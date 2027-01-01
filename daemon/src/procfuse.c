/*
 * ADR-0262 / issue #336 -- the host-side FUSE server behind a
 * container's own /proc/meminfo and friends. See daemon/include/procfuse.h
 * for why it is one server rather than one per container.
 *
 * The FUSE ABI comes from the kernel's own <linux/fuse.h>, not from
 * libfuse. That is not a compromise of ADR-0262's "raw protocol"
 * decision, it is what the decision meant: the argument against libfuse
 * was its ABI surface, its FUSE_USE_VERSION to track and a third-party
 * dependency for one consumer, none of which a uapi header brings. This
 * project already includes <linux/rtnetlink.h>, <linux/netlink.h> and
 * <linux/veth.h> the same way.
 *
 * Checked before relying on it, because this platform has been bitten
 * by a kernel header before: <linux/fuse.h> contains no
 * __attribute__((packed)) at all, so ADR-0008's TCC packing trap --
 * where TCC silently ignores the attribute and lays a struct out
 * differently from the kernel -- cannot apply here. Every field is a
 * naturally aligned u32/u64 with explicit padding.
 */
#include "procfuse.h"
#include "proctitle.h"

#include "logstore.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/fuse.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <sys/statfs.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define CGROUP_ROOT "/sys/fs/cgroup"
#define FUSE_DEV "/dev/fuse"

/*
 * One request plus its payload. FUSE negotiates max_write in INIT; this
 * is a read-only filesystem that never receives a write, so the only
 * inbound payload of any size is a path component. The kernel will not
 * send more than this because INIT says so.
 */
#define PROCFUSE_BUF_MAX 65536

/* Longest file this synthesises. cpuinfo on a many-CPU host is the one
 * that grows; a stanza is a few hundred bytes and this bounds it well
 * above anything a stanza-per-CPU listing reaches on real hardware. */
#define PROCFUSE_CONTENT_MAX 65536

static const struct procfuse_file g_files[] = PROCFUSE_FILES;

static pid_t g_server_pid = -1;
static char g_mount_path[PATH_MAX];
static int g_mounted;

/* ------------------------------------------------------------------ */
/* cgroup resolution: the request's pid, not the server's own cgroup    */
/* ------------------------------------------------------------------ */

/*
 * /proc/<pid>/cgroup on a cgroup v2 host is one line, "0::/<path>".
 *
 * A container's own line is its path in the HOST's hierarchy, which is
 * what this needs -- the server reads /sys/fs/cgroup/<path>/... from
 * outside. Note the container itself cannot do this: a build container
 * has no cgroup tree mounted at all (measured, probe-cgroup-view/1),
 * which is exactly why the server is on this side.
 *
 * Returns 0 and fills out with an absolute directory under
 * /sys/fs/cgroup, or -1 when the pid is gone, unreadable, or at the
 * root -- in which case the caller reports the host's real numbers,
 * which is the correct answer for a process that is not confined.
 */
static int cgroup_dir_for_pid(uint32_t pid, char *out, size_t out_size)
{
	char path[64];
	char line[PATH_MAX];
	FILE *f;
	char *rel;
	size_t len;

	snprintf(path, sizeof(path), "/proc/%u/cgroup", (unsigned)pid);
	f = fopen(path, "r");
	if (f == NULL)
		return -1;
	line[0] = '\0';
	while (fgets(line, sizeof(line), f) != NULL) {
		if (strncmp(line, "0::", 3) == 0)
			break;
		line[0] = '\0';
	}
	fclose(f);
	if (line[0] == '\0')
		return -1;

	rel = line + 3;
	len = strlen(rel);
	while (len > 0 && (rel[len - 1] == '\n' || rel[len - 1] == '\r'))
		rel[--len] = '\0';
	/* "/" means the root cgroup: not confined, so no limits to report. */
	if (len == 0 || (len == 1 && rel[0] == '/'))
		return -1;
	if (snprintf(out, out_size, CGROUP_ROOT "%s", rel) >= (int)out_size)
		return -1;
	return 0;
}

/*
 * One number out of one cgroup file. Returns `absent` for a missing
 * file, an unreadable one, or the literal "max" -- all three mean "no
 * limit here", and collapsing them is right because the caller's next
 * move is identical for each.
 */
static long long cgroup_ll(const char *dir, const char *file, long long absent)
{
	char path[PATH_MAX];
	char buf[64];
	FILE *f;
	long long v;

	if (dir == NULL)
		return absent;
	if (snprintf(path, sizeof(path), "%s/%s", dir, file) >= (int)sizeof(path))
		return absent;
	f = fopen(path, "r");
	if (f == NULL)
		return absent;
	if (fgets(buf, sizeof(buf), f) == NULL) {
		fclose(f);
		return absent;
	}
	fclose(f);
	if (strncmp(buf, "max", 3) == 0)
		return absent;
	errno = 0;
	v = strtoll(buf, NULL, 10);
	if (errno != 0)
		return absent;
	return v;
}

/* One key out of a flat "key value\n" cgroup file (memory.stat). */
static long long cgroup_stat_key(const char *dir, const char *file, const char *key,
                                  long long absent)
{
	char path[PATH_MAX];
	char line[256];
	FILE *f;
	size_t keylen = strlen(key);
	long long v = absent;

	if (dir == NULL)
		return absent;
	if (snprintf(path, sizeof(path), "%s/%s", dir, file) >= (int)sizeof(path))
		return absent;
	f = fopen(path, "r");
	if (f == NULL)
		return absent;
	while (fgets(line, sizeof(line), f) != NULL) {
		if (strncmp(line, key, keylen) == 0 && line[keylen] == ' ') {
			v = strtoll(line + keylen + 1, NULL, 10);
			break;
		}
	}
	fclose(f);
	return v;
}

/* The host's own value for a /proc/meminfo key, in kB. */
static long long host_meminfo_kb(const char *key)
{
	char line[256];
	FILE *f;
	size_t keylen = strlen(key);
	long long v = 0;

	f = fopen("/proc/meminfo", "r");
	if (f == NULL)
		return 0;
	while (fgets(line, sizeof(line), f) != NULL) {
		if (strncmp(line, key, keylen) == 0 && line[keylen] == ':') {
			v = strtoll(line + keylen + 1, NULL, 10);
			break;
		}
	}
	fclose(f);
	return v;
}

/* ------------------------------------------------------------------ */
/* content synthesis                                                    */
/* ------------------------------------------------------------------ */

/*
 * Every /proc/meminfo field cgroup v2 can actually answer, in one
 * table, because the alternative is a chain of strcmp()s in the
 * streaming loop and one of them silently not matching.
 *
 * `kb` is the value in kB. A key absent from this table is passed
 * through from the host unchanged.
 *
 * WHY NOT JUST PASS THE HOST'S THROUGH. A 1 GiB container would then
 * report the host's `Active: 3 GB` -- a field larger than its own
 * MemTotal, which is not merely imprecise but arithmetically impossible
 * and will confuse any tool that cross-checks them.
 *
 * WHY NOT JUST EMIT THE FEW WE KNOW. That was the first version: eight
 * fields where the host has fifty, so everything reading Active, Dirty,
 * Slab, SReclaimable, AnonPages, Mapped or PageTables got nothing at
 * all (#359).
 *
 * The fields deliberately left to the host are the ones no cgroup
 * accounts: HugePages_*, Vmalloc*, DirectMap*, CommitLimit,
 * HardwareCorrupted and friends. They describe the machine, not the
 * cgroup, and are the same for every reader.
 */
static int meminfo_override(const char *cg, const char *key, size_t keylen, long long *kb)
{
	long long limit = cgroup_ll(cg, "memory.max", -1);
	long long total_kb, cur_kb;
	long long swap_total_kb, swap_cur_kb;

	if (limit < 0) {
		total_kb = host_meminfo_kb("MemTotal");
		cur_kb = total_kb - host_meminfo_kb("MemFree");
	} else {
		total_kb = limit / 1024;
		cur_kb = cgroup_ll(cg, "memory.current", 0) / 1024;
	}
	if (cur_kb < 0)
		cur_kb = 0;
	if (cur_kb > total_kb)
		cur_kb = total_kb;

	swap_total_kb = cgroup_ll(cg, "memory.swap.max", -1);
	swap_total_kb = swap_total_kb < 0 ? 0 : swap_total_kb / 1024;
	swap_cur_kb = cgroup_ll(cg, "memory.swap.current", 0) / 1024;
	if (swap_cur_kb < 0)
		swap_cur_kb = 0;

#define MSTAT(k) (cgroup_stat_key(cg, "memory.stat", (k), 0) / 1024)
#define MATCH(name) (keylen == sizeof(name) - 1 && strncmp(key, (name), keylen) == 0)

	if (MATCH("MemTotal")) {
		*kb = total_kb;
	} else if (MATCH("MemFree")) {
		*kb = total_kb - cur_kb;
	} else if (MATCH("MemAvailable")) {
		/* Reclaimable page cache counts as available even though it is
		 * in use -- that is what MemAvailable means and why it is not
		 * MemFree. */
		long long avail = total_kb - cur_kb + MSTAT("inactive_file");

		*kb = avail < 0 ? 0 : (avail > total_kb ? total_kb : avail);
	} else if (MATCH("Buffers")) {
		/* cgroup v2 does not separate buffer cache from page cache;
		 * all of it is reported as Cached. Zero here is a real answer,
		 * not a placeholder. */
		*kb = 0;
	} else if (MATCH("Cached")) {
		*kb = MSTAT("file");
	} else if (MATCH("SwapCached")) {
		*kb = 0;
	} else if (MATCH("SwapTotal")) {
		*kb = swap_total_kb;
	} else if (MATCH("SwapFree")) {
		*kb = swap_total_kb - swap_cur_kb;
	} else if (MATCH("Active")) {
		*kb = MSTAT("active_anon") + MSTAT("active_file");
	} else if (MATCH("Inactive")) {
		*kb = MSTAT("inactive_anon") + MSTAT("inactive_file");
	} else if (MATCH("Active(anon)")) {
		*kb = MSTAT("active_anon");
	} else if (MATCH("Inactive(anon)")) {
		*kb = MSTAT("inactive_anon");
	} else if (MATCH("Active(file)")) {
		*kb = MSTAT("active_file");
	} else if (MATCH("Inactive(file)")) {
		*kb = MSTAT("inactive_file");
	} else if (MATCH("Unevictable")) {
		*kb = MSTAT("unevictable");
	} else if (MATCH("Dirty")) {
		*kb = MSTAT("file_dirty");
	} else if (MATCH("Writeback")) {
		*kb = MSTAT("file_writeback");
	} else if (MATCH("AnonPages")) {
		*kb = MSTAT("anon");
	} else if (MATCH("Mapped")) {
		*kb = MSTAT("file_mapped");
	} else if (MATCH("Shmem")) {
		*kb = MSTAT("shmem");
	} else if (MATCH("KReclaimable") || MATCH("SReclaimable")) {
		*kb = MSTAT("slab_reclaimable");
	} else if (MATCH("SUnreclaim")) {
		*kb = MSTAT("slab_unreclaimable");
	} else if (MATCH("Slab")) {
		*kb = MSTAT("slab");
	} else if (MATCH("KernelStack")) {
		*kb = MSTAT("kernel_stack");
	} else if (MATCH("PageTables")) {
		*kb = MSTAT("pagetables");
	} else {
		return 0;
	}
#undef MATCH
#undef MSTAT
	if (*kb < 0)
		*kb = 0;
	return 1;
}

