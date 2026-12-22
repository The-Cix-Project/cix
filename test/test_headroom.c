/*
 * #810: cixd short of descriptors stays itself. On 2026-12-18 the site
 * box's cixd ran out of its 1024, spun on clients it could not accept,
 * and left a zombie for every helper it could not watch until no process
 * on the host could start.
 *
 * Its own daemon, whose limit is moved with prlimit(). Nothing outside
 * that process is limited. The per-pass firmware jobs that made the
 * storm run only in init mode, so what is held here is what they rely
 * on: no child without a watch, and no spin.
 */
#include "httpclient.h"
#include "json.h"
#include "test_image_fixture.h"
#include "test_drift.h"
#include "headroom.h"

#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

#define TEST_PORT 7731
#define PORT_ARG "--port=7731"

static char g_data_dir[PATH_MAX];
static char g_image_root[PATH_MAX];
static int g_failures;

#define CHECK(cond, msg) \
	do { \
		if (!(cond)) { \
			fprintf(stderr, "FAIL: %s\n", msg); \
			g_failures++; \
		} \
	} while (0)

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

static int create(struct cix_client *c, const char *name, char *why, size_t why_size)
{
	struct cix_response r;
	char body[400];
	int status = -1;

	snprintf(body, sizeof(body),
	         "{\"name\":\"%s\",\"image\":\"headroom\",\"services\":[{\"name\":\"main\","
	         "\"on_exit\":\"fail-container\",\"cmd\":[\"/bin/daemon_child\",\"900\",\"0\"]}]}",
	         name);
	memset(&r, 0, sizeof(r));
	if (cix_client_request(c, "POST", "/v1/containers", body, &r) == 0) {
		status = r.status;
		snprintf(why, why_size, "%.160s", r.body != NULL ? r.body : "");
	}
	cix_response_free(&r);
	return status;
}

static int get(struct cix_client *c, const char *path)
{
	struct cix_response r;
	int status = -1;

	memset(&r, 0, sizeof(r));
	if (cix_client_request(c, "GET", path, NULL, &r) == 0)
		status = r.status;
	cix_response_free(&r);
	return status;
}

static void destroy(struct cix_client *c, const char *name)
{
	struct cix_response r;
	char path[128];

	snprintf(path, sizeof(path), "/v1/containers/%s", name);
	memset(&r, 0, sizeof(r));
	cix_client_request(c, "DELETE", path, NULL, &r);
	cix_response_free(&r);
}

static int idle_connect(void)
{
	struct sockaddr_in a;
	int fd = socket(AF_INET, SOCK_STREAM, 0);

	memset(&a, 0, sizeof(a));
	a.sin_family = AF_INET;
	a.sin_port = htons(TEST_PORT);
	a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	if (fd >= 0 && connect(fd, (struct sockaddr *)&a, sizeof(a)) != 0) {
		close(fd);
		return -1;
	}
	return fd;
}

static long cpu_ticks(pid_t pid)
{
	char path[64], buf[600], *p;
	long ut = 0, st = 0;
	FILE *f;
	size_t n;

	snprintf(path, sizeof(path), "/proc/%d/stat", (int)pid);
	f = fopen(path, "r");
	if (f == NULL)
		return -1;
	n = fread(buf, 1, sizeof(buf) - 1, f);
	fclose(f);
	buf[n] = '\0';
	p = strrchr(buf, ')');
	if (p != NULL)
		sscanf(p + 2, "%*c %*d %*d %*d %*d %*d %*u %*u %*u %*u %*u %ld %ld", &ut, &st);
	return ut + st;
}

static int stop_daemon(pid_t pid)
{
	int status;

	kill(pid, SIGTERM);
	return waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0 ? 0
	                                                                                         : -1;
}

static int fds(pid_t pid)
{
	char dir[64];
	struct dirent *de;
	int n = 0;
	DIR *d;

	snprintf(dir, sizeof(dir), "/proc/%d/fd", (int)pid);
	d = opendir(dir);
	if (d == NULL)
		return -1;
	while ((de = readdir(d)) != NULL)
		if (de->d_name[0] != '.')
			n++;
	closedir(d);
	return n;
}

static int zombies(pid_t pid)
{
	DIR *d = opendir("/proc");
	struct dirent *de;
	int n = 0;

	while (d != NULL && (de = readdir(d)) != NULL) {
		char path[300], buf[400], *p;
		int ppid = 0;
		char state = 0;
		size_t got;
		FILE *f;

		if (de->d_name[0] < '0' || de->d_name[0] > '9')
			continue;
		f = fopen(path, "r");
		if (f == NULL)
			continue;
		got = fread(buf, 1, sizeof(buf) - 1, f);
		fclose(f);
		buf[got] = '\0';
		p = strrchr(buf, ')');
		if (p != NULL && sscanf(p + 2, "%c %d", &state, &ppid) == 2 && state == 'Z' &&
		    ppid == (int)pid)
			n++;
	}
	if (d != NULL)
		closedir(d);
	return n;
}

