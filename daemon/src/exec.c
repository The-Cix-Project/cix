#include "exec.h"
#include "container.h"

#include "iohelpers.h"
#include "logstore.h"

#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

/*
 * Every /proc/<target_pid>/ns/* fd needed below MUST be opened before
 * any setns() call is made -- not interleaved one at a time. The first
 * setns() (mnt) moves the calling process into the container's own
 * mount namespace immediately, and from that point on "/proc" no
 * longer resolves to the host's procfs at all (it's whatever, if
 * anything, the container itself has mounted there -- often nothing).
 * Opening the *later* fds (uts/net/pid) after that point would then
 * fail outright or, worse, silently resolve a different pid. Confirmed
 * by hitting exactly this failure empirically against a real running
 * container before this fix (ENOENT opening ns/uts right after the
 * ns/mnt setns() had already succeeded).
 */
static int open_ns_fd(pid_t target_pid, const char *ns_name)
{
	char path[64];
	int fd;

	snprintf(path, sizeof(path), "/proc/%d/ns/%s", (int)target_pid, ns_name);
	fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		fprintf(stderr, "exec_into_container: open %s: %s\n", path, strerror(errno));
	return fd;
}

/*
 * The container's user namespace, when it has one of its own (#293).
 *
 * A session that never enters it runs with HOST credentials inside the
 * container's mount namespace: it reads every on-disk id unmapped, so a
 * container uid 10000 whose files are host 4369840 shows up as 4369840
 * and belongs to nobody the session can be. That is what made a console
 * login report "change directory failed: Permission denied" on the
 * user's own home directory while the identical login over SSH -- which
 * happens inside the container -- worked. The more serious half is that
 * such a session holds real host root against the container's
 * filesystem, so the isolation userns is there to provide was simply
 * absent on this path.
 *
 * Returns 1 and sets *out_fd when the namespace differs and must be
 * joined, 0 with *out_fd == -1 when it is the one this process is
 * already in (setns() onto your own user namespace is EINVAL, which is
 * every non-userns container), and -1 on a real failure. The three
 * cases are kept distinct deliberately: treating an error as "nothing
 * to join" would restore the bug silently, which is how it survived.
 */
static int open_userns_fd(pid_t target_pid, int *out_fd)
{
	struct stat target_st, self_st;
	char path[64];
	int fd;

	*out_fd = -1;
	snprintf(path, sizeof(path), "/proc/%d/ns/user", (int)target_pid);
	if (stat(path, &target_st) != 0) {
		fprintf(stderr, "exec_into_container: stat %s: %s\n", path, strerror(errno));
		return -1;
	}
	if (stat("/proc/self/ns/user", &self_st) != 0) {
		fprintf(stderr, "exec_into_container: stat /proc/self/ns/user: %s\n", strerror(errno));
		return -1;
	}
	if (target_st.st_dev == self_st.st_dev && target_st.st_ino == self_st.st_ino)
		return 0;
	fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0) {
		fprintf(stderr, "exec_into_container: open %s: %s\n", path, strerror(errno));
		return -1;
	}
	*out_fd = fd;
	return 1;
}

/*
 * The host uid that the target's own uid 0 maps to, read from the
 * kernel's uid_map rather than plumbed through from the container spec
 * -- the map is what setns() will actually apply, and it is the one
 * source of truth for the answer. A container sharing this process's
 * user namespace maps 0 to 0, so callers get 0 and do nothing.
 */
static long long userns_base_of(pid_t target_pid)
{
	char path[64];
	FILE *f;
	long long inside, host, len;
	long long base = 0;

	snprintf(path, sizeof(path), "/proc/%d/uid_map", (int)target_pid);
	f = fopen(path, "r");
	if (f == NULL)
		return 0;
	while (fscanf(f, "%lld %lld %lld", &inside, &host, &len) == 3) {
		if (inside == 0) {
			base = host;
			break;
		}
	}
	fclose(f);
	return base;
}

/* mnt/uts/net all take effect on the calling process immediately;
 * pid only affects children created *after* the call (setns(2)/
 * pid_namespaces(7)) -- so it's entered last here, right before the
 * fork() that actually needs it, even though its fd (like every
 * other one) was opened up front. No ipc namespace: containers never
 * isolate it in the first place (src/container.c), so there's none
 * to join. */