/*
 * The host's /proc/meminfo with every field this cgroup can answer
 * written over it, and the rest passed through.
 *
 * ADR-0262 is explicit that these are never fractions of the limit. A
 * process deciding whether it can allocate reads exactly these fields,
 * and a fixed half is a lie in both directions -- it refuses work that
 * would fit and admits work that will not.
 */
static size_t render_meminfo(const char *cg, char *out, size_t cap)
{
	FILE *f;
	char line[512];
	size_t len = 0;

	f = fopen("/proc/meminfo", "r");
	if (f == NULL)
		return 0;
	while (fgets(line, sizeof(line), f) != NULL) {
		const char *colon = strchr(line, ':');
		long long kb;

		if (colon != NULL &&
		    meminfo_override(cg, line, (size_t)(colon - line), &kb)) {
			len += (size_t)snprintf(out + len, len < cap ? cap - len : 0,
			                         "%.*s:%*lld kB\n", (int)(colon - line), line,
			                         (int)(23 - (colon - line)), kb);
			continue;
		}
		if (len < cap)
			len += (size_t)snprintf(out + len, cap - len, "%s", line);
	}
	fclose(f);
	return len < cap ? len : cap;
}

/*
 * Counts the CPUs in a cpuset list ("0-1", "0,2-3", "" for none).
 * Returns -1 when the file is absent or empty, which means unconfined.
 */
static int cpuset_count(const char *cg)
{
	char path[PATH_MAX];
	char buf[512];
	FILE *f;
	const char *p;
	int n = 0;

	if (cg == NULL)
		return -1;
	if (snprintf(path, sizeof(path), "%s/cpuset.cpus.effective", cg) >= (int)sizeof(path))
		return -1;
	f = fopen(path, "r");
	if (f == NULL)
		return -1;
	if (fgets(buf, sizeof(buf), f) == NULL) {
		fclose(f);
		return -1;
	}
	fclose(f);

	p = buf;
	while (*p != '\0' && *p != '\n') {
		long a, b;
		char *end;

		a = strtol(p, &end, 10);
		if (end == p)
			break;
		p = end;
		b = a;
		if (*p == '-') {
			p++;
			b = strtol(p, &end, 10);
			if (end == p)
				break;
			p = end;
		}
		if (b >= a)
			n += (int)(b - a + 1);
		if (*p == ',')
			p++;
	}
	return n > 0 ? n : -1;
}

/*
 * The host's own per-processor stanzas, renumbered 0..n-1, truncated to
 * the cpuset's count.
 *
 * It follows cpuset.cpus.effective and deliberately NOT cpu.max. That is
 * the measured decision (ADR-0262, probe-cgroup-view): a build
 * container's quota is exactly one CPU while nproc reports 2, and nproc
 * reads sched_getaffinity, which a cpuset constrains and a quota does
 * not. A cpuinfo derived from the quota would report 1 and turn every
 * `make -j$(nproc)` into -j1, with nothing in the build output saying
 * why.
 *
 * Real stanzas rather than a synthetic vendor and model, because things
 * read those fields.
 */
static size_t render_cpuinfo(const char *cg, char *out, size_t cap)
{
	FILE *f;
	char line[512];
	int want = cpuset_count(cg);
	int emitted = 0;
	size_t len = 0;
	int skipping = 0;

	f = fopen("/proc/cpuinfo", "r");
	if (f == NULL)
		return 0;
	while (fgets(line, sizeof(line), f) != NULL) {
		if (strncmp(line, "processor", 9) == 0) {
			if (want > 0 && emitted >= want) {
				skipping = 1;
				continue;
			}
			skipping = 0;
			len += (size_t)snprintf(out + len, len < cap ? cap - len : 0,
			                         "processor\t: %d\n", emitted);
			emitted++;
			continue;
		}
		if (skipping)
			continue;
		/*
		 * Topology has to agree with the processor count, or a tool
		 * reads one CPU and two siblings and believes whichever it
		 * asked for second. Measured before this existed: a container
		 * pinned to `cpuset_cpus: "0"` emitted one processor block
		 * carrying the host's `siblings: 2` and `cpu cores: 2`.
		 */
		if (want > 0 && strncmp(line, "siblings", 8) == 0) {
			len += (size_t)snprintf(out + len, len < cap ? cap - len : 0,
			                         "siblings\t: %d\n", want);
			continue;
		}
		if (want > 0 && strncmp(line, "cpu cores", 9) == 0) {
			len += (size_t)snprintf(out + len, len < cap ? cap - len : 0,
			                         "cpu cores\t: %d\n", want);
			continue;
		}
		if (len < cap)
			len += (size_t)snprintf(out + len, cap - len, "%s", line);
	}
	fclose(f);
	return len < cap ? len : cap;
}

/*
 * ------------------------------------------------------------------
 * One time base for every renderer that needs one (#359)
 * ------------------------------------------------------------------
 *
 * /proc/stat's idle column and /proc/uptime's second field are the same
 * quantity in different units, so they are computed once, here. When
 * they were computed separately they were both simply zero; if they
 * were computed separately and correctly they would still drift apart,
 * and a tool that cross-checks them would see a machine whose numbers
 * do not add up.
 */

/*
 * Walks the cgroup's threads ONCE, its own and every descendant
 * cgroup's, and answers everything that needs them: when the oldest
 * thread in this container started, how many of its threads are
 * running or blocked right now, and how many there are.
 *
 * THREADS, NOT PROCESSES, AND THE SUBTREE, NOT THE LEAF (ADR-0349).
 * The kernel's procs_running, procs_blocked and load average all count
 * tasks, which are threads, so a walk of cgroup.procs undercounts every
 * multi-threaded process. And a container that delegates sub-cgroups
 * (CLONE_NEWCGROUP) keeps its threads below its root, where its own
 * cgroup.threads is empty. One walk serves /proc/stat, /proc/uptime and
 * the load-average sampler, so the three cannot disagree. The oldest
 * thread is the oldest process's main thread, so uptime is unchanged
 * by the switch.
 *
 * WHY THE OLDEST PROCESS AND NOT THE CGROUP DIRECTORY'S mtime. The
 * first version anchored container uptime on the cgroup directory's
 * mtime, which has two faults measured rather than supposed. A
 * directory's mtime moves whenever an entry is added, and this
 * platform's own src/cgroup.c records the case in as many words -- a
 * nested cixd enables subtree_control on its own cgroup, so a container
 * that runs containers gains child cgroups and its uptime would jump
 * backwards to zero. And mtime is realtime, so an NTP step moves it;
 * `starttime` is measured in ticks since boot and cannot be stepped.
 *
 * cix-init is pid 1 in every container for that container's whole life
 * (ADR-0260), so the oldest process is always there to ask.
 *
 * Field 22 of /proc/<pid>/stat is parsed from the LAST ')' rather than
 * by counting from the start: field 2 is the executable name, it is not
 * escaped, and a process really can be called "foo) 1 2 3 (bar".
 */
struct cgroup_threads_info {
	long long oldest_starttime_ticks; /* -1 when nothing was readable */
	long long running;
	long long blocked;
	long long threads;
};

/* A delegated tree deeper than this is not walked further: the bound
 * keeps a hostile container from making the walk unbounded, and no
 * real nesting comes near it. */
#define CGROUP_WALK_DEPTH_MAX 16

static void threads_info_clear(struct cgroup_threads_info *t)
{
	t->oldest_starttime_ticks = -1;
	t->running = 0;
	t->blocked = 0;
	t->threads = 0;
}

static void threads_info_add(struct cgroup_threads_info *into, const struct cgroup_threads_info *t)
{
	into->running += t->running;
	into->blocked += t->blocked;
	into->threads += t->threads;
	if (t->oldest_starttime_ticks >= 0 &&
	    (into->oldest_starttime_ticks < 0 ||
	     t->oldest_starttime_ticks < into->oldest_starttime_ticks))
		into->oldest_starttime_ticks = t->oldest_starttime_ticks;
}

/* The threads listed in one cgroup's own cgroup.threads, added to out. */
static void cgroup_threads_own(const char *cg, struct cgroup_threads_info *out)
{
	char path[PATH_MAX];
	char line[64];
	FILE *f;

	if (snprintf(path, sizeof(path), "%s/cgroup.threads", cg) >= (int)sizeof(path))
		return;
	f = fopen(path, "r");
	if (f == NULL)
		return;
	while (fgets(line, sizeof(line), f) != NULL) {
		char statpath[64];
		char buf[1024];
		FILE *sf;
		char *close_paren;
		char *p;
		size_t n;
		long pid = strtol(line, NULL, 10);
		int field;
		char state = '\0';

		if (pid <= 0)
			continue;
		snprintf(statpath, sizeof(statpath), "/proc/%ld/stat", pid);
		sf = fopen(statpath, "r");
		if (sf == NULL)
			continue; /* exited between the list and the read */
		n = fread(buf, 1, sizeof(buf) - 1, sf);
		fclose(sf);
		buf[n] = '\0';

		close_paren = strrchr(buf, ')');
		if (close_paren == NULL || close_paren[1] == '\0')
			continue;
		p = close_paren + 1;

		/*
		 * p now sits just before field 3. starttime is field 22, so it
		 * is the 20th whitespace-separated token from here.
		 */
		for (field = 3; field <= 22; field++) {
			while (*p == ' ')
				p++;
			if (*p == '\0')
				break;
			if (field == 3)
				state = *p;
			if (field == 22) {
				long long st = strtoll(p, NULL, 10);

				if (st >= 0 && (out->oldest_starttime_ticks < 0 ||
				                st < out->oldest_starttime_ticks))
					out->oldest_starttime_ticks = st;
				break;
			}
			while (*p != '\0' && *p != ' ')
				p++;
		}
		out->threads++;
		if (state == 'R')
			out->running++;
		else if (state == 'D')
			out->blocked++;
	}
	fclose(f);
}