/* pid's descriptor limits, from /proc: prlimit() on a process in another
 * user namespace needs a capability a build container may not have. */
static int nofile_of(pid_t pid, long *soft, long *hard)
{
	char path[64], line[256];
	int ok = -1;
	FILE *f;

	snprintf(path, sizeof(path), "/proc/%d/limits", (int)pid);
	f = fopen(path, "r");
	if (f == NULL)
		return -1;
	while (fgets(line, sizeof(line), f) != NULL)
		if (sscanf(line, "Max open files %ld %ld", soft, hard) == 2)
			ok = 0;
	fclose(f);
	return ok;
}

static int limit_to(pid_t pid, int soft)
{
	struct rlimit rl;

	if (prlimit(pid, RLIMIT_NOFILE, NULL, &rl) != 0)
		return -1;
	rl.rlim_cur = (rlim_t)soft;
	return prlimit(pid, RLIMIT_NOFILE, &rl, NULL);
}

static long stat_field(struct cix_client *c, const char *field)
{
	struct cix_response r;
	const struct json_value *v;
	long n = -2;

	memset(&r, 0, sizeof(r));
	if (cix_client_request(c, "GET", "/v1/system/stats", NULL, &r) == 0 && r.status == 200) {
		v = json_object_get(json_object_get(r.json, "headroom"), field);
		if (v != NULL && v->type == JSON_NUMBER)
			n = (long)json_as_number(v);
	}
	cix_response_free(&r);
	return n;
}

static long container_pid(struct cix_client *c, const char *name)
{
	struct cix_response r;
	char path[128];
	long pid = 0;

	snprintf(path, sizeof(path), "/v1/containers/%s", name);
	memset(&r, 0, sizeof(r));
	if (cix_client_request(c, "GET", path, NULL, &r) == 0 && r.status == 200)
		pid = (long)json_as_number(json_object_get(r.json, "pid"));
	cix_response_free(&r);
	return pid;
}

/* How many of n connections the daemon has closed. */
static int closed_by_peer(const int *conns, int n)
{
	int i, closed = 0;

	for (i = 0; i < n; i++) {
		struct pollfd p = { conns[i], POLLIN, 0 };
		char b;

		if (poll(&p, 1, 0) > 0 && recv(conns[i], &b, 1, MSG_DONTWAIT) <= 0)
			closed++;
	}
	return closed;
}

static void all_done(int *conns, int n)
{
	int i;

	for (i = 0; i < n; i++)
		close(conns[i]);
}

