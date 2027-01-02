/*
 * ADR-0054 end-to-end test: GET /v1/containers/{name}/stats over real
 * HTTP against a real cixd subprocess and a real running container
 * (stats_child.c) that actively burns CPU, touches memory, and appends
 * to a real on-disk file in a loop -- proving the returned numbers
 * genuinely move across two samples, not just that the endpoint
 * returns 200 with plausible-looking zeros. Also proves the daemon's
 * own startup-time io-controller enablement (cgroup_enable_io_
 * accounting()) actually takes effect, and that the networks[] entry
 * names the network, not the internal host-side veth.
 */
#include "httpclient.h"
#include "json.h"
#include "test_image_fixture.h"
#include "test_drift.h"

#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

extern char **environ;

#define TEST_PORT 7636
#define PORT_ARG "--port=7636"

static char g_data_dir[PATH_MAX];
static char g_image_root[PATH_MAX];

static int wait_for_daemon(const struct cix_client *c, int max_attempts)
{
	int i;
	struct cix_response r;

	for (i = 0; i < max_attempts; i++) {
		if (cix_client_request(c, "GET", "/v1/health", NULL, &r) == 0) {
			cix_response_free(&r);
			return 0;
		}
		usleep(100000);
	}
	return -1;
}

static const char *json_str_field(const struct json_value *obj, const char *key)
{
	return json_as_string(json_object_get(obj, key));
}

static long long json_num_field(const struct json_value *obj, const char *key)
{
	return (long long)json_as_number(json_object_get(obj, key));
}

static int str_eq(const char *a, const char *b)
{
	return a != NULL && b != NULL && strcmp(a, b) == 0;
}

static pid_t start_daemon(void)
{
	pid_t pid;
	char *dargv[4];
	static char data_dir_arg[PATH_MAX + 11];

	snprintf(data_dir_arg, sizeof(data_dir_arg), "--data-dir=%s", g_data_dir);
	dargv[0] = "build/cixd";
	dargv[1] = PORT_ARG;
	dargv[2] = data_dir_arg;
	dargv[3] = NULL;

	pid = fork();
	if (pid < 0) {
		perror("fork");
		return -1;
	}
	if (pid == 0) {
		execve("build/cixd", dargv, environ);
		perror("execve build/cixd");
		_exit(127);
	}
	return pid;
}

static int stop_daemon(pid_t pid)
{
	int status;

	kill(pid, SIGTERM);
	if (waitpid(pid, &status, 0) != pid)
		return -1;
	return (WIFEXITED(status) && WEXITSTATUS(status) == 0) ? 0 : -1;
}

static int fetch_stats(const struct cix_client *c, const char *name, struct cix_response *out)
{
	char path[128];

	snprintf(path, sizeof(path), "/v1/containers/%s/stats", name);
	memset(out, 0, sizeof(*out));
	return cix_client_request(c, "GET", path, NULL, out);
}

/*
 * cpu.limit, the container's CPU limit in CPUs: null with no limit (never
 * 0), else quota / period. Returns 1 and sets *out for a number, 0 for
 * null, -1 when the stats cannot be read or the field is missing.
 */
static int fetch_cpu_limit(const struct cix_client *c, const char *name, double *out)
{
	struct cix_response r;
	const struct json_value *lim;
	int res = -1;

	if (fetch_stats(c, name, &r) == 0 && r.status == 200) {
		lim = json_object_get(json_object_get(r.json, "cpu"), "limit");
		if (lim != NULL && lim->type == JSON_NUMBER) {
			*out = json_as_number(lim);
			res = 1;
		} else if (lim != NULL && lim->type == JSON_NULL) {
			res = 0;
		}
	}
	cix_response_free(&r);
	return res;
}

/* Sets the container's real cpu.max, as an operator or another tool
 * would; the stats must follow it. */
static int write_cpu_max(const char *name, const char *value)
{
	char path[PATH_MAX];
	FILE *f;

	snprintf(path, sizeof(path), "/sys/fs/cgroup/cix-workload/%s/cpu.max", name);
	f = fopen(path, "w");
	if (f == NULL)
		return -1;
	fprintf(f, "%s\n", value);
	return fclose(f) == 0 ? 0 : -1;
}