struct load_pass;
static void load_record(struct load_pass *pass, const char *dir,
                        const struct cgroup_threads_info *t);

/*
 * `dir` is a PATH_MAX buffer holding the cgroup's directory; each child
 * is appended in place and cut off again, so a walk allocates nothing.
 * The subtree's totals are summed bottom-up, so every thread is read
 * once per walk however deep it sits. With `pass` set, every cgroup on
 * the way is recorded for the load-average sampler (ADR-0349).
 */
static void cgroup_threads_walk(char *dir, int depth, struct cgroup_threads_info *out,
                                struct load_pass *pass)
{
	size_t len = strlen(dir);
	DIR *d;
	struct dirent *de;

	threads_info_clear(out);
	cgroup_threads_own(dir, out);
	if (depth < CGROUP_WALK_DEPTH_MAX) {
		d = opendir(dir);
		while (d != NULL && (de = readdir(d)) != NULL) {
			struct cgroup_threads_info child;

			if (de->d_type != DT_DIR || de->d_name[0] == '.')
				continue;
			if (len + 1 + strlen(de->d_name) >= PATH_MAX)
				continue;
			dir[len] = '/';
			strcpy(dir + len + 1, de->d_name);
			cgroup_threads_walk(dir, depth + 1, &child, pass);
			dir[len] = '\0';
			threads_info_add(out, &child);
		}
		if (d != NULL)
			closedir(d);
	}
	if (pass != NULL)
		load_record(pass, dir, out);
}

static void cgroup_threads_scan(const char *cg, struct cgroup_threads_info *out)
{
	char dir[PATH_MAX];

	threads_info_clear(out);
	if (cg == NULL || snprintf(dir, sizeof(dir), "%s", cg) >= (int)sizeof(dir))
		return;
	cgroup_threads_walk(dir, 0, out, NULL);
}

/* The host's own uptime in seconds, which every fallback here needs. */
static double host_uptime_seconds(void)
{
	FILE *f = fopen("/proc/uptime", "r");
	double up = 0.0;

	if (f == NULL)
		return 0.0;
	if (fscanf(f, "%lf", &up) != 1)
		up = 0.0;
	fclose(f);
	return up;
}

/*
 * How long this container has been up, in seconds.
 *
 * Falls back to the cgroup directory's mtime when the thread list
 * cannot be read, and to the host's uptime when there is no cgroup at
 * all -- an unconfined reader is genuinely looking at the host.
 */
static double container_uptime(const char *cg, const struct cgroup_threads_info *procs)
{
	long ticks = sysconf(_SC_CLK_TCK);
	double host_up = host_uptime_seconds();
	struct stat st;

	if (cg == NULL)
		return host_up;
	if (ticks <= 0)
		ticks = 100;
	if (procs->oldest_starttime_ticks >= 0) {
		double up = host_up - (double)procs->oldest_starttime_ticks / (double)ticks;

		return up > 0.0 ? up : 0.0;
	}
	if (stat(cg, &st) == 0) {
		struct timespec now;

		if (clock_gettime(CLOCK_REALTIME, &now) == 0) {
			double up = (double)(now.tv_sec - st.st_mtim.tv_sec) +
			            ((double)now.tv_nsec - (double)st.st_mtim.tv_nsec) / 1e9;

			return up > 0.0 ? up : 0.0;
		}
	}
	return host_up;
}

/*
 * How many processors this container can run on AT ONCE. This is a
 * parallelism bound and it deliberately ignores the quota -- see
 * container_cpu_allowance() below for why the two are different
 * questions, and procfuse.h for why cpuinfo must answer this one.
 */
static int container_ncpu(const char *cg)
{
	int n = cpuset_count(cg);
	long host;

	if (n > 0)
		return n;
	host = sysconf(_SC_NPROCESSORS_ONLN);
	return host > 0 ? (int)host : 1;
}

/*
 * How much CPU this container may consume over time, in CPUs -- which
 * is a THROUGHPUT bound and can be fractional.
 *
 * TWO DIFFERENT LIMITS, AND ONLY ONE OF THEM IS THE CPU COUNT.
 * `cpuset.cpus.effective` says how many CPUs may run this container's
 * tasks simultaneously; `cpu.max` says how much CPU time it may use per
 * period. A container can have one CPU in its cpuset and a quota of
 * half a CPU, and its real ceiling is the smaller of the two.
 *
 * Using the cpuset alone here was a real bug and exactly the one this
 * whole feature exists to prevent. A container pinned to one CPU with
 * `cpu.max` of "50000 100000" cannot exceed half a CPU; running flat
 * out against that cap, a capacity of uptime x 1 CPU makes the busy
 * half of the total and every tool reports 50% -- "half idle" for a
 * workload with no headroom whatsoever, which is #278/#279's own shape:
 * a number that says there is room when there is none. With the quota
 * in the denominator the same container reads ~100%, which is true and
 * is what tells an operator it is throttled.
 *
 * NOT the same question as cpuinfo's processor count, and procfuse.h
 * records why that one follows the cpuset instead: a quota-derived
 * processor count would turn every `make -j$(nproc)` here into -j1.
 * Parallelism and throughput are separate limits and each file answers
 * the one its readers act on.
 */
static double container_cpu_allowance(const char *cg)
{
	double cpus = (double)container_ncpu(cg);
	char path[PATH_MAX];
	char buf[64];
	FILE *f;
	double quota_cpus;

	if (cg == NULL)
		return cpus;
	if (snprintf(path, sizeof(path), "%s/cpu.max", cg) >= (int)sizeof(path))
		return cpus;
	f = fopen(path, "r");
	if (f == NULL)
		return cpus;
	if (fgets(buf, sizeof(buf), f) == NULL) {
		fclose(f);
		return cpus;
	}
	fclose(f);
	/* Unlimited: the cpuset alone decides. */
	if (procfuse_cpu_max_parse(buf, &quota_cpus) != 0)
		return cpus;
	if (quota_cpus < cpus)
		cpus = quota_cpus;
	return cpus;
}

/*
 * cpu.max's text ("<quota> <period>" in microseconds, or "max <period>")
 * as a number of CPUs. This is the one place that reads that format: the
 * /proc renderers above and GET /containers/{name}/stats both use it.
 * Returns 0 and sets *cpus when a limit is set; -1 when there is none
 * ("max") or the text is not a positive quota and period, so a caller
 * never gets a 0 that would pass for a limit.
 */
int procfuse_cpu_max_parse(const char *text, double *cpus)
{
	long long quota, period;
	char *end;

	if (text == NULL || strncmp(text, "max", 3) == 0)
		return -1;
	quota = strtoll(text, &end, 10);
	period = strtoll(end, NULL, 10);
	if (quota <= 0 || period <= 0)
		return -1;
	*cpus = (double)quota / (double)period;
	return 0;
}

/*
 * The cgroup's CPU accounting in /proc/stat's own units, with the idle
 * column SYNTHESISED rather than left at zero.
 *
 * This is the defect that made #359 worth doing. cgroup v2 accounts
 * only busy time -- there is no idle counter -- and the first version
 * emitted 0 for it. Every CPU-percentage tool computes
 * 100 x (total - idle) / total over a delta, so an idle column pinned
 * at zero makes the denominator the busy time itself and the answer
 * 100% at any load above nothing. Measured on 192.168.15.95: a
 * container given one CPU and one busy loop for 15 s went from
 * `cpu 0 0 0 ...` to `cpu 1501 0 0 ...`, and a container using HALF a
 * CPU would read 100% by the same arithmetic while truly using 50%.
 * That is worse than reporting the host's figures, because it is
 * confidently wrong rather than obviously foreign.
 *
 * Idle is what the container could have used and did not:
 * uptime x ncpus x HZ, less what it did use. Clamped at zero because
 * the two clocks are sampled independently and a busy container can
 * momentarily account for more than the window suggests.
 */
/*
 * A /proc/stat counter MUST NOT go backwards, and a synthesised one can.
 *
 * Measured on 192.168.15.95 (v2.57.25), a container pegged at a
 * half-CPU cap over 20 s: `delta: [1001, 0, 1, -1, ...]` -- the idle
 * column fell by one tick between samples. The cause is real rather
 * than rounding: idle is capacity minus busy, and CFS bandwidth lets a
 * container overrun its nominal quota slightly within a period, so
 * measured busy (1002 ticks) can exceed capacity computed from the
 * nominal quota (1001). Clamping idle at zero stops it going negative;
 * it does not stop it FALLING from one to zero.
 *
 * That matters because every consumer of /proc/stat computes a delta,
 * and several compute it in unsigned arithmetic, where a one-tick
 * decrease becomes a number near 2^64 and the percentage derived from
 * it is nonsense. The kernel's own counters are monotonic and a reader
 * is entitled to rely on it.
 *
 * So the last value served for a cgroup is remembered and never
 * lowered. The table is small and fixed: there are at most
 * REGISTRY_MAX_CONTAINERS live cgroups and this process serves them
 * all.
 *
 * KEYED ON THE PATH, THE CONTAINER'S START TIME, AND ITS ALLOWANCE.
 *
 * The start time, because cgroup names are reused constantly -- build
 * slots are literally named after the slot index (src/cgroup.c says
 * so). Without it, a new container inheriting a recycled name would
 * inherit its predecessor's idle floor and report a pinned,
 * far-too-high idle for its whole life.
 *
 * The allowance, because idle is capacity-so-far less busy-so-far, and
 * changing a container's cpu.max or cpuset changes what capacity-so-far
 * even means. That is an operator action recomputing the basis, not the
 * jitter this floor exists to absorb, so the floor starts over. It is
 * the one moment the served counter may legitimately step down, and it
 * is deliberate: pinning idle to a floor computed under a limit that no
 * longer applies would be a permanently wrong number rather than a
 * momentarily surprising one.
 */
#define IDLE_CACHE_MAX 128

struct idle_cache_entry {
	char cg[PATH_MAX];
	long long starttime_ticks;
	double allowance;
	long long idle;
	unsigned long long used; /* for replacing the least recently seen */
};

