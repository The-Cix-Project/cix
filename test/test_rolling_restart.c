/*
 * Proves Part 5 of the pkg/ redesign (task #770, ADR-0124): a
 * follow_rolling container tracks its own image's current_version --
 * when a rolling image auto-rebuilds (ADR-0107's own trigger,
 * unmodified), apply_rolling_container_restarts() (daemon/src/main.c)
 * patches the container's persisted image_version pin and, if it's
 * still live, kills and replays it onto the new rootfs via a jittered
 * one-shot timer (CONN_ROLLING_RESTART_TIMER). Proven two-sided: a
 * follow_rolling container gets a genuinely new process (pid changes,
 * not just relabeled) pinned to the new version; an otherwise-identical
 * container on the same image WITHOUT follow_rolling is left
 * completely untouched -- the opt-in gate the user asked for. Also
 * proves the per-container follow_rolling_jitter_seconds override
 * (Part 5 follow-up): round-trips through create/GET, and actually
 * takes precedence over a much larger daemon-wide default when a
 * second rebuild fires.
 *
 * Kept hermetic and gcc-free: the "package" installed is a real,
 * already-compiled test binary (build/daemon_child, dynamically linked
 * against system glibc like everything else this project produces) tar-
 * wrapped as the recipe's declared source, with a no-op build phase and
 * an install that just copies it -- the old image baseline
 * already stages the runtime lib closure (ld-linux/libc/...) onto
 * every image, so this binary runs inside the container with no
 * compiler ever invoked.
 */
#include "httpclient.h"
#include "rollorder.h"
#include "json.h"
#include "test_image_fixture.h"
#include "test_drift.h"
#include "test_floor.h"

#include <limits.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

extern char **environ;

#define TEST_PORT 7657
#define PORT_ARG "--port=7657"

/*
 * Poll budget for an async operation that involves a real package build
 * or a container restart under this test's own load. 300 * 200ms = 60s.
 * Was 12s at the install wait and 20s at the rebuild waits (issue #123),
 * which a real filesystem journal stall -- the daemon's own stall
 * watchdog logs 5-13s of jbd2_log_wait_commit here on a busy box --
 * could exceed, failing the wait and cascading into every assertion
 * after it. The assertion is that the operation COMPLETES, never that it
 * completes fast; 60s is generous headroom over the worst stall observed
 * while still bounded well under the harness timeout.
 */
#define ROLL_POLL_ATTEMPTS 300

static char g_data_dir[PATH_MAX];
static int g_failures;

#define CHECK(cond, msg) \
	do { \
		if (!(cond)) { \
			fprintf(stderr, "FAIL: %s\n", msg); \
			g_failures++; \
		} \
	} while (0)

static int run_cmd(const char *fmt, ...)
{
	char cmd[2048];
	va_list ap;
	int rc;

	va_start(ap, fmt);
	vsnprintf(cmd, sizeof(cmd), fmt, ap);
	va_end(ap);
	rc = system(cmd);
	return (rc == 0) ? 0 : -1;
}