/*
 * Become the container's own root after joining its user namespace
 * (#293).
 *
 * setns(CLONE_NEWUSER) does not carry a uid across -- it reinterprets
 * the one already held. The daemon is host uid 0, and host 0 is not in
 * the container's map (0 <base> 65536), so the process lands on the
 * overflow uid: a session that has correctly entered the namespace and
 * then has no identity in it, which a shell greets with
 * "I have no name!" and which owns nothing. The capabilities gained by
 * joining are what make this setuid legal, and nsenter spells the same
 * step --setuid 0.
 *
 * Groups are dropped before the uid changes, in that order, because
 * setgroups() needs the privilege that setuid(0)-from-overflow does not
 * take away but a later drop would.
 */
static int become_container_root(void)
{
	if (setgid(0) != 0) {
		fprintf(stderr, "exec_into_container: setgid(0) in the container userns: %s\n",
		        strerror(errno));
		return -1;
	}
	if (setgroups(0, NULL) != 0) {
		fprintf(stderr, "exec_into_container: setgroups(0) in the container userns: %s\n",
		        strerror(errno));
		return -1;
	}
	if (setuid(0) != 0) {
		fprintf(stderr, "exec_into_container: setuid(0) in the container userns: %s\n",
		        strerror(errno));
		return -1;
	}
	return 0;
}

static int join_namespaces(int user_fd, int mnt_fd, int uts_fd, int ipc_fd, int net_fd, int pid_fd)
{
	static const struct { int flag; const char *name; } order[] = {
		{ CLONE_NEWUSER, "user" },
		{ CLONE_NEWNS, "mnt" },
		{ CLONE_NEWUTS, "uts" },
		{ CLONE_NEWIPC, "ipc" },
		{ CLONE_NEWNET, "net" },
		{ CLONE_NEWPID, "pid" },
	};
	int fds[6];
	size_t i;

	/* user FIRST (#293): the capabilities this process gains in the
	 * target's user namespace are what make the setns(mnt) below
	 * legitimate, which is the order nsenter -U -m uses. Joining mnt
	 * first and user afterwards fails, because a process that has
	 * already entered a foreign mount namespace no longer holds
	 * CAP_SYS_ADMIN over the user namespace owning it. */
	fds[0] = user_fd;
	fds[1] = mnt_fd;
	fds[2] = uts_fd;
	fds[3] = ipc_fd;
	fds[4] = net_fd;
	fds[5] = pid_fd;

	for (i = 0; i < 6; i++) {
		/* Only user_fd is ever absent, and only for a container that
		 * shares this process's own user namespace -- there is nothing
		 * to join there and setns() would refuse it EINVAL. */
		if (fds[i] < 0)
			continue;
		if (setns(fds[i], order[i].flag) != 0) {
			fprintf(stderr, "exec_into_container: setns(%s): %s\n", order[i].name, strerror(errno));
			return -1;
		}
	}
	return 0;
}

int exec_resize_pty(int pty_master_fd, unsigned short cols, unsigned short rows)
{
	struct winsize wsz;

	if (cols == 0 || rows == 0) {
		errno = EINVAL;
		return -1;
	}
	memset(&wsz, 0, sizeof(wsz));
	wsz.ws_col = cols;
	wsz.ws_row = rows;
	/* ws_xpixel/ws_ypixel stay 0: they describe a pixel geometry only
	 * a real graphical terminal knows, nothing here has it, and no
	 * terminal-handling program requires it. */
	return ioctl(pty_master_fd, TIOCSWINSZ, &wsz) == 0 ? 0 : -1;
}

/*
 * #372: which step in the intermediate failed, and with what errno.
 *
 * #108 gave a failed execve() a way home -- it writes its errno down a
 * pipe the daemon is already reading. It was the ONLY failure in that
 * child that reported anything. Four earlier exits wrote nothing, so a
 * namespace join refused, no identity inside the container's userns, a
 * /dev/pts/<n> that will not open, and an exhausted fork all arrived at
 * the caller as one blanket ECHILD. Two of them printed to stderr,
 * which this daemon never mirrors into the log store, so on a real host
 * the reason was simply gone.
 *
 * The protocol already carries two writes: the grandchild pid, then an
 * optional errno. A NEGATIVE pid is impossible for a real child and the
 * daemon already treats it as failure, so it is free to carry which
 * step died -- no second channel, no change to the success path, and an
 * old daemon reading a new child still sees "failure" exactly as
 * before.
 */