static struct idle_cache_entry g_idle_cache[IDLE_CACHE_MAX];
static unsigned long long g_idle_clock;

static long long idle_monotonic(const char *cg, const struct cgroup_threads_info *procs,
                                 double allowance, long long idle)
{
	struct idle_cache_entry *slot = NULL;
	struct idle_cache_entry *oldest = &g_idle_cache[0];
	int i;

	if (cg == NULL)
		return idle;

	for (i = 0; i < IDLE_CACHE_MAX; i++) {
		struct idle_cache_entry *e = &g_idle_cache[i];

		if (e->cg[0] != '\0' && strcmp(e->cg, cg) == 0) {
			slot = e;
			break;
		}
		if (e->cg[0] == '\0') {
			slot = e;
			break;
		}
		if (e->used < oldest->used)
			oldest = e;
	}
	if (slot == NULL)
		slot = oldest;

	/* A recycled name, a different occupant, or a changed limit all
	 * mean the counter has a new basis and the floor starts over. */
	if (slot->cg[0] == '\0' || strcmp(slot->cg, cg) != 0 ||
	    slot->starttime_ticks != procs->oldest_starttime_ticks ||
	    slot->allowance != allowance) {
		snprintf(slot->cg, sizeof(slot->cg), "%s", cg);
		slot->starttime_ticks = procs->oldest_starttime_ticks;
		slot->allowance = allowance;
		slot->idle = idle;
	} else if (idle > slot->idle) {
		slot->idle = idle;
	}
	slot->used = ++g_idle_clock;
	return slot->idle;
}

struct cpu_times {
	long long user;   /* ticks */
	long long system; /* ticks */
	long long idle;   /* ticks */
	int ncpu;
	double uptime; /* seconds */
};

static void cgroup_cpu_times(const char *cg, const struct cgroup_threads_info *procs,
                              struct cpu_times *t)
{
	long long user_usec = cgroup_stat_key(cg, "cpu.stat", "user_usec", 0);
	long long system_usec = cgroup_stat_key(cg, "cpu.stat", "system_usec", 0);
	long ticks = sysconf(_SC_CLK_TCK);
	long long capacity;
	double allowance;

	if (ticks <= 0)
		ticks = 100;
	if (user_usec < 0)
		user_usec = 0;
	if (system_usec < 0)
		system_usec = 0;

	/*
	 * usec -> ticks as (usec * HZ) / 1000000, not usec / (1000000 / HZ):
	 * the latter truncates the divisor first and is wrong for any HZ
	 * that does not divide 1000000 exactly.
	 */
	t->user = user_usec * ticks / 1000000;
	t->system = system_usec * ticks / 1000000;
	t->ncpu = container_ncpu(cg);
	t->uptime = container_uptime(cg, procs);

	/*
	 * The denominator is the ALLOWANCE, not the processor count: a
	 * container held at half a CPU by cpu.max is at its ceiling, and
	 * dividing by a whole CPU would report it half idle.
	 */
	allowance = container_cpu_allowance(cg);
	capacity = (long long)(t->uptime * allowance * (double)ticks);
	t->idle = capacity - t->user - t->system;
	if (t->idle < 0)
		t->idle = 0;
	t->idle = idle_monotonic(cg, procs, allowance, t->idle);
}

/*
 * /proc/uptime: this container's age, and the idle time that goes with
 * it. Both from the one time base above, so the second field here and
 * /proc/stat's idle column are always the same quantity.
 */
static size_t render_uptime(const char *cg, char *out, size_t cap)
{
	struct cgroup_threads_info procs;
	struct cpu_times t;
	long ticks = sysconf(_SC_CLK_TCK);

	if (ticks <= 0)
		ticks = 100;
	if (cg == NULL)
		return (size_t)snprintf(out, cap, "%.2f %.2f\n", host_uptime_seconds(), 0.0);

	cgroup_threads_scan(cg, &procs);
	cgroup_cpu_times(cg, &procs, &t);
	return (size_t)snprintf(out, cap, "%.2f %.2f\n", t.uptime, (double)t.idle / (double)ticks);
}

/*
 * /proc/stat: the host's file with what this cgroup knows written over
 * it, rather than a short file of our own.
 *
 * PASSTHROUGH IS THE POINT, and it is the same shape render_cpuinfo
 * already uses. The first version emitted seven lines of its own and
 * every field it could not compute was a fabricated zero -- which is a
 * different and worse thing than a host value. Two of those zeros were
 * real breakage rather than mere absence:
 *
 *   btime 0    /proc/<pid>/stat's `starttime` is jiffies since HOST
 *              boot and is not namespaced, and ps/top compute a
 *              process's wall-clock start as btime + starttime/HZ. So
 *              btime MUST stay the host's: a container-relative one
 *              would be wrong by the host's whole uptime, and zero puts
 *              every process in 1970.
 *
 *   no cpuN    htop draws no CPU meters at all without per-CPU lines.
 *
 * intr, ctxt, processes and softirq are passed through for the same
 * reason: cgroup v2 does not account them, and the host's true number
 * is a better answer than an invented zero.
 *
 * The per-CPU lines split the aggregate evenly. cgroup v2 has no
 * per-CPU breakdown to draw on, and an even split is the one
 * distribution that is guaranteed to sum back to the total a tool also
 * reads on the `cpu` line.
 */
static size_t render_stat(const char *cg, char *out, size_t cap)
{
	struct cgroup_threads_info procs;
	struct cpu_times t;
	FILE *f;
	char line[4096];
	size_t len = 0;
	int i;

	cgroup_threads_scan(cg, &procs);
	cgroup_cpu_times(cg, &procs, &t);

	f = fopen("/proc/stat", "r");
	if (f == NULL)
		return 0;
	while (fgets(line, sizeof(line), f) != NULL) {
		if (strncmp(line, "cpu", 3) == 0 && (line[3] == ' ' || (line[3] >= '0' && line[3] <= '9'))) {
			/*
			 * Both the aggregate and every host per-CPU line are
			 * dropped here; ours are emitted once, in their place,
			 * when the aggregate comes past.
			 */
			if (line[3] != ' ')
				continue;
			len += (size_t)snprintf(out + len, len < cap ? cap - len : 0,
			                         "cpu  %lld 0 %lld %lld 0 0 0 0 0 0\n", t.user, t.system,
			                         t.idle);
			for (i = 0; i < t.ncpu; i++) {
				long long u = t.user / t.ncpu;
				long long s = t.system / t.ncpu;
				long long d = t.idle / t.ncpu;

				/* The remainder lands on cpu0 so the parts sum to
				 * the whole rather than quietly losing up to
				 * ncpu-1 ticks per column. */
				if (i == 0) {
					u += t.user % t.ncpu;
					s += t.system % t.ncpu;
					d += t.idle % t.ncpu;
				}
				len += (size_t)snprintf(out + len, len < cap ? cap - len : 0,
				                         "cpu%d %lld 0 %lld %lld 0 0 0 0 0 0\n", i, u, s, d);
			}
			continue;
		}
		if (strncmp(line, "procs_running", 13) == 0) {
			len += (size_t)snprintf(out + len, len < cap ? cap - len : 0,
			                         "procs_running %lld\n",
			                         procs.running > 0 ? procs.running : 1);
			continue;
		}
		if (strncmp(line, "procs_blocked", 13) == 0) {
			len += (size_t)snprintf(out + len, len < cap ? cap - len : 0,
			                         "procs_blocked %lld\n", procs.blocked);
			continue;
		}
		if (len < cap)
			len += (size_t)snprintf(out + len, cap - len, "%s", line);
	}
	fclose(f);
	return len < cap ? len : cap;
}

/* ------------------------------------------------------------------ */
/* load average: sampled, not computed at read (ADR-0349)              */
/* ------------------------------------------------------------------ */

/*
 * The kernel keeps no load average per cgroup, so the server keeps one,
 * by the kernel's own arithmetic (kernel/sched/loadavg.c): every
 * LOAD_FREQ (5 s) each average moves toward the count of running plus
 * uninterruptible tasks, in 11-bit fixed point.
 */
#define LOAD_FSHIFT 11
#define LOAD_FIXED_1 (1UL << LOAD_FSHIFT)
static const unsigned long g_load_exp[3] = { 1884, 2014, 2037 }; /* EXP_1, EXP_5, EXP_15 */

static unsigned long load_calc(unsigned long load, unsigned long exp, unsigned long active)
{
	unsigned long newload = load * exp + active * (LOAD_FIXED_1 - exp);

	if (active >= load)
		newload += LOAD_FIXED_1 - 1;
	return newload / LOAD_FIXED_1;
}

/*
 * The table cixd and the server share, mapped before the fork exactly
 * as stallwatch maps its page (stallwatch.c), and with that file's
 * convention: every field volatile, no atomics.
 *
 * Only the server writes. Each entry's seq is odd while it does, so a
 * reader copies an entry between two reads of seq and keeps the copy
 * only when both are the same even number. That is correct on x86-64
 * because stores are not reordered with other stores and loads are not
 * reordered with other loads, and volatile keeps the compiler from
 * reordering either. `used` is a high-water mark, so a lookup and a
 * pass touch only the entries ever used, not all of them.
 */
#define LOAD_ENTRIES 4096
#define LOAD_PATH_MAX 128
#define LOAD_READ_TRIES 64

struct load_entry {
	volatile unsigned long long seq;
	volatile unsigned long long pass; /* the pass that last saw it; 0 is free */
	volatile long long starttime;     /* the subtree's oldest, the reset rule */
	volatile unsigned long avenrun[3];
	volatile long long running;
	volatile long long threads;
	volatile char path[LOAD_PATH_MAX]; /* relative to the base */
};

/*
 * The page's layout version. A handover (ADR-0375) maps a page that
 * another build's server writes, so a change to this struct's layout
 * changes this number, and a cixd refuses a page of another format.
 */
#define LOAD_PAGE_FORMAT 1u

struct load_page {
	volatile unsigned int format;
	volatile unsigned long long passes;
	volatile long long unrecorded;
	volatile int used;
	struct load_entry e[LOAD_ENTRIES];
};

static struct load_page *g_load;
static char g_load_base[PATH_MAX];

struct load_pass {
	unsigned long long number;
	size_t base_len;
	long long unrecorded;
};

static int vpath_eq(const volatile char *a, const char *b)
{
	size_t i;

	for (i = 0; i < LOAD_PATH_MAX; i++) {
		if (a[i] != b[i])
			return 0;
		if (b[i] == '\0')
			return 1;
	}
	return 0;
}