int main(void)
{
	pid_t d;
	struct cix_client c;
	char image_dir[PATH_MAX], why[200];
	int conns[20], i, n, before;
	long soft = 0, hard = 0, was, t0, used, pid;

	if (test_data_dir_create(g_data_dir, sizeof(g_data_dir)) != 0)
		return 1;
	snprintf(g_image_root, sizeof(g_image_root), "%s/rebuildable/images/headroom/v1/rootfs",
	         g_data_dir);
	snprintf(image_dir, sizeof(image_dir), "%s/rebuildable/images/headroom", g_data_dir);
	if (test_image_fixture_write_manifest(image_dir, "v1") != 0 ||
	    test_image_fixture_build(g_image_root, "build/daemon_child", "daemon_child") != 0) {
		test_data_dir_cleanup(g_data_dir);
		return 1;
	}
	d = start_daemon();
	cix_client_init(&c, "127.0.0.1", TEST_PORT);
	if (d < 0 || wait_for_daemon(&c, 50) != 0) {
		fprintf(stderr, "FAIL: daemon never accepted connections\n");
		test_data_dir_cleanup(g_data_dir);
		return 1;
	}

	/* 1. Its own limit is raised; a container's is the kernel's default. */
	CHECK(nofile_of(d, &soft, &hard) == 0 && soft == hard && soft >= 4096,
	      "cixd raised its descriptor limit to all it may have");
	was = soft;
	CHECK(create(&c, "hr1", why, sizeof(why)) == 201, "create hr1");
	pid = container_pid(&c, "hr1");
	CHECK(pid > 0 && nofile_of((pid_t)pid, &soft, &hard) == 0 && soft == 1024 && hard == 4096,
	      "a container still starts with 1024 of 4096, not cixd's limit");
	if (soft != 1024 || hard != 4096)
		fprintf(stderr, "      the container has %ld of %ld\n", soft, hard);

	/* 2. It reports what it has left. */
	used = stat_field(&c, "descriptors_open");
	before = fds(d);
	CHECK(used >= before - 2 && used <= before + 3,
	      "stats' headroom.descriptors_open is what /proc says");
	if (used < before - 2 || used > before + 3)
		fprintf(stderr, "      reported %ld, /proc has %d\n", used, before);
	CHECK(stat_field(&c, "descriptors_limit") == was, "and descriptors_limit is its limit");
	CHECK(stat_field(&c, "tasks") > 0 && stat_field(&c, "tasks_limit") > 0,
	      "and the host's process slots are there");

	/*
	 * #826: the process slots. The write itself happens only on a real
	 * host; the decision and the reported limit are held here.
	 */
	CHECK(headroom_pid_max_wanted(32768, 0) == 4194304, "the kernel's default is raised");
	CHECK(headroom_pid_max_wanted(32768, 1) == 0, "not when the operator configured it");
	CHECK(headroom_pid_max_wanted(100000, 0) == 0 && headroom_pid_max_wanted(-1, 0) == 0,
	      "nor when it is no longer the default, or cannot be read");
	{
		long pids = -1, threads = -1;
		FILE *f = fopen("/proc/sys/kernel/pid_max", "r");

		if (f != NULL) {
			if (fscanf(f, "%ld", &pids) != 1)
				pids = -1;
			fclose(f);
		}
		f = fopen("/proc/sys/kernel/threads-max", "r");
		if (f != NULL) {
			if (fscanf(f, "%ld", &threads) != 1)
				threads = -1;
			fclose(f);
		}
		CHECK(pids > 0 && threads > 0 &&
		          stat_field(&c, "tasks_limit") == (pids < threads ? pids : threads),
		      "tasks_limit is the lower of the kernel's two limits");
	}
	destroy(&c, "hr1");
	sleep(17); /* past the stop's own 15 s timer, so the count is settled */

	/*
	 * 3. Three descriptors free and twenty clients: those it cannot take
	 * are refused, and it does not spin on them. Before, it used 998 of
	 * 1000 ticks here (probe-exhaustion@1-4).
	 */
	before = fds(d);
	CHECK(limit_to(d, before + 3) == 0, "limit cixd to three more descriptors");
	for (n = 0; n < 20; n++)
		if ((conns[n] = idle_connect()) < 0)
			break;
	sleep(2);
	i = closed_by_peer(conns, n);
	CHECK(n == 20 && i >= 15, "clients there is no descriptor for are refused, not left waiting");
	if (n != 20 || i < 15)
		fprintf(stderr, "      %d connected, %d refused\n", n, i);
	t0 = cpu_ticks(d);
	sleep(5);
	used = cpu_ticks(d) - t0;
	CHECK(used < 100, "and cixd is idle while full");
	if (used >= 100)
		fprintf(stderr, "      it used %ld of 500 ticks\n", used);
	CHECK(zombies(d) == 0, "and has no zombie");
	all_done(conns, n);
	sleep(1);

	/*
	 * 4. One descriptor free: the request takes it, and its helper cannot
	 * be watched. No child may be created, or it is one nobody reaps.
	 */
	CHECK(limit_to(d, fds(d) + 1) == 0, "limit cixd to one more descriptor");
	for (i = 0; i < 100; i++)
		get(&c, "/v1/system/logs?regex=nothing&tail=5");
	CHECK(zombies(d) == 0, "a hundred requests whose helper cannot be watched leave no zombie");
	if (zombies(d) != 0)
		fprintf(stderr, "      %d zombies\n", zombies(d));
	CHECK(limit_to(d, (int)was) == 0, "give cixd its limit back");
	CHECK(get(&c, "/v1/system/logs?regex=nothing&tail=5") == 200, "and the same request answers");

	/* 5. A client that says nothing is let go; one that talks is not. */
	before = fds(d);
	for (n = 0; n < 20; n++)
		if ((conns[n] = idle_connect()) < 0)
			break;
	sleep(40);
	CHECK(closed_by_peer(conns, n) == 0, "a client quiet for 40 s is still connected");
	CHECK(n == 20 && send(conns[0], "GET /v1/hea", 11, MSG_NOSIGNAL) == 11,
	      "one of them starts a request");
	sleep(25);
	i = closed_by_peer(conns + 1, n - 1);
	CHECK(i == n - 1, "clients quiet for over 60 s are let go");
	if (i != n - 1)
		fprintf(stderr, "      %d of %d\n", i, n - 1);
	CHECK(closed_by_peer(conns, 1) == 0, "the one that sent something 25 s ago is not");
	all_done(conns, n);

	CHECK(test_assert_no_drift(&c, NULL) == 0, "nothing this test changed went unannounced (ADR-0339)");
	CHECK(stop_daemon(d) == 0, "daemon shut down cleanly");
	test_data_dir_cleanup(g_data_dir);
	printf("test_headroom: %s\n", g_failures == 0 ? "PASS" : "FAIL");
	return g_failures == 0 ? 0 : 1;
}
