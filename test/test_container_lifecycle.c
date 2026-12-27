/*
 * Phase A (ADR-0045) end-to-end test: proves the container lifecycle
 * completeness fixes over real HTTP against a real cixd subprocess
 * -- POST .../start actually recovers a stopped-but-defined container
 * without a daemon restart, POST .../pause and .../unpause are a real
 * cgroup v2 freeze (checked against the real cgroup.events file, not
 * just a status string), the freeze-before-kill fix in registry_remove()
 * doesn't hang on DELETE of a paused container, GET now lists a
 * stopped container instead of it vanishing, and containerdef_
 * autostart_all() no longer leaves a revived "always" container's
 * stopped flag permanently stale after a real daemon restart.
 */
#include "httpclient.h"
#include "json.h"
#include "test_image_fixture.h"
#include "test_drift.h"

#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

extern char **environ;

#define TEST_PORT 7635
#define PORT_ARG "--port=7635"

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

static long json_num_field(const struct json_value *obj, const char *key)
{
	return (long)json_as_number(json_object_get(obj, key));
}

static int json_bool_field(const struct json_value *obj, const char *key)
{
	const struct json_value *v = json_object_get(obj, key);

	return v != NULL && v->type == JSON_BOOL && v->u.boolean;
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

static long fetch_pid(const struct cix_client *c, const char *name)
{
	char path[128];
	struct cix_response r;
	long pid = -1;

	snprintf(path, sizeof(path), "/v1/containers/%s", name);
	memset(&r, 0, sizeof(r));
	if (cix_client_request(c, "GET", path, NULL, &r) == 0 && r.status == 200)
		pid = json_num_field(r.json, "pid");
	cix_response_free(&r);
	return pid;
}

/*
 * ADR-0180: stop/delete of a live container are asynchronous -- the
 * response records intent; the registry entry settles ("stopped" /
 * gone) when the reactor reaps the child. Usually that is one loop
 * turn.
 *
 * 200 x 100ms, not 50. This said "a SIGKILLed sleeping child taking
 * >5s to settle is a regression", which contradicts what the platform
 * actually promises: a container asked to stop within milliseconds of
 * being created can take the FULL 15-second grace, because a signal
 * sent to a pid-namespace init before it has installed a handler is
 * discarded rather than queued (ADR-0260, and test_cli.c's own
 * wait_rm_settled() documents the same mechanism). How long it takes
 * is a property of the container's AGE, not of the code under test,
 * which is exactly what makes it look random -- and it failed a
 * release build on that (#309).
 *
 * Not a timeout raised to quiet a race: a bound that asserted
 * something the design deliberately does not promise, corrected to
 * what it does. It returns the instant the state settles, so a healthy
 * run costs nothing.
 */
static int wait_status(struct cix_client *client, const char *path, const char *want, int want_http)
{
	struct cix_response r;
	int i;

	for (i = 0; i < TEST_SETTLE_ATTEMPTS; i++) {
		memset(&r, 0, sizeof(r));
		if (cix_client_request(client, "GET", path, NULL, &r) == 0) {
			if (want_http == 404 && r.status == 404) {
				cix_response_free(&r);
				return 1;
			}
			if (r.status == want_http && want != NULL &&
			    str_eq(json_str_field(r.json, "status"), want)) {
				cix_response_free(&r);
				return 1;
			}
		}
		cix_response_free(&r);
		usleep(100 * 1000);
	}
	return 0;
}

/* Reads /sys/fs/cgroup/<name>/<file> verbatim (trailing newline
 * stripped) -- the real, kernel-authoritative value cgroup_create()
 * wrote via struct cgroup_limits, not just what POST echoed back
 * (this daemon doesn't echo cpu_max/cpuset_cpus/memory_max/pids_max
 * back in any response). Used for both cpu.max (Part 1) and
 * cpuset.cpus (Part 2). */
static int read_cgroup_value(const char *name, const char *file, char *out, size_t out_size)
{
	char path[256];
	FILE *f;
	size_t n;

	snprintf(path, sizeof(path), "/sys/fs/cgroup/cix-workload/%s/%s", name, file);
	f = fopen(path, "r");
	if (f == NULL)
		return -1;
	if (fgets(out, (int)out_size, f) == NULL) {
		fclose(f);
		return -1;
	}
	fclose(f);
	n = strlen(out);
	if (n > 0 && out[n - 1] == '\n')
		out[n - 1] = '\0';
	return 0;
}

/* Reads /sys/fs/cgroup/<name>/cgroup.events and returns 1 if "frozen 1"
 * is present, 0 if "frozen 0", -1 on any read failure -- the real,
 * kernel-authoritative freeze state, not just what the REST API claims. */
static int cgroup_is_frozen(const char *name)
{
	char path[256];
	FILE *f;
	char line[64];
	int result = -1;

	/* Issue #86: leaves live under the workload parent now, so their
	 * COLLECTIVE demand is bounded and the control plane keeps a real
	 * reservation. The freeze itself is unchanged -- the daemon writes
	 * through its own cgroup_fd and never rebuilds this path. */
	snprintf(path, sizeof(path), "/sys/fs/cgroup/cix-workload/%s/cgroup.events", name);
	f = fopen(path, "r");
	if (f == NULL)
		return -1;
	while (fgets(line, sizeof(line), f) != NULL) {
		if (strncmp(line, "frozen ", 7) == 0) {
			result = atoi(line + 7);
			break;
		}
	}
	fclose(f);
	return result;
}

/*
 * Waits for cgroup.events to report the freeze state we asked for.
 *
 * Writing cgroup.freeze is asynchronous: the kernel reports "frozen 1"
 * only once every task in the cgroup has actually stopped, so the 200
 * from POST .../pause means the write happened, not that the freeze
 * has landed. Reading immediately raced that and failed intermittently
 * on a real host -- which is the same defect as this file's
 * captured_output poll, in the other direction: there the loop exited
 * before the condition it asserted, here there was no loop at all.
 *
 * Bounded so a freeze that genuinely never lands still fails, rather
 * than hanging the suite.
 */
static int cgroup_wait_frozen(const char *name, int want)
{
	int attempt;

	for (attempt = 0; attempt < 50; attempt++) {
		if (cgroup_is_frozen(name) == want)
			return want;
		usleep(100000);
	}
	return cgroup_is_frozen(name);
}

int main(void)
{
	pid_t daemon_pid;
	struct cix_client client;
	int ok = 1;
	struct cix_response r;

	if (test_data_dir_create(g_data_dir, sizeof(g_data_dir)) != 0)
		return 1;
	snprintf(g_image_root, sizeof(g_image_root), "%s/rebuildable/images/lifecycletest/v1/rootfs", g_data_dir);
	{
		char image_dir[PATH_MAX];

		snprintf(image_dir, sizeof(image_dir), "%s/rebuildable/images/lifecycletest", g_data_dir);
		if (test_image_fixture_write_manifest(image_dir, "v1") != 0) {
			test_data_dir_cleanup(g_data_dir);
			return 1;
		}
	}

	if (test_image_fixture_build(g_image_root, "build/daemon_child", "daemon_child") != 0) {
		test_data_dir_cleanup(g_data_dir);
		return 1;
	}
	if (test_image_fixture_build(g_image_root, "build/output_child", "output_child") != 0) {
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

	/* 1. Create a long-lived "always" container. */
	memset(&r, 0, sizeof(r));
	if (cix_client_request(&client, "POST", "/v1/containers",
	                       "{\"name\":\"lc1\",\"image\":\"lifecycletest\","
	                       "\"services\":[{\"name\":\"main\",\"on_exit\":\"fail-container\",\"cmd\":[\"/bin/daemon_child\",\"120\",\"0\"]}],"
	                       "\"restart\":\"always\"}",
	                       &r) != 0 ||
	    r.status != 201) {
		fprintf(stderr, "FAIL: POST lc1, status=%d\n", r.status);
		ok = 0;
	}
	cix_response_free(&r);

	/* ADR-0407: a container has its own IPC namespace, so its System V
	 * segments, semaphores and queues are never another's. The daemon
	 * under test shares this process's IPC namespace, so the container's
	 * link must name a different one. */
	{
		long cpid = fetch_pid(&client, "lc1");
		char cpath[64], clink[64] = "", slink[64] = "";
		ssize_t n;

		snprintf(cpath, sizeof(cpath), "/proc/%ld/ns/ipc", cpid);
		n = cpid > 0 ? readlink(cpath, clink, sizeof(clink) - 1) : -1;
		if (n > 0)
			clink[n] = '\0';
		n = readlink("/proc/self/ns/ipc", slink, sizeof(slink) - 1);
		if (n > 0)
			slink[n] = '\0';
		if (clink[0] == '\0' || slink[0] == '\0' || strcmp(clink, slink) == 0) {
			fprintf(stderr, "FAIL: ADR-0407 lc1 (pid %ld) ipc namespace \"%s\", ours \"%s\"\n",
			        cpid, clink, slink);
			ok = 0;
		}
	}

	/* 2. stop -- must still be visible via GET (not 404), status
	 * "stopped", not just "gone." This is the actual bug reported. */
	{
		long pid1 = fetch_pid(&client, "lc1");

		memset(&r, 0, sizeof(r));
		if (cix_client_request(&client, "POST", "/v1/containers/lc1/stop", NULL, &r) != 0 ||
		    r.status != 200) {
			fprintf(stderr, "FAIL: POST lc1/stop, status=%d\n", r.status);
			ok = 0;
		}
		cix_response_free(&r);

		if (!wait_status(&client, "/v1/containers/lc1", "stopped", 200)) {
			fprintf(stderr, "FAIL: lc1 never settled to 200/stopped after async stop\n");
			ok = 0;
		}
		memset(&r, 0, sizeof(r));
		if (cix_client_request(&client, "GET", "/v1/containers/lc1", NULL, &r) != 0 ||
		    r.status != 200 || !json_bool_field(r.json, "stopped")) {
			fprintf(stderr, "FAIL: settled lc1 should report stopped:true, got status=%d\n",
			        r.status);
			ok = 0;
		}
		cix_response_free(&r);

		/* Also confirm it shows up in the plain list, not just single-GET. */
		memset(&r, 0, sizeof(r));
		if (cix_client_request(&client, "GET", "/v1/containers", NULL, &r) != 0 || r.status != 200) {
			fprintf(stderr, "FAIL: GET /v1/containers, status=%d\n", r.status);
			ok = 0;
		} else {
			const struct json_value *list = json_object_get(r.json, "containers");
			size_t i;
			int found = 0;

			for (i = 0; list != NULL && i < list->u.array.count; i++) {
				if (str_eq(json_str_field(list->u.array.items[i], "name"), "lc1")) {
					found = 1;
					break;
				}
			}
			if (!found) {
				fprintf(stderr, "FAIL: lc1 missing from GET /v1/containers after stop\n");
				ok = 0;
			}
		}
		cix_response_free(&r);

		/* 3. start -- brings it back, no daemon restart, fresh pid. */
		memset(&r, 0, sizeof(r));
		if (cix_client_request(&client, "POST", "/v1/containers/lc1/start", NULL, &r) != 0 ||
		    r.status != 200 || !str_eq(json_str_field(r.json, "status"), "running") ||
		    json_bool_field(r.json, "stopped")) {
			fprintf(stderr, "FAIL: POST lc1/start, status=%d\n", r.status);
			ok = 0;
		}
		cix_response_free(&r);

		if (fetch_pid(&client, "lc1") == pid1 || fetch_pid(&client, "lc1") < 0) {
			fprintf(stderr, "FAIL: lc1 should have a fresh pid after start\n");
			ok = 0;
		}

		/* Idempotent: starting an already-live container is 200, not an error. */
		memset(&r, 0, sizeof(r));
		if (cix_client_request(&client, "POST", "/v1/containers/lc1/start", NULL, &r) != 0 ||
		    r.status != 200) {
			fprintf(stderr, "FAIL: idempotent re-start, status=%d\n", r.status);
			ok = 0;
		}
		cix_response_free(&r);

		/*
		 * Issue #11: edit the stored definition in place, instead of
		 * delete-and-recreate being the only way to change a cmd, an
		 * env var or a file.
		 *
		 * The edit is asserted through a real STOP/START cycle, not
		 * just by reading the definition back: what matters is that
		 * the next start actually runs the new definition, and a
		 * response that merely echoes what it was told proves nothing.
		 */
		memset(&r, 0, sizeof(r));
		if (cix_client_request(&client, "PATCH", "/v1/containers/lc1",
		                       "{\"services\":[{\"name\":\"main\",\"on_exit\":\"fail-container\",\"cmd\":[\"/bin/daemon_child\",\"45\",\"0\"]}],"
		                       "\"env\":{\"PATCHED\":\"yes\"}}",
		                       &r) != 0 ||
		    r.status != 200 || !str_eq(json_str_field(r.json, "applies"), "next-start") ||
		    !json_bool_field(r.json, "restart_required")) {
			fprintf(stderr, "FAIL: PATCH lc1, status=%d\n", r.status);
			ok = 0;
		}
		cix_response_free(&r);

		/* Its identity is not editable -- that is a different container. */
		memset(&r, 0, sizeof(r));
		if (cix_client_request(&client, "PATCH", "/v1/containers/lc1", "{\"name\":\"lc1-renamed\"}",
		                       &r) != 0 ||
		    r.status != 400) {
			fprintf(stderr, "FAIL: PATCH name should be 400, got %d\n", r.status);
			ok = 0;
		}
		cix_response_free(&r);

		/* An index field is refused with a 400 that names it, rather
		 * than being silently stored and quietly ignored. */
		memset(&r, 0, sizeof(r));
		if (cix_client_request(&client, "PATCH", "/v1/containers/lc1", "{\"restart\":\"always\"}",
		                       &r) != 0 ||
		    r.status != 400 || json_str_field(r.json, "error") == NULL ||
		    strstr(json_str_field(r.json, "error"), "restart") == NULL) {
			fprintf(stderr, "FAIL: PATCH restart should 400 naming it, got %d\n", r.status);
			ok = 0;
		}
		cix_response_free(&r);

		/* Now prove the edit is real: stop, start, and read the
		 * container back -- the new env must be there. */
		memset(&r, 0, sizeof(r));
		cix_client_request(&client, "POST", "/v1/containers/lc1/stop", NULL, &r);
		cix_response_free(&r);
		{
			int i;

			for (i = 0; i < TEST_SETTLE_ATTEMPTS; i++) {
				memset(&r, 0, sizeof(r));
				if (cix_client_request(&client, "GET", "/v1/containers/lc1", NULL, &r) == 0 &&
				    r.status == 200 && str_eq(json_str_field(r.json, "status"), "stopped")) {
					cix_response_free(&r);
					break;
				}
				cix_response_free(&r);
				usleep(100000);
			}
		}
		memset(&r, 0, sizeof(r));
		if (cix_client_request(&client, "POST", "/v1/containers/lc1/start", NULL, &r) != 0 ||
		    r.status != 200) {
			fprintf(stderr, "FAIL: start after PATCH, status=%d\n", r.status);
			ok = 0;
		}
		cix_response_free(&r);

		memset(&r, 0, sizeof(r));
		if (cix_client_request(&client, "GET", "/v1/containers/lc1", NULL, &r) != 0 ||
		    r.status != 200) {
			fprintf(stderr, "FAIL: GET lc1 after patched start, status=%d\n", r.status);
			ok = 0;
		} else {
			const struct json_value *env = json_object_get(r.json, "env");
			const char *patched = env != NULL ? json_str_field(env, "PATCHED") : NULL;
			int found = patched != NULL && strcmp(patched, "yes") == 0;

			if (!found) {
				fprintf(stderr, "FAIL: patched env did not reach the restarted container\n");
				ok = 0;
			}
		}
		cix_response_free(&r);

		/* start on a name with no definition at all is 404. */
		memset(&r, 0, sizeof(r));
		if (cix_client_request(&client, "POST", "/v1/containers/never-existed/start", NULL, &r) != 0 ||
		    r.status != 404) {
			fprintf(stderr, "FAIL: start on unknown name should be 404, got %d\n", r.status);
			ok = 0;
		}
		cix_response_free(&r);
	}

	/* 4. pause -- real cgroup freeze, checked against the kernel's own
	 * cgroup.events, not just the REST status string. */
	{
		memset(&r, 0, sizeof(r));
		if (cix_client_request(&client, "POST", "/v1/containers/lc1/pause", NULL, &r) != 0 ||
		    r.status != 200 || !str_eq(json_str_field(r.json, "status"), "paused") ||
		    !json_bool_field(r.json, "paused")) {
			fprintf(stderr, "FAIL: POST lc1/pause, status=%d\n", r.status);
			ok = 0;
		}
		cix_response_free(&r);

		if (cgroup_wait_frozen("lc1", 1) != 1) {
			fprintf(stderr, "FAIL: cgroup.events for lc1 does not report frozen 1 after pause\n");
			ok = 0;
		}

		/* Double-pause is 409, not a silent no-op. */
		memset(&r, 0, sizeof(r));
		if (cix_client_request(&client, "POST", "/v1/containers/lc1/pause", NULL, &r) != 0 ||
		    r.status != 409) {
			fprintf(stderr, "FAIL: double-pause should be 409, got %d\n", r.status);
			ok = 0;
		}
		cix_response_free(&r);

		/* 5. unpause -- real thaw. */
		memset(&r, 0, sizeof(r));
		if (cix_client_request(&client, "POST", "/v1/containers/lc1/unpause", NULL, &r) != 0 ||
		    r.status != 200 || !str_eq(json_str_field(r.json, "status"), "running") ||
		    json_bool_field(r.json, "paused")) {
			fprintf(stderr, "FAIL: POST lc1/unpause, status=%d\n", r.status);
			ok = 0;
		}
		cix_response_free(&r);

		if (cgroup_wait_frozen("lc1", 0) != 0) {
			fprintf(stderr, "FAIL: cgroup.events for lc1 does not report frozen 0 after unpause\n");
			ok = 0;
		}

		/* Double-unpause is 409. */
		memset(&r, 0, sizeof(r));
		if (cix_client_request(&client, "POST", "/v1/containers/lc1/unpause", NULL, &r) != 0 ||
		    r.status != 409) {
			fprintf(stderr, "FAIL: double-unpause should be 409, got %d\n", r.status);
			ok = 0;
		}
		cix_response_free(&r);

		/* pause/unpause on a stopped-but-defined (not live) container is 404. */
		memset(&r, 0, sizeof(r));
		if (cix_client_request(&client, "POST", "/v1/containers/lc1/stop", NULL, &r) != 0 || r.status != 200) {
			fprintf(stderr, "FAIL: POST lc1/stop (pre-pause-404-check), status=%d\n", r.status);
			ok = 0;
		}
		cix_response_free(&r);
		if (!wait_status(&client, "/v1/containers/lc1", "stopped", 200)) {
			fprintf(stderr, "FAIL: lc1 never settled to stopped (pre-pause-404-check)\n");
			ok = 0;
		}
		memset(&r, 0, sizeof(r));
		if (cix_client_request(&client, "POST", "/v1/containers/lc1/pause", NULL, &r) != 0 ||
		    r.status != 404) {
			fprintf(stderr, "FAIL: pause on a stopped container should be 404, got %d\n", r.status);
			ok = 0;
		}
		cix_response_free(&r);
		memset(&r, 0, sizeof(r));
		if (cix_client_request(&client, "POST", "/v1/containers/lc1/start", NULL, &r) != 0 || r.status != 200) {
			fprintf(stderr, "FAIL: POST lc1/start (post-pause-404-check), status=%d\n", r.status);
			ok = 0;
		}
		cix_response_free(&r);
	}

	/* 6. Freeze-before-kill: DELETE on a paused container must not hang. */
	{
		time_t t0, t1;

		memset(&r, 0, sizeof(r));
		if (cix_client_request(&client, "POST", "/v1/containers/lc1/pause", NULL, &r) != 0 ||
		    r.status != 200) {
			fprintf(stderr, "FAIL: pause before delete, status=%d\n", r.status);
			ok = 0;
		}
		cix_response_free(&r);

		t0 = time(NULL);
		memset(&r, 0, sizeof(r));
		if (cix_client_request(&client, "DELETE", "/v1/containers/lc1", NULL, &r) != 0 ||
		    r.status != 204) {
			fprintf(stderr, "FAIL: DELETE paused lc1, status=%d\n", r.status);
			ok = 0;
		}
		cix_response_free(&r);
		t1 = time(NULL);

		if (t1 - t0 > 5) {
			fprintf(stderr, "FAIL: DELETE of a paused container took %ld s -- looks hung\n",
			        (long)(t1 - t0));
			ok = 0;
		}

		/* ADR-0180: DELETE of a live container is asynchronous now --
		 * the 204 means the intent is durably recorded and the SIGKILL
		 * sent; the registry entry (briefly visible as status
		 * "deleting") is released by the reactor when the process is
		 * actually reaped, typically within one loop turn. Poll,
		 * bounded: anything beyond a few seconds for a SIGKILLed
		 * sleeping child is a real regression, not slack. */
		{
			int i, gone = 0;

			for (i = 0; i < TEST_SETTLE_ATTEMPTS; i++) {
				memset(&r, 0, sizeof(r));
				if (cix_client_request(&client, "GET", "/v1/containers/lc1", NULL, &r) == 0 &&
				    r.status == 404) {
					gone = 1;
					cix_response_free(&r);
					break;
				}
				cix_response_free(&r);
				usleep(100 * 1000);
			}
			if (!gone) {
				fprintf(stderr, "FAIL: lc1 still present 5s after async DELETE\n");
				ok = 0;
			}
		}
	}

	/* 7. Autostart stale-flag fix: an "always" container that was
	 * manually stopped, then revived by a real daemon restart, must
	 * come back with stopped == false -- not permanently stuck true
	 * (which would silently defeat its own crash-restart policy from
	 * then on -- see ADR-0045). */
	{
		memset(&r, 0, sizeof(r));
		if (cix_client_request(&client, "POST", "/v1/containers",
		                       "{\"name\":\"lc2\",\"image\":\"lifecycletest\","
		                       "\"services\":[{\"name\":\"main\",\"on_exit\":\"fail-container\",\"cmd\":[\"/bin/daemon_child\",\"120\",\"0\"]}],"
		                       "\"restart\":\"always\"}",
		                       &r) != 0 ||
		    r.status != 201) {
			fprintf(stderr, "FAIL: POST lc2, status=%d\n", r.status);
			ok = 0;
		}
		cix_response_free(&r);

		memset(&r, 0, sizeof(r));
		if (cix_client_request(&client, "POST", "/v1/containers/lc2/stop", NULL, &r) != 0 ||
		    r.status != 200) {
			fprintf(stderr, "FAIL: POST lc2/stop, status=%d\n", r.status);
			ok = 0;
		}
		cix_response_free(&r);

		if (test_assert_no_drift(&client, NULL) != 0)
			ok = 0;
		if (stop_daemon(daemon_pid) != 0) {
			fprintf(stderr, "FAIL: daemon did not exit cleanly on SIGTERM\n");
			ok = 0;
		}
		daemon_pid = start_daemon();
		if (daemon_pid < 0 || wait_for_daemon(&client, 50) != 0) {
			fprintf(stderr, "FAIL: daemon did not come back up after restart\n");
			test_data_dir_cleanup(g_data_dir);
			return 1;
		}

		memset(&r, 0, sizeof(r));
		if (cix_client_request(&client, "GET", "/v1/containers/lc2", NULL, &r) != 0 ||
		    r.status != 200 || !str_eq(json_str_field(r.json, "status"), "running") ||
		    json_bool_field(r.json, "stopped")) {
			fprintf(stderr,
			        "FAIL: lc2 should be running with stopped==false after daemon restart "
			        "(autostart stale-flag fix), got status=%d\n",
			        r.status);
			ok = 0;
		}
		cix_response_free(&r);
	}

	/* 7b. A container that FAILED to start must not claim an operator
	 * stopped it (#268).
	 *
	 * "stopped" means one thing: someone called POST .../stop. It is
	 * set there and cleared by containerdef_add(), and nothing in the
	 * crash path touches it. But the JSON for a definition that is not
	 * live wrote the value as a CONSTANT 1, so a container whose
	 * execve failed reported exactly what a deliberately stopped one
	 * reports -- and the single field that tells a fault apart from an
	 * operator's own choice was the field being overwritten.
	 *
	 * That is what makes a deploy able to call itself successful while
	 * a container that should be running is not: with a constant here,
	 * no client can ask the question at all.
	 *
	 * A long restart delay keeps the window open: the point is to
	 * observe the definition while nothing is live for it. */
	{
		memset(&r, 0, sizeof(r));
		if (cix_client_request(&client, "POST", "/v1/containers",
		                       "{\"name\":\"lc3\",\"image\":\"lifecycletest\","
		                       "\"services\":[{\"name\":\"main\",\"on_exit\":\"fail-container\",\"cmd\":[\"/bin/no-such-binary-here\"]}],"
		                       "\"restart\":\"always\",\"restart_delay_seconds\":60}",
		                       &r) != 0 ||
		    r.status != 201) {
			fprintf(stderr, "FAIL: POST lc3, status=%d\n", r.status);
			ok = 0;
		}
		cix_response_free(&r);

		if (!wait_status(&client, "/v1/containers/lc3", "stopped", 200)) {
			fprintf(stderr, "FAIL: lc3 never settled to 200/stopped after a failed exec\n");
			ok = 0;
		}
		memset(&r, 0, sizeof(r));
		if (cix_client_request(&client, "GET", "/v1/containers/lc3", NULL, &r) != 0 ||
		    r.status != 200 || json_bool_field(r.json, "stopped")) {
			fprintf(stderr,
			        "FAIL: lc3 failed its exec and nothing stopped it, so stopped must be "
			        "false, got status=%d\n",
			        r.status);
			ok = 0;
		}
		cix_response_free(&r);

		/* And it must still be visible at all: the reconciliation this
		 * enables needs the definition listed, not silently absent
		 * between restart backoff windows. */
		memset(&r, 0, sizeof(r));
		if (cix_client_request(&client, "GET", "/v1/containers", NULL, &r) != 0 ||
		    r.status != 200 || r.body == NULL || strstr(r.body, "\"lc3\"") == NULL) {
			fprintf(stderr, "FAIL: lc3 missing from the container list while not running\n");
			ok = 0;
		}
		cix_response_free(&r);

		memset(&r, 0, sizeof(r));
		cix_client_request(&client, "DELETE", "/v1/containers/lc3", NULL, &r);
		cix_response_free(&r);
		/* The next case creates lc3 again, which waits for the name. */
		if (!wait_status(&client, "/v1/containers/lc3", NULL, 404)) {
			fprintf(stderr, "FAIL: lc3 was not gone after its delete\n");
			ok = 0;
		}
	}

	/* 8. cpu_max (Part 1 of the bare-metal-readiness plan): a real
	 * cpu.max value round-trips into the container's own real cgroup,
	 * not just accepted and silently dropped. cgroup_create() (src/
	 * cgroup.c) already had this mechanism -- this proves the daemon's
	 * own JSON-to-spec.cg.cpu_max wiring (create_container_from_body(),
	 * daemon/src/main.c) actually reaches it. */
	{
		char cpu_max[64];

		memset(&r, 0, sizeof(r));
		if (cix_client_request(&client, "POST", "/v1/containers",
		                       "{\"name\":\"lc3\",\"image\":\"lifecycletest\","
		                       "\"services\":[{\"name\":\"main\",\"on_exit\":\"fail-container\",\"cmd\":[\"/bin/daemon_child\",\"5\",\"0\"]}],"
		                       "\"cpu_max\":\"50000 100000\"}",
		                       &r) != 0 ||
		    r.status != 201) {
			fprintf(stderr, "FAIL: POST lc3 with cpu_max, status=%d\n", r.status);
			ok = 0;
		}
		cix_response_free(&r);

		if (read_cgroup_value("lc3", "cpu.max", cpu_max, sizeof(cpu_max)) != 0) {
			fprintf(stderr, "FAIL: could not read /sys/fs/cgroup/lc3/cpu.max\n");
			ok = 0;
		} else if (strcmp(cpu_max, "50000 100000") != 0) {
			fprintf(stderr, "FAIL: /sys/fs/cgroup/lc3/cpu.max = \"%s\", expected \"50000 100000\"\n",
			        cpu_max);
			ok = 0;
		}

		memset(&r, 0, sizeof(r));
		if (cix_client_request(&client, "DELETE", "/v1/containers/lc3", NULL, &r) != 0 ||
		    r.status != 204) {
			fprintf(stderr, "FAIL: DELETE lc3, status=%d\n", r.status);
			ok = 0;
		}
		cix_response_free(&r);
	}

	/* 9. cpuset_cpus (Part 2 of the bare-metal-readiness plan): same
	 * shape as step 8's cpu_max check -- a real cpuset.cpus value
	 * round-trips into the container's own real cgroup. Uses "0" only
	 * (not a range) so this passes on a single-vCPU test host too. */
	{
		char cpuset_cpus[64];

		memset(&r, 0, sizeof(r));
		if (cix_client_request(&client, "POST", "/v1/containers",
		                       "{\"name\":\"lc4\",\"image\":\"lifecycletest\","
		                       "\"services\":[{\"name\":\"main\",\"on_exit\":\"fail-container\",\"cmd\":[\"/bin/daemon_child\",\"5\",\"0\"]}],"
		                       "\"cpuset_cpus\":\"0\"}",
		                       &r) != 0 ||
		    r.status != 201) {
			fprintf(stderr, "FAIL: POST lc4 with cpuset_cpus, status=%d\n", r.status);
			ok = 0;
		}
		cix_response_free(&r);

		if (read_cgroup_value("lc4", "cpuset.cpus", cpuset_cpus, sizeof(cpuset_cpus)) != 0) {
			fprintf(stderr, "FAIL: could not read /sys/fs/cgroup/lc4/cpuset.cpus\n");
			ok = 0;
		} else if (strcmp(cpuset_cpus, "0") != 0) {
			fprintf(stderr,
			        "FAIL: /sys/fs/cgroup/lc4/cpuset.cpus = \"%s\", expected \"0\"\n",
			        cpuset_cpus);
			ok = 0;
		}

		memset(&r, 0, sizeof(r));
		if (cix_client_request(&client, "DELETE", "/v1/containers/lc4", NULL, &r) != 0 ||
		    r.status != 204) {
			fprintf(stderr, "FAIL: DELETE lc4, status=%d\n", r.status);
			ok = 0;
		}
		cix_response_free(&r);
	}

	/* cpu_weight: a share, not a limit. It reaches the container's own
	 * cgroup and reads back, a container without it reads the kernel's 100,
	 * and a value the kernel would refuse is refused before anything is
	 * made. */
	{
		char weight[64];

		memset(&r, 0, sizeof(r));
		if (cix_client_request(&client, "POST", "/v1/containers",
		                       "{\"name\":\"lcw\",\"image\":\"lifecycletest\","
		                       "\"services\":[{\"name\":\"main\",\"on_exit\":\"fail-container\",\"cmd\":[\"/bin/daemon_child\",\"5\",\"0\"]}],"
		                       "\"cpu_weight\":1000}",
		                       &r) != 0 ||
		    r.status != 201 || json_as_number(json_object_get(r.json, "cpu_weight")) != 1000) {
			fprintf(stderr, "FAIL: POST lcw with cpu_weight, status=%d %.200s\n", r.status,
			        r.body != NULL ? r.body : "");
			ok = 0;
		}
		cix_response_free(&r);
		if (read_cgroup_value("lcw", "cpu.weight", weight, sizeof(weight)) != 0 ||
		    strcmp(weight, "1000") != 0) {
			fprintf(stderr, "FAIL: lcw's cpu.weight is \"%s\", expected 1000\n", weight);
			ok = 0;
		}
		memset(&r, 0, sizeof(r));
		cix_client_request(&client, "DELETE", "/v1/containers/lcw", NULL, &r);
		cix_response_free(&r);
		memset(&r, 0, sizeof(r));
		if (cix_client_request(&client, "POST", "/v1/containers",
		                       "{\"name\":\"lcw0\",\"image\":\"lifecycletest\","
		                       "\"services\":[{\"name\":\"main\",\"on_exit\":\"fail-container\",\"cmd\":[\"/bin/daemon_child\",\"5\",\"0\"]}],"
		                       "\"cpu_weight\":0}",
		                       &r) != 0 ||
		    r.status != 400 || r.body == NULL || strstr(r.body, "cpu_weight") == NULL) {
			fprintf(stderr, "FAIL: cpu_weight 0 must be a 400 naming it, got %d\n", r.status);
			ok = 0;
		}
		cix_response_free(&r);
	}

	/*
	 * Issue #52: memory_swap_max round-trips into the container's own
	 * real memory.swap.max, and 0 is a REAL setting -- this container
	 * may not swap at all -- distinguishable from the field being
	 * absent, which leaves the kernel's own "max". A limit whose "off"
	 * value and whose strictest setting were the same number could not
	 * express that, which is why 0 is asserted rather than a round
	 * number nobody would confuse.
	 */
	{
		char swap_max[64];

		memset(&r, 0, sizeof(r));
		if (cix_client_request(&client, "POST", "/v1/containers",
		                       "{\"name\":\"lc4s\",\"image\":\"lifecycletest\","
		                       "\"services\":[{\"name\":\"main\",\"on_exit\":\"fail-container\",\"cmd\":[\"/bin/daemon_child\",\"5\",\"0\"]}],"
		                       "\"memory_swap_max\":0}",
		                       &r) != 0 ||
		    r.status != 201) {
			fprintf(stderr, "FAIL: POST lc4s with memory_swap_max=0, status=%d\n", r.status);
			ok = 0;
		}
		cix_response_free(&r);

		if (read_cgroup_value("lc4s", "memory.swap.max", swap_max, sizeof(swap_max)) != 0) {
			fprintf(stderr, "FAIL: could not read lc4s memory.swap.max -- this kernel may not "
			                "expose cgroup swap accounting at all\n");
			ok = 0;
		} else if (strcmp(swap_max, "0") != 0) {
			fprintf(stderr, "FAIL: lc4s memory.swap.max = \"%s\", expected \"0\"\n", swap_max);
			ok = 0;
		}

		/* And it is reported back, read from the kernel rather than
		 * echoed -- 0, not the null that means "no limit". */
		memset(&r, 0, sizeof(r));
		if (cix_client_request(&client, "GET", "/v1/containers/lc4s", NULL, &r) != 0 ||
		    r.status != 200 || json_object_get(r.json, "memory_swap_max") == NULL ||
		    json_object_get(r.json, "memory_swap_max")->type != JSON_NUMBER ||
		    (long long)json_as_number(json_object_get(r.json, "memory_swap_max")) != 0) {
			fprintf(stderr, "FAIL: #52 GET lc4s did not report memory_swap_max=0\n");
			ok = 0;
		}
		cix_response_free(&r);

		memset(&r, 0, sizeof(r));
		cix_client_request(&client, "DELETE", "/v1/containers/lc4s", NULL, &r);
		cix_response_free(&r);

		/* Absent means unlimited, and must report as null rather than
		 * as the 0 that means the opposite. */
		memset(&r, 0, sizeof(r));
		if (cix_client_request(&client, "POST", "/v1/containers",
		                       "{\"name\":\"lc4t\",\"image\":\"lifecycletest\","
		                       "\"services\":[{\"name\":\"main\",\"on_exit\":\"fail-container\",\"cmd\":[\"/bin/daemon_child\",\"5\",\"0\"]}]}",
		                       &r) != 0 ||
		    r.status != 201) {
			fprintf(stderr, "FAIL: POST lc4t, status=%d\n", r.status);
			ok = 0;
		}
		cix_response_free(&r);

		memset(&r, 0, sizeof(r));
		if (cix_client_request(&client, "GET", "/v1/containers/lc4t", NULL, &r) != 0 ||
		    r.status != 200 || json_object_get(r.json, "memory_swap_max") == NULL ||
		    json_object_get(r.json, "memory_swap_max")->type != JSON_NULL) {
			fprintf(stderr, "FAIL: #52 an unset memory_swap_max is not reported as null\n");
			ok = 0;
		}
		cix_response_free(&r);

		memset(&r, 0, sizeof(r));
		cix_client_request(&client, "DELETE", "/v1/containers/lc4t", NULL, &r);
		cix_response_free(&r);

		/* A negative is refused rather than silently meaning "unset" --
		 * that is what omitting the field is for. */
		memset(&r, 0, sizeof(r));
		if (cix_client_request(&client, "POST", "/v1/containers",
		                       "{\"name\":\"lc4u\",\"image\":\"lifecycletest\","
		                       "\"services\":[{\"name\":\"main\",\"on_exit\":\"fail-container\",\"cmd\":[\"/bin/daemon_child\",\"5\",\"0\"]}],"
		                       "\"memory_swap_max\":-1}",
		                       &r) != 0 ||
		    r.status != 400) {
			fprintf(stderr, "FAIL: #52 a negative memory_swap_max should 400, got %d\n", r.status);
			ok = 0;
		}
		cix_response_free(&r);
	}

	/* 10. capture_output: a container created with "capture_output":true
	 * has its real stdout/stderr captured into the registry entry's own
	 * "captured_output" field, readable back via GET even after the
	 * process has exited -- the feature that makes an otherwise-silent
	 * crash-loop (e.g. sshd -D -e exiting 1 on a config problem)
	 * diagnosable without a working console/exec path. A sibling
	 * container created WITHOUT the option must report
	 * "captured_output":null, not an empty string -- the two are
	 * deliberately distinguishable (opted out vs. captured-but-empty). */
	{
		int attempt;
		char captured_buf[4096];
		int captured_found = 0;

		captured_buf[0] = '\0';

		memset(&r, 0, sizeof(r));
		if (cix_client_request(&client, "POST", "/v1/containers",
		                       "{\"name\":\"lc5\",\"image\":\"lifecycletest\","
		                       "\"services\":[{\"name\":\"main\",\"on_exit\":\"fail-container\",\"cmd\":[\"/bin/output_child\"]}],"
		                       "\"capture_output\":true}",
		                       &r) != 0 ||
		    r.status != 201) {
			fprintf(stderr, "FAIL: POST lc5 with capture_output, status=%d\n", r.status);
			ok = 0;
		}
		cix_response_free(&r);

		/* output_child exits almost immediately -- poll briefly for the
		 * pipe's EOF to be drained into captured_output rather than
		 * racing it. The matched string is copied out into a local
		 * buffer BEFORE cix_response_free(&r) -- captured pointed into
		 * r.json's own tree, which that free() invalidates, so holding
		 * onto the struct json_value* itself across the free (as an
		 * earlier version of this test did) is a real use-after-free,
		 * not just untidy. */
		for (attempt = 0; attempt < 50; attempt++) {
			memset(&r, 0, sizeof(r));
			if (cix_client_request(&client, "GET", "/v1/containers/lc5", NULL, &r) == 0 &&
			    r.status == 200) {
				const struct json_value *captured = json_object_get(r.json, "captured_output");

				/*
				 * Wait for BOTH lines, not just the first.
				 *
				 * This loop used to break as soon as the stdout line
				 * appeared while the assertion below required the
				 * stderr line too, so a poll landing in the window
				 * where one had been drained and the other had not
				 * broke out immediately and then failed the check it
				 * had not waited for. Intermittent by construction,
				 * and it reports as "after 0 attempts" -- the loop
				 * having exited on its very first pass is the tell.
				 * The two writes are separate pipe reads, so that
				 * window is real and ordinary.
				 */
				if (captured != NULL && captured->type == JSON_STRING &&
				    strstr(captured->u.string, "capture-test-stdout-line") != NULL &&
				    strstr(captured->u.string, "capture-test-stderr-line") != NULL) {
					snprintf(captured_buf, sizeof(captured_buf), "%s", captured->u.string);
					captured_found = 1;
					cix_response_free(&r);
					break;
				}
			}
			cix_response_free(&r);
			usleep(100000);
		}

		if (!captured_found || strstr(captured_buf, "capture-test-stdout-line") == NULL ||
		    strstr(captured_buf, "capture-test-stderr-line") == NULL) {
			fprintf(stderr,
			        "FAIL: lc5's captured_output did not contain both expected lines "
			        "after %d attempts (got: \"%s\")\n",
			        attempt, captured_buf);
			ok = 0;
		}
		/* task #760: output_child.c's stdout line carries a real ANSI
		 * color escape (raw ESC 0x1b) -- jw_escaped_string() writes it
		 * as a \u00XX escape to stay valid JSON, so this only round-trips
		 * correctly if json_parse() (used by cix_client_request() just
		 * above, the same shared client every CLI command goes
		 * through) actually decodes \uXXXX back into a real byte
		 * rather than failing the whole parse. */
		if (captured_found && strstr(captured_buf, "\x1b[31mcolor-marker\x1b[0m") == NULL) {
			fprintf(stderr,
			        "FAIL: lc5's captured_output lost its raw ANSI escape byte "
			        "across the JSON round trip (got: \"%s\")\n",
			        captured_buf);
			ok = 0;
		}

		memset(&r, 0, sizeof(r));
		if (cix_client_request(&client, "DELETE", "/v1/containers/lc5", NULL, &r) != 0 ||
		    r.status != 204) {
			fprintf(stderr, "FAIL: DELETE lc5, status=%d\n", r.status);
			ok = 0;
		}
		cix_response_free(&r);

		/* Sibling without capture_output: captured_output must be JSON null. */
		memset(&r, 0, sizeof(r));
		if (cix_client_request(&client, "POST", "/v1/containers",
		                       "{\"name\":\"lc6\",\"image\":\"lifecycletest\","
		                       "\"services\":[{\"name\":\"main\",\"on_exit\":\"fail-container\",\"cmd\":[\"/bin/output_child\"]}]}",
		                       &r) != 0 ||
		    r.status != 201) {
			fprintf(stderr, "FAIL: POST lc6 without capture_output, status=%d\n", r.status);
			ok = 0;
		}
		cix_response_free(&r);

		memset(&r, 0, sizeof(r));
		if (cix_client_request(&client, "GET", "/v1/containers/lc6", NULL, &r) != 0 ||
		    r.status != 200) {
			fprintf(stderr, "FAIL: GET lc6, status=%d\n", r.status);
			ok = 0;
		} else {
			const struct json_value *v = json_object_get(r.json, "captured_output");

			if (v == NULL || v->type != JSON_NULL) {
				fprintf(stderr,
				        "FAIL: lc6's captured_output should be JSON null "
				        "(capture_output not requested)\n");
				ok = 0;
			}
		}
		cix_response_free(&r);

		/*
		 * lc6 never asked for capture_output (confirmed null just
		 * above) -- but transparent container-log capture (Part 1 of
		 * the logging/UI epic, ADR-0126) is unconditional, so its own
		 * real stdout/stderr must still be independently discoverable
		 * via GET /v1/system/logs?source=container, tagged with its
		 * own container name. Polled briefly: the same async
		 * container-exits-almost-immediately race the capture_output
		 * check above already has to poll for.
		 */
		{
			int seen = 0;
			int i;

			for (i = 0; i < 30 && !seen; i++) {
				memset(&r, 0, sizeof(r));
				if (cix_client_request(&client, "GET",
				                       "/v1/system/logs?source=container&container=lc6", NULL,
				                       &r) == 0 &&
				    r.status == 200 && r.json != NULL && r.json->type == JSON_ARRAY) {
					size_t j;

					for (j = 0; j < r.json->u.array.count; j++) {
						const struct json_value *e = r.json->u.array.items[j];
						const struct json_value *msg = json_object_get(e, "msg");
						const struct json_value *cont = json_object_get(e, "container");

						if (msg != NULL && msg->type == JSON_STRING &&
						    strstr(msg->u.string, "capture-test-stdout-line") != NULL &&
						    cont != NULL && cont->type == JSON_STRING &&
						    strcmp(cont->u.string, "lc6") == 0) {
							seen = 1;
							break;
						}
					}
				}
				cix_response_free(&r);
				if (!seen)
					usleep(100000);
			}
			if (!seen) {
				fprintf(stderr,
				        "FAIL: lc6's real stdout never showed up in "
				        "GET /v1/system/logs?source=container&container=lc6 "
				        "(transparent capture should be unconditional)\n");
				ok = 0;
			}
		}

		/* A container-name filter for an unrelated name must exclude it. */
		memset(&r, 0, sizeof(r));
		if (cix_client_request(&client, "GET",
		                       "/v1/system/logs?source=container&container=no-such-container", NULL,
		                       &r) != 0 ||
		    r.status != 200 || r.json == NULL || r.json->type != JSON_ARRAY ||
		    r.json->u.array.count != 0) {
			fprintf(stderr,
			        "FAIL: container filter for an unrelated name should return zero entries\n");
			ok = 0;
		}
		cix_response_free(&r);

		/* A malformed regex is a 400, not a silent empty match. */
		memset(&r, 0, sizeof(r));
		if (cix_client_request(&client, "GET", "/v1/system/logs?regex=%5B", NULL, &r) != 0 ||
		    r.status != 400) {
			fprintf(stderr, "FAIL: malformed regex filter expected 400, got %d\n", r.status);
			ok = 0;
		}
		cix_response_free(&r);

		memset(&r, 0, sizeof(r));
		if (cix_client_request(&client, "DELETE", "/v1/containers/lc6", NULL, &r) != 0 ||
		    r.status != 204) {
			fprintf(stderr, "FAIL: DELETE lc6, status=%d\n", r.status);
			ok = 0;
		}
		cix_response_free(&r);
	}

	if (test_assert_no_drift(&client, NULL) != 0)
		ok = 0;
	stop_daemon(daemon_pid);
	test_data_dir_cleanup(g_data_dir);

	if (ok)
		printf("test_container_lifecycle: PASS\n");
	return ok ? 0 : 1;
}