/*
 * The page is a memfd rather than anonymous memory so it can outlive an
 * exec: a handover (ADR-0375) passes the descriptor across execve and
 * the new cixd maps the same page the server still writes. The server
 * inherits the mapping at fork; closing its copy of the descriptor
 * there changes nothing.
 */
static int g_load_fd = -1;

int procfuse_load_attach(const char *cgroup_base)
{
	void *p;
	int fd;

	if (g_load != NULL)
		return 0;
	if (snprintf(g_load_base, sizeof(g_load_base), "%s", cgroup_base) >= (int)sizeof(g_load_base))
		return -1;
	fd = memfd_create("cixd-procfuse-load", MFD_CLOEXEC);
	if (fd < 0)
		return -1;
	if (ftruncate(fd, (off_t)sizeof(*g_load)) != 0) {
		close(fd);
		return -1;
	}
	p = mmap(NULL, sizeof(*g_load), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (p == MAP_FAILED) {
		close(fd);
		return -1;
	}
	memset(p, 0, sizeof(*g_load));
	g_load = p;
	g_load->format = LOAD_PAGE_FORMAT;
	g_load_fd = fd;
	return 0;
}

/*
 * One cgroup's sample. A new entry, and an entry whose subtree's oldest
 * start time changed, start from zero: the latter is a recreated or
 * restarted container, which must not inherit its predecessor's load.
 * That is the rule idle_monotonic() already uses for /proc/stat.
 */
static void load_record(struct load_pass *pass, const char *dir,
                        const struct cgroup_threads_info *t)
{
	const char *rel = dir + pass->base_len;
	struct load_entry *slot = NULL;
	struct load_entry *free_slot = NULL;
	unsigned long active;
	int fresh;
	int i;

	if (*rel == '/')
		rel++;
	if (strlen(rel) >= LOAD_PATH_MAX) {
		pass->unrecorded++;
		return;
	}
	for (i = 0; i < g_load->used; i++) {
		struct load_entry *e = &g_load->e[i];

		if (e->pass == 0) {
			if (free_slot == NULL)
				free_slot = e;
		} else if (vpath_eq(e->path, rel)) {
			slot = e;
			break;
		}
	}
	if (slot == NULL)
		slot = free_slot;
	if (slot == NULL) {
		if (g_load->used >= LOAD_ENTRIES) {
			pass->unrecorded++;
			return;
		}
		slot = &g_load->e[g_load->used];
		g_load->used++;
	}

	fresh = slot->pass == 0 || slot->starttime != t->oldest_starttime_ticks;
	active = (unsigned long)(t->running + t->blocked) * LOAD_FIXED_1;
	slot->seq++;
	if (fresh) {
		for (i = 0; rel[i] != '\0'; i++)
			slot->path[i] = rel[i];
		slot->path[i] = '\0';
		slot->starttime = t->oldest_starttime_ticks;
		for (i = 0; i < 3; i++)
			slot->avenrun[i] = 0;
	}
	for (i = 0; i < 3; i++)
		slot->avenrun[i] = load_calc(slot->avenrun[i], g_load_exp[i], active);
	slot->running = t->running;
	slot->threads = t->threads;
	slot->pass = pass->number;
	slot->seq++;
}

void procfuse_load_pass(const char *top)
{
	struct load_pass pass;
	struct cgroup_threads_info total;
	char dir[PATH_MAX];
	int i;

	if (g_load == NULL || top == NULL)
		return;
	if (snprintf(dir, sizeof(dir), "%s/%s", g_load_base, top) >= (int)sizeof(dir))
		return;
	pass.number = g_load->passes + 1;
	pass.base_len = strlen(g_load_base);
	pass.unrecorded = 0;
	cgroup_threads_walk(dir, 0, &total, &pass);

	/* A cgroup this pass did not see is gone; its entry is freed. */
	for (i = 0; i < g_load->used; i++) {
		struct load_entry *e = &g_load->e[i];

		if (e->pass != 0 && e->pass != pass.number) {
			e->seq++;
			e->pass = 0;
			e->path[0] = '\0';
			e->seq++;
		}
	}
	g_load->unrecorded = pass.unrecorded;
	g_load->passes = pass.number;
}

int procfuse_load_get(const char *cgroup_rel, struct procfuse_load *out)
{
	int used;
	int i;

	if (g_load == NULL || cgroup_rel == NULL)
		return -1;
	used = g_load->used;
	for (i = 0; i < used && i < LOAD_ENTRIES; i++) {
		const struct load_entry *e = &g_load->e[i];
		int tries;

		for (tries = 0; tries < LOAD_READ_TRIES; tries++) {
			unsigned long long s1 = e->seq;
			unsigned long avenrun[3];
			long long running, threads;
			int match;
			int k;

			if (s1 & 1)
				continue;
			match = e->pass != 0 && vpath_eq(e->path, cgroup_rel);
			for (k = 0; k < 3; k++)
				avenrun[k] = e->avenrun[k];
			running = e->running;
			threads = e->threads;
			if (e->seq != s1)
				continue;
			if (!match)
				break;
			/* Formatted as the kernel formats /proc/loadavg: round
			 * to the hundredth, then split (fs/proc/loadavg.c). */
			for (k = 0; k < 3; k++) {
				unsigned long x = avenrun[k] + LOAD_FIXED_1 / 200;

				out->avg_int[k] = x >> LOAD_FSHIFT;
				out->avg_frac[k] = ((x & (LOAD_FIXED_1 - 1)) * 100) >> LOAD_FSHIFT;
			}
			out->running = running;
			out->threads = threads;
			return 0;
		}
	}
	return -1;
}

long long procfuse_load_unrecorded(void)
{
	return g_load != NULL ? g_load->unrecorded : 0;
}

/* The host's own line, for a reader the sampler has no figure for. */
static size_t host_loadavg(char *out, size_t cap, char *last_pid, size_t last_pid_cap)
{
	char buf[256];
	FILE *f;
	char *sp;

	snprintf(last_pid, last_pid_cap, "1");
	f = fopen("/proc/loadavg", "r");
	if (f == NULL)
		return (size_t)snprintf(out, cap, "0.00 0.00 0.00 1/1 1\n");
	if (fgets(buf, sizeof(buf), f) == NULL)
		buf[0] = '\0';
	fclose(f);
	sp = strrchr(buf, ' ');
	if (sp != NULL) {
		snprintf(last_pid, last_pid_cap, "%s", sp + 1);
		last_pid[strcspn(last_pid, "\n")] = '\0';
	}
	return (size_t)snprintf(out, cap, "%s", buf);
}

/*
 * The reader's own cgroup's sampled figure (ADR-0349). Field 5, the
 * most recently created pid, stays the host's: the container's own is
 * ns_last_pid, readable only from inside its pid namespace, so serving
 * it would cost a fork per read, and uptime, top and w do not read it.
 * A reader with no figure -- outside the sampled tree, or in a cgroup
 * not sampled yet -- gets the host's line, as it did before.
 */
static size_t render_loadavg(const char *cg, char *out, size_t cap)
{
	struct procfuse_load l;
	char last_pid[32];
	size_t base_len = strlen(g_load_base);
	size_t n = host_loadavg(out, cap, last_pid, sizeof(last_pid));

	if (cg == NULL || base_len == 0 || strncmp(cg, g_load_base, base_len) != 0 ||
	    cg[base_len] != '/' || procfuse_load_get(cg + base_len + 1, &l) != 0)
		return n;
	return (size_t)snprintf(out, cap, "%lu.%02lu %lu.%02lu %lu.%02lu %lld/%lld %s\n",
	                        l.avg_int[0], l.avg_frac[0], l.avg_int[1], l.avg_frac[1],
	                        l.avg_int[2], l.avg_frac[2], l.running, l.threads, last_pid);
}

/* The cgroup's own swap accounting, in /proc/swaps' shape. An empty
 * table (header only) is the honest answer when swap is not permitted
 * here, and is what a container with memory.swap.max of 0 should see. */
static size_t render_swaps(const char *cg, char *out, size_t cap)
{
	long long swap_max = cgroup_ll(cg, "memory.swap.max", -1);
	long long swap_cur = cgroup_ll(cg, "memory.swap.current", 0);
	size_t len = (size_t)snprintf(out, cap,
	                               "Filename\t\t\t\tType\t\tSize\t\tUsed\t\tPriority\n");

	if (swap_max > 0)
		len += (size_t)snprintf(out + len, len < cap ? cap - len : 0,
		                         "/swap\t\t\t\t\tfile\t\t%lld\t\t%lld\t\t-2\n", swap_max / 1024,
		                         (swap_cur < 0 ? 0 : swap_cur) / 1024);
	return len < cap ? len : cap;
}

/*
 * /sys/devices/system/cpu/{online,present,possible} for this container.
 *
 * All three get the same answer -- the container's own cpuset -- because
 * from inside, a CPU it may never be scheduled on is not present in any
 * sense the reader can act on, and a container's set does not change
 * under it the way a host's can with real hotplug.
 *
 * cpuset.cpus.effective is already a kernel range list ("0", "0-1",
 * "0,2-3"), which is exactly this file's format, so it is emitted
 * verbatim rather than re-rendered from a parsed count -- re-rendering
 * would turn "0,2-3" into something that no longer names the same CPUs
 * as /proc/stat's filtered per-cpu lines.
 *
 * An unconfined container falls back to the host's own file, which is
 * the truthful answer for a container that really may use every CPU.
 */
static size_t render_cpu_range(const char *cg, char *out, size_t cap)
{
	char path[PATH_MAX];
	char buf[512];
	FILE *f;
	size_t n;

	buf[0] = '\0';
	if (cg != NULL && snprintf(path, sizeof(path), "%s/cpuset.cpus.effective", cg) <
	                       (int)sizeof(path)) {
		f = fopen(path, "r");
		if (f != NULL) {
			if (fgets(buf, sizeof(buf), f) == NULL)
				buf[0] = '\0';
			fclose(f);
		}
	}
	if (buf[0] == '\0' || buf[0] == '\n') {
		f = fopen("/sys/devices/system/cpu/online", "r");
		if (f != NULL) {
			if (fgets(buf, sizeof(buf), f) == NULL)
				buf[0] = '\0';
			fclose(f);
		}
	}
	if (buf[0] == '\0')
		snprintf(buf, sizeof(buf), "0\n");
	n = strlen(buf);
	while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == ' '))
		n--;
	buf[n] = '\0';
	return (size_t)snprintf(out, cap, "%s\n", buf);
}