/*
 * disk.usage.bytes is measured in the BACKGROUND now (#474/ADR-0293),
 * because walking a container's tree inside the request stalled the one
 * event loop of a pid-1 daemon. So it is eventually consistent: null
 * until the first measurement lands, and refreshed no more often than
 * the last walk cost.
 *
 * This test still asserts the real property -- that the figure is real
 * and tracks the container's growth -- but it has to wait for it
 * rather than demand it from the next response. That is a weaker test
 * in exactly the way the API is weaker, and pretending otherwise by
 * measuring inline is the bug this replaced.
 */
/*
 * #671: on btrfs with quotas the figure is the rootfs subvolume's qgroup
 * EXCL bytes (main.c's stats handler, `source: "qgroup"`), which settles
 * at transaction commit -- ~30 s apart -- and a fresh snapshot shares all
 * of its image, so it reads 0 until a commit accounts the appends. The
 * release selftest runs on btrfs ($TMPDIR, ADR-0360), and 0.2.57-655's
 * run read 0 for all 15 s; the walk could never answer 0, since it sums
 * the whole tree, /bin/stats_child included. So each read is preceded by
 * syncfs() on the data directory, which commits the transaction: the
 * test asserts the measurement, not where the commit timer happened to
 * be. A no-op on tmpfs, where the walk answers.
 */
static void commit_data_dir(void)
{
	int fd = open(g_data_dir, O_RDONLY | O_DIRECTORY);

	if (fd >= 0) {
		(void)syncfs(fd);
		close(fd);
	}
}

static long long poll_usage_bytes(const struct cix_client *client, const char *name,
                                  long long more_than, int timeout_ms, char *source,
                                  size_t source_size)
{
	int waited = 0;

	for (;;) {
		struct cix_response r;
		long long v = -1;

		commit_data_dir();
		memset(&r, 0, sizeof(r));
		if (fetch_stats(client, name, &r) == 0 && r.status == 200) {
			const struct json_value *disk = json_object_get(r.json, "disk");
			const struct json_value *usage = json_object_get(disk, "usage");
			const struct json_value *ub = json_object_get(usage, "bytes");
			const char *src = json_as_string(json_object_get(usage, "source"));

			/* null while unmeasured -- distinct from a real 0. */
			if (ub != NULL && ub->type == JSON_NUMBER)
				v = (long long)ub->u.number;
			snprintf(source, source_size, "%s", src != NULL ? src : "(none)");
		}
		cix_response_free(&r);
		if (v > more_than)
			return v;
		if (waited >= timeout_ms)
			return v;
		usleep(200000);
		waited += 200;
	}
}

/* Step 4b already changed the quota. Require fresh stalls and throttling
 * under this limit so an earlier nonzero sample cannot pass the test. */
static int check_cpu_pressure(struct cix_client client)
{
	struct timespec now, deadline;
	struct cix_response r;
	long long first = -1, total = 0, initial_throttled = 0, throttled = 0;
	double avg10 = 0;

	clock_gettime(CLOCK_MONOTONIC, &deadline);
	deadline.tv_sec += 30;
	for (;;) {
		const struct json_value *cpu, *some, *avg, *usec, *count;
		long remaining;

		clock_gettime(CLOCK_MONOTONIC, &now);
		remaining = (deadline.tv_sec - now.tv_sec) * 1000 +
		            (deadline.tv_nsec - now.tv_nsec) / 1000000;
		if (remaining <= 0)
			break;
		client.timeout_ms = remaining;
		if (fetch_stats(&client, "statsctr", &r) != 0 || r.status != 200) {
			fprintf(stderr, "FAIL: GET statsctr/stats for CPU pressure, status=%d\n", r.status);
			cix_response_free(&r);
			return -1;
		}
		cpu = json_object_get(r.json, "cpu");
		some = json_object_get(json_object_get(cpu, "pressure"), "some");
		avg = json_object_get(some, "avg10");
		usec = json_object_get(some, "total_usec");
		count = json_object_get(cpu, "nr_throttled");
		if (!some || !avg || avg->type != JSON_NUMBER || !usec || usec->type != JSON_NUMBER ||
		    !count || count->type != JSON_NUMBER) {
			fprintf(stderr, "FAIL: statsctr under CPU limit: %s\n",
			        !some ? "cpu.pressure.some is absent" :
			        "expected numeric cpu.pressure.some.avg10, total_usec and cpu.nr_throttled");
			cix_response_free(&r);
			return -1;
		}
		avg10 = json_as_number(avg);
		total = json_as_number(usec);
		throttled = json_as_number(count);
		cix_response_free(&r);
		if (first < 0) {
			first = total;
			initial_throttled = throttled;
		}
		clock_gettime(CLOCK_MONOTONIC, &now);
		if (now.tv_sec > deadline.tv_sec ||
		    (now.tv_sec == deadline.tv_sec && now.tv_nsec > deadline.tv_nsec))
			break;
		if (avg10 > 0 && total > first && throttled > initial_throttled)
			return 0;
		usleep(200000);
	}
	fprintf(stderr, "FAIL: expected fresh CPU pressure and throttling within 30 s, "
	        "cpu.pressure.some present (avg10=%g total_usec=%lld -> %lld), nr_throttled=%lld -> %lld\n",
	        avg10, first, total, initial_throttled, throttled);
	return -1;
}