enum exec_step {
	EXEC_STEP_JOIN_NS = -1,
	EXEC_STEP_BECOME_ROOT = -2,
	EXEC_STEP_OPEN_SLAVE = -3,
	EXEC_STEP_FORK = -4
};

static const char *exec_step_name(pid_t step)
{
	switch ((int)step) {
	case EXEC_STEP_JOIN_NS:
		return "joining the container's namespaces";
	case EXEC_STEP_BECOME_ROOT:
		return "taking root inside the container's user namespace";
	case EXEC_STEP_OPEN_SLAVE:
		return "opening the pty slave inside the container";
	case EXEC_STEP_FORK:
		return "forking the process to exec";
	default:
		return "an unnamed step";
	}
}

/*
 * Report a step failure and die. Runs in the intermediate child, so it
 * may only use async-signal-safe-ish primitives and must never return.
 */
static void exec_step_fail(int pipe_w, enum exec_step step, int err)
{
	pid_t code = (pid_t)step;
	int e = err;

	(void)!write(pipe_w, &code, sizeof(code));
	(void)!write(pipe_w, &e, sizeof(e));
	_exit(127);
}

int exec_into_container(pid_t target_pid, int cgroup_procs_fd, char *const cmd_argv[],
                         char *const envp[], const struct exec_term *term,
                         int *out_pty_master_fd, pid_t *out_child_pid)
{
	int master_fd, slave_fd;
	char slave_path[64];
	int pipefd[2];
	int mnt_fd, uts_fd, ipc_fd, net_fd, pid_fd;
	int mnt_errno, uts_errno, ipc_errno, net_errno, pid_errno;
	int user_fd = -1;
	int user_errno = 0;
	pid_t intermediate;
	unsigned short term_cols = EXEC_TERM_COLS_DEFAULT;
	unsigned short term_rows = EXEC_TERM_ROWS_DEFAULT;
	const char *term_name = EXEC_TERM_NAME_DEFAULT;

	if (term != NULL) {
		if (term->cols != 0)
			term_cols = term->cols;
		if (term->rows != 0)
			term_rows = term->rows;
		if (term->term != NULL && term->term[0] != '\0')
			term_name = term->term;
	}

	/* Opened here, in the daemon's own (host) mount namespace, before
	 * anything below ever calls setns() -- see join_namespaces()'s own
	 * comment for why opening these any later would be wrong.
	 *
	 * task #764: each open_ns_fd() call's own errno is captured
	 * immediately, before the next open() or any close() below can
	 * clobber it -- this branch used to force a blanket errno=ESRCH
	 * regardless of which of the four actually failed or why.
	 * open_ns_fd() already fprintf(stderr,...)s the real reason, but
	 * that goes nowhere a REST client can ever see (cixd's own
	 * stderr on a real installed box, no host shell access).
	 * Preserving the real first failure's errno here lets the caller
	 * (main.c's try_console_upgrade()) put it in the HTTP response
	 * body instead of a generic "failed to start console session". */
	mnt_fd = open_ns_fd(target_pid, "mnt");
	mnt_errno = errno;
	uts_fd = open_ns_fd(target_pid, "uts");
	uts_errno = errno;
	/* ADR-0407: a console sees the container's own System V IPC. */
	ipc_fd = open_ns_fd(target_pid, "ipc");
	ipc_errno = errno;
	net_fd = open_ns_fd(target_pid, "net");
	net_errno = errno;
	pid_fd = open_ns_fd(target_pid, "pid");
	pid_errno = errno;
	/* Up front with the rest, for the same reason (#293): once the
	 * mount namespace is joined, /proc no longer resolves to the
	 * host's procfs and this path cannot be opened at all. */
	if (open_userns_fd(target_pid, &user_fd) < 0)
		user_errno = errno;
	if (mnt_fd < 0 || uts_fd < 0 || ipc_fd < 0 || net_fd < 0 || pid_fd < 0 ||
	    user_errno != 0) {
		int saved_errno = mnt_fd < 0   ? mnt_errno
		                   : uts_fd < 0 ? uts_errno
		                   : ipc_fd < 0 ? ipc_errno
		                   : net_fd < 0 ? net_errno
		                   : pid_fd < 0 ? pid_errno
		                                : user_errno;

		if (mnt_fd >= 0) close(mnt_fd);
		if (uts_fd >= 0) close(uts_fd);
		if (ipc_fd >= 0) close(ipc_fd);
		if (net_fd >= 0) close(net_fd);
		if (pid_fd >= 0) close(pid_fd);
		if (user_fd >= 0) close(user_fd);
		errno = saved_errno;
		return -1;
	}

	/*
	 * The pty is allocated from the CONTAINER's devpts, not this
	 * daemon's (#290).
	 *
	 * posix_openpt() opens the host's /dev/ptmx, so the slave lands in
	 * the host's devpts instance. Handing that slave's fd to a process
	 * inside a container gives it a terminal that reads and writes
	 * perfectly and CANNOT BE NAMED: /proc/self/fd/0 says /dev/pts/0,
	 * the container's own /dev/pts holds no such entry, and ttyname()
	 * fails ENODEV. bash never notices. login(1) resolves its terminal
	 * name in init_tty(), reports the failure to syslog rather than to
	 * the terminal it is holding, and sleepexit()s -- measured on
	 * 192.168.15.95 as a console that upgrades cleanly, sends zero
	 * bytes, and closes after exactly 5.0 seconds. Every program that
	 * names its own tty is affected: agetty, who, w, wall, script, and
	 * anything writing utmp.
	 *
	 * Opening the container's own /dev/pts/ptmx fixes it at the
	 * source. The kernel resolves which devpts instance a ptmx open
	 * belongs to from the PATH used (path_pts(), the /dev/pts sibling
	 * of the ptmx being opened), so a slave allocated through the
	 * container's ptmx belongs to the container's instance and is
	 * named there. Measured on the jump box, which mounts its own:
	 * "devpts rw,mode=620,ptmxmode=666" -- ptmxmode is what makes this
	 * open permitted at all.
	 *
	 * Reached via /proc/<pid>/root rather than by entering the mount
	 * namespace first: the daemon must keep the master fd and must not
	 * setns() itself, and this is the same host-side route into a
	 * container's tree that container_file_host_path() (#269) already
	 * established for exactly that reason.
	 *
	 * grantpt() is deliberately NOT called. Its job is to fix up the
	 * slave's ownership and mode, which devpts already did at
	 * allocation from its own mount options -- and glibc's
	 * implementation reasons about /dev/pts in THIS process's mount
	 * namespace, which is not the instance the slave lives in. There
	 * is nothing correct for it to do here.
	 */
	{
		char ptmx_path[64];
		int ptn = -1;

		snprintf(ptmx_path, sizeof(ptmx_path), "/proc/%ld/root/dev/pts/ptmx", (long)target_pid);
		/*
		 * O_NONBLOCK, and it is load-bearing rather than tidy (#294).
		 *
		 * The daemon reads this master from its single epoll loop, and
		 * epoll(7) is explicit that a readiness notification may be
		 * spurious -- a blocking read after EPOLLIN is therefore an
		 * unbounded hang, and on a single-threaded daemon that hang is
		 * the whole control plane. It is not theoretical: cixd on
		 * 192.168.15.95 sat in state S, wchan n_tty_read, for over
		 * seventeen minutes with no request in flight, serving nothing,
		 * until the box was reset by hand.
		 *
		 * The flag is per file description, so it governs the writes in
		 * main.c as well -- which is the point. Writing into a master
		 * whose slave has stopped reading blocks in exactly the same
		 * way once the input buffer fills.
		 */
		master_fd = open(ptmx_path, O_RDWR | O_NOCTTY | O_CLOEXEC | O_NONBLOCK);
		if (master_fd < 0) {
			fprintf(stderr, "exec_into_container: open %s: %s\n", ptmx_path, strerror(errno));
			close(mnt_fd); close(uts_fd); close(ipc_fd); close(net_fd); close(pid_fd); if (user_fd >= 0) close(user_fd);
			return -1;
		}
		if (unlockpt(master_fd) != 0 || ioctl(master_fd, TIOCGPTN, &ptn) != 0 || ptn < 0) {
			fprintf(stderr, "exec_into_container: unlockpt/TIOCGPTN: %s\n", strerror(errno));
			close(master_fd);
			close(mnt_fd); close(uts_fd); close(ipc_fd); close(net_fd); close(pid_fd); if (user_fd >= 0) close(user_fd);
			return -1;
		}
		/* A path in the CONTAINER's mount namespace, which is the only
		 * namespace it is valid in -- opened by the intermediate below,
		 * after it has joined. */
		snprintf(slave_path, sizeof(slave_path), "/dev/pts/%d", ptn);

		/*
		 * Hand the slave to the container's own root before anything
		 * joins the user namespace (#293).
		 *
		 * devpts created it for whoever opened ptmx -- this daemon, so
		 * host uid 0 -- at the mode src/mountns.c mounts it with, 0620.
		 * The intermediate below now enters the container's user
		 * namespace, where host 0 is not mapped at all, and container
		 * root cannot DAC_OVERRIDE an inode whose owner is unmapped.
		 * Without this the open() a few lines down fails EACCES on
		 * every userns container, which is every new container under
		 * ADR-0207 -- the console would go from showing wrong ids to
		 * having no terminal at all.
		 *
		 * Done host-side, because this is the last moment a process
		 * with host credentials holds this path. login(1) re-chowns the
		 * tty to whoever logs in, from inside the namespace, so this
		 * ownership is a starting point rather than a final answer.
		 */
		{
			long long base = userns_base_of(target_pid);
			char slave_host_path[80];

			snprintf(slave_host_path, sizeof(slave_host_path), "/proc/%ld/root/dev/pts/%d",
			         (long)target_pid, ptn);
			if (base != 0 && chown(slave_host_path, (uid_t)base, (gid_t)base) != 0) {
				fprintf(stderr, "exec_into_container: chown %s to %lld: %s\n", slave_host_path,
				        base, strerror(errno));
				close(master_fd);
				close(mnt_fd); close(uts_fd); close(ipc_fd); close(net_fd); close(pid_fd); if (user_fd >= 0) close(user_fd);
				return -1;
			}
		}
	}
	/*
	 * Size the pty BEFORE the fork, not after the 101 is sent: ncurses
	 * reads the window size once during setupterm() at program start,
	 * so a size arriving even slightly later is a size the program has
	 * already missed. There is no race to lose here if it is set now,
	 * because the child does not exist yet.
	 *
	 * A failure is reported and not fatal. It cannot realistically
	 * happen on a pty master this function created three lines ago,
	 * and if it somehow does, the result is the unsized terminal that
	 * was this endpoint's behaviour for its whole history -- a plain
	 * shell session still works perfectly well on one, so refusing the
	 * whole console over it would turn a cosmetic failure into a
	 * regression for every non-full-screen caller.
	 */
	if (exec_resize_pty(master_fd, term_cols, term_rows) != 0)
		fprintf(stderr, "exec_into_container: TIOCSWINSZ %ux%u: %s\n",
		        (unsigned)term_cols, (unsigned)term_rows, strerror(errno));

	if (pipe2(pipefd, O_CLOEXEC) != 0) {
		close(master_fd);
		close(mnt_fd); close(uts_fd); close(ipc_fd); close(net_fd); close(pid_fd); if (user_fd >= 0) close(user_fd);
		return -1;
	}

	intermediate = fork();
	if (intermediate < 0) {
		close(master_fd);
		close(pipefd[0]);
		close(pipefd[1]);
		close(mnt_fd); close(uts_fd); close(ipc_fd); close(net_fd); close(pid_fd); if (user_fd >= 0) close(user_fd);
		return -1;
	}

	if (intermediate == 0) {
		pid_t grandchild;

		close(pipefd[0]);
		close(master_fd); /* only the daemon-side relay ever touches the master */

		/*
		 * #278: an exec session runs workload code and must be an ordinary
		 * OOM candidate, not inherit the control plane's exemption. Here,
		 * before anything is joined, and inherited by the grandchild. It
		 * was written there, after become_container_root(), and did not
		 * take: test_console_exec, run in a virtual machine as true root on
		 * 2026-12-27 (ADR-0434's trial), found the exec'd process still
		 * exempt. A build container cannot set the exemption at all, so
		 * there the test passed for nothing. Probably the process does not
		 * own its /proc/self files after that change of identity; that
		 * part is not proven.
		 */
		cix_oom_unprotect_self();

		if (join_namespaces(user_fd, mnt_fd, uts_fd, ipc_fd, net_fd, pid_fd) != 0)
			exec_step_fail(pipefd[1], EXEC_STEP_JOIN_NS, errno);
		if (user_fd >= 0 && become_container_root() != 0)
			exec_step_fail(pipefd[1], EXEC_STEP_BECOME_ROOT, errno);
		close(mnt_fd); close(uts_fd); close(ipc_fd); close(net_fd); close(pid_fd); if (user_fd >= 0) close(user_fd);

		/*
		 * The slave is opened HERE, after the mount namespace has been
		 * joined, because /dev/pts/<n> exists only in the container's
		 * own devpts (#290). Deliberately not O_CLOEXEC -- the
		 * grandchild needs this fd to survive its own execve().
		 */
		slave_fd = open(slave_path, O_RDWR);
		if (slave_fd < 0)
			exec_step_fail(pipefd[1], EXEC_STEP_OPEN_SLAVE, errno);

		grandchild = fork();
		if (grandchild < 0)
			exec_step_fail(pipefd[1], EXEC_STEP_FORK, errno);

		if (grandchild == 0) {
			/* Now a real member of the container's own pid namespace
			 * (pid namespaces are hierarchical -- this process's pid
			 * here is namespace-local, distinct from the outer pid the
			 * intermediate process just handed back to the daemon
			 * below). setsid() + TIOCSCTTY makes the pty slave this
			 * new session's controlling terminal regardless of whether
			 * it was already open before or after the session was
			 * formed -- more robust than relying on open-order alone. */
			/*
			 * Join the container's cgroup before running anything.
			 *
			 * "0" means "the process doing the write", so this works
			 * without knowing our own host-side pid -- which we do not
			 * have, being inside the container's pid namespace. The fd
			 * was opened by the daemon before any setns(), because the
			 * host's /sys/fs/cgroup is not reachable from in here.
			 *
			 * Non-fatal: a session that runs against the host's
			 * resource accounting is wrong about /proc but still a
			 * working session, and refusing to open a console is the
			 * worse failure on a host with no other way in.
			 */
			if (cgroup_procs_fd >= 0 &&
			    write(cgroup_procs_fd, "0\n", 2) != 2)
				fprintf(stderr, "exec_into_container: joining the container cgroup: %s\n",
				         strerror(errno));
			/* #810: a session has the container's limits, not cixd's. */
			if (container_default_limits() != 0)
				perror("exec_into_container: container_default_limits");
			setsid();
			ioctl(slave_fd, TIOCSCTTY, 0);
			dup2(slave_fd, STDIN_FILENO);
			dup2(slave_fd, STDOUT_FILENO);
			dup2(slave_fd, STDERR_FILENO);
			if (slave_fd > STDERR_FILENO)
				close(slave_fd);
			chdir("/");
			/*
			 * $TERM names the terminfo entry describing what this
			 * pty can do. Without this, the exec'd process inherited
			 * whatever cixd itself has -- measured on a real host as
			 * "linux", the kernel console's type, since cixd runs as
			 * pid 1 from the bootloader. That is a valid terminfo
			 * entry, so nothing failed; every session simply claimed
			 * to be a Linux virtual console no matter what was really
			 * attached, mis-describing the colour and key-sequence
			 * capabilities of anything that is not one.
			 *
			 * The rest is the container's own environment and
			 * nothing of cixd's (#663, exec.h): the session is
			 * envp's entries, a TERM in it replaced by this pty's.
			 * Built on the stack, so no allocation after fork().
			 */
			{
				char term_kv[96];
				char *envv[EXEC_ENV_MAX + 2];
				size_t n = 0, k;

				snprintf(term_kv, sizeof(term_kv), "TERM=%s", term_name);
				for (k = 0; envp != NULL && envp[k] != NULL && n < EXEC_ENV_MAX; k++) {
					if (strncmp(envp[k], "TERM=", 5) != 0)
						envv[n++] = envp[k];
				}
				envv[n++] = term_kv;
				envv[n] = NULL;
				execve(cmd_argv[0], cmd_argv, envv);
			}
			/*
			 * Issue #108: report the failure back to the daemon, not
			 * just to the pty.
			 *
			 * This used to _exit(127) and nothing else, on the stated
			 * reasoning that stdio now points at the pty slave so the
			 * console's own client is the right audience. It is not
			 * reachable in practice: the daemon has not sent its 101
			 * yet, so there IS no client attached to read it, and
			 * anything written here lands in a pty nobody is holding.
			 * The observable result was a console that accepted the
			 * upgrade and then produced nothing at all, forever --
			 * indistinguishable from a working session with nothing
			 * to say.
			 *
			 * pipefd is O_CLOEXEC, so a SUCCESSFUL execve closes it
			 * and the daemon's read below sees a clean EOF. Only a
			 * failure ever puts bytes here, which is what makes the
			 * absence of bytes a trustworthy success signal.
			 */
			{
				int exec_errno = errno;

				(void)!write(pipefd[1], &exec_errno, sizeof(exec_errno));
			}
			_exit(127);
		}

		/* Intermediate: hand the grandchild's outer-namespace-visible
		 * pid back to the daemon, then exit immediately -- the daemon
		 * reaps the grandchild itself via pidfd, the same convention
		 * every other child it tracks already uses; this intermediate
		 * process's own brief zombie window is reaped by the daemon's
		 * ordinary child-reaping path right below.
		 *
		 * #399: that first sentence described an intention, not the
		 * code. No pidfd was ever registered for the grandchild -- the
		 * only thing reaping it was a blocking waitpid() on the
		 * reactor in console_session_teardown(), which is the bug that
		 * comment made invisible: it read as documentation of an
		 * existing safety property, so nobody looked. The registration
		 * now exists (register_console_exec_reap() in main.c), and the
		 * sentence is true. Kept in this shape deliberately -- a
		 * comment asserting a mechanism is a claim about the code, and
		 * this one went unchecked long enough to freeze a real host. */
		if (write(pipefd[1], &grandchild, sizeof(grandchild)) != (ssize_t)sizeof(grandchild))
			fprintf(stderr, "exec_into_container: pipe write: %s\n", strerror(errno));
		close(pipefd[1]);
		_exit(0);
	}

	/* Daemon (original process): never joined any namespace, stays
	 * exactly where it was the whole time -- only the intermediate
	 * child (already forked, its own copies of these fds still open)
	 * needed them. */
	close(pipefd[1]);
	close(mnt_fd);
	close(uts_fd);
	close(ipc_fd);
	close(net_fd);
	close(pid_fd);
	if (user_fd >= 0) close(user_fd);

	{
		pid_t grandchild_pid = -1;
		ssize_t n;

		n = read(pipefd[0], &grandchild_pid, sizeof(grandchild_pid));
		waitpid(intermediate, NULL, 0);

		if (n != (ssize_t)sizeof(grandchild_pid) || grandchild_pid <= 0) {
			/*
			 * #372: a negative pid is a STEP CODE, written by
			 * exec_step_fail() with the real errno behind it. Four
			 * distinct causes used to arrive here as one blanket
			 * ECHILD -- "something failed", for a syscall that was
			 * never made -- and two of them had printed their reason
			 * to stderr, which this daemon does not mirror into the
			 * log store, so on a real host it was gone.
			 *
			 * A zero-byte read still means the child died without
			 * saying anything, which is what ECHILD honestly
			 * describes; that case is kept exactly as it was.
			 */
			int step_errno = 0;

			if (n == (ssize_t)sizeof(grandchild_pid) && grandchild_pid < 0 &&
			    read(pipefd[0], &step_errno, sizeof(step_errno)) ==
			        (ssize_t)sizeof(step_errno)) {
				logstore_write("cixd", "error",
				                "exec into container: failed while %s: %s",
				                exec_step_name(grandchild_pid), strerror(step_errno));
				close(pipefd[0]);
				close(master_fd);
				errno = step_errno != 0 ? step_errno : ECHILD;
				return -1;
			}
			close(pipefd[0]);
			close(master_fd);
			errno = ECHILD;
			return -1;
		}

		/*
		 * Issue #108: a second read, and it is the whole point of this
		 * change. The pid above is written BEFORE the grandchild has
		 * tried to execve() anything, so a valid pid proved only that
		 * fork() worked -- this function returned success for a
		 * command that does not exist in the container, the caller
		 * sent its 101, and the client then waited forever on a pty
		 * whose process was already dead. Really hit on a container
		 * whose image has no shell at all.
		 *
		 * The write end is O_CLOEXEC in the grandchild, so a
		 * successful execve() closes it and this read sees EOF
		 * immediately once the intermediate has exited. It therefore
		 * cannot block waiting on a healthy long-lived session.
		 */
		{
			int exec_errno = 0;
			ssize_t en = read(pipefd[0], &exec_errno, sizeof(exec_errno));

			close(pipefd[0]);
			if (en == (ssize_t)sizeof(exec_errno) && exec_errno != 0) {
				waitpid(grandchild_pid, NULL, 0);
				close(master_fd);
				errno = exec_errno;
				return -1;
			}
		}

		*out_pty_master_fd = master_fd;
		*out_child_pid = grandchild_pid;
		return 0;
	}
}