/*
 * The set of block-device NAMES (as /proc/partitions lists them:
 * "vdb5", not "/dev/vdb5") that back the mounts in a mountinfo file.
 * Small fixed bound: a container mounts a handful of real filesystems,
 * and one that somehow exceeds it has the overflow omitted rather than
 * a growing allocation in the read path.
 */
#define PARTITIONS_MAX_DEVS 32
#define PARTITIONS_NAME_MAX 64

struct dev_set {
	char name[PARTITIONS_MAX_DEVS][PARTITIONS_NAME_MAX];
	size_t count;
};

static void dev_set_add(struct dev_set *s, const char *name)
{
	size_t i;

	for (i = 0; i < s->count; i++)
		if (strcmp(s->name[i], name) == 0)
			return;
	if (s->count >= PARTITIONS_MAX_DEVS)
		return;
	snprintf(s->name[s->count], PARTITIONS_NAME_MAX, "%s", name);
	s->count++;
}

static int dev_set_has(const struct dev_set *s, const char *name)
{
	size_t i;

	for (i = 0; i < s->count; i++)
		if (strcmp(s->name[i], name) == 0)
			return 1;
	return 0;
}

/*
 * The mount SOURCE of one mountinfo line -- the field after the " - "
 * separator, past the filesystem type. Written into `src` (capacity
 * `cap`); returns 0 on success, -1 when the line has no source.
 *
 * mountinfo after the separator is `<fstype> <source> <superopts>`, so
 * the source is the token two past " - ".
 */
static int mountinfo_source(const char *line, char *src, size_t cap)
{
	const char *sep, *fstype, *source, *end;
	size_t len;

	sep = strstr(line, " - ");
	if (sep == NULL)
		return -1;
	fstype = sep + 3;
	while (*fstype == ' ')
		fstype++;
	source = fstype;
	while (*source != '\0' && *source != ' ')
		source++;
	while (*source == ' ')
		source++;
	if (*source == '\0')
		return -1;
	end = source;
	while (*end != '\0' && *end != ' ' && *end != '\n')
		end++;
	len = (size_t)(end - source);
	if (len == 0 || len >= cap)
		return -1;
	memcpy(src, source, len);
	src[len] = '\0';
	return 0;
}

size_t procfuse_render_partitions_from(const char *mountinfo_path,
                                       const char *partitions_path, char *out,
                                       size_t cap)
{
	struct dev_set devs;
	char line[PATH_MAX * 2];
	FILE *f;
	size_t used = 0;
	int header_written = 0;

	devs.count = 0;

	/*
	 * Gather the device name of every /dev/... source this container
	 * mounts. A source that is not a device path (proc, sysfs, tmpfs, a
	 * fuse tag) has no row in /proc/partitions and is skipped. The set
	 * is keyed on the device NAME, not the line's st_dev (mountinfo
	 * field 3), because a btrfs mount's st_dev is an ANONYMOUS device
	 * (measured inside jump, 2026-09-13: "0:22" for a /dev/vdb5 mount)
	 * that matches no /proc/partitions row -- whereas the source's
	 * basename ("vdb5") is exactly the name column of the row that
	 * describes it. This also sidesteps stat()ing a device node, which
	 * a build container and the dev sandbox cannot do at all.
	 */
	f = fopen(mountinfo_path, "r");
	if (f == NULL)
		return 0;
	while (fgets(line, sizeof(line), f) != NULL) {
		char src[PATH_MAX];
		const char *base;

		if (mountinfo_source(line, src, sizeof(src)) != 0)
			continue;
		if (strncmp(src, "/dev/", 5) != 0)
			continue;
		base = strrchr(src, '/');
		base = (base != NULL) ? base + 1 : src;
		if (*base != '\0')
			dev_set_add(&devs, base);
	}
	fclose(f);

	/*
	 * Copy the header and blank line of the real /proc/partitions
	 * verbatim, then only the data rows whose device name this
	 * container actually backs. Rows are appended byte-for-byte from
	 * the source file; the sscanf is used only to decide keep-or-drop.
	 */
	f = fopen(partitions_path, "r");
	if (f == NULL)
		return 0;
	while (fgets(line, sizeof(line), f) != NULL) {
		unsigned int maj, min;
		unsigned long long blocks;
		char name[PARTITIONS_NAME_MAX];
		size_t linelen = strlen(line);

		if (sscanf(line, "%u %u %llu %63s", &maj, &min, &blocks, name) != 4) {
			/* The header ("major minor  #blocks  name") and the blank
			 * line that follows it: kept once, so the file opens the
			 * same way the kernel's does. */
			if (!header_written && used + linelen < cap) {
				memcpy(out + used, line, linelen);
				used += linelen;
			}
			continue;
		}
		header_written = 1;
		if (!dev_set_has(&devs, name))
			continue;
		if (used + linelen >= cap)
			break;
		memcpy(out + used, line, linelen);
		used += linelen;
	}
	fclose(f);
	return used;
}

/*
 * The FUSE path for /proc/partitions: the reader's mount table lives at
 * /proc/<pid>/mountinfo, and the pid is the host-namespace pid the FUSE
 * header carries, so the host-side server reads the container's own
 * mount view directly.
 */
static size_t render_partitions(uint32_t pid, char *out, size_t cap)
{
	char mountinfo[64];

	snprintf(mountinfo, sizeof(mountinfo), "/proc/%u/mountinfo", (unsigned)pid);
	return procfuse_render_partitions_from(mountinfo, "/proc/partitions", out, cap);
}

/*
 * One entry point so the opcode handler never grows a second copy of
 * the file table's ordering.
 */
size_t procfuse_render_for_cgroup(int index, const char *cg, char *out, size_t cap)
{
	switch (index) {
	case 0:
		return render_meminfo(cg, out, cap);
	case 1:
		return render_cpuinfo(cg, out, cap);
	case 2:
		return render_stat(cg, out, cap);
	case 3:
		return render_uptime(cg, out, cap);
	case 4:
		return render_loadavg(cg, out, cap);
	case 5:
		return render_swaps(cg, out, cap);
	case 6:
	case 7:
	case 8:
		return render_cpu_range(cg, out, cap);
	default:
		return 0;
	}
}

/*
 * The FUSE path: resolve the asking process to its cgroup, then render
 * through the one function above. Split from it so a test can drive
 * every renderer against a crafted cgroup directory without FUSE, root,
 * or a real container -- and so what the test exercises is the code
 * that actually serves reads, not a second copy of the arithmetic
 * (#359).
 */
static size_t render_file(int index, uint32_t pid, char *out, size_t cap)
{
	char cgbuf[PATH_MAX];
	const char *cg = NULL;

	/* /proc/partitions is a function of the reader's mount namespace,
	 * not its cgroup, so it takes the pid directly (ADR-0286 tier 1). */
	if (index == PROCFUSE_INDEX_PARTITIONS)
		return render_partitions(pid, out, cap);

	if (cgroup_dir_for_pid(pid, cgbuf, sizeof(cgbuf)) == 0)
		cg = cgbuf;
	return procfuse_render_for_cgroup(index, cg, out, cap);
}


/* ------------------------------------------------------------------ */
/* the /dev/fuse protocol                                               */
/* ------------------------------------------------------------------ */

/*
 * Every reply is a fuse_out_header followed by an optional body, in one
 * write. The kernel matches it to the request by `unique`, so a reply
 * that loses that field is a request that never completes -- and a
 * process blocked in read() with no error anywhere, which is the worst
 * shape this server can fail in.
 */
static void reply(int fd, uint64_t unique, int error, const void *body, size_t body_len)
{
	char buf[PROCFUSE_CONTENT_MAX + sizeof(struct fuse_out_header)];
	struct fuse_out_header *h = (struct fuse_out_header *)buf;

	if (error != 0)
		body_len = 0;
	if (body_len > sizeof(buf) - sizeof(*h))
		body_len = sizeof(buf) - sizeof(*h);

	h->len = (uint32_t)(sizeof(*h) + body_len);
	h->error = error;
	h->unique = unique;
	if (body_len > 0 && body != NULL)
		memcpy(buf + sizeof(*h), body, body_len);
	/* A short or failed write here is not recoverable for this request;
	 * the kernel times it out. Nothing to do but continue serving. */
	if (write(fd, buf, sizeof(*h) + body_len) < 0)
		return;
}

/*
 * attr_valid and entry_valid are ZERO everywhere, deliberately.
 *
 * The content of every file here depends on WHO is reading it. A
 * non-zero validity lets the kernel serve one container's cached size or
 * mtime to another, which is not a stale number -- it is a different
 * container's number. ADR-0262 records this as load-bearing rather than
 * a tuning choice, and lxcfs sets it the same way for the same reason.
 */
static void fill_attr(struct fuse_attr *a, uint64_t ino)
{
	memset(a, 0, sizeof(*a));
	a->ino = ino;
	a->size = 0; /* a synthetic file has no size until it is read */
	a->blocks = 0;
	a->mode = (ino == FUSE_ROOT_ID) ? (S_IFDIR | 0555) : (S_IFREG | 0444);
	a->nlink = (ino == FUSE_ROOT_ID) ? 2 : 1;
	a->uid = 0;
	a->gid = 0;
	a->blksize = 4096;
}

/* Table index for an inode, or -1 if it is not one of ours. */
static int index_for_ino(uint64_t ino)
{
	if (ino < PROCFUSE_INO_FIRST || ino >= PROCFUSE_INO_FIRST + PROCFUSE_FILE_COUNT)
		return -1;
	return (int)(ino - PROCFUSE_INO_FIRST);
}

static void handle_lookup(int fd, const struct fuse_in_header *hdr, const char *name)
{
	struct fuse_entry_out out;
	int i;

	for (i = 0; i < PROCFUSE_FILE_COUNT; i++) {
		if (strcmp(name, g_files[i].name) != 0)
			continue;
		memset(&out, 0, sizeof(out));
		out.nodeid = PROCFUSE_INO_FIRST + i;
		out.generation = 1;
		out.entry_valid = 0;
		out.attr_valid = 0;
		fill_attr(&out.attr, out.nodeid);
		reply(fd, hdr->unique, 0, &out, sizeof(out));
		return;
	}
	reply(fd, hdr->unique, -ENOENT, NULL, 0);
}