int main(void)
{
	struct cix_client client;
	struct cix_response r;
	pid_t daemon_pid;
	int ok = 1;
	long long cpu1, cpu2, disk1, disk2, mem1;
	char disk_source[32] = "(no response)";

	if (test_data_dir_create(g_data_dir, sizeof(g_data_dir)) != 0)
		return 1;
	snprintf(g_image_root, sizeof(g_image_root), "%s/rebuildable/images/statstest/v1/rootfs", g_data_dir);
	{
		char image_dir[PATH_MAX];

		snprintf(image_dir, sizeof(image_dir), "%s/rebuildable/images/statstest", g_data_dir);
		if (test_image_fixture_write_manifest(image_dir, "v1") != 0) {
			test_data_dir_cleanup(g_data_dir);
			return 1;
		}
	}

	if (test_image_fixture_build(g_image_root, "build/stats_child", "stats_child") != 0) {
		test_data_dir_cleanup(g_data_dir);
		return 1;
	}

	daemon_pid = start_daemon();
	if (daemon_pid < 0) {
		test_data_dir_cleanup(g_data_dir);
		return 1;
	}

	cix_client_init(&client, "127.0.0.1", TEST_PORT);
	if (wait_for_daemon(&client, 50) != 0) {
		fprintf(stderr, "FAIL: daemon never accepted connections\n");
		kill(daemon_pid, SIGKILL);
		waitpid(daemon_pid, NULL, 0);
		test_data_dir_cleanup(g_data_dir);
		return 1;
	}

	/* 1. 404 for a name that was never created. */
	memset(&r, 0, sizeof(r));
	if (cix_client_request(&client, "GET", "/v1/containers/nosuchthing/stats", NULL, &r) != 0 ||
	    r.status != 404) {
		fprintf(stderr, "FAIL: GET stats for nonexistent container expected 404, got %d\n", r.status);
		ok = 0;
	}
	cix_response_free(&r);

	/* 2. a network to attach to, so networks[] has a real entry to check. */
	memset(&r, 0, sizeof(r));
	if (cix_client_request(&client, "POST", "/v1/networks",
	                       "{\"name\":\"statsnet\",\"subnet\":\"172.40.0.0\",\"prefix_len\":24}", &r) !=
	        0 ||
	    r.status != 201) {
		fprintf(stderr, "FAIL: POST /v1/networks, status=%d\n", r.status);
		ok = 0;
	}
	cix_response_free(&r);

	/* 3. the real container: stats_child burns CPU, touches memory, and
	 * appends to /statsdata.bin in a loop until killed. */
	memset(&r, 0, sizeof(r));
	if (cix_client_request(&client, "POST", "/v1/containers",
	                       "{\"name\":\"statsctr\",\"image\":\"statstest\","
	                       "\"services\":[{\"name\":\"main\",\"on_exit\":\"fail-container\",\"cmd\":[\"/bin/stats_child\"]}],"
	                       "\"memory_max\":67108864,"
	                       "\"networks\":[\"statsnet\"]}",
	                       &r) != 0 ||
	    r.status != 201) {
		fprintf(stderr, "FAIL: POST statsctr, status=%d\n", r.status);
		ok = 0;
	}
	cix_response_free(&r);

	/* Let it run through at least one real CPU-burn + disk-append cycle
	 * before the first sample. */
	usleep(300000);

	/* 4. first sample -- real numbers, not all zero. */
	memset(&r, 0, sizeof(r));
	if (fetch_stats(&client, "statsctr", &r) != 0 || r.status != 200) {
		fprintf(stderr, "FAIL: GET statsctr/stats (1st), status=%d\n", r.status);
		ok = 0;
		cpu1 = disk1 = mem1 = 0;
	} else {
		const struct json_value *cpu = json_object_get(r.json, "cpu");
		const struct json_value *mem = json_object_get(r.json, "memory");
		const struct json_value *disk = json_object_get(r.json, "disk");
		const struct json_value *nets = json_object_get(r.json, "networks");

		cpu1 = json_num_field(cpu, "usage_usec");
		mem1 = json_num_field(mem, "current");
		/* Waits for the first background measurement rather than
		 * reading this response, which is legitimately null. */
		(void)disk;
		disk1 = poll_usage_bytes(&client, "statsctr", 0, 15000, disk_source,
		                         sizeof(disk_source));

		if (cpu1 <= 0) {
			fprintf(stderr, "FAIL: cpu.usage_usec should already be > 0 after a real CPU burn, got %lld\n",
			        cpu1);
			ok = 0;
		}
		if (mem1 <= 0) {
			fprintf(stderr, "FAIL: memory.current should be > 0 (a 4MiB buffer was touched), got %lld\n",
			        mem1);
			ok = 0;
		}
		if (disk1 <= 0) {
			fprintf(stderr,
			        "FAIL: disk.usage.bytes should be > 0 within 15s (/statsdata.bin was "
			        "appended to, and the data directory committed before each read), got "
			        "%lld from source %s\n",
			        disk1, disk_source);
			ok = 0;
		}
		if (json_num_field(mem, "max") != 67108864) {
			fprintf(stderr, "FAIL: memory.max should echo the real memory_max limit, got %lld\n",
			        json_num_field(mem, "max"));
			ok = 0;
		}
		if (nets == NULL || nets->type != JSON_ARRAY || nets->u.array.count != 1) {
			fprintf(stderr, "FAIL: networks[] should have exactly one entry\n");
			ok = 0;
		} else {
			const struct json_value *n0 = nets->u.array.items[0];

			if (!str_eq(json_str_field(n0, "name"), "statsnet")) {
				fprintf(stderr, "FAIL: networks[0].name should be \"statsnet\" (the network name, "
				                "not the internal veth name), got %s\n",
				        json_str_field(n0, "name"));
				ok = 0;
			}
			if (json_object_get(n0, "rx_bytes") == NULL || json_object_get(n0, "tx_bytes") == NULL) {
				fprintf(stderr, "FAIL: networks[0] missing rx_bytes/tx_bytes\n");
				ok = 0;
			}
		}
	}
	cix_response_free(&r);

	/*
	 * 4b. the CPU limit in CPUs, and the throttling counters. statsctr was
	 * created with no cpu_max: the limit is null, not 0. Then the limit is
	 * set and changed in the real cgroup, and the stats follow each time;
	 * and removed again, back to null.
	 */
	{
		double lim = -1;
		const struct json_value *cpu;

		if (fetch_cpu_limit(&client, "statsctr", &lim) != 0) {
			fprintf(stderr, "FAIL: cpu.limit should be null for a container with no limit\n");
			ok = 0;
		}
		if (write_cpu_max("statsctr", "50000 100000") != 0 ||
		    fetch_cpu_limit(&client, "statsctr", &lim) != 1 || lim < 0.499 || lim > 0.501) {
			fprintf(stderr, "FAIL: cpu.limit should be 0.5 under cpu.max 50000 100000, got %f\n", lim);
			ok = 0;
		}
		if (write_cpu_max("statsctr", "150000 100000") != 0 ||
		    fetch_cpu_limit(&client, "statsctr", &lim) != 1 || lim < 1.499 || lim > 1.501) {
			fprintf(stderr, "FAIL: cpu.limit should follow a change to 1.5, got %f\n", lim);
			ok = 0;
		}
		if (write_cpu_max("statsctr", "1000 1000000") != 0 ||
		    fetch_cpu_limit(&client, "statsctr", &lim) != 1 || lim < 0.000999 || lim > 0.001001) {
			fprintf(stderr, "FAIL: cpu.limit should preserve 0.001 CPU, got %f\n", lim);
			ok = 0;
		}
		if (write_cpu_max("statsctr", "max 100000") != 0 ||
		    fetch_cpu_limit(&client, "statsctr", &lim) != 0) {
			fprintf(stderr, "FAIL: cpu.limit should be null again once the limit is removed\n");
			ok = 0;
		}

		memset(&r, 0, sizeof(r));
		if (fetch_stats(&client, "statsctr", &r) != 0 || r.status != 200) {
			fprintf(stderr, "FAIL: GET statsctr/stats for the throttling counters, status=%d\n", r.status);
			ok = 0;
		} else {
			cpu = json_object_get(r.json, "cpu");
			if (json_object_get(cpu, "nr_throttled") == NULL ||
			    json_object_get(cpu, "nr_throttled")->type != JSON_NUMBER ||
			    json_object_get(cpu, "throttled_usec") == NULL ||
			    json_object_get(cpu, "throttled_usec")->type != JSON_NUMBER) {
				fprintf(stderr, "FAIL: cpu.nr_throttled and cpu.throttled_usec should be numbers\n");
				ok = 0;
			}
		}
		cix_response_free(&r);
	}

	/* Real wall-clock time for another CPU-burn + disk-append cycle. */
	usleep(400000);

	/* 5. second sample -- cpu.usage_usec and disk.usage.bytes must have
	 * genuinely advanced (real, monotonic, not the same snapshot
	 * replayed). */
	memset(&r, 0, sizeof(r));
	if (fetch_stats(&client, "statsctr", &r) != 0 || r.status != 200) {
		fprintf(stderr, "FAIL: GET statsctr/stats (2nd), status=%d\n", r.status);
		ok = 0;
	} else {
		const struct json_value *cpu = json_object_get(r.json, "cpu");
		const struct json_value *disk = json_object_get(r.json, "disk");

		cpu2 = json_num_field(cpu, "usage_usec");
		/* Must ADVANCE, which is the property that matters and the one
		 * a flat freshness window broke: the file is still being
		 * appended to, so a figure that never moves is a figure that
		 * is not being re-measured. */
		(void)disk;
		disk2 = poll_usage_bytes(&client, "statsctr", disk1, 15000, disk_source,
		                         sizeof(disk_source));

		if (cpu2 <= cpu1) {
			fprintf(stderr, "FAIL: cpu.usage_usec did not advance (%lld -> %lld)\n", cpu1, cpu2);
			ok = 0;
		}
		if (disk2 <= disk1) {
			fprintf(stderr,
			        "FAIL: disk.usage.bytes did not advance within 15s (%lld -> %lld, source "
			        "%s) -- the measurement is not re-running, so a growing container "
			        "would report a size frozen at whatever it was first measured at\n",
			        disk1, disk2, disk_source);
			ok = 0;
		}
	}
	cix_response_free(&r);

	/* 5b. Hold the running CPU burner at one tenth of a CPU. */
	if (write_cpu_max("statsctr", "10000 100000") != 0) {
		fprintf(stderr, "FAIL: could not set cpu.max for the pressure check\n");
		ok = 0;
	} else {
		if (check_cpu_pressure(client) != 0)
			ok = 0;
		if (write_cpu_max("statsctr", "max 100000") != 0) {
			fprintf(stderr, "FAIL: could not restore cpu.max after the pressure check\n");
			ok = 0;
		}
	}

	/*
	 * 6. a container that exits ON ITS OWN (not via POST .../stop, which
	 * calls registry_remove() and genuinely tears the cgroup fd down --
	 * see handle_stop()) stays in the registry with running == 0
	 * (registry_mark_exited(), a different, non-destructive path) --
	 * its cgroup leaf is never rmdir()'d while that entry exists, so
	 * stats must still return 200, not 404. daemon_child (already built
	 * for test_container_lifecycle.c/test_daemon.c) sleeps 1s then
	 * exits with code 7.
	 */
	if (test_image_fixture_build(g_image_root, "build/daemon_child", "daemon_child") != 0) {
		fprintf(stderr, "FAIL: could not stage daemon_child into the stats test image\n");
		ok = 0;
	}
	memset(&r, 0, sizeof(r));
	if (cix_client_request(&client, "POST", "/v1/containers",
	                       "{\"name\":\"statsexited\",\"image\":\"statstest\","
	                       "\"services\":[{\"name\":\"main\",\"on_exit\":\"fail-container\",\"cmd\":[\"/bin/daemon_child\",\"1\",\"7\"]}]}",
	                       &r) != 0 ||
	    r.status != 201) {
		fprintf(stderr, "FAIL: POST statsexited, status=%d\n", r.status);
		ok = 0;
	}
	cix_response_free(&r);

	{
		int i, exited = 0;

		for (i = 0; i < 50 && !exited; i++) {
			memset(&r, 0, sizeof(r));
			if (cix_client_request(&client, "GET", "/v1/containers/statsexited", NULL, &r) == 0 &&
			    r.status == 200 && str_eq(json_str_field(r.json, "status"), "exited"))
				exited = 1;
			cix_response_free(&r);
			if (!exited)
				usleep(100000);
		}
		if (!exited) {
			fprintf(stderr, "FAIL: statsexited never reached status \"exited\"\n");
			ok = 0;
		}
	}

	memset(&r, 0, sizeof(r));
	if (fetch_stats(&client, "statsexited", &r) != 0 || r.status != 200) {
		fprintf(stderr, "FAIL: GET statsexited/stats after a natural exit should still be 200, got %d\n",
		        r.status);
		ok = 0;
	}
	cix_response_free(&r);

	/*
	 * 7. POST .../stop, unlike a natural exit, removes the registry
	 * entry (registry_remove(), same as pause/unpause already 404 after
	 * it) -- stats must 404 too, for consistency with every other
	 * registry_find()-based endpoint.
	 *
	 * The removal is ASYNCHRONOUS: stop asks cix-init to shut down and
	 * answers, and the exit's completion removes the entry (main.c's
	 * #162 comment says so). This used to assert the 404 on the very
	 * next request, which passed on the overlay path by timing and
	 * failed on btrfs at compile probe 0.2.57-642, the first gate run
	 * there (cix#658). So it waits, for longer than the 15 s SIGKILL
	 * grace, and says how long the removal took.
	 */
	memset(&r, 0, sizeof(r));
	if (cix_client_request(&client, "POST", "/v1/containers/statsctr/stop", NULL, &r) != 0 ||
	    r.status != 200) {
		fprintf(stderr, "FAIL: POST statsctr/stop, status=%d\n", r.status);
		ok = 0;
	}
	cix_response_free(&r);

	{
		int gone = 0, last = 0, polls;

		for (polls = 0; polls < 200 && !gone; polls++) {
			memset(&r, 0, sizeof(r));
			if (fetch_stats(&client, "statsctr", &r) == 0)
				last = r.status;
			gone = (last == 404);
			cix_response_free(&r);
			if (!gone)
				usleep(100000);
		}
		if (!gone) {
			fprintf(stderr,
			        "FAIL: GET statsctr/stats should be 404 once the stop's exit removes "
			        "the entry, still %d after 20 s\n",
			        last);
			ok = 0;
		} else {
			fprintf(stderr, "statsctr: stats answered 404 within %d ms of the stop\n",
			        polls * 100);
		}
	}

	/*
	 * Delete the real bridge this test created (DELETE /v1/networks is
	 * the only thing that tears it down -- a daemon SIGTERM does not,
	 * confirmed live, and this project's daemon-linked tests all share
	 * the host's own real network namespace, so a leftover bridge here
	 * would break this same test's own next run with a real EEXIST on
	 * the host, same convention test_dns.c/test_networks.c already
	 * follow).
	 */
	memset(&r, 0, sizeof(r));
	if (cix_client_request(&client, "DELETE", "/v1/networks/statsnet", NULL, &r) != 0 || r.status != 204) {
		fprintf(stderr, "FAIL: DELETE /v1/networks/statsnet, status=%d\n", r.status);
		ok = 0;
	}
	cix_response_free(&r);

	if (test_assert_no_drift(&client, NULL) != 0)
		ok = 0;
	if (stop_daemon(daemon_pid) != 0) {
		fprintf(stderr, "FAIL: daemon did not exit cleanly on SIGTERM\n");
		ok = 0;
	}

	test_data_dir_cleanup(g_data_dir);

	printf("CONTAINER STATS RESULT: %s\n", ok ? "PASS" : "FAIL");
	return ok ? 0 : 1;
}