static int compute_file_sha256(const char *path, char *out_sha256, size_t sha256_size)
{
	char shacmd[700];
	FILE *sp;
	char buf[128] = { 0 };

	snprintf(shacmd, sizeof(shacmd), "sha256sum '%s'", path);
	sp = popen(shacmd, "r");
	if (sp == NULL)
		return -1;
	if (fgets(buf, sizeof(buf), sp) == NULL) {
		pclose(sp);
		return -1;
	}
	pclose(sp);
	if (strlen(buf) < 64 || 64 >= sha256_size)
		return -1;
	memcpy(out_sha256, buf, 64);
	out_sha256[64] = '\0';
	return 0;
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

static const char *json_str_field(const struct json_value *obj, const char *key)
{
	return json_as_string(json_object_get(obj, key));
}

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

/* Stages <scratch_dir>/rollsvc-<version>/rollsvc (a copy of the
 * already-compiled binary_path), tars it with the usual
 * <name>-<version>/ wrapper, returns its sha256. */
static int stage_binary_fixture(const char *scratch_dir, const char *version,
                                 const char *binary_path, char *out_tarball_path,
                                 size_t tarball_path_size, char *out_sha256, size_t sha256_size)
{
	char src_dir[512];
	char dst_bin[600];

	snprintf(src_dir, sizeof(src_dir), "%s/rollsvc-%s", scratch_dir, version);
	if (run_cmd("mkdir -p '%s'", src_dir) != 0)
		return -1;

	snprintf(dst_bin, sizeof(dst_bin), "%s/rollsvc", src_dir);
	if (run_cmd("cp '%s' '%s' && chmod +x '%s'", binary_path, dst_bin, dst_bin) != 0)
		return -1;

	snprintf(out_tarball_path, tarball_path_size, "%s/rollsvc-%s.tarball", scratch_dir, version);
	if (run_cmd("tar -cf '%s' -C '%s' 'rollsvc-%s'", out_tarball_path, scratch_dir, version) != 0)
		return -1;

	return compute_file_sha256(out_tarball_path, out_sha256, sha256_size);
}
/*
 * The rollsvc recipe, rendered once for all three call sites -- the
 * one written straight to disk below, and the 2.0 and 3.0 revisions
 * published over POST /v1/pkg/recipes later in this file. They were
 * three copies of the same text, and converting them to CPDL was a
 * chance to stop that rather than make it three CPDL copies (cix#516).
 *
 * rollsvc is already a real ELF binary in the tarball, so there is
 * nothing to compile: the build phase is a no-op and the install copies
 * it. chmod is explicit because this test runs the result -- a
 * container whose service binary is not executable fails at execve with
 * a message about the container, not about the mode.
 */
static const char *rollsvc_recipe_text(const char *version, const char *tarball_path,
                                        const char *sha256)
{
	static char buf[1600];

	snprintf(buf, sizeof(buf),
	         "package \"rollsvc\" {\n"
	         "    version \"%s\"\n"
	         "    release 1\n"
	         "    format \"cixpkg\"\n"
	         "\n"
	         "    sources {\n"
	         "        main \"rollsvc\" {\n"
	         "            url \"%s\"\n"
	         "            sha256 \"%s\"\n"
	         "        }\n"
	         "    }\n"
	         "\n"
	         "    requires {\n"
	         "        build {\n"
	         "            tool \"bash\"\n"
	         "            tool \"coreutils\"\n"
	         /* binutils for strip, not for compiling: rollsvc IS a real
	          * ELF binary, and ADR-0251's finalize policy strips every
	          * ELF a package produces and refuses the build when strip
	          * is absent -- "this package produced ELF output but the
	          * build image has no strip" (192.168.15.95, 2026-09-26). */
	         "            tool \"binutils\"\n"
	         "        }\n"
	         "    }\n"
	         "\n"
	         "    build {\n"
	         "        run \"true\" {\n"
	         "        }\n"
	         "    }\n"
	         "\n"
	         "    install {\n"
	         "        mkdir \"${dest}/usr/bin\" chmod 0755\n"
	         "        copy \"${src}/rollsvc/rollsvc-%s/rollsvc\" to \"${dest}/usr/bin/rollsvc\"\n"
	         "        chmod 0755 \"${dest}/usr/bin/rollsvc\"\n"
	         "    }\n"
	         "}\n",
	         version, test_http_src(tarball_path), sha256, version);
	return buf;
}
/*
 * Publishes a rollsvc revision through the API rather than writing it
 * into the store.
 *
 * That is not a stylistic preference. A CPDL recipe's identity comes
 * from `cbs explain --json`, derived once at publish (ADR-0305) or by
 * the daemon's startup sweep; a file dropped into the store while the
 * daemon is already running gets neither, and every install of it is
 * refused with 400. A shell recipe needed no such derivation, which is
 * why writing the file worked before and is the one thing a conversion
 * cannot carry over. Measured on 192.168.15.95, 2026-09-25
 * (probe-cix-testreport@60): test_pkg_concurrent_stress writes its
 * fixtures BEFORE start_daemon and passed; this test and test_images
 * wrote theirs after and failed identically at POST install (cix#516).
 */
static int publish_rollsvc_recipe(const struct cix_client *c, const char *version,
                                   const char *tarball_path, const char *sha256)
{
	struct json_writer w;
	struct cix_response r;
	int ok;

	jw_init(&w);
	jw_obj_open(&w);
	jw_key(&w, "name");
	jw_str(&w, "rollsvc");
	jw_key(&w, "content");
	jw_str(&w, rollsvc_recipe_text(version, tarball_path, sha256));
	jw_obj_close(&w);
	w.buf[w.len] = '\0';

	memset(&r, 0, sizeof(r));
	ok = (cix_client_request(c, "POST", "/v1/pkg/recipes", w.buf, &r) == 0 && r.status == 204);
	if (!ok)
		fprintf(stderr, "      POST /v1/pkg/recipes rollsvc %s: status=%d %.200s\n", version,
		        r.status, r.body != NULL ? r.body : "");
	cix_response_free(&r);
	jw_free(&w);
	return ok ? 0 : -1;
}


/*
 * ADR-0323 answer 4: how many bad-version marks there are, and the
 * from/to of the one for package@version (empty when it has none).
 */
static int fetch_bad_mark(const struct cix_client *c, const char *package, const char *version,
                          char *from, size_t from_size, char *to, size_t to_size)
{
	struct cix_response r;
	const struct json_value *arr;
	int n = -1;
	size_t i;

	from[0] = '\0';
	to[0] = '\0';
	memset(&r, 0, sizeof(r));
	if (cix_client_request(c, "GET", "/v1/pkg/bad-versions", NULL, &r) == 0 && r.status == 200 &&
	    (arr = json_object_get(r.json, "bad_versions")) != NULL && arr->type == JSON_ARRAY) {
		n = (int)arr->u.array.count;
		for (i = 0; i < arr->u.array.count; i++) {
			const struct json_value *e = arr->u.array.items[i];
			const char *p = json_str_field(e, "package"), *v = json_str_field(e, "version");

			if (p != NULL && v != NULL && strcmp(p, package) == 0 && strcmp(v, version) == 0) {
				const char *fr = json_str_field(e, "from"), *t = json_str_field(e, "to");

				snprintf(from, from_size, "%s", fr != NULL ? fr : "");
				snprintf(to, to_size, "%s", t != NULL ? t : "");
			}
		}
	}
	cix_response_free(&r);
	return n;
}

static int poll_pkg_installed_version(const struct cix_client *c, const char *pkg_at_image,
                                       const char *want_version, int max_attempts)
{
	int i;
	char path[256];
	char last_state[32] = "(never answered)";
	char last_version[64] = "";
	char last_error[240] = "";

	snprintf(path, sizeof(path), "/v1/pkg/%s", pkg_at_image);
	for (i = 0; i < max_attempts; i++) {
		struct cix_response r;
		int matched = 0;

		memset(&r, 0, sizeof(r));
		if (cix_client_request(c, "GET", path, NULL, &r) == 0 && r.status == 200) {
			const char *st = json_str_field(r.json, "state");
			const char *ver = json_str_field(r.json, "version");
			const char *err = json_str_field(r.json, "error");

			if (st != NULL)
				snprintf(last_state, sizeof(last_state), "%s", st);
			if (ver != NULL)
				snprintf(last_version, sizeof(last_version), "%s", ver);
			if (err != NULL)
				snprintf(last_error, sizeof(last_error), "%s", err);
			matched = st != NULL && strcmp(st, "installed") == 0 && ver != NULL &&
			          strcmp(ver, want_version) == 0;
		}
		cix_response_free(&r);
		if (matched)
			return 0;
		usleep(200000);
	}
	/*
	 * Say what it WAS, not only that it never became what was wanted.
	 * A bare -1 here reported a build failure as a timeout and sent a
	 * conversion back twice for want of one line (cix#516): the package
	 * had reached "failed" in the first second and this loop then spent
	 * its whole budget re-reading that. The build log is where the
	 * cause is written -- the error field carries an exit status and no
	 * more.
	 */
	fprintf(stderr, "      %s never reached installed/%s -- last state '%s', version '%s'%s%s\n",
	        pkg_at_image, want_version, last_state, last_version,
	        last_error[0] != '\0' ? ", error: " : "", last_error);
	{
		char bare[64];
		char *at;

		snprintf(bare, sizeof(bare), "%s", pkg_at_image);
		at = strchr(bare, '@');
		if (at != NULL)
			*at = '\0';
		test_print_build_log(c, bare, 40);
	}
	return -1;
}

/* Fetches pid and image_version for name; returns 0 on success. */
static int fetch_container_pid_version(const struct cix_client *c, const char *name, long *out_pid,
                                        char *out_version, size_t version_size)
{
	struct cix_response r;
	char path[300];
	int rc = -1;

	snprintf(path, sizeof(path), "/v1/containers/%s", name);
	memset(&r, 0, sizeof(r));
	if (cix_client_request(c, "GET", path, NULL, &r) == 0 && r.status == 200) {
		const char *ver = json_str_field(r.json, "image_version");

		*out_pid = (long)json_as_number(json_object_get(r.json, "pid"));
		if (ver != NULL)
			snprintf(out_version, version_size, "%s", ver);
		else
			out_version[0] = '\0';
		rc = 0;
	}
	cix_response_free(&r);
	return rc;
}

/* ADR-0401: a container read's roll_held, "" when absent. */
static void fetch_roll_held(const struct cix_client *c, const char *name, char *out, size_t size)
{
	struct cix_response r;
	char path[300];
	const char *held;

	out[0] = '\0';
	snprintf(path, sizeof(path), "/v1/containers/%s", name);
	memset(&r, 0, sizeof(r));
	if (cix_client_request(c, "GET", path, NULL, &r) == 0 && r.status == 200) {
		held = json_str_field(r.json, "roll_held");
		if (held != NULL)
			snprintf(out, size, "%s", held);
	}
	cix_response_free(&r);
}

/* ADR-0433: one member of the pair rpair, which declares no order. */
static int create_pair_member(const struct cix_client *c, const char *name)
{
	struct cix_response r;
	char body[600];
	int ok;

	snprintf(body, sizeof(body),
	         "{\"name\":\"%s\",\"image\":\"rollctrimg\","
	         "\"services\":[{\"name\":\"main\",\"on_exit\":\"fail-container\","
	         "\"cmd\":[\"/usr/bin/rollsvc\",\"300\",\"0\"]}],"
	         "\"restart\":\"always\",\"follow_rolling\":true,\"follow_rolling_jitter_seconds\":0,"
	         "\"roll_group\":\"rpair\"}",
	         name);
	memset(&r, 0, sizeof(r));
	ok = cix_client_request(c, "POST", "/v1/containers", body, &r) == 0 && r.status == 201 &&
	     r.json != NULL && json_object_get(r.json, "roll_order") != NULL &&
	     json_object_get(r.json, "roll_order")->type == JSON_NULL;
	cix_response_free(&r);
	return ok ? 0 : -1;
}

/* 1 when the daemon's own log holds a line matching regex (url-encoded). */
static int daemon_logged(const struct cix_client *c, const char *regex)
{
	struct cix_response r;
	char path[400];
	int seen;

	snprintf(path, sizeof(path), "/v1/system/logs?source=cixd&regex=%s&tail=20", regex);
	memset(&r, 0, sizeof(r));
	seen = cix_client_request(c, "GET", path, NULL, &r) == 0 && r.status == 200 &&
	       r.body != NULL && strstr(r.body, "rollctr-down") != NULL;
	cix_response_free(&r);
	return seen;
}

/* Waits until name runs a process on version; 0 when it does. */
static int wait_running_on(const struct cix_client *c, const char *name, const char *version,
                           int attempts, long *out_pid)
{
	char ver[128];
	int i;

	for (i = 0; i < attempts; i++) {
		if (fetch_container_pid_version(c, name, out_pid, ver, sizeof(ver)) == 0 &&
		    *out_pid > 0 && strcmp(ver, version) == 0)
			return 0;
		usleep(200000);
	}
	return -1;
}

/*
 * Kills rollctr-down once it has been up past the 30 s that count as
 * stable, waits until it reads down, and clears rollsvc@6.0-1's mark, so
 * the rolling pass that clear runs finds the follower in its 30 s crash
 * backoff.
 */
static int crash_then_clear_mark(const struct cix_client *c, long pid)
{
	struct cix_response r;
	char ver[128];
	long now_pid = pid;
	int i, ok;

	sleep(32);
	if (pid <= 1 || kill((pid_t)pid, SIGKILL) != 0)
		return -1;
	for (i = 0; i < 50 && now_pid > 0; i++) {
		usleep(100000);
		if (fetch_container_pid_version(c, "rollctr-down", &now_pid, ver, sizeof(ver)) != 0)
			return -1;
	}
	if (now_pid > 0)
		return -1;
	memset(&r, 0, sizeof(r));
	ok = cix_client_request(c, "DELETE", "/v1/pkg/bad-versions/rollsvc/6.0-1", NULL, &r) == 0 &&
	     r.status == 204;
	cix_response_free(&r);
	return ok ? 0 : -1;
}

/*
 * #798: a follower that is down, waiting out a crash backoff, when the
 * rolling pass runs. Its roll is a roll like any other: recorded, never
 * brought up on a version marked bad meanwhile, and gone back from when
 * it fails. rollsvc 6.0 is /usr/bin/false.
 */
static void check_rolls_of_a_down_follower(const struct cix_client *c, const char *scratch_dir,
                                           const char *image_dir, const char *good)
{
	char tarball[512], sha[128], bad[128], from[128], to[128], body[700];
	struct cix_response r;
	long pid = 0;
	int i, marked;

	CHECK(stage_binary_fixture(scratch_dir, "6.0", "/usr/bin/false", tarball, sizeof(tarball), sha,
	                            sizeof(sha)) == 0 &&
	          publish_rollsvc_recipe(c, "6.0", tarball, sha) == 0,
	      "#798: publish rollsvc 6.0 (/usr/bin/false)");
	marked = 0;
	for (i = 0; i < 4 * ROLL_POLL_ATTEMPTS && !marked; i++) {
		marked = fetch_bad_mark(c, "rollsvc", "6.0-1", from, sizeof(from), to, sizeof(to)) > 0 &&
		         from[0] != '\0';
		if (!marked)
			usleep(200000);
	}
	CHECK(marked && wait_running_on(c, "rollctr-jitter", good, 2 * ROLL_POLL_ATTEMPTS, &pid) == 0,
	      "#798: 6.0 is marked bad and rollctr-jitter is back on the good version");
	CHECK(test_image_fixture_read_current_version(image_dir, bad, sizeof(bad)) == 0 &&
	          strcmp(bad, good) != 0,
	      "#798: the image's current version is the one holding 6.0");

	/* rollctr-p2 may still be held on a 6.0 roll; the pair is not needed. */
	memset(&r, 0, sizeof(r));
	cix_client_request(c, "DELETE", "/v1/containers/rollctr-p2", NULL, &r);
	cix_response_free(&r);
	memset(&r, 0, sizeof(r));
	cix_client_request(c, "DELETE", "/v1/containers/rollctr-p1", NULL, &r);
	cix_response_free(&r);

	/* Pinned at the good version: a create that names none takes the
	 * image's current one. */
	snprintf(body, sizeof(body),
	         "{\"name\":\"rollctr-down\",\"image\":\"rollctrimg\",\"image_version\":\"%s\","
	         "\"services\":[{\"name\":\"main\",\"on_exit\":\"fail-container\","
	         "\"cmd\":[\"/usr/bin/rollsvc\",\"3000\",\"0\"]}],"
	         "\"restart\":\"always\",\"restart_delay_seconds\":30,"
	         "\"follow_rolling\":true,\"follow_rolling_jitter_seconds\":0}",
	         good);
	memset(&r, 0, sizeof(r));
	CHECK(cix_client_request(c, "POST", "/v1/containers", body, &r) == 0 && r.status == 201,
	      "#798: POST rollctr-down, pinned at the good version");
	cix_response_free(&r);
	CHECK(wait_running_on(c, "rollctr-down", good, ROLL_POLL_ATTEMPTS, &pid) == 0,
	      "#798: rollctr-down runs the good version");

	/*
	 * Marked while it is down: rollctr-jitter, up, takes 6.0 at once and
	 * has it marked within its 10 s window, before rollctr-down's 30 s
	 * backoff ends. rollctr-down must come back on the good version.
	 */
	CHECK(crash_then_clear_mark(c, pid) == 0,
	      "#798: rollctr-down is down when the mark is cleared");
	sleep(40);
	CHECK(fetch_bad_mark(c, "rollsvc", "6.0-1", from, sizeof(from), to, sizeof(to)) > 0 &&
	          from[0] != '\0',
	      "#798: rollctr-jitter had 6.0 marked bad again");
	CHECK(daemon_logged(c, "rollctr-down%3A%20roll%20to%20.*withdrawn"),
	      "#798: a crash restart asks the bad marks first: rollctr-down's roll was withdrawn");
	CHECK(!daemon_logged(c, "rollctr-down%3A%20rolled%20to"),
	      "#798: so rollctr-down never ran the marked version");
	CHECK(wait_running_on(c, "rollctr-down", good, ROLL_POLL_ATTEMPTS, &pid) == 0,
	      "#798: rollctr-down came back on the good version");

	/*
	 * Not marked meanwhile: rollctr-down is the only follower, so its own
	 * roll is the one that finds 6.0 broken, and must go back from it.
	 */
	memset(&r, 0, sizeof(r));
	CHECK(cix_client_request(c, "DELETE", "/v1/containers/rollctr-jitter", NULL, &r) == 0 &&
	          r.status == 204,
	      "#798: DELETE rollctr-jitter");
	cix_response_free(&r);
	CHECK(crash_then_clear_mark(c, pid) == 0,
	      "#798: rollctr-down is down again when the mark is cleared again");
	marked = 0;
	for (i = 0; i < 2 * ROLL_POLL_ATTEMPTS && !marked; i++) {
		marked = fetch_bad_mark(c, "rollsvc", "6.0-1", from, sizeof(from), to, sizeof(to)) > 0 &&
		         from[0] != '\0';
		if (!marked)
			usleep(200000);
	}
	CHECK(marked && strcmp(from, good) == 0 && strcmp(to, bad) == 0,
	      "#798: a roll made while the follower was down is watched: 6.0 failed and was marked");
	CHECK(daemon_logged(c, "rollctr-down%3A%20rolled%20to"),
	      "#798: and the log says it rolled");
	CHECK(wait_running_on(c, "rollctr-down", good, 2 * ROLL_POLL_ATTEMPTS, &pid) == 0,
	      "#798: rollctr-down went back to the good version");
}

int main(void)
{
	pid_t daemon_pid;
	struct cix_client client;
	struct cix_response r;
	char scratch_dir[] = "/tmp/cix_test_rollrestart_XXXXXX";
	char image_dir[PATH_MAX];
	char tarball_v1[512], sha_v1[128];
	char tarball_v2[512], sha_v2[128];
	char old_version[128], new_version[128];
	long follow_pid_before, follow_pid_after;
	long plain_pid_before, plain_pid_after;
	char follow_ver_before[128], follow_ver_after[128];
	char plain_ver_before[128], plain_ver_after[128];
	int i;

	/* ADR-0433: a group's order, declared or not. */
	CHECK(rollorder_before(-1, "vpn-1", -1, "vpn-2") && !rollorder_before(-1, "vpn-2", -1, "vpn-1"),
	      "with no roll_order, the first by name rolls first");
	CHECK(rollorder_before(1, "b", 2, "a") && !rollorder_before(2, "a", 1, "b"),
	      "a lower roll_order rolls first, whatever the names");
	CHECK(rollorder_before(999, "b", -1, "a") && !rollorder_before(-1, "a", 999, "b"),
	      "a member that declares one rolls before one that does not");
	CHECK(rollorder_before(5, "a", 5, "b") && !rollorder_before(5, "b", 5, "a"),
	      "equal values go by name");

	if (test_data_dir_create(g_data_dir, sizeof(g_data_dir)) != 0)
		return 1;
	/*
	 * ADR-0209: the build floor. Real, recipe-built package artifacts
	 * seeded into this daemon's own cache, so installing them is a
	 * cache hit that needs no build environment -- the same way a fresh
	 * host gets its first packages. There is no shared sandbox to
	 * inherit one from any more, and nothing here is fabricated.
	 */
	if (test_image_fixture_seed_floor_packages(g_data_dir, "build-inputs/floor-artifacts") != 0) {
		fprintf(stderr, "could not seed the build floor -- fetch the real package artifacts "
		                "into build-inputs/floor-artifacts first (ADR-0209)\n");
		return 1;
	}
	if (mkdtemp(scratch_dir) == NULL) {
		fprintf(stderr, "FAIL: mkdtemp\n");
		test_data_dir_cleanup(g_data_dir);
		return 1;
	}
	snprintf(image_dir, sizeof(image_dir), "%s/rebuildable/images/rollctrimg", g_data_dir);

	daemon_pid = start_daemon();
	if (daemon_pid < 0) {
		test_data_dir_cleanup(g_data_dir);
		return 1;
	}
	cix_client_init(&client, "127.0.0.1", TEST_PORT);
	if (wait_for_daemon(&client, 50) != 0) {
		fprintf(stderr, "FAIL: daemon never became healthy\n");
		kill(daemon_pid, SIGKILL);
		waitpid(daemon_pid, NULL, 0);
		test_data_dir_cleanup(g_data_dir);
		return 1;
	}

	/* Regular (non-hostbuild) `pkg install` builds every package inside
	 * a shared toolchain sandbox (g_pkgbuild_rootfs, ADR-0056), never
	 * the target image's own rootfs -- an empty POST here bootstraps it
	 * from this sandbox's own real host environment (same call
	 * test_pkg.c's own scenario 1 makes), needed before any install
	 * below can create its build container. */
	CHECK(test_floor_install_all(&client) == 0, "install the build floor");

	/* --- rolling-config GET/PUT round trip, and range validation --- */
	memset(&r, 0, sizeof(r));
	CHECK(cix_client_request(&client, "GET", "/v1/system/rolling-config", NULL, &r) == 0 &&
	          r.status == 200,
	      "GET /v1/system/rolling-config (default)");
	if (r.json != NULL) {
		CHECK((long)json_as_number(json_object_get(r.json, "jitter_window_seconds")) == 60,
		      "default jitter_window_seconds is 60");
	}
	cix_response_free(&r);

	memset(&r, 0, sizeof(r));
	CHECK(cix_client_request(&client, "PUT", "/v1/system/rolling-config",
	                         "{\"jitter_window_seconds\":99999}", &r) == 0 &&
	          r.status == 400,
	      "PUT rolling-config out of range (99999) is 400");
	cix_response_free(&r);

	/* Deterministic restart timing for the rest of this test: no jitter. */
	memset(&r, 0, sizeof(r));
	CHECK(cix_client_request(&client, "PUT", "/v1/system/rolling-config",
	                         "{\"jitter_window_seconds\":0}", &r) == 0 &&
	          r.status == 200,
	      "PUT rolling-config jitter_window_seconds=0");
	if (r.json != NULL) {
		CHECK((long)json_as_number(json_object_get(r.json, "jitter_window_seconds")) == 0,
		      "rolling-config round-trips to 0");
	}
	cix_response_free(&r);

	/* --- stage rollsvc 1.0 (a real prebuilt binary, no compiler) --- */
	CHECK(stage_binary_fixture(scratch_dir, "1.0", "build/daemon_child", tarball_v1,
	                            sizeof(tarball_v1), sha_v1, sizeof(sha_v1)) == 0,
	      "stage rollsvc 1.0 fixture");
	CHECK(publish_rollsvc_recipe(&client, "1.0", tarball_v1, sha_v1) == 0,
	      "publish rollsvc 1.0 recipe");

	memset(&r, 0, sizeof(r));
	CHECK(cix_client_request(&client, "POST", "/v1/images", "{\"name\":\"rollctrimg\"}", &r) == 0 &&
	          r.status == 201,
	      "POST rollctrimg image");
	cix_response_free(&r);

	memset(&r, 0, sizeof(r));
	/* Containers run from this image below, so it needs a C library to
	 * execve anything (#186) -- a package now, not four files the
	 * baseline used to copy off the build host. */
	CHECK(cix_client_request(&client, "POST", "/v1/pkg/install",
	                         "{\"name\":\"glibc\",\"image\":\"rollctrimg\"}", &r) == 0 &&
	              r.status == 202,
	      "POST install glibc@rollctrimg");
	cix_response_free(&r);
	CHECK(poll_pkg_installed_version(&client, "glibc@rollctrimg", TEST_FLOOR_GLIBC_VERSION, ROLL_POLL_ATTEMPTS) == 0,
	      "glibc@rollctrimg reaches installed");

	memset(&r, 0, sizeof(r));
	CHECK(cix_client_request(&client, "POST", "/v1/pkg/install",
	                         "{\"name\":\"rollsvc\",\"image\":\"rollctrimg\"}", &r) == 0 &&
	          r.status == 202,
	      "POST install rollsvc@rollctrimg");
	cix_response_free(&r);
	CHECK(poll_pkg_installed_version(&client, "rollsvc@rollctrimg", "1.0-1", ROLL_POLL_ATTEMPTS) == 0,
	      "rollsvc@rollctrimg (1.0) reaches installed");

	memset(&r, 0, sizeof(r));
	CHECK(cix_client_request(&client, "POST", "/v1/images/rollctrimg/manifest",
	                         "{\"package\":\"rollsvc\",\"mode\":\"rolling\",\"version\":\"1.0\"}",
	                         &r) == 0 &&
	          r.status == 204,
	      "POST rollctrimg manifest (rollsvc rolling@1.0)");
	cix_response_free(&r);

	CHECK(test_image_fixture_read_current_version(image_dir, old_version, sizeof(old_version)) == 0,
	      "read rollctrimg's pre-rebuild current_version");

	/* ADR-0385: a roll_group that is not a plain name is refused at create. */
	memset(&r, 0, sizeof(r));
	CHECK(cix_client_request(&client, "POST", "/v1/containers",
	                         "{\"name\":\"rollctr-badgroup\",\"image\":\"rollctrimg\","
	                         "\"services\":[{\"name\":\"main\",\"cmd\":[\"/usr/bin/rollsvc\",\"300\",\"0\"]}],"
	                         "\"restart\":\"always\",\"roll_group\":\"two words\"}",
	                         &r) == 0 &&
	          r.status == 400 && r.body != NULL && strstr(r.body, "roll_group") != NULL,
	      "a roll_group with a space is refused (400)");
	cix_response_free(&r);

	/* --- two containers on the same rolling image: one opts in, one doesn't --- */
	memset(&r, 0, sizeof(r));
	CHECK(cix_client_request(&client, "POST", "/v1/containers",
	                         "{\"name\":\"rollctr-follow\",\"image\":\"rollctrimg\","
	                         "\"services\":[{\"name\":\"main\",\"on_exit\":\"fail-container\",\"cmd\":[\"/usr/bin/rollsvc\",\"300\",\"0\"]}],"
	                         "\"restart\":\"always\",\"follow_rolling\":true}",
	                         &r) == 0 &&
	          r.status == 201,
	      "POST rollctr-follow (follow_rolling=true)");
	if (r.json != NULL) {
		const struct json_value *fr = json_object_get(r.json, "follow_rolling");

		CHECK(fr != NULL && fr->type == JSON_BOOL && fr->u.boolean,
		      "create response reports follow_rolling=true");
	}
	cix_response_free(&r);

	memset(&r, 0, sizeof(r));
	CHECK(cix_client_request(&client, "POST", "/v1/containers",
	                         "{\"name\":\"rollctr-plain\",\"image\":\"rollctrimg\","
	                         "\"services\":[{\"name\":\"main\",\"on_exit\":\"fail-container\",\"cmd\":[\"/usr/bin/rollsvc\",\"300\",\"0\"]}],"
	                         "\"restart\":\"always\"}",
	                         &r) == 0 &&
	          r.status == 201,
	      "POST rollctr-plain (no follow_rolling)");
	if (r.json != NULL) {
		const struct json_value *fr = json_object_get(r.json, "follow_rolling");

		CHECK(fr != NULL && fr->type == JSON_BOOL && !fr->u.boolean,
		      "create response reports follow_rolling=false by default");
	}
	cix_response_free(&r);

	CHECK(fetch_container_pid_version(&client, "rollctr-follow", &follow_pid_before,
	                                   follow_ver_before, sizeof(follow_ver_before)) == 0 &&
	          follow_pid_before > 0,
	      "rollctr-follow is running before the rebuild");
	CHECK(fetch_container_pid_version(&client, "rollctr-plain", &plain_pid_before,
	                                   plain_ver_before, sizeof(plain_ver_before)) == 0 &&
	          plain_pid_before > 0,
	      "rollctr-plain is running before the rebuild");
	CHECK(strcmp(follow_ver_before, old_version) == 0, "rollctr-follow pinned to pre-rebuild version");
	CHECK(strcmp(plain_ver_before, old_version) == 0, "rollctr-plain pinned to pre-rebuild version");

	/* --- publish rollsvc 2.0: the ONLY action taken. No install/upgrade
	 * request, no restart request -- the daemon's own rolling-rebuild
	 * trigger (ADR-0107, unmodified) and this test's new reconciliation
	 * hook (ADR-0124) must do everything from here. --- */
	CHECK(stage_binary_fixture(scratch_dir, "2.0", "build/daemon_child", tarball_v2,
	                            sizeof(tarball_v2), sha_v2, sizeof(sha_v2)) == 0,
	      "stage rollsvc 2.0 fixture");
	{
		struct json_writer w;
		char body[2048];

		/* Published through POST /v1/pkg/recipes, like 1.0 above, so
		 * that pkg_recipe_add()'s own trigger
		 * (queue_rolling_rebuilds_for()) fires for it -- that trigger
		 * is what this block tests, and a recipe written to disk
		 * never reaches it.
		 *
		 * 1.0 went the same way since cix#516: a CPDL recipe dropped
		 * into the store while the daemon is running has no derived
		 * identity and every install of it is refused 400. So the API
		 * is no longer one of two options here, it is the only one.
		 */
		{
			const char *content = rollsvc_recipe_text("2.0", tarball_v2, sha_v2);

			jw_init(&w);
			jw_obj_open(&w);
			jw_key(&w, "name");
			jw_str(&w, "rollsvc");
			jw_key(&w, "content");
			jw_str(&w, content);
			jw_obj_close(&w);
			w.buf[w.len] = '\0';
			snprintf(body, sizeof(body), "%s", w.buf);
		}

		memset(&r, 0, sizeof(r));
		CHECK(cix_client_request(&client, "POST", "/v1/pkg/recipes", body, &r) == 0 &&
		          r.status == 204,
		      "publish rollsvc 2.0 recipe (triggers rolling auto-rebuild)");
		jw_free(&w);
		cix_response_free(&r);
	}

	/* Wait for the auto-rebuild to move rollctrimg's own current_version. */
	new_version[0] = '\0';
	for (i = 0; i < ROLL_POLL_ATTEMPTS; i++) {
		if (test_image_fixture_read_current_version(image_dir, new_version, sizeof(new_version)) ==
		        0 &&
		    strcmp(new_version, old_version) != 0)
			break;
		usleep(200000);
	}
	CHECK(strcmp(new_version, old_version) != 0, "rollctrimg's current_version advanced");

	/* Wait for rollctr-follow to actually restart onto it: real proof is
	 * a DIFFERENT pid (killed and replayed, not just relabeled) AND the
	 * new image_version. */
	follow_pid_after = follow_pid_before;
	follow_ver_after[0] = '\0';
	for (i = 0; i < ROLL_POLL_ATTEMPTS; i++) {
		if (fetch_container_pid_version(&client, "rollctr-follow", &follow_pid_after,
		                                 follow_ver_after, sizeof(follow_ver_after)) == 0 &&
		    follow_pid_after != follow_pid_before && strcmp(follow_ver_after, new_version) == 0)
			break;
		usleep(200000);
	}
	CHECK(follow_pid_after > 0 && follow_pid_after != follow_pid_before,
	      "rollctr-follow got a genuinely new process (pid changed)");
	CHECK(strcmp(follow_ver_after, new_version) == 0,
	      "rollctr-follow's pinned image_version advanced to the new current_version");

	/* rollctr-plain must be completely untouched. */
	CHECK(fetch_container_pid_version(&client, "rollctr-plain", &plain_pid_after, plain_ver_after,
	                                   sizeof(plain_ver_after)) == 0,
	      "rollctr-plain still reachable");
	CHECK(plain_pid_after == plain_pid_before,
	      "rollctr-plain's pid is unchanged (opt-in gate honored)");
	CHECK(strcmp(plain_ver_after, old_version) == 0,
	      "rollctr-plain is still pinned to the pre-rebuild version");

	/* --- per-container jitter override (Part 5 follow-up) ---
	 *
	 * First, a pure round-trip proof: an explicit
	 * follow_rolling_jitter_seconds on create is echoed back by GET,
	 * not silently dropped.
	 *
	 * Second, a real behavioral proof that the override actually wins
	 * over the daemon-wide default, not just that it's stored: crank
	 * the daemon-wide default up to its own maximum (3600s -- up to an
	 * hour), give a new container an explicit override of 0 (restart
	 * immediately, no jitter), trigger one more rebuild, and confirm
	 * this container restarts within a short poll window. If the
	 * per-container override were being ignored in favor of the
	 * (now huge) daemon default, a short poll window would essentially
	 * never observe a restart -- rolling_jitter_seconds() draws
	 * uniformly from [0, 3600], so P(<=~10s by chance alone) is under
	 * 0.3%.
	 */
	memset(&r, 0, sizeof(r));
	CHECK(cix_client_request(&client, "POST", "/v1/containers",
	                         "{\"name\":\"rollctr-jitter\",\"image\":\"rollctrimg\","
	                         "\"services\":[{\"name\":\"main\",\"on_exit\":\"fail-container\",\"cmd\":[\"/usr/bin/rollsvc\",\"300\",\"0\"]}],"
	                         "\"restart\":\"always\",\"follow_rolling\":true,"
	                         "\"follow_rolling_jitter_seconds\":0}",
	                         &r) == 0 &&
	          r.status == 201,
	      "POST rollctr-jitter (follow_rolling=true, jitter override=0)");
	if (r.json != NULL) {
		const struct json_value *jj = json_object_get(r.json, "follow_rolling_jitter_seconds");

		CHECK(jj != NULL && jj->type == JSON_NUMBER && (long)json_as_number(jj) == 0,
		      "create response echoes follow_rolling_jitter_seconds=0, not null");
	}
	cix_response_free(&r);

	memset(&r, 0, sizeof(r));
	CHECK(cix_client_request(&client, "GET", "/v1/containers/rollctr-jitter", NULL, &r) == 0 &&
	          r.status == 200,
	      "GET rollctr-jitter");
	if (r.json != NULL) {
		const struct json_value *jj = json_object_get(r.json, "follow_rolling_jitter_seconds");

		CHECK(jj != NULL && jj->type == JSON_NUMBER && (long)json_as_number(jj) == 0,
		      "GET rollctr-jitter reports follow_rolling_jitter_seconds=0");
	}
	cix_response_free(&r);

	memset(&r, 0, sizeof(r));
	CHECK(cix_client_request(&client, "PUT", "/v1/system/rolling-config",
	                         "{\"jitter_window_seconds\":3600}", &r) == 0 &&
	          r.status == 200,
	      "PUT rolling-config jitter_window_seconds=3600 (the daemon-wide default a container-level "
	      "override must beat)");
	cix_response_free(&r);

	{
		long jitter_pid_before, jitter_pid_after;
		char jitter_ver_before[128], jitter_ver_after[128];
		char tarball_v3[512], sha_v3[128];
		char newer_version[128];
		struct json_writer w;
		char body[2048];
		char content[1200];

		CHECK(fetch_container_pid_version(&client, "rollctr-jitter", &jitter_pid_before,
		                                   jitter_ver_before, sizeof(jitter_ver_before)) == 0 &&
		          jitter_pid_before > 0,
		      "rollctr-jitter is running before the second rebuild");
		CHECK(strcmp(jitter_ver_before, new_version) == 0,
		      "rollctr-jitter pinned to the first rebuild's version");

		CHECK(stage_binary_fixture(scratch_dir, "3.0", "build/daemon_child", tarball_v3,
		                            sizeof(tarball_v3), sha_v3, sizeof(sha_v3)) == 0,
		      "stage rollsvc 3.0 fixture");

		snprintf(content, sizeof(content), "%s", rollsvc_recipe_text("3.0", tarball_v3, sha_v3));

		jw_init(&w);
		jw_obj_open(&w);
		jw_key(&w, "name");
		jw_str(&w, "rollsvc");
		jw_key(&w, "content");
		jw_str(&w, content);
		jw_obj_close(&w);
		w.buf[w.len] = '\0';
		snprintf(body, sizeof(body), "%s", w.buf);

		memset(&r, 0, sizeof(r));
		CHECK(cix_client_request(&client, "POST", "/v1/pkg/recipes", body, &r) == 0 &&
		          r.status == 204,
		      "publish rollsvc 3.0 recipe (triggers second rolling auto-rebuild)");
		jw_free(&w);
		cix_response_free(&r);

		newer_version[0] = '\0';
		for (i = 0; i < ROLL_POLL_ATTEMPTS; i++) {
			if (test_image_fixture_read_current_version(image_dir, newer_version,
			                                             sizeof(newer_version)) == 0 &&
			    strcmp(newer_version, new_version) != 0)
				break;
			usleep(200000);
		}
		CHECK(strcmp(newer_version, new_version) != 0,
		      "rollctrimg's current_version advanced a second time");

		jitter_pid_after = jitter_pid_before;
		jitter_ver_after[0] = '\0';
		for (i = 0; i < 50; i++) { /* ~10s -- see this block's own comment on why */
			if (fetch_container_pid_version(&client, "rollctr-jitter", &jitter_pid_after,
			                                 jitter_ver_after, sizeof(jitter_ver_after)) == 0 &&
			    jitter_pid_after != jitter_pid_before &&
			    strcmp(jitter_ver_after, newer_version) == 0)
				break;
			usleep(200000);
		}
		CHECK(jitter_pid_after > 0 && jitter_pid_after != jitter_pid_before,
		      "rollctr-jitter restarted promptly despite a 3600s daemon-wide default -- its own "
		      "jitter_seconds=0 override took effect");
		CHECK(strcmp(jitter_ver_after, newer_version) == 0,
		      "rollctr-jitter's pinned image_version advanced to the second rebuild's version");
	}

	/*
	 * --- ADR-0323 answer 4: a roll that fails at runtime goes back ---
	 *
	 * rollsvc 4.0 is /usr/bin/false: a real, executable ELF that exits 1
	 * whatever it is given, so both following containers crash-loop on
	 * it. Each must go back to the version before, rollsvc@4.0-1 must be
	 * marked bad, and the next rolling pass must leave them where they
	 * are. A healthy 5.0 must then roll and STAY -- the confirm path.
	 */
	{
		char good_version[128], bad_version[128], healthy_version[128];
		char tarball_v4[512], sha_v4[128], tarball_v5[512], sha_v5[128];
		char from[128], to[128], ver[128];
		const char *const followers[] = { "rollctr-jitter" };
		long pid, pid_settled, pair_p1_pid, pair_p2_pid, pair_pid;
		char held[200];
		int held_seen;
		time_t p1_rolled_at, p2_rolled_at;
		int k, back;

		memset(&r, 0, sizeof(r));
		CHECK(cix_client_request(&client, "GET", "/v1/system/rolling-config", NULL, &r) == 0 &&
		          r.status == 200 && r.json != NULL &&
		          (long)json_as_number(json_object_get(r.json, "rollback_window_seconds")) == 300,
		      "default rollback_window_seconds is 300");
		cix_response_free(&r);

		memset(&r, 0, sizeof(r));
		CHECK(cix_client_request(&client, "PUT", "/v1/system/rolling-config",
		                         "{\"jitter_window_seconds\":0,\"rollback_window_seconds\":5}",
		                         &r) == 0 &&
		          r.status == 400,
		      "a rollback window below 10 s is 400");
		cix_response_free(&r);
		memset(&r, 0, sizeof(r));
		CHECK(cix_client_request(&client, "GET", "/v1/system/rolling-config", NULL, &r) == 0 &&
		          r.json != NULL &&
		          (long)json_as_number(json_object_get(r.json, "jitter_window_seconds")) == 3600,
		      "and that 400 changed nothing, not even the valid field beside it");
		cix_response_free(&r);

		memset(&r, 0, sizeof(r));
		CHECK(cix_client_request(&client, "PUT", "/v1/system/rolling-config",
		                         "{\"jitter_window_seconds\":0,\"rollback_window_seconds\":60}",
		                         &r) == 0 &&
		          r.status == 200 && r.json != NULL &&
		          (long)json_as_number(json_object_get(r.json, "rollback_window_seconds")) == 60,
		      "PUT rolling-config rollback_window_seconds=60, jitter 0");
		cix_response_free(&r);

		/*
		 * rollctr-follow rolled to 3.0 under the 3600 s daemon-wide
		 * jitter set above, so its restart may still be pending: it
		 * runs 2.0 with a 3.0 pin, and a failed 4.0 rightly sends it
		 * back to 2.0, not to 3.0. A different case from the one this
		 * block proves, so it goes. 0.2.57-452's selftest log shows it
		 * restarting after 2.0 and not after 3.0.
		 */
		memset(&r, 0, sizeof(r));
		CHECK(cix_client_request(&client, "DELETE", "/v1/containers/rollctr-follow", NULL, &r) ==
		              0 &&
		          r.status == 204,
		      "DELETE rollctr-follow");
		cix_response_free(&r);

		CHECK(test_image_fixture_read_current_version(image_dir, good_version,
		                                               sizeof(good_version)) == 0,
		      "read rollctrimg's last good version");

		/*
		 * ADR-0433: a pair on the same image, with a group and no
		 * order: that alone is enough. rollctr-p1, first by name, rolls
		 * first; rollctr-p2 must never restart onto 4.0, because p1
		 * fails on it and the version is marked bad while p2 waits.
		 */
		memset(&r, 0, sizeof(r));
		CHECK(cix_client_request(&client, "POST", "/v1/containers",
		                         "{\"name\":\"rollctr-badorder\",\"image\":\"rollctrimg\","
		                         "\"services\":[{\"name\":\"main\",\"cmd\":[\"/usr/bin/rollsvc\",\"300\",\"0\"]}],"
		                         "\"restart\":\"always\",\"roll_group\":\"rpair\",\"roll_order\":1000}",
		                         &r) == 0 &&
		          r.status == 400 && r.body != NULL && strstr(r.body, "roll_order") != NULL,
		      "a roll_order above 999 is refused (400)");
		cix_response_free(&r);
		CHECK(create_pair_member(&client, "rollctr-p1") == 0,
		      "POST rollctr-p1 (roll_group rpair, no roll_order)");
		CHECK(create_pair_member(&client, "rollctr-p2") == 0,
		      "POST rollctr-p2 (roll_group rpair, no roll_order)");
		pair_p2_pid = 0;
		for (i = 0; i < ROLL_POLL_ATTEMPTS && pair_p2_pid <= 0; i++) {
			if (fetch_container_pid_version(&client, "rollctr-p2", &pair_p2_pid, ver,
			                                 sizeof(ver)) != 0)
				pair_p2_pid = 0;
			if (pair_p2_pid <= 0)
				usleep(200000);
		}
		CHECK(pair_p2_pid > 0 && strcmp(ver, good_version) == 0,
		      "rollctr-p2 runs the last good version");

		CHECK(stage_binary_fixture(scratch_dir, "4.0", "/usr/bin/false", tarball_v4,
		                            sizeof(tarball_v4), sha_v4, sizeof(sha_v4)) == 0,
		      "stage rollsvc 4.0 (/usr/bin/false)");
		CHECK(publish_rollsvc_recipe(&client, "4.0", tarball_v4, sha_v4) == 0,
		      "publish rollsvc 4.0 recipe (triggers a rolling rebuild onto a broken binary)");

		bad_version[0] = '\0';
		for (i = 0; i < ROLL_POLL_ATTEMPTS; i++) {
			if (test_image_fixture_read_current_version(image_dir, bad_version,
			                                             sizeof(bad_version)) == 0 &&
			    strcmp(bad_version, good_version) != 0)
				break;
			usleep(200000);
		}
		CHECK(strcmp(bad_version, good_version) != 0, "rollctrimg advanced to the 4.0 version");

		/* ADR-0401: while p1 tries 4.0, p2's restart is held, and says why. */
		held_seen = 0;
		for (i = 0; i < 2 * ROLL_POLL_ATTEMPTS && !held_seen; i++) {
			fetch_roll_held(&client, "rollctr-p2", held, sizeof(held));
			held_seen = held[0] != '\0';
			if (!held_seen)
				usleep(200000);
		}
		CHECK(held_seen, "rollctr-p2's read shows its restart held while rollctr-p1 rolls first");
		if (held_seen)
			printf("      rollctr-p2 roll_held: %s\n", held);

		/* Three unstable exits under backoff, or a create that fails
		 * outright: either way back within two minutes. */
		back = 0;
		for (i = 0; i < 2 * ROLL_POLL_ATTEMPTS && !back; i++) {
			back = fetch_bad_mark(&client, "rollsvc", "4.0-1", from, sizeof(from), to,
			                      sizeof(to)) > 0 &&
			       from[0] != '\0';
			for (k = 0; back && k < 1; k++)
				back = fetch_container_pid_version(&client, followers[k], &pid, ver,
				                                   sizeof(ver)) == 0 &&
				       pid > 0 && strcmp(ver, good_version) == 0;
			if (!back)
				usleep(200000);
		}
		CHECK(back, "rollctr-jitter went back to the last good version, and rollsvc@4.0-1 is "
		            "marked bad");
		CHECK(strcmp(from, good_version) == 0 && strcmp(to, bad_version) == 0,
		      "the mark records the version it failed on and the version it went back to");
		if (!back || strcmp(from, good_version) != 0 || strcmp(to, bad_version) != 0) {
			fetch_container_pid_version(&client, "rollctr-jitter", &pid, ver, sizeof(ver));
			fprintf(stderr, "      good=%.12s bad=%.12s mark from=%.12s to=%.12s; "
			                "rollctr-jitter pid=%ld on %.12s\n",
			        good_version, bad_version, from, to, pid, ver);
		}
		CHECK(fetch_bad_mark(&client, "rollsvc", "4.0-1", from, sizeof(from), to, sizeof(to)) ==
		          1,
		      "one mark: glibc did not change between the two versions, so only rollsvc is "
		      "suspect");
		/* Which path ran: with a 60 s window and a 2 s doubling restart
		 * backoff, the third unstable exit (~12 s in) comes first. The
		 * not-ready-at-the-deadline path is not exercised here. */
		memset(&r, 0, sizeof(r));
		CHECK(cix_client_request(&client, "GET", "/v1/pkg/bad-versions", NULL, &r) == 0 &&
		          r.body != NULL && strstr(r.body, "crash-looped") != NULL,
		      "the mark says it crash-looped -- the unstable-exit path, not the window");
		if (r.body != NULL)
			printf("      bad-versions: %.400s\n", r.body);
		cix_response_free(&r);

		/*
		 * ADR-0401 decision 4: p1 went back too, and p2's roll onto
		 * the marked version is withdrawn once p1 is ready again --
		 * p2 never restarted, and nothing holds it any more.
		 */
		back = 0;
		for (i = 0; i < 2 * ROLL_POLL_ATTEMPTS && !back; i++) {
			back = fetch_container_pid_version(&client, "rollctr-p1", &pair_p1_pid, ver,
			                                   sizeof(ver)) == 0 &&
			       pair_p1_pid > 0 && strcmp(ver, good_version) == 0;
			if (back) {
				fetch_roll_held(&client, "rollctr-p2", held, sizeof(held));
				back = held[0] == '\0';
			}
			if (!back)
				usleep(200000);
		}
		CHECK(back, "rollctr-p1 went back to the last good version, and rollctr-p2 is no "
		            "longer held");
		CHECK(fetch_container_pid_version(&client, "rollctr-p2", &pair_pid, ver, sizeof(ver)) ==
		              0 &&
		          pair_pid == pair_p2_pid && strcmp(ver, good_version) == 0,
		      "rollctr-p2 never restarted: same process, still on the last good version");
		if (pair_pid != pair_p2_pid || strcmp(ver, good_version) != 0)
			fprintf(stderr, "      rollctr-p2 pid %ld (was %ld) on %.12s; good=%.12s bad=%.12s\n",
			        pair_pid, pair_p2_pid, ver, good_version, bad_version);
		sleep(2 * 5 + 1); /* two of the gate's rechecks (ROLL_GROUP_RECHECK_SECONDS) */
		CHECK(fetch_container_pid_version(&client, "rollctr-p2", &pair_pid, ver, sizeof(ver)) ==
		              0 &&
		          pair_pid == pair_p2_pid && strcmp(ver, good_version) == 0,
		      "and its roll stays withdrawn: no restart onto 4.0 after further rechecks");

		/* Any finished pkg job runs a rolling pass. The pass must leave
		 * rollctr-jitter on the good version, not walk it back in. */
		CHECK(fetch_container_pid_version(&client, "rollctr-jitter", &pid, ver, sizeof(ver)) == 0,
		      "rollctr-jitter's pid before the next pass");
		memset(&r, 0, sizeof(r));
		CHECK(cix_client_request(&client, "POST", "/v1/images", "{\"name\":\"rolltrig\"}", &r) ==
		              0 &&
		          r.status == 201,
		      "POST rolltrig image");
		cix_response_free(&r);
		memset(&r, 0, sizeof(r));
		CHECK(cix_client_request(&client, "POST", "/v1/pkg/install",
		                         "{\"name\":\"glibc\",\"image\":\"rolltrig\"}", &r) == 0 &&
		          r.status == 202,
		      "a pkg job, to run a rolling pass");
		cix_response_free(&r);
		CHECK(poll_pkg_installed_version(&client, "glibc@rolltrig", TEST_FLOOR_GLIBC_VERSION,
		                                 ROLL_POLL_ATTEMPTS) == 0,
		      "glibc@rolltrig reaches installed");
		sleep(3);
		CHECK(fetch_container_pid_version(&client, "rollctr-jitter", &pid_settled, ver,
		                                   sizeof(ver)) == 0 &&
		          pid_settled == pid && strcmp(ver, good_version) == 0,
		      "the next rolling pass did not move rollctr-jitter onto the marked version");

		memset(&r, 0, sizeof(r));
		CHECK(cix_client_request(&client, "DELETE", "/v1/pkg/bad-versions/rollsvc/4.0-1", NULL,
		                         &r) == 0 &&
		          r.status == 204,
		      "an operator clears the mark (204)");
		cix_response_free(&r);
		memset(&r, 0, sizeof(r));
		CHECK(cix_client_request(&client, "DELETE", "/v1/pkg/bad-versions/rollsvc/4.0-1", NULL,
		                         &r) == 0 &&
		          r.status == 404,
		      "clearing it again is 404, so a mistyped version cannot report success");
		cix_response_free(&r);
		/*
		 * #756: clearing the mark runs the rolling pass at once, with no
		 * package job ending, so the followers try 4.0 again now: it
		 * crash-loops as before and goes back, marked again. Waited out
		 * here so the 5.0 roll below starts from the good version.
		 */
		back = 0;
		for (i = 0; i < 4 * ROLL_POLL_ATTEMPTS && !back; i++) {
			back = fetch_bad_mark(&client, "rollsvc", "4.0-1", from, sizeof(from), to,
			                      sizeof(to)) > 0 &&
			       fetch_container_pid_version(&client, "rollctr-jitter", &pid, ver,
			                                   sizeof(ver)) == 0 &&
			       pid > 0 && strcmp(ver, good_version) == 0 &&
			       fetch_container_pid_version(&client, "rollctr-p1", &pair_p1_pid, ver,
			                                   sizeof(ver)) == 0 &&
			       pair_p1_pid > 0 && strcmp(ver, good_version) == 0;
			if (back) {
				fetch_roll_held(&client, "rollctr-p2", held, sizeof(held));
				back = held[0] == '\0';
			}
			if (!back)
				usleep(200000);
		}
		CHECK(back, "the clear rolled the followers onto 4.0 again at once, and 4.0 went back "
		            "and was marked again (#756)");

		/* A healthy release rolls, and stays past the window. */
		memset(&r, 0, sizeof(r));
		CHECK(cix_client_request(&client, "PUT", "/v1/system/rolling-config",
		                         "{\"rollback_window_seconds\":10}", &r) == 0 &&
		          r.status == 200,
		      "PUT rolling-config rollback_window_seconds=10 alone");
		cix_response_free(&r);
		CHECK(stage_binary_fixture(scratch_dir, "5.0", "build/daemon_child", tarball_v5,
		                            sizeof(tarball_v5), sha_v5, sizeof(sha_v5)) == 0,
		      "stage rollsvc 5.0");
		CHECK(publish_rollsvc_recipe(&client, "5.0", tarball_v5, sha_v5) == 0,
		      "publish rollsvc 5.0 recipe");
		healthy_version[0] = '\0';
		for (i = 0; i < ROLL_POLL_ATTEMPTS; i++) {
			if (test_image_fixture_read_current_version(image_dir, healthy_version,
			                                             sizeof(healthy_version)) == 0 &&
			    strcmp(healthy_version, good_version) != 0 &&
			    strcmp(healthy_version, bad_version) != 0)
				break;
			usleep(200000);
		}

		/*
		 * ADR-0401: p1 rolls first, and p2 only once p1's 10 s rollback
		 * window has passed with p1 ready -- p1 is the canary.
		 */
		p1_rolled_at = p2_rolled_at = 0;
		held_seen = 0;
		for (i = 0; i < 4 * ROLL_POLL_ATTEMPTS && p2_rolled_at == 0; i++) {
			if (p1_rolled_at == 0 &&
			    fetch_container_pid_version(&client, "rollctr-p1", &pid, ver, sizeof(ver)) == 0 &&
			    pid > 0 && strcmp(ver, healthy_version) == 0)
				p1_rolled_at = time(NULL);
			if (fetch_container_pid_version(&client, "rollctr-p2", &pid, ver, sizeof(ver)) == 0 &&
			    pid > 0 && strcmp(ver, healthy_version) == 0)
				p2_rolled_at = time(NULL);
			if (p1_rolled_at != 0 && p2_rolled_at == 0 && !held_seen) {
				fetch_roll_held(&client, "rollctr-p2", held, sizeof(held));
				held_seen = strstr(held, "rolls first") != NULL;
				if (held_seen)
					printf("      rollctr-p2 roll_held: %s\n", held);
			}
			if (p2_rolled_at == 0)
				usleep(200000);
		}
		CHECK(p1_rolled_at != 0 && p2_rolled_at != 0, "both members of rpair rolled to 5.0");
		CHECK(p1_rolled_at != 0 && p2_rolled_at >= p1_rolled_at + 9,
		      "rollctr-p2 rolled only after rollctr-p1's 10 s rollback window");
		CHECK(held_seen, "meanwhile rollctr-p2's read said it waits for rollctr-p1 to roll first");
		if (p1_rolled_at == 0 || p2_rolled_at < p1_rolled_at + 9)
			fprintf(stderr, "      p1 rolled at %ld, p2 at %ld\n", (long)p1_rolled_at,
			        (long)p2_rolled_at);
		pid = 0;
		for (i = 0; i < ROLL_POLL_ATTEMPTS; i++) {
			if (fetch_container_pid_version(&client, "rollctr-jitter", &pid, ver, sizeof(ver)) ==
			        0 &&
			    pid > 0 && strcmp(ver, healthy_version) == 0)
				break;
			usleep(200000);
		}
		CHECK(strcmp(ver, healthy_version) == 0, "rollctr-jitter rolled to the 5.0 version");
		sleep(15);
		CHECK(fetch_container_pid_version(&client, "rollctr-jitter", &pid_settled, ver,
		                                   sizeof(ver)) == 0 &&
		          pid_settled == pid && strcmp(ver, healthy_version) == 0,
		      "and is still on it, same process, after the 10 s window -- the roll is confirmed");

		check_rolls_of_a_down_follower(&client, scratch_dir, image_dir, healthy_version);
	}

	CHECK(test_assert_no_drift(&client, NULL) == 0,
	      "nothing this test changed went unannounced (ADR-0339)");
	CHECK(stop_daemon(daemon_pid) == 0, "daemon shut down cleanly");
	run_cmd("rm -rf '%s'", scratch_dir);
	test_data_dir_cleanup(g_data_dir);

	if (g_failures > 0) {
		fprintf(stderr, "test_rolling_restart: %d failure(s)\n", g_failures);
		return 1;
	}
	printf("test_rolling_restart: OK\n");
	return 0;
}