static void handle_getattr(int fd, const struct fuse_in_header *hdr)
{
	struct fuse_attr_out out;

	if (hdr->nodeid != FUSE_ROOT_ID && index_for_ino(hdr->nodeid) < 0) {
		reply(fd, hdr->unique, -ENOENT, NULL, 0);
		return;
	}
	memset(&out, 0, sizeof(out));
	out.attr_valid = 0;
	fill_attr(&out.attr, hdr->nodeid);
	reply(fd, hdr->unique, 0, &out, sizeof(out));
}

static void handle_open(int fd, const struct fuse_in_header *hdr)
{
	struct fuse_open_out out;

	if (index_for_ino(hdr->nodeid) < 0) {
		reply(fd, hdr->unique, -ENOENT, NULL, 0);
		return;
	}
	memset(&out, 0, sizeof(out));
	/*
	 * FOPEN_DIRECT_IO is the other half of the per-reader correctness
	 * above: without it the page cache answers the second reader with
	 * the first reader's bytes, and the second reader is a different
	 * container. Not a performance knob.
	 */
	out.open_flags = FOPEN_DIRECT_IO;
	reply(fd, hdr->unique, 0, &out, sizeof(out));
}

static void handle_read(int fd, const struct fuse_in_header *hdr, const struct fuse_read_in *in)
{
	char content[PROCFUSE_CONTENT_MAX];
	size_t len;
	int idx = index_for_ino(hdr->nodeid);

	if (idx < 0) {
		reply(fd, hdr->unique, -ENOENT, NULL, 0);
		return;
	}
	/*
	 * Rendered per read, from the REQUESTER's pid -- hdr->pid, never
	 * this server's own cgroup. That single field is what makes one
	 * server correct for every container.
	 */
	len = render_file(idx, hdr->pid, content, sizeof(content));
	if (len > sizeof(content))
		len = sizeof(content);
	if (in->offset >= len) {
		reply(fd, hdr->unique, 0, NULL, 0);
		return;
	}
	len -= (size_t)in->offset;
	if (len > in->size)
		len = in->size;
	reply(fd, hdr->unique, 0, content + in->offset, len);
}

static void handle_readdir(int fd, const struct fuse_in_header *hdr, const struct fuse_read_in *in)
{
	char buf[PROCFUSE_CONTENT_MAX];
	size_t used = 0;
	int i;

	if (hdr->nodeid != FUSE_ROOT_ID) {
		reply(fd, hdr->unique, -ENOTDIR, NULL, 0);
		return;
	}
	for (i = 0; i < PROCFUSE_FILE_COUNT; i++) {
		struct fuse_dirent *d = (struct fuse_dirent *)(buf + used);
		size_t namelen = strlen(g_files[i].name);
		size_t entlen = FUSE_DIRENT_ALIGN(FUSE_NAME_OFFSET + namelen);

		/* offset is the index of the NEXT entry, so a resumed readdir
		 * continues rather than repeating. */
		if ((uint64_t)i < in->offset)
			continue;
		if (used + entlen > sizeof(buf) || used + entlen > in->size)
			break;
		memset(d, 0, entlen);
		d->ino = PROCFUSE_INO_FIRST + i;
		d->off = i + 1;
		d->namelen = (uint32_t)namelen;
		d->type = DT_REG;
		memcpy(d->name, g_files[i].name, namelen);
		used += entlen;
	}
	reply(fd, hdr->unique, 0, buf, used);
}

static void handle_init(int fd, const struct fuse_in_header *hdr, const struct fuse_init_in *in)
{
	struct fuse_init_out out;

	memset(&out, 0, sizeof(out));
	out.major = FUSE_KERNEL_VERSION;
	/*
	 * Never offer a minor the kernel did not ask for: the reply is the
	 * negotiated version, and claiming newer than the peer understands
	 * is how a mount comes up and then misbehaves in a way that reads
	 * as a filesystem bug.
	 */
	out.minor = in->minor < FUSE_KERNEL_MINOR_VERSION ? in->minor : FUSE_KERNEL_MINOR_VERSION;
	out.max_readahead = in->max_readahead;
	out.max_write = PROCFUSE_BUF_MAX - 4096;
	out.max_background = 8;
	out.congestion_threshold = 4;
	reply(fd, hdr->unique, 0, &out, sizeof(out));
}

static void handle_statfs(int fd, const struct fuse_in_header *hdr)
{
	struct fuse_statfs_out out;

	memset(&out, 0, sizeof(out));
	out.st.namelen = 255;
	out.st.bsize = 4096;
	out.st.files = PROCFUSE_FILE_COUNT;
	reply(fd, hdr->unique, 0, &out, sizeof(out));
}

/*
 * The server loop. Blocks in read() on /dev/fuse, which is precisely why
 * it is a separate process: ADR-0247 refuses a blocking read anywhere in
 * the reactor, and being forked is what makes blocking here correct
 * rather than a violation.
 *
 * With a load top it also samples every PROCFUSE_LOAD_PERIOD_MS
 * (ADR-0349), waiting in poll() for whichever comes first, a request or
 * the next deadline. An on-time pass keeps the cadence exact; a late one
 * sets the next deadline from now, so passes never pile up.
 */
static long long monotonic_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void procfuse_main(int fd, const char *load_top)
{
	static char buf[PROCFUSE_BUF_MAX];
	long long next_pass = monotonic_ms() + PROCFUSE_LOAD_PERIOD_MS;

	for (;;) {
		ssize_t n;
		const struct fuse_in_header *hdr;
		const void *body;

		if (load_top != NULL) {
			long long now = monotonic_ms();
			struct pollfd pfd;
			int r;

			if (now >= next_pass) {
				procfuse_load_pass(load_top);
				next_pass += PROCFUSE_LOAD_PERIOD_MS;
				if (next_pass <= now)
					next_pass = now + PROCFUSE_LOAD_PERIOD_MS;
				continue;
			}
			pfd.fd = fd;
			pfd.events = POLLIN;
			pfd.revents = 0;
			r = poll(&pfd, 1, (int)(next_pass - now));
			/* The deadline, or EINTR. Any other failure falls through
			 * to read(), whose error ends the server below. */
			if (r == 0 || (r < 0 && errno == EINTR))
				continue;
		}
		n = read(fd, buf, sizeof(buf));
		if (n < 0) {
			if (errno == EINTR || errno == EAGAIN)
				continue;
			/* ENODEV is the mount going away: an orderly end, not a
			 * failure, and the parent must not treat it as a crash to
			 * restart into a mount that no longer exists. */
			_exit(errno == ENODEV ? 0 : 1);
		}
		if ((size_t)n < sizeof(*hdr))
			continue;
		hdr = (const struct fuse_in_header *)buf;
		body = buf + sizeof(*hdr);

		switch (hdr->opcode) {
		case FUSE_INIT:
			handle_init(fd, hdr, (const struct fuse_init_in *)body);
			break;
		case FUSE_LOOKUP:
			handle_lookup(fd, hdr, (const char *)body);
			break;
		case FUSE_GETATTR:
			handle_getattr(fd, hdr);
			break;
		case FUSE_OPEN:
		case FUSE_OPENDIR:
			if (hdr->opcode == FUSE_OPENDIR) {
				struct fuse_open_out out;

				memset(&out, 0, sizeof(out));
				reply(fd, hdr->unique, 0, &out, sizeof(out));
			} else {
				handle_open(fd, hdr);
			}
			break;
		case FUSE_READ:
			handle_read(fd, hdr, (const struct fuse_read_in *)body);
			break;
		case FUSE_READDIR:
			handle_readdir(fd, hdr, (const struct fuse_read_in *)body);
			break;
		case FUSE_RELEASE:
		case FUSE_RELEASEDIR:
		case FUSE_FLUSH:
			reply(fd, hdr->unique, 0, NULL, 0);
			break;
		case FUSE_FORGET:
			/* No reply, by protocol. Replying to it desynchronises the
			 * channel for every request after it. */
			break;
		case FUSE_STATFS:
			handle_statfs(fd, hdr);
			break;
		default:
			reply(fd, hdr->unique, -ENOSYS, NULL, 0);
			break;
		}
	}
}

/* ------------------------------------------------------------------ */
/* lifecycle                                                            */
/* ------------------------------------------------------------------ */

const char *procfuse_mount_path(void)
{
	return g_mounted ? g_mount_path : NULL;
}

/*
 * Forks the server onto fd, the FUSE connection. Its pid, or -1 with
 * errno. The parent keeps its own copy of fd and closes it itself.
 */
static pid_t spawn_server(int fd, const char *load_top)
{
	pid_t pid = fork();

	if (pid != 0)
		return pid;
	{
		/*
		 * A fork of cixd inherits the HTTPS listener, every accepted
		 * connection, the epoll set and every pidfd. A child holding
		 * the listener is a daemon that cannot be restarted, for a
		 * reason nothing in the restart path would name -- so close
		 * everything except the one descriptor this process exists to
		 * serve. stallwatch gets away without this because it opens
		 * nothing.
		 *
		 * Fd 3 is part of a contract: procfuse_replace_server() takes
		 * a running server's FUSE connection by that number. Every
		 * server since #456/#448 has kept it there.
		 */
		int keep = fd;

		if (keep != 3) {
			if (dup2(keep, 3) < 0)
				_exit(1);
			keep = 3;
		}
		close_range(4, ~0U, 0);
		signal(SIGPIPE, SIG_IGN);
		/*
		 * Name the child so it is not a third anonymous "cixd" in
		 * GET /system/processes and the watchdog record (#456). The
		 * whole of #448 turned on identifying this exact process --
		 * pid 133, "cixd", wchan fuse_dev_do_read -- as the procfuse
		 * server by inference; a name says it outright. 15 chars fit
		 * TASK_COMM_LEN's budget exactly.
		 */
		prctl(PR_SET_NAME, (unsigned long)"cixd [procfuse]", 0UL, 0UL, 0UL);
		/* And the longer command_line field, which is a different
		 * string: without this the child reports the daemon's own
		 * "/bin/cixd --init-mode ..." inherited across the fork. */
		proctitle_set("cixd [procfuse]");
		procfuse_main(keep, load_top);
		_exit(0);
	}
}

int procfuse_start(const char *state_dir, const char *load_top)
{
	char opts[256];
	int fd;
	pid_t pid;

	if (snprintf(g_mount_path, sizeof(g_mount_path), "%s/%s", state_dir,
	              PROCFUSE_MOUNT_DIRNAME) >= (int)sizeof(g_mount_path)) {
		errno = ENAMETOOLONG;
		return -1;
	}
	if (mkdir(g_mount_path, 0755) != 0 && errno != EEXIST) {
		logstore_write("cixd", "error", "procfuse: cannot create %s: %s", g_mount_path,
		                strerror(errno));
		return -1;
	}

	/*
	 * Opened here, in the parent, so the reason reaches the log store
	 * with a real errno. A kernel without FUSE gives ENOENT on this
	 * open, and that is a diagnosis rather than a mystery -- the whole
	 * feature then stays off and containers read the host's /proc,
	 * which is what they do today.
	 */
	fd = open(FUSE_DEV, O_RDWR | O_CLOEXEC);
	if (fd < 0) {
		logstore_write("cixd", "info",
		                "procfuse: %s is not available (%s) -- containers will read the host's "
		                "own /proc, as they did before this feature",
		                FUSE_DEV, strerror(errno));
		return -1;
	}

	/*
	 * allow_other, because the readers are containers.
	 *
	 * A FUSE mount is by default reachable only by the uid that mounted
	 * it -- root, here. Every container on this platform is idmapped by
	 * default (ADR-0207), so its processes run as mapped uids and would
	 * be refused with EACCES on a file bound in front of their /proc.
	 * Since the whole point is that a container reads these, the mount
	 * has to permit it.
	 *
	 * Safe to widen here in a way it would not be for a general
	 * filesystem: this one is read-only, serves six synthetic files,
	 * and every answer is computed from the READER's own cgroup -- so
	 * "another user can open it" grants them their own numbers, which
	 * is exactly what they would get anyway.
	 */
	snprintf(opts, sizeof(opts), "fd=%d,rootmode=40000,user_id=0,group_id=0,allow_other", fd);
	if (mount("cix-procfuse", g_mount_path, "fuse", MS_NOSUID | MS_NODEV, opts) != 0) {
		logstore_write("cixd", "error", "procfuse: mount %s failed: %s", g_mount_path,
		                strerror(errno));
		close(fd);
		return -1;
	}

	/* Before the fork, so cixd and the server share the page
	 * (ADR-0349). Without it containers read the host's load, as they
	 * did before that ADR, and everything else is served as usual. */
	if (load_top != NULL && procfuse_load_attach(CGROUP_ROOT) != 0) {
		logstore_write("cixd", "error",
		                "procfuse: cannot map the load-average page (%s) -- containers "
		                "will read the host's load average",
		                strerror(errno));
		load_top = NULL;
	}

	pid = spawn_server(fd, load_top);
	if (pid < 0) {
		logstore_write("cixd", "error", "procfuse: fork failed: %s", strerror(errno));
		umount2(g_mount_path, MNT_DETACH);
		close(fd);
		return -1;
	}

	close(fd); /* the child owns it now */
	g_server_pid = pid;
	g_mounted = 1;
	logstore_write("cixd", "info", "procfuse: serving %d virtualised /proc files at %s (pid %d)",
	                PROCFUSE_FILE_COUNT, g_mount_path, (int)pid);
	return 0;
}

void procfuse_handover_state(pid_t *server_pid, int *load_fd)
{
	*server_pid = g_mounted && g_server_pid > 0 ? g_server_pid : 0;
	*load_fd = *server_pid > 0 ? g_load_fd : -1;
}

#ifndef FUSE_SUPER_MAGIC
#define FUSE_SUPER_MAGIC 0x65735546
#endif

int procfuse_resume(const char *state_dir, pid_t server_pid, int load_fd, char *err,
                    size_t err_size)
{
	struct statfs sfs;
	struct stat st;
	void *p;

	if (snprintf(g_mount_path, sizeof(g_mount_path), "%s/%s", state_dir,
	              PROCFUSE_MOUNT_DIRNAME) >= (int)sizeof(g_mount_path)) {
		snprintf(err, err_size, "handover: procfuse's mount path is too long (ADR-0375)");
		return -1;
	}
	if (statfs(g_mount_path, &sfs) != 0 || (unsigned long)sfs.f_type != FUSE_SUPER_MAGIC) {
		snprintf(err, err_size, "handover: %s is not procfuse's FUSE mount (ADR-0375)",
		         g_mount_path);
		return -1;
	}
	if (load_fd >= 0) {
		/* F_GET_SEALS answers only for a memfd. */
		if (fcntl(load_fd, F_GET_SEALS) < 0 || fstat(load_fd, &st) != 0 ||
		    st.st_size != (off_t)sizeof(*g_load) ||
		    fcntl(load_fd, F_SETFD, FD_CLOEXEC) != 0) {
			snprintf(err, err_size,
			         "handover: descriptor %d is not procfuse's load page (ADR-0375)", load_fd);
			return -1;
		}
		p = mmap(NULL, sizeof(*g_load), PROT_READ | PROT_WRITE, MAP_SHARED, load_fd, 0);
		if (p == MAP_FAILED) {
			snprintf(err, err_size, "handover: cannot map procfuse's load page: %s (ADR-0375)",
			         strerror(errno));
			return -1;
		}
		if (((const struct load_page *)p)->format != LOAD_PAGE_FORMAT) {
			snprintf(err, err_size,
			         "handover: procfuse's load page is format %u, this build reads %u "
			         "(ADR-0375)",
			         ((const struct load_page *)p)->format, LOAD_PAGE_FORMAT);
			munmap(p, sizeof(*g_load));
			return -1;
		}
		snprintf(g_load_base, sizeof(g_load_base), "%s", CGROUP_ROOT);
		g_load = p;
		g_load_fd = load_fd;
	}
	g_server_pid = server_pid;
	g_mounted = 1;
	return 0;
}

int procfuse_has_load_page(void)
{
	return g_load != NULL;
}

#ifndef SYS_pidfd_open
#define SYS_pidfd_open 434
#endif
#ifndef SYS_pidfd_getfd
#define SYS_pidfd_getfd 438
#endif

/*
 * Is the stopped server at a point where it holds no FUSE request? Read
 * from /proc/<pid>/syscall, which for a task stopped inside a system
 * call gives that call's number and arguments, and "-1 ..." in user
 * mode. procfuse_main() blocks in exactly two places: poll() on the
 * FUSE connection when it samples load (nr 7, ppoll 271), and read()
 * on fd 3 when it does not (nr 0, first argument 0x3). A request is
 * dequeued by read() and answered by write(); between the two the
 * server is in user mode or in a load pass's own reads of cgroup files,
 * both of which this refuses. 1, or 0.
 */
static int server_idle(pid_t pid)
{
	char path[64], buf[256];
	long nr;
	char *p;
	ssize_t n;
	int fd;

	snprintf(path, sizeof(path), "/proc/%d/syscall", (int)pid);
	fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return 0;
	n = read(fd, buf, sizeof(buf) - 1);
	close(fd);
	if (n <= 0)
		return 0;
	buf[n] = '\0';
	nr = strtol(buf, &p, 10);
	if (p == buf)
		return 0;
	if (nr == 7 || nr == 271)
		return 1;
	return nr == 0 && strncmp(p, " 0x3 ", 5) == 0;
}

/* Every load entry a writer left odd -- stopped between its two
 * increments -- made even, so the next writer's ++ does not leave it
 * odd for good. */
static void load_page_settle(void)
{
	int i;

	if (g_load == NULL)
		return;
	for (i = 0; i < LOAD_ENTRIES; i++)
		if (g_load->e[i].seq & 1)
			g_load->e[i].seq++;
}

int procfuse_replace_server(const char *load_top, char *err, size_t err_size)
{
	struct stat st;
	pid_t old = g_server_pid, fresh;
	int pidfd, fusefd, tries, status;

	if (!g_mounted || old <= 0) {
		snprintf(err, err_size, "no procfuse server is running");
		return -1;
	}
	pidfd = (int)syscall(SYS_pidfd_open, old, 0);
	if (pidfd < 0) {
		snprintf(err, err_size, "pidfd_open(%d): %s", (int)old, strerror(errno));
		return -1;
	}
	fusefd = (int)syscall(SYS_pidfd_getfd, pidfd, 3, 0);
	close(pidfd);
	if (fusefd < 0) {
		snprintf(err, err_size, "taking fd 3 of the server (pid %d): %s", (int)old,
		         strerror(errno));
		return -1;
	}
	/* /dev/fuse is misc 10:229. */
	if (fstat(fusefd, &st) != 0 || !S_ISCHR(st.st_mode) || major(st.st_rdev) != 10 ||
	    minor(st.st_rdev) != 229) {
		snprintf(err, err_size, "fd 3 of the server (pid %d) is not /dev/fuse", (int)old);
		close(fusefd);
		return -1;
	}
	fcntl(fusefd, F_SETFD, FD_CLOEXEC);

	/* Stop it where it holds no request, then end it. Requests that
	 * arrive meanwhile queue on the connection, which fusefd keeps
	 * open, and the new server reads them. */
	for (tries = 0; tries < 400; tries++) {
		kill(old, SIGSTOP);
		if (waitpid(old, &status, WUNTRACED) != old) {
			snprintf(err, err_size, "waiting for the server (pid %d) to stop: %s", (int)old,
			         strerror(errno));
			kill(old, SIGCONT);
			close(fusefd);
			return -1;
		}
		if (server_idle(old))
			break;
		kill(old, SIGCONT);
		usleep(5000);
	}
	if (tries == 400) {
		kill(old, SIGCONT);
		snprintf(err, err_size,
		         "the server (pid %d) was never stopped while idle in 2 s of trying", (int)old);
		close(fusefd);
		return -1;
	}
	kill(old, SIGKILL);
	waitpid(old, NULL, 0);

	load_page_settle();
	fresh = spawn_server(fusefd, g_load != NULL ? load_top : NULL);
	if (fresh < 0) {
		snprintf(err, err_size, "forking the new server: %s", strerror(errno));
		close(fusefd);
		g_server_pid = -1;
		return -1;
	}
	close(fusefd);
	g_server_pid = fresh;
	snprintf(err, err_size, "pid %d -> %d", (int)old, (int)fresh);
	return 0;
}

void procfuse_stop(void)
{
	if (g_server_pid > 0) {
		/* Not SIGTERM: the server is a fork of cixd and keeps cixd's handler
		 * for it, which sets a flag nothing there reads, so this waited for
		 * ever (2026-12-27, in a virtual machine). It serves read-only files
		 * and has nothing to save, and procfuse_replace_server() ends it the
		 * same way. */
		kill(g_server_pid, SIGKILL);
		waitpid(g_server_pid, NULL, 0);
		g_server_pid = -1;
	}
	if (g_mounted) {
		umount2(g_mount_path, MNT_DETACH);
		g_mounted = 0;
	}
}
