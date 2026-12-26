/*
 * Proves Part 3 of the pkg/ redesign (task #768, ADR-0122): the local
 * build-artifact cache + LRU eviction, and the plain-HTTP precompiled-
 * artifact server tier, both feeding into the exact same cache-hit
 * install path (a real, unmodified build container whose own upperdir
 * is pre-populated before it ever runs, see pkg.c's own comment).
 * Kept hermetic like test_pkg.c's own fixture: real gcc compiles a
 * real tiny C program from loopback http:// sources, and the shared
 * loopback server (test_image_fixture.c) stands in for an artifact host.
 */
#include "httpclient.h"
#include "json.h"
#include "test_image_fixture.h"
#include "test_drift.h"
#include "test_floor.h"

#include <dirent.h>
#include <limits.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

#define TEST_PORT 7649
#define PORT_ARG "--port=7649"
static int g_http_port; /* assigned by test_http_server_start() */
/* Issue #129: the push receiver -- a separate port from the pull
 * server above, so a push can never be mistaken for a pull. */
static int g_push_port; /* assigned by test_http_server_start() */

static char g_data_dir[PATH_MAX];
static char g_pkg_state_dir[PATH_MAX];
static char g_cache_dir[PATH_MAX];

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
		/* As on an installed host, whose control-plane root has no /tmp:
		 * whatever cixd runs must be given its scratch space (ADR-0430). */
		setenv("TMPDIR", "/no-such-directory", 1);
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

static int wait_for_pkg_state(const struct cix_client *c, const char *name, const char *image,
                               const char *want, int max_attempts)
{
	int i;
	char path[256];

	if (image != NULL)
		snprintf(path, sizeof(path), "/v1/pkg/%s@%s", name, image);
	else
		snprintf(path, sizeof(path), "/v1/pkg/%s", name);
	for (i = 0; i < max_attempts; i++) {
		struct cix_response r;
		const char *state;
		int matched;

		memset(&r, 0, sizeof(r));
		if (cix_client_request(c, "GET", path, NULL, &r) != 0 || r.status != 200) {
			cix_response_free(&r);
			return -1;
		}
		state = json_str_field(r.json, "state");
		matched = state != NULL && strcmp(state, want) == 0;
		/* A failed package will not become `want`: say why and stop
		 * waiting (cix-tests v2.57.251-1 reported only the CHECK text). */
		if (!matched && state != NULL && strcmp(state, "failed") == 0) {
			const char *err = json_str_field(r.json, "error");

			fprintf(stderr, "    %s failed: %s\n", path, err != NULL ? err : "(no error field)");
			cix_response_free(&r);
			return -1;
		}
		cix_response_free(&r);
		if (matched)
			return 0;
		usleep(100000);
	}
	return -1;
}

/* Real gcc "hello" fixture (name embedded in both source and output
 * filename), tarred with the standard <name>-<version>/ wrapper. */
static int stage_source_tarball(const char *scratch_dir, const char *name, const char *version,
                                 char *out_tarball_path, size_t tarball_path_size, char *out_sha256,
                                 size_t sha256_size)
{
	char src_dir[512], hello_c[600], makefile[600];
	FILE *f;

	snprintf(src_dir, sizeof(src_dir), "%s/%s-%s", scratch_dir, name, version);
	if (run_cmd("mkdir -p '%s'", src_dir) != 0)
		return -1;

	snprintf(hello_c, sizeof(hello_c), "%s/hello.c", src_dir);
	f = fopen(hello_c, "w");
	if (f == NULL)
		return -1;
	fprintf(f, "#include <stdio.h>\nint main(void){printf(\"hello from %s v%s\\n\");return 0;}\n",
	        name, version);
	fclose(f);

	snprintf(makefile, sizeof(makefile), "%s/Makefile", src_dir);
	f = fopen(makefile, "w");
	if (f == NULL)
		return -1;
	fprintf(f, "hello: hello.c\n\ttcc -o hello hello.c\n");
	fclose(f);

	snprintf(out_tarball_path, tarball_path_size, "%s/%s-%s.tarball", scratch_dir, name, version);
	if (run_cmd("tar -cf '%s' -C '%s' '%s-%s'", out_tarball_path, scratch_dir, name, version) != 0)
		return -1;
	return compute_file_sha256(out_tarball_path, out_sha256, sha256_size);
}

/* ADR-0430: a project named `name`, version 1.0, whose Cargo.lock holds its
 * own entry (no source, so nothing to fetch) and `entry`. */
static int stage_lock_project(const char *scratch_dir, const char *name, const char *entry,
                              char *out_path, size_t out_path_size, char *out_sha256,
                              size_t sha256_size)
{
	char path[PATH_MAX];
	FILE *f;

	if (run_cmd("mkdir -p '%s/%s-1.0'", scratch_dir, name) != 0)
		return -1;
	snprintf(path, sizeof(path), "%s/%s-1.0/Cargo.lock", scratch_dir, name);
	f = fopen(path, "w");
	if (f == NULL)
		return -1;
	fprintf(f, "version = 3\n\n[[package]]\nname = \"%s\"\nversion = \"1.0.0\"\n\n%s", name, entry);
	if (fclose(f) != 0)
		return -1;
	snprintf(out_path, out_path_size, "%s/%s-1.0.tarball", scratch_dir, name);
	if (run_cmd("tar -cf '%s' -C '%s' '%s-1.0'", out_path, scratch_dir, name) != 0)
		return -1;
	return compute_file_sha256(out_path, out_sha256, sha256_size);
}

/*
 * ADR-0309 clause 3: the fixtures that BUILD are CPDL.
 *
 * `stage_source_tarball()` wraps its tree in `<name>-<version>/`, and
 * cbs unpacks a declared source under `${src}/<source-name>/`, so a
 * build phase reaches the tree at `${src}/<name>/<name>-<version>`.
 * That is the one piece of path arithmetic the shell form did not
 * need, because cixd extracted straight into /build/src.
 *
 * TWO THINGS MOVE WITH THE CONVERSION and both are load-bearing here,
 * in a file whose whole subject is artifact caching and naming:
 * a CPDL version carries its release, so `1.0` becomes `1.0-1`; and a
 * CBS recipe always produces `.cixpkg` (ADR-0307), so a cached or
 * pushed artifact is `<name>-1.0-1[-<arch>].cixpkg`, never `.tar.gz`.
 *
 * The two fixtures served from the artifact tier -- `artifacttest`
 * and `cix` -- are CPDL too, published by publish_approved_recipe()
 * with their .cixpkg approved in metadata. They used to be shell
 * recipes written straight into the store, serving a .tar.gz; shell
 * recipes and tar.gz artifacts no longer exist (cix#569).
 */
static int publish_cpdl_recipe(const struct cix_client *c, const char *name, const char *version,
                               const char *source_url, const char *sha256,
                               const char *items, const char *build_body,
                               const char *install_body)
{
	char content[4096];
	struct json_writer w;
	struct cix_response r;
	int ok;

	snprintf(content, sizeof(content),
	         "package \"%s\" {\n"
	         "    version \"%s\"\n"
	         "    release 1\n"
	         "    format \"cixpkg\"\n"
	         "\n"
	         "    sources {\n"
	         "        main \"%s\" {\n"
	         "            url \"%s\"\n"
	         "            sha256 \"%s\"\n"
	         "        }\n"
	         "    }\n"
	         "%s"
	         "\n"
	         "    requires {\n"
	         "        build {\n"
	         "            compiler \"tcc\"\n"
	         "            tool \"linux-headers\"\n"
	         "            tool \"bash\"\n"
	         "            tool \"coreutils\"\n"
	         "            tool \"binutils\"\n"
	         "        }\n"
	         "    }\n"
	         "\n"
	         "    build {\n"
	         "%s"
	         "    }\n"
	         "\n"
	         "    install {\n"
	         "%s"
	         "    }\n"
	         "}\n",
	         name, version, name, source_url, sha256, items, build_body, install_body);

	jw_init(&w);
	jw_obj_open(&w);
	jw_key(&w, "name");
	jw_str(&w, name);
	jw_key(&w, "content");
	jw_str(&w, content);
	jw_obj_close(&w);
	w.buf[w.len] = '\0';

	memset(&r, 0, sizeof(r));
	ok = (cix_client_request(c, "POST", "/v1/pkg/recipes", w.buf, &r) == 0 && r.status == 204);
	if (!ok)
		fprintf(stderr, "      POST /v1/pkg/recipes %s@%s: status=%d %.200s\n", name, version,
		        r.status, r.body != NULL ? r.body : "");
	cix_response_free(&r);
	jw_free(&w);
	return ok ? 0 : -1;
}

/*
 * A CPDL recipe whose only route to `installed` is its approved
 * artifact: version 1.0 release 1, a source that can never be fetched,
 * and `metadata { "artifact_sha256" }` naming the .cixpkg the fixture
 * serves. Published through the API, so the daemon derives its
 * identity with `cbs explain` exactly as for any other recipe.
 *
 * The recipe also declares each of the n outputs, claiming
 * usr/bin/<output>, with its own approval line
 * (`"artifact_sha256.<output>"`, ADR-0367 decision 4).
 */
static int publish_approved_recipe(const struct cix_client *c, const char *name,
                                   const char *artifact_sha256, const char *const *outputs,
                                   const char *const *output_sha256s, int n)
{
	char content[3072];
	char output_block[512] = "";
	char output_approval[384] = "";
	size_t ob = 0, oa = 0;
	struct json_writer w;
	struct cix_response r;
	int ok, k;

	for (k = 0; k < n; k++) {
		ob += (size_t)snprintf(output_block + ob, sizeof(output_block) - ob,
		                       "    output \"%s\" {\n"
		                       "        files {\n"
		                       "            \"usr/bin/%s\"\n"
		                       "        }\n"
		                       "    }\n"
		                       "\n",
		                       outputs[k], outputs[k]);
		oa += (size_t)snprintf(output_approval + oa, sizeof(output_approval) - oa,
		                       "        \"artifact_sha256.%s\" \"%s\"\n", outputs[k],
		                       output_sha256s[k]);
	}
	snprintf(content, sizeof(content),
	         "package \"%s\" {\n"
	         "    version \"1.0\"\n"
	         "    release 1\n"
	         "    format \"cixpkg\"\n"
	         "\n"
	         "    sources {\n"
	         "        main \"%s\" {\n"
	         "            url \"%s\"\n"
	         "            sha256 \"%s\"\n"
	         "        }\n"
	         "    }\n"
	         "\n"
	         "    requires {\n"
	         "        build {\n"
	         "            tool \"bash\"\n"
	         "        }\n"
	         "    }\n"
	         "\n"
	         "    metadata {\n"
	         "        \"artifact_sha256\" \"%s\"\n"
	         "%s"
	         "    }\n"
	         "\n"
	         "%s"
	         "    build {\n"
	         "        run \"true\" {\n"
	         "        }\n"
	         "    }\n"
	         "\n"
	         "    install {\n"
	         "        mkdir \"${dest}/usr/share/%s\" parents\n"
	         "    }\n"
	         "}\n",
	         name, name, test_http_src("/nonexistent/source.tar"), artifact_sha256,
	         artifact_sha256, output_approval, output_block, name);

	jw_init(&w);
	jw_obj_open(&w);
	jw_key(&w, "name");
	jw_str(&w, name);
	jw_key(&w, "content");
	jw_str(&w, content);
	jw_obj_close(&w);
	w.buf[w.len] = '\0';

	memset(&r, 0, sizeof(r));
	ok = (cix_client_request(c, "POST", "/v1/pkg/recipes", w.buf, &r) == 0 && r.status == 204);
	if (!ok)
		fprintf(stderr, "      POST /v1/pkg/recipes %s: status=%d %.200s\n", name, r.status,
		        r.body != NULL ? r.body : "");
	cix_response_free(&r);
	jw_free(&w);
	return ok ? 0 : -1;
}

/* The ordinary compile-and-install fixture, as CPDL: build `hello`
 * inside the tarball's own wrapper directory, install it under the
 * package's own name. */
static int publish_hello_recipe(const struct cix_client *c, const char *name, const char *version,
                                const char *source_url, const char *sha256)
{
	char build_body[512], install_body[512];

	snprintf(build_body, sizeof(build_body),
	         "        cd \"${src}/%s/%s-%s\" {\n"
	         "            run \"tcc\" {\n"
	         "                \"-o\" \"hello\" \"hello.c\"\n"
	         "            }\n"
	         "        }\n",
	         name, name, version);
	snprintf(install_body, sizeof(install_body),
	         "        mkdir \"${dest}/usr/bin\" chmod 0755\n"
	         "        copy \"${src}/%s/%s-%s/hello\" to \"${dest}/usr/bin/%s\"\n",
	         name, name, version, name);
	return publish_cpdl_recipe(c, name, version, source_url, sha256, "", build_body, install_body);
}

/*
 * The daemon that knows WHY a fixture build failed is this test's own,
 * and its log store lives under the mkdtemp data directory the test
 * deletes on exit -- so a failure here has historically been a bare
 * "exited (status 3) after 0s" with the reason already destroyed.
 *
 * That cost a full release cycle on 2026-09-26 (cix#529): the floor
 * artifacts moved to .cixpkg, a fixture build started failing at 0s,
 * and nothing in the release log said more than the exit status.
 * test_kmod_build and test_console_exec already fetch their daemon's
 * log for exactly this reason; this one did not.
 */
static void print_daemon_log(const struct cix_client *c)
{
	struct cix_response r;
	size_t i;

	memset(&r, 0, sizeof(r));
	if (cix_client_request(c, "GET", "/v1/system/logs?source=cixd&tail=40", NULL, &r) != 0 ||
	    r.status != 200 || r.json == NULL || r.json->type != JSON_ARRAY) {
		fprintf(stderr, "    (daemon log unavailable: GET /v1/system/logs status=%d)\n",
		        r.status);
		cix_response_free(&r);
		return;
	}
	for (i = 0; i < r.json->u.array.count; i++) {
		const char *msg = json_as_string(json_object_get(r.json->u.array.items[i], "msg"));

		if (msg != NULL)
			fprintf(stderr, "    dlog: %.300s\n", msg);
	}
	cix_response_free(&r);
}

/*
 * The BUILD log, which is a different store from the one above and is
 * the only place cbs's own stderr goes.
 *
 * logstore_write() does not echo to stderr, so a daemon diagnostic
 * never reaches a build's captured output -- and the converse is what
 * bites here: cbs's complaint never reaches the daemon log. A fixture
 * build that dies with "exited (status 3) after 0s" has its actual
 * reason in <cache>/build-logs, and for a test daemon that store is
 * deleted with the mkdtemp data directory the moment the test ends.
 *
 * cix#529 spent four release cycles inferring causes that could have
 * been read here: a dependency that did not resolve, an engine
 * version skew, a CPDL keyword the floor's cbs predated. Each guess
 * cost a full hostbuild. This prints the newest log's tail instead.
 */
static void print_last_build_log(const struct cix_client *c)
{
	struct cix_response r;
	const struct json_value *logs;
	const char *file;
	char path[512];

	memset(&r, 0, sizeof(r));
	if (cix_client_request(c, "GET", "/v1/pkg/build/logs", NULL, &r) != 0 || r.status != 200 ||
	    r.json == NULL) {
		fprintf(stderr, "    (build-log list unavailable: status=%d)\n", r.status);
		cix_response_free(&r);
		return;
	}
	/* Newest first, per the endpoint's own contract, so [0] is the
	 * build that just failed. */
	logs = json_object_get(r.json, "logs");
	if (logs == NULL || logs->type != JSON_ARRAY || logs->u.array.count == 0) {
		fprintf(stderr, "    (no build logs kept)\n");
		cix_response_free(&r);
		return;
	}
	file = json_as_string(json_object_get(logs->u.array.items[0], "file"));
	if (file == NULL) {
		cix_response_free(&r);
		return;
	}
	snprintf(path, sizeof(path), "/v1/pkg/build/logs/%s", file);
	cix_response_free(&r);

	memset(&r, 0, sizeof(r));
	if (cix_client_request(c, "GET", path, NULL, &r) != 0 || r.status != 200 || r.body == NULL) {
		fprintf(stderr, "    (build log %s unavailable: status=%d)\n", file, r.status);
		cix_response_free(&r);
		return;
	}
	fprintf(stderr, "    --- build log %s (last 2KB) ---\n", file);
	if (r.body_len > 2048)
		fprintf(stderr, "%.2048s\n", r.body + (r.body_len - 2048));
	else
		fprintf(stderr, "%.*s\n", (int)r.body_len, r.body);
	fprintf(stderr, "    --- end build log ---\n");
	cix_response_free(&r);
}

/*
 * The architecture an artifact server's names carry: uname(2)'s machine
 * field, which is what pkg_host_arch() stamps on every artifact the
 * daemon fetches or pushes (#183). The fixtures staged these names
 * unstamped, so every artifact-tier fetch 404'd and every push landed
 * under a name the test never looked for (probe-cix-testreport@5-1,
 * 192.168.15.95, 2026-09-23).
 */
static const char *host_arch(void)
{
	static struct utsname u;

	if (u.machine[0] == '\0' && uname(&u) != 0)
		snprintf(u.machine, sizeof(u.machine), "unknown");
	return u.machine;
}

static long cache_json_long(const struct json_value *v, const char *key)
{
	return (long)json_as_number(json_object_get(v, key));
}

enum cache_want { CACHE_EQ, CACHE_GT, CACHE_LE };

/*
 * ADR-0377 part 2: GET /v1/pkg/cache answers from the disk snapshot's
 * last walk of the cache. That walk follows a store, a lowered cap or a
 * clear within about a second, evicts if the cache is over its cap, and
 * is announced when it lands. So a check that follows a write first
 * waits for the walk -- up to 40 s for `key` to satisfy want/value --
 * and then makes its ordinary read and assertion, which this does not
 * replace. A wait that runs out is not itself a failure; the assertion
 * after it is.
 *
 * 40 s, not a second, because one write here is made behind the
 * daemon's back: test_image_fixture_clear_floor_cache() unlinks the
 * floor's artifacts directly, which nothing announces, so the walk that
 * sees it is the 30 s periodic one (ADR-0377 item 7). Measured in
 * compile probe 0.2.57-728, whose fresh-cache check read the floor's
 * entries from an earlier walk.
 */
static void wait_cache_field(const struct cix_client *client, const char *key,
                             enum cache_want want, long value)
{
	int i;

	for (i = 0; i < 160; i++) {
		struct cix_response r;
		int done = 0;

		memset(&r, 0, sizeof(r));
		if (cix_client_request(client, "GET", "/v1/pkg/cache", NULL, &r) == 0 &&
		    r.status == 200 && r.json != NULL) {
			long got = cache_json_long(r.json, key);

			done = (want == CACHE_EQ && got == value) || (want == CACHE_GT && got > value) ||
			       (want == CACHE_LE && got <= value);
		}
		cix_response_free(&r);
		if (done)
			return;
		usleep(250000);
	}
}

/*
 * The shared loopback file server (test_image_fixture.c), rooted at dir.
 * This was `python3 -m http.server`, and a Cix build environment has no
 * Python, so the test failed before reaching what it tests
 * (cix-tests@v2.57.246-1, 192.168.15.95, 2026-09-23).
 */
static pid_t start_http_server(const char *dir)
{
	pid_t pid;

	if (test_http_server_start(dir, 0, &g_http_port, &pid) != 0) {
		perror("test_http_server_start");
		return -1;
	}
	return pid;
}

static int stop_http_server(pid_t pid)
{
	return test_http_server_stop(pid);
}

/*
 * Issue #129: a PUT-accepting artifact server standing in for the real
 * one: the shared loopback server (test_image_fixture.c) with PUT
 * recording on. The test asserts on what it recorded -- the body plus
 * the Authorization and X-Cix-Sha256 headers the contract depends on --
 * so a daemon that sent the wrong digest is caught here rather than
 * quietly accepted. This was a python3 script, and a Cix build
 * environment has no Python.
 */
static pid_t start_push_server(const char *dir)
{
	pid_t pid;

	if (test_http_server_start(dir, 1, &g_push_port, &pid) != 0) {
		perror("test_http_server_start (push)");
		return -1;
	}
	return pid;
}

/* How many descriptors the daemon holds open. */
static int open_descriptors(pid_t pid)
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

int main(void)
{
	pid_t daemon_pid, http_pid;
	struct cix_client client;
	struct cix_response r;
	char scratch_dir[] = "/tmp/cix_test_pkgcache_XXXXXX";
	char tarball_path[512], sha256[128];
	char recipe_check_path[PATH_MAX];
	char *content;
	size_t content_len;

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
	snprintf(g_pkg_state_dir, sizeof(g_pkg_state_dir), "%s/rebuildable/pkg", g_data_dir);
	snprintf(g_cache_dir, sizeof(g_cache_dir), "%s/cache", g_pkg_state_dir);

	if (mkdtemp(scratch_dir) == NULL) {
		fprintf(stderr, "FAIL: mkdtemp\n");
		test_data_dir_cleanup(g_data_dir);
		return 1;
	}
	if (stage_source_tarball(scratch_dir, "cachetest", "1.0", tarball_path, sizeof(tarball_path),
	                          sha256, sizeof(sha256)) != 0) {
		fprintf(stderr, "FAIL: could not stage source fixture\n");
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
		fprintf(stderr, "FAIL: daemon never became healthy\n");
		kill(daemon_pid, SIGKILL);
		waitpid(daemon_pid, NULL, 0);
		test_data_dir_cleanup(g_data_dir);
		return 1;
	}

	{
		CHECK(test_floor_install_all(&client) == 0, "install the build floor");
		/* The floor has done its job. Its tarballs are ~90 MB and this
		 * test reasons about cache size and LRU eviction, so leaving
		 * them in would change the subject -- and did: they evicted the
		 * very entries under test. */
		if (test_image_fixture_clear_floor_cache(g_data_dir) != 0) {
			fprintf(stderr, "could not clear the floor from the cache\n");
			return 1;
		}
	}

	/* #500: an install into an image that does not exist is refused, so
	 * every image this test installs into is created first. */
	{
		static const char *const imgs[] = { "imgA", "imgB", "imgC", "imgD", "imgE", "imgF" };
		size_t k;

		for (k = 0; k < sizeof(imgs) / sizeof(imgs[0]); k++) {
			char body[64];

			snprintf(body, sizeof(body), "{\"name\":\"%s\"}", imgs[k]);
			memset(&r, 0, sizeof(r));
			CHECK(cix_client_request(&client, "POST", "/v1/images", body, &r) == 0 &&
			          r.status == 201,
			      "POST /v1/images for a test image");
			cix_response_free(&r);
		}
	}

	{
		char source_url[600];

		snprintf(source_url, sizeof(source_url), "%s", test_http_src(tarball_path));
		CHECK(publish_hello_recipe(&client, "cachetest", "1.0", source_url, sha256) == 0,
		      "write cachetest recipe");
	}

	/* --- scenario 1: fresh cache is empty --- */
	wait_cache_field(&client, "entry_count", CACHE_EQ, 0);
	memset(&r, 0, sizeof(r));
	CHECK(cix_client_request(&client, "GET", "/v1/pkg/cache", NULL, &r) == 0 && r.status == 200,
	      "GET /v1/pkg/cache (fresh)");
	if (r.json != NULL)
		CHECK(cache_json_long(r.json, "entry_count") == 0, "fresh cache has zero entries");
	cix_response_free(&r);

	/* --- scenario 2: a real install (real fetch, real gcc compile)
	 * populates the cache. --- */
	memset(&r, 0, sizeof(r));
	CHECK(cix_client_request(&client, "POST", "/v1/pkg/install",
	                         "{\"name\":\"cachetest\",\"image\":\"imgA\"}", &r) == 0 &&
	              r.status == 202,
	      "POST /v1/pkg/install cachetest@imgA (real build)");
	cix_response_free(&r);
	{
		/* The first build in this file. If it fails, every later
		 * assertion fails with it and none of them says why, so the
		 * daemon's own log is printed here and nowhere else. */
		int built = wait_for_pkg_state(&client, "cachetest", "imgA", "installed", 300) == 0;

		CHECK(built, "cachetest@imgA reaches state=installed");
		if (!built) {
			print_daemon_log(&client);
			print_last_build_log(&client);
		}
	}

	wait_cache_field(&client, "entry_count", CACHE_EQ, 1);
	memset(&r, 0, sizeof(r));
	CHECK(cix_client_request(&client, "GET", "/v1/pkg/cache", NULL, &r) == 0 && r.status == 200,
	      "GET /v1/pkg/cache (after real build)");
	if (r.json != NULL) {
		CHECK(cache_json_long(r.json, "entry_count") == 1,
		      "cache has exactly one entry after the real build");
		CHECK(cache_json_long(r.json, "current_bytes") > 0, "cache reports nonzero occupied bytes");
	}
	cix_response_free(&r);

	{
		char cache_tarball[PATH_MAX];

		snprintf(cache_tarball, sizeof(cache_tarball), "%s/cachetest-1.0-1.cixpkg", g_cache_dir);
		CHECK(access(cache_tarball, F_OK) == 0, "cache tarball actually exists on disk");
	}

	/* --- scenario 3: prove the SECOND install (different image, same
	 * name+version) is a genuine cache hit, not a lucky re-fetch --
	 * delete the real source tarball first so a real fetch would fail. */
	CHECK(unlink(tarball_path) == 0, "delete the real source tarball before the second install");

	memset(&r, 0, sizeof(r));
	CHECK(cix_client_request(&client, "POST", "/v1/pkg/install",
	                         "{\"name\":\"cachetest\",\"image\":\"imgB\"}", &r) == 0 &&
	              r.status == 202,
	      "POST /v1/pkg/install cachetest@imgB (cache hit -- source tarball no longer exists)");
	cix_response_free(&r);
	CHECK(wait_for_pkg_state(&client, "cachetest", "imgB", "installed", 300) == 0,
	      "cachetest@imgB reaches state=installed via cache hit despite missing source");

	/*
	 * --- #810: a cached install leaves nothing open. It runs no build
	 * container, and the build log and output pipe used to close only
	 * when one ended: two descriptors of cixd's, for good, each time.
	 */
	{
		int before, after = 0, n, i;

		sleep(3);
		before = open_descriptors(daemon_pid);
		for (n = 0; n < 5; n++) {
			char body[128], image[16];

			snprintf(image, sizeof(image), "imgfd%d", n);
			snprintf(body, sizeof(body), "{\"name\":\"%s\"}", image);
			memset(&r, 0, sizeof(r));
			CHECK(cix_client_request(&client, "POST", "/v1/images", body, &r) == 0 &&
			              r.status == 201,
			      "#810: POST an image for a cached install");
			cix_response_free(&r);
			snprintf(body, sizeof(body), "{\"name\":\"cachetest\",\"image\":\"%s\"}", image);
			memset(&r, 0, sizeof(r));
			CHECK(cix_client_request(&client, "POST", "/v1/pkg/install", body, &r) == 0 &&
			              r.status == 202,
			      "#810: a cached install");
			cix_response_free(&r);
			CHECK(wait_for_pkg_state(&client, "cachetest", image, "installed", 300) == 0,
			      "#810: which finishes");
		}
		for (i = 0; i < 20; i++) {
			after = open_descriptors(daemon_pid);
			if (after <= before + 1)
				break;
			sleep(1);
		}
		CHECK(before > 0 && after <= before + 1,
		      "#810: five cached installs left no descriptor of cixd's open");
		if (after > before + 1)
			fprintf(stderr, "      %d open before, %d after\n", before, after);
	}

	/* --- scenario 4: cache-config get/set --- */
	memset(&r, 0, sizeof(r));
	CHECK(cix_client_request(&client, "GET", "/v1/pkg/cache/config", NULL, &r) == 0 &&
	              r.status == 200,
	      "GET /v1/pkg/cache/config (default)");
	if (r.json != NULL)
		CHECK(cache_json_long(r.json, "max_bytes") == 2147483648L, "default cache cap is 2 GiB");
	cix_response_free(&r);

	memset(&r, 0, sizeof(r));
	CHECK(cix_client_request(&client, "PUT", "/v1/pkg/cache/config", "{\"max_bytes\":104857600}",
	                         &r) == 0 &&
	              r.status == 200,
	      "PUT /v1/pkg/cache/config (100 MiB)");
	if (r.json != NULL)
		CHECK(cache_json_long(r.json, "max_bytes") == 104857600L, "cache cap updated to 100 MiB");
	cix_response_free(&r);

	/* --- scenario 5: LRU eviction -- a cap smaller than the existing
	 * cached entry forces it out when a second, distinct package is
	 * cached. --- */
	{
		char tarball2[512], sha2562[128], source_url2[600];

		if (stage_source_tarball(scratch_dir, "cachetest2", "1.0", tarball2, sizeof(tarball2),
		                          sha2562, sizeof(sha2562)) == 0) {
			snprintf(source_url2, sizeof(source_url2), "%s", test_http_src(tarball2));
			CHECK(publish_hello_recipe(&client, "cachetest2", "1.0", source_url2, sha2562) ==
			              0,
			      "write cachetest2 recipe");
		}

		/* Cap small enough that only one tiny compiled-hello artifact
		 * fits at a time (~a few KB each), forcing the older
		 * cachetest-1.0 entry to be evicted once cachetest2 is cached. */
		memset(&r, 0, sizeof(r));
		/*
		 * 2048, not 4096. The cap has to admit exactly one artifact and
		 * refuse the second, and the artifacts got smaller: fixture
		 * recipes compile with tcc now rather than the host's gcc
		 * (ADR-0209 -- tcc is what this project builds with, and what
		 * the seeded floor actually contains). A tcc-built hello packs
		 * to ~1.1 KB against gcc's ~2.3 KB, so two of them fit under
		 * 4096 and nothing was ever evicted -- the test passed on
		 * arithmetic that no longer held. Measured, not guessed.
		 */
		CHECK(cix_client_request(&client, "PUT", "/v1/pkg/cache/config", "{\"max_bytes\":2048}",
		                         &r) == 0 &&
		              r.status == 200,
		      "PUT /v1/pkg/cache/config (tiny cap, forces eviction)");
		cix_response_free(&r);

		memset(&r, 0, sizeof(r));
		CHECK(cix_client_request(&client, "POST", "/v1/pkg/install",
		                         "{\"name\":\"cachetest2\",\"image\":\"imgC\"}", &r) == 0 &&
		              r.status == 202,
		      "POST /v1/pkg/install cachetest2@imgC");
		cix_response_free(&r);
		CHECK(wait_for_pkg_state(&client, "cachetest2", "imgC", "installed", 300) == 0,
		      "cachetest2@imgC reaches state=installed");

		/*
		 * The eviction is the walk's, so the walk that saw cachetest2
		 * has to have run before the total or the evicted file can be
		 * checked. current_bytes <= 2048 does not say that: the walk
		 * before cachetest2 was stored already read ~1.1 KB, so it is
		 * true on that stale walk too, and compile probe 0.2.57-734
		 * found cachetest-1.0 still on disk that way. artifact_cached
		 * reads the same walk (ADR-0377), so cachetest2 showing as
		 * cached means the walk that evicts has landed. Up to 40 s, for
		 * wait_cache_field()'s reason.
		 */
		{
			int w;

			for (w = 0; w < 160; w++) {
				const struct json_value *v;
				int cached;

				memset(&r, 0, sizeof(r));
				cached = cix_client_request(&client, "GET", "/v1/pkg/cachetest2@imgC", NULL,
				                            &r) == 0 &&
				         r.status == 200 && r.json != NULL &&
				         (v = json_object_get(r.json, "artifact_cached")) != NULL &&
				         v->type == JSON_BOOL && v->u.boolean;
				cix_response_free(&r);
				if (cached)
					break;
				usleep(250000);
			}
		}
		memset(&r, 0, sizeof(r));
		CHECK(cix_client_request(&client, "GET", "/v1/pkg/cache", NULL, &r) == 0 && r.status == 200,
		      "GET /v1/pkg/cache (after LRU eviction)");
		if (r.json != NULL) {
			long total = cache_json_long(r.json, "current_bytes");

			CHECK(total <= 2048, "cache stays under its own tiny configured cap after eviction");
		}
		cix_response_free(&r);

		{
			char old_cache_tarball[PATH_MAX];

			snprintf(old_cache_tarball, sizeof(old_cache_tarball), "%s/cachetest-1.0-1.cixpkg",
			         g_cache_dir);
			CHECK(access(old_cache_tarball, F_OK) != 0,
			      "the older cachetest-1.0 cache entry was actually evicted");
		}
	}

	/* Restore a real cap before the artifact-server scenarios below. */
	memset(&r, 0, sizeof(r));
	CHECK(cix_client_request(&client, "PUT", "/v1/pkg/cache/config", "{\"max_bytes\":104857600}",
	                         &r) == 0 &&
	              r.status == 200,
	      "PUT /v1/pkg/cache/config (restore 100 MiB before artifact scenarios)");
	cix_response_free(&r);

	/* --- scenario 6b (ADR-0382): the source cache. Scenario 5 evicted
	 * cachetest-1.0's artifact and scenario 3 deleted its source tarball,
	 * so a fresh build of cachetest can only get its source from the
	 * source cache, which kept it when scenario 2's real build verified
	 * it. Scenario 6 below then clears both caches, so what this stores
	 * is gone before scenario 7 counts the artifact cache. --- */
	memset(&r, 0, sizeof(r));
	CHECK(cix_client_request(&client, "POST", "/v1/pkg/install",
	                         "{\"name\":\"cachetest\",\"image\":\"imgF\"}", &r) == 0 &&
	              r.status == 202,
	      "POST /v1/pkg/install cachetest@imgF (no artifact, no source tarball)");
	cix_response_free(&r);
	CHECK(wait_for_pkg_state(&client, "cachetest", "imgF", "installed", 300) == 0,
	      "ADR-0382: cachetest@imgF builds from the source cache, its tarball long gone");
	memset(&r, 0, sizeof(r));
	CHECK(cix_client_request(&client, "GET",
	                         "/v1/system/logs?source=cixd&regex=came%20from%20the%20source%20cache",
	                         NULL, &r) == 0 &&
	              r.status == 200 && r.body != NULL && strstr(r.body, "cachetest") != NULL,
	      "ADR-0382: the build says its source came from the source cache");
	cix_response_free(&r);
	wait_cache_field(&client, "source_entry_count", CACHE_GT, 0);
	memset(&r, 0, sizeof(r));
	CHECK(cix_client_request(&client, "GET", "/v1/pkg/cache", NULL, &r) == 0 && r.status == 200 &&
	              r.json != NULL && cache_json_long(r.json, "source_entry_count") >= 1 &&
	              cache_json_long(r.json, "source_total_bytes") > 0,
	      "ADR-0382: GET /v1/pkg/cache reports the source cache");
	cix_response_free(&r);

	/* --- scenario 6c (#808): drop one source's files, not the whole cache.
	 * Three source-cache entries and one partial file a fetch left are
	 * written where the daemon keeps them. sha256 B goes by its hash, the
	 * partial file by its recipe, and cachetest's own entry (scenario 6b's)
	 * by its recipe; A and C must survive all three. --- */
	if (geteuid() != 0) {
		/* Test boxes run unprivileged by design (IT, 2026-12-20); the
		 * cix-root image build's selftest runs this scenario as root. */
		printf("scenario 6c (#808): skipped: needs root\n");
	} else {
		char sha_a[65], sha_b[65], sha_c[65];
		char dir_src[PATH_MAX], dir_cache[PATH_MAX], p[PATH_MAX], q[PATH_MAX];
		char req[300];
		int k;

		for (k = 0; k < 64; k++) {
			sha_a[k] = 'a';
			sha_b[k] = 'b';
			sha_c[k] = 'c';
		}
		sha_a[64] = sha_b[64] = sha_c[64] = '\0';
		snprintf(dir_src, sizeof(dir_src), "%s/sources", g_pkg_state_dir);
		snprintf(dir_cache, sizeof(dir_cache), "%s/source-cache", g_pkg_state_dir);
		CHECK(run_cmd("mkdir -p %s %s && echo a > %s/%s && echo b > %s/%s && echo c > %s/%s && "
		              "echo part > %s/c0-droptest-1.0-1-0.src",
		              dir_src, dir_cache, dir_cache, sha_a, dir_cache, sha_b, dir_cache, sha_c,
		              dir_src) == 0,
		      "#808: write source-cache entries and a partial source file");

		memset(&r, 0, sizeof(r));
		CHECK(cix_client_request(&client, "DELETE", "/v1/pkg/cache/sources", NULL, &r) == 0 &&
		              r.status == 400,
		      "#808: selecting nothing is a 400");
		cix_response_free(&r);
		memset(&r, 0, sizeof(r));
		CHECK(cix_client_request(&client, "DELETE",
		                         "/v1/pkg/cache/sources?recipe=droptest&version=1.0-1&sha256=bbbb",
		                         NULL, &r) == 0 &&
		              r.status == 400,
		      "#808: selecting by recipe and sha256 together is a 400");
		cix_response_free(&r);

		snprintf(req, sizeof(req), "/v1/pkg/cache/sources?sha256=%s", sha_b);
		memset(&r, 0, sizeof(r));
		CHECK(cix_client_request(&client, "DELETE", req, NULL, &r) == 0 && r.status == 200 &&
		              r.body != NULL && strstr(r.body, sha_b) != NULL &&
		              strstr(r.body, "\"cached\"") != NULL,
		      "#808: dropping by sha256 answers the entry it removed");
		cix_response_free(&r);
		snprintf(p, sizeof(p), "%s/%s", dir_cache, sha_b);
		snprintf(q, sizeof(q), "%s/%s", dir_cache, sha_a);
		CHECK(access(p, F_OK) != 0 && access(q, F_OK) == 0,
		      "#808: only the entry named by its sha256 is gone");
		memset(&r, 0, sizeof(r));
		CHECK(cix_client_request(&client, "DELETE", req, NULL, &r) == 0 && r.status == 404,
		      "#808: dropping what is no longer there is a 404");
		cix_response_free(&r);

		memset(&r, 0, sizeof(r));
		CHECK(cix_client_request(&client, "DELETE",
		                         "/v1/pkg/cache/sources?recipe=droptest&version=1.0-1", NULL,
		                         &r) == 0 &&
		              r.status == 200 && r.body != NULL &&
		              strstr(r.body, "c0-droptest-1.0-1-0.src") != NULL &&
		              strstr(r.body, "\"fetched\"") != NULL,
		      "#808: dropping by recipe answers the partial file it removed");
		cix_response_free(&r);
		snprintf(p, sizeof(p), "%s/c0-droptest-1.0-1-0.src", dir_src);
		snprintf(q, sizeof(q), "%s/%s", dir_cache, sha_c);
		CHECK(access(p, F_OK) != 0 && access(q, F_OK) == 0,
		      "#808: the partial file is gone and an unrelated entry is not");

		memset(&r, 0, sizeof(r));
		CHECK(cix_client_request(&client, "DELETE",
		                         "/v1/pkg/cache/sources?recipe=cachetest&version=1.0-1", NULL,
		                         &r) == 0 &&
		              r.status == 200 && r.body != NULL && strstr(r.body, sha256) != NULL,
		      "#808: dropping by recipe also removes the source-cache entry its source declares");
		cix_response_free(&r);
		snprintf(p, sizeof(p), "%s/%s", dir_cache, sha256);
		snprintf(q, sizeof(q), "%s/%s", dir_cache, sha_a);
		CHECK(access(p, F_OK) != 0 && access(q, F_OK) == 0,
		      "#808: cachetest's entry is gone and the others stay");
	}

	/* --- scenario 6d (#848): a source cache of more than 4096 files is
	 * counted whole and evicted down to its cap. The walk used to stop at
	 * 4096, so what was past it was never counted and never removed. ---
	 */
	if (geteuid() != 0) {
		printf("scenario 6d (#848): skipped: needs root\n");
	} else {
		char dir_cache[PATH_MAX], p[PATH_MAX];
		int k, wrote = 1;

		snprintf(dir_cache, sizeof(dir_cache), "%s/source-cache", g_pkg_state_dir);
		for (k = 0; k < 5000; k++) {
			FILE *f;

			snprintf(p, sizeof(p), "%s/%064d", dir_cache, k);
			f = fopen(p, "w");
			if (f == NULL || fputs("0123456789", f) == EOF)
				wrote = 0;
			if (f != NULL && fclose(f) != 0)
				wrote = 0;
		}
		CHECK(wrote, "#848: write 5000 source-cache entries of 10 bytes");
		wait_cache_field(&client, "source_entry_count", CACHE_GT, 4999);
		memset(&r, 0, sizeof(r));
		CHECK(cix_client_request(&client, "GET", "/v1/pkg/cache", NULL, &r) == 0 &&
		              r.status == 200 && r.json != NULL &&
		              cache_json_long(r.json, "source_entry_count") >= 5000 &&
		              cache_json_long(r.json, "source_total_bytes") >= 50000,
		      "#848: every source is counted, not the first 4096");
		cix_response_free(&r);

		memset(&r, 0, sizeof(r));
		CHECK(cix_client_request(&client, "PUT", "/v1/pkg/cache/config",
		                         "{\"source_max_bytes\":1000}", &r) == 0 &&
		              r.status == 200,
		      "#848: lower source_max_bytes to 1000");
		cix_response_free(&r);
		wait_cache_field(&client, "source_total_bytes", CACHE_LE, 1000);
		memset(&r, 0, sizeof(r));
		CHECK(cix_client_request(&client, "GET", "/v1/pkg/cache", NULL, &r) == 0 &&
		              r.status == 200 && r.json != NULL &&
		              cache_json_long(r.json, "source_total_bytes") <= 1000 &&
		              cache_json_long(r.json, "source_entry_count") <= 100,
		      "#848: the walk evicts down to the cap, however many files there are");
		cix_response_free(&r);
		memset(&r, 0, sizeof(r));
		CHECK(cix_client_request(&client, "PUT", "/v1/pkg/cache/config",
		                         "{\"source_max_bytes\":8589934592}", &r) == 0 &&
		              r.status == 200,
		      "#848: restore source_max_bytes");
		cix_response_free(&r);
	}

	/* --- scenario 6e (ADR-0430): a recipe that names its project's own
	 * lockfile. cixd asks cbs what the lockfile pins, takes the crate from
	 * the source cache (a build container's daemon has no network), and
	 * the build finds it unpacked. A git dependency is refused by name. --- */
	if (geteuid() != 0) {
		printf("scenario 6e (ADR-0430): skipped: needs root\n");
	} else {
		static const char lock_item[] = "    lock \"cargo\" {\n"
		                                "        source \"%s\"\n"
		                                "        file \"%s-${version}/Cargo.lock\"\n"
		                                "        into \"${build}/vendor\"\n"
		                                "    }\n";
		static const char lock_install[] =
		    "        mkdir \"${dest}/usr/share/locked\" parents\n"
		    "        copy \"${build}/vendor/onecrate-1.0.0/Cargo.toml\" to "
		    "\"${dest}/usr/share/locked/crate.toml\"\n"
		    "        copy \"${build}/vendor.config.toml\" to "
		    "\"${dest}/usr/share/locked/config.toml\"\n";
		char crate[PATH_MAX], crate_sha[128], project[PATH_MAX], project_sha[128];
		char item[512], entry[512], locked_url[600];
		const char *err;

		snprintf(crate, sizeof(crate), "%s/onecrate-1.0.0.crate", scratch_dir);
		CHECK(run_cmd("mkdir -p '%s/onecrate-1.0.0' && echo '[package]' > "
		              "'%s/onecrate-1.0.0/Cargo.toml' && tar -cf '%s' -C '%s' onecrate-1.0.0",
		              scratch_dir, scratch_dir, crate, scratch_dir) == 0 &&
		              compute_file_sha256(crate, crate_sha, sizeof(crate_sha)) == 0 &&
		              run_cmd("mkdir -p '%s/source-cache' && cp '%s' '%s/source-cache/%s'",
		                      g_pkg_state_dir, crate, g_pkg_state_dir, crate_sha) == 0,
		      "ADR-0430: a crate archive in the source cache");

		snprintf(entry, sizeof(entry),
		         "[[package]]\nname = \"onecrate\"\nversion = \"1.0.0\"\n"
		         "source = \"registry+https://github.com/rust-lang/crates.io-index\"\n"
		         "checksum = \"%s\"\n",
		         crate_sha);
		CHECK(stage_lock_project(scratch_dir, "lockproj", entry, project, sizeof(project),
		                         project_sha, sizeof(project_sha)) == 0,
		      "ADR-0430: a project whose lockfile pins that crate");
		snprintf(item, sizeof(item), lock_item, "lockproj", "lockproj");
		snprintf(locked_url, sizeof(locked_url), "%s", test_http_src(project));
		CHECK(publish_cpdl_recipe(&client, "lockproj", "1.0", locked_url, project_sha, item,
		                          "        run \"true\" {\n        }\n", lock_install) == 0,
		      "ADR-0430: publish a recipe that names the lockfile");
		memset(&r, 0, sizeof(r));
		CHECK(cix_client_request(&client, "POST", "/v1/pkg/install",
		                         "{\"name\":\"lockproj\",\"image\":\"imgF\"}", &r) == 0 &&
		              r.status == 202,
		      "ADR-0430: install it");
		cix_response_free(&r);
		CHECK(wait_for_pkg_state(&client, "lockproj", "imgF", "installed", 300) == 0,
		      "ADR-0430: it builds with the crate its lockfile pins, unpacked for it");
		memset(&r, 0, sizeof(r));
		CHECK(cix_client_request(&client, "GET",
		                         "/v1/system/logs?source=cixd&regex=its%20lockfile%20pins", NULL,
		                         &r) == 0 &&
		              r.status == 200 && r.body != NULL &&
		              strstr(r.body, "1 crate(s) its lockfile pins are here and verified, 1 of "
		                             "them from the source cache") != NULL,
		      "ADR-0430: the log says how many crates came, and from where");
		cix_response_free(&r);

		CHECK(stage_lock_project(scratch_dir, "lockgit",
		                         "[[package]]\nname = \"gitdep\"\nversion = \"1.0.0\"\n"
		                         "source = \"git+https://example.invalid/g.git?rev=abc#abc\"\n",
		                         project, sizeof(project), project_sha,
		                         sizeof(project_sha)) == 0,
		      "ADR-0430: a project whose lockfile pins a git dependency");
		snprintf(item, sizeof(item), lock_item, "lockgit", "lockgit");
		snprintf(locked_url, sizeof(locked_url), "%s", test_http_src(project));
		CHECK(publish_cpdl_recipe(&client, "lockgit", "1.0", locked_url, project_sha, item,
		                          "        run \"true\" {\n        }\n", lock_install) == 0,
		      "ADR-0430: publish its recipe");
		memset(&r, 0, sizeof(r));
		CHECK(cix_client_request(&client, "POST", "/v1/pkg/install",
		                         "{\"name\":\"lockgit\",\"image\":\"imgF\"}", &r) == 0 &&
		              r.status == 202,
		      "ADR-0430: install it too");
		cix_response_free(&r);
		CHECK(wait_for_pkg_state(&client, "lockgit", "imgF", "failed", 60) == 0,
		      "ADR-0430: a git dependency stops the package");
		memset(&r, 0, sizeof(r));
		CHECK(cix_client_request(&client, "GET", "/v1/pkg/lockgit@imgF", NULL, &r) == 0 &&
		              r.status == 200 && (err = json_str_field(r.json, "error")) != NULL &&
		              strstr(err, "gitdep") != NULL,
		      "ADR-0430: and its error names that dependency");
		if (r.body != NULL && strstr(r.body, "gitdep") == NULL)
			fprintf(stderr, "      it said: %.400s\n", r.body);
		cix_response_free(&r);
	}

	/* --- scenario 6: cache-clear, both caches (ADR-0382) --- */
	memset(&r, 0, sizeof(r));
	CHECK(cix_client_request(&client, "DELETE", "/v1/pkg/cache", NULL, &r) == 0 && r.status == 204,
	      "DELETE /v1/pkg/cache");
	cix_response_free(&r);
	wait_cache_field(&client, "entry_count", CACHE_EQ, 0);
	wait_cache_field(&client, "source_entry_count", CACHE_EQ, 0);
	memset(&r, 0, sizeof(r));
	CHECK(cix_client_request(&client, "GET", "/v1/pkg/cache", NULL, &r) == 0 && r.status == 200,
	      "GET /v1/pkg/cache (after clear)");
	if (r.json != NULL) {
		CHECK(cache_json_long(r.json, "entry_count") == 0, "cache is empty after clear");
		CHECK(cache_json_long(r.json, "source_entry_count") == 0,
		      "ADR-0382: the source cache is empty after the clear too");
	}
	cix_response_free(&r);

	/* --- scenario 7: network artifact-fetch tier -- a recipe with an
	 * approved artifact_sha256, an intentionally-broken source,
	 * and a real artifact server: install must succeed via the
	 * artifact, never touching the broken source at all. --- */
	{
		char artifact_stage_dir[PATH_MAX];
		char artifact_bin_dir[PATH_MAX];
		char artifact_c[PATH_MAX], artifact_bin[PATH_MAX];
		char artifact_pkg[PATH_MAX], cix_pkg[PATH_MAX], output_pkg[2][PATH_MAX];
		char artifact_sha[128], cix_sha[128], output_sha[2][128];
		int ok = 1;

		snprintf(artifact_stage_dir, sizeof(artifact_stage_dir), "%s/artifact-serve", scratch_dir);
		snprintf(artifact_bin_dir, sizeof(artifact_bin_dir), "%s/stage/usr/bin", artifact_stage_dir);
		if (run_cmd("mkdir -p '%s'", artifact_bin_dir) != 0)
			ok = 0;
		snprintf(artifact_c, sizeof(artifact_c), "%s/art.c", scratch_dir);
		{
			FILE *f = fopen(artifact_c, "w");

			if (f == NULL) {
				ok = 0;
			} else {
				fputs("#include <stdio.h>\nint main(void){printf(\"hello from "
				      "artifact\\n\");return 0;}\n",
				      f);
				fclose(f);
			}
		}
		snprintf(artifact_bin, sizeof(artifact_bin), "%s/artifacttest", artifact_bin_dir);
		if (run_cmd("gcc -o '%s' '%s'", artifact_bin, artifact_c) != 0)
			ok = 0;

		if (ok) {
			/* A .cixpkg written by cbs, the only artifact format there
			 * is (cix#569), named <name>-<version>-<release>-<arch>. */
			snprintf(artifact_pkg, sizeof(artifact_pkg), "%s/artifacttest-1.0-1-%s.cixpkg",
			         artifact_stage_dir, host_arch());
			if (run_cmd("cbs package '%s/stage' --name artifacttest --version 1.0 --release 1 "
			            "--arch %s --output '%s' >/dev/null",
			            artifact_stage_dir, host_arch(), artifact_pkg) != 0)
				ok = 0;
		}
		if (ok && compute_file_sha256(artifact_pkg, artifact_sha, sizeof(artifact_sha)) != 0)
			ok = 0;

		CHECK(ok, "stage artifact-server fixture (compiled binary + cixpkg)");

		if (ok) {
			http_pid = start_http_server(artifact_stage_dir);
			CHECK(http_pid > 0, "start artifact http.server");
			usleep(300000);

			{
				char artifact_url[256], put_body[512];

				snprintf(artifact_url, sizeof(artifact_url), "http://127.0.0.1:%d", g_http_port);
				/*
				 * ADR-0324 step B: two repositories, the first one
				 * unreachable (port 9, discard). The install below can
				 * only succeed through the artifact tier, so reaching
				 * `installed` proves the list is walked past a miss to
				 * the next repository rather than giving up on the first.
				 */
				memset(&r, 0, sizeof(r));
				CHECK(cix_client_request(&client, "POST", "/v1/pkg/repositories",
				                         "{\"name\":\"unreachable\","
				                         "\"url\":\"http://127.0.0.1:9\"}",
				                         &r) == 0 &&
				              r.status == 201,
				      "POST /v1/pkg/repositories (an unreachable first mirror)");
				cix_response_free(&r);
				snprintf(put_body, sizeof(put_body), "{\"name\":\"stage\",\"url\":\"%s\"}",
				         artifact_url);
				memset(&r, 0, sizeof(r));
				CHECK(cix_client_request(&client, "POST", "/v1/pkg/repositories", put_body, &r) ==
				              0 &&
				              r.status == 201,
				      "POST /v1/pkg/repositories (the mirror that has it)");
				cix_response_free(&r);
			}

			CHECK(publish_approved_recipe(&client, "artifacttest", artifact_sha, NULL, NULL, 0) == 0,
			      "publish artifacttest (unfetchable source, approved artifact)");

			memset(&r, 0, sizeof(r));
			CHECK(cix_client_request(&client, "POST", "/v1/pkg/install",
			                         "{\"name\":\"artifacttest\",\"image\":\"imgD\"}", &r) == 0 &&
			              r.status == 202,
			      "POST /v1/pkg/install artifacttest@imgD (artifact tier, broken source)");
			cix_response_free(&r);
			CHECK(wait_for_pkg_state(&client, "artifacttest", "imgD", "installed", 300) == 0,
			      "artifacttest@imgD reaches state=installed via the artifact tier");

			wait_cache_field(&client, "entry_count", CACHE_EQ, 1);
			memset(&r, 0, sizeof(r));
			CHECK(cix_client_request(&client, "GET", "/v1/pkg/cache", NULL, &r) == 0 &&
			              r.status == 200,
			      "GET /v1/pkg/cache (after artifact-tier install)");
			if (r.json != NULL)
				CHECK(cache_json_long(r.json, "entry_count") == 1,
				      "the verified artifact was promoted into the local cache");
			cix_response_free(&r);

			/*
			 * ---- an output-bearing recipe's siblings come with it ----
			 *
			 * An artifact hit skips the build container entirely (#144).
			 * A recipe with outputs is one build, so the outputs' copies
			 * are taken from the repository with the main package's and
			 * cached beside it (cache_sibling_outputs()).
			 *
			 * This case used to install `cix` as a hostbuild and check
			 * that the hostbuild asked for the bootroot assembly
			 * (ADR-0057). Since ADR-0380 release B nothing hostbuilds
			 * cix: a release reaches the root as cix-root's rolling cixd,
			 * and a hostbuild named cix is refused. So the case installs
			 * cix into an image, as the drain does, and checks the refusal.
			 */
			{
				/* The same tree, packaged as `cix` under the name the
				 * daemon will ask for: <base>/<name>-<version>-<arch>.cixpkg. */
				snprintf(cix_pkg, sizeof(cix_pkg), "%s/cix-1.0-1-%s.cixpkg",
				         artifact_stage_dir, host_arch());
				CHECK(run_cmd("cbs package '%s/stage' --name cix --version 1.0 --release 1 "
				              "--arch %s --output '%s' >/dev/null",
				              artifact_stage_dir, host_arch(), cix_pkg) == 0 &&
				          compute_file_sha256(cix_pkg, cix_sha, sizeof(cix_sha)) == 0,
				      "package the cix artifact under its own name");

				/* ADR-0367, ADR-0371: the root takes /usr/bin/cixctl from the
				 * cixctl package and /bin/cixd from the cixd package the
				 * same cix build produced, so the recipe declares both
				 * outputs, and a repository copy of cix counts only when
				 * both copies come with it. The same tree serves; only
				 * the name and approval matter. */
				{
					static const char *const outs[2] = { "cixctl", "cixd" };
					const char *shas[2];
					int o;

					for (o = 0; o < 2; o++) {
						snprintf(output_pkg[o], sizeof(output_pkg[o]),
						         "%s/%s-1.0-1-%s.cixpkg", artifact_stage_dir, outs[o],
						         host_arch());
						CHECK(run_cmd("cbs package '%s/stage' --name %s --version 1.0 "
						              "--release 1 --arch %s --output '%s' >/dev/null",
						              artifact_stage_dir, outs[o], host_arch(),
						              output_pkg[o]) == 0 &&
						          compute_file_sha256(output_pkg[o], output_sha[o],
						                              sizeof(output_sha[o])) == 0,
						      "package an output's artifact under its own name");
						shas[o] = output_sha[o];
					}
					CHECK(publish_approved_recipe(&client, "cix", cix_sha, outs, shas, 2) == 0,
					      "publish a cix recipe, with its cixctl and cixd outputs, served "
					      "only by the artifact tier");
				}

				/* ADR-0380: a hostbuild named cix is a second deploy
				 * route, and is refused naming the ADR. */
				memset(&r, 0, sizeof(r));
				CHECK(cix_client_request(&client, "POST", "/v1/pkg/hostbuild",
				                         "{\"name\":\"cix\"}",
				                         &r) == 0 &&
				              r.status == 400 && r.body != NULL &&
				              strstr(r.body, "ADR-0380") != NULL,
				      "POST /v1/pkg/hostbuild cix is refused (ADR-0380)");
				cix_response_free(&r);

				memset(&r, 0, sizeof(r));
				CHECK(cix_client_request(&client, "POST", "/v1/pkg/install",
				                         "{\"name\":\"cix\",\"image\":\"imgE\"}", &r) == 0 &&
				              r.status == 202,
				      "POST /v1/pkg/install cix@imgE (artifact tier, no build container)");
				cix_response_free(&r);

				CHECK(wait_for_pkg_state(&client, "cix", "imgE", "installed", 300) == 0,
				      "cix@imgE reaches state=installed from the artifact");

				wait_cache_field(&client, "entry_count", CACHE_EQ, 4);
				memset(&r, 0, sizeof(r));
				CHECK(cix_client_request(&client, "GET", "/v1/pkg/cache", NULL, &r) == 0 &&
				              r.status == 200 && r.json != NULL &&
				              cache_json_long(r.json, "entry_count") == 4,
				      "the cixctl and cixd siblings came from the repository with cix and "
				      "were cached (artifacttest, cix, cixctl, cixd)");
				if (r.status == 200 && r.body != NULL &&
				    (strstr(r.body, "\"cixctl\"") == NULL || strstr(r.body, "\"cixd\"") == NULL))
					fprintf(stderr, "  cache listing: %s\n", r.body);
				cix_response_free(&r);
			}

			stop_http_server(http_pid);
		}
	}

	/*
	 * ---- issue #129: a fresh build publishes itself ----
	 *
	 * The whole point: before this, a built artifact lived only in one
	 * box's local cache and nothing could retrieve it, so every other
	 * host rebuilt it from source. Here a real build must result in a
	 * real PUT arriving at the configured server, under exactly the
	 * name a puller will later ask for, carrying a digest that
	 * actually matches the bytes.
	 */
	{
		char push_dir[PATH_MAX];
		char pushed[PATH_MAX];
		char headers_path[PATH_MAX];
		char push_tarball[512];
		char source_url[600];
		char push_sha256[128];
		pid_t push_pid;
		int ok = 1;
		int i;

		snprintf(push_dir, sizeof(push_dir), "%s/pushed", scratch_dir);
		if (run_cmd("mkdir -p '%s'", push_dir) != 0)
			ok = 0;
		CHECK(ok, "create push receiver directory");

		if (ok && stage_source_tarball(scratch_dir, "pushtest", "1.0", push_tarball,
		                                sizeof(push_tarball), push_sha256,
		                                sizeof(push_sha256)) != 0)
			ok = 0;
		snprintf(source_url, sizeof(source_url), "%s", test_http_src(push_tarball));
		CHECK(ok, "stage pushtest source tarball");

		if (ok) {
			push_pid = start_push_server(push_dir);
			CHECK(push_pid > 0, "start push receiver");
			usleep(400000);

			{
				char put_body[640];

				snprintf(put_body, sizeof(put_body),
				         "{\"name\":\"pushcache\",\"url\":\"http://127.0.0.1:%d\","
				         "\"token\":\"tok-129\",\"push\":true}",
				         g_push_port);
				memset(&r, 0, sizeof(r));
				CHECK(cix_client_request(&client, "POST", "/v1/pkg/repositories", put_body,
				                         &r) == 0 &&
				              r.status == 201,
				      "POST /v1/pkg/repositories marked push");
				CHECK(r.body != NULL &&
				          strstr(r.body, "\"name\":\"pushcache\",\"url\":") != NULL &&
				          strstr(r.body, "\"token_set\":true,\"push\":true") != NULL,
				      "the repository reports push on and a token set");
				CHECK(r.body != NULL && strstr(r.body, "tok-129") == NULL,
				      "the token itself is never echoed back");
				cix_response_free(&r);
			}

			CHECK(publish_hello_recipe(&client, "pushtest", "1.0", source_url, push_sha256) == 0,
			      "publish pushtest recipe (real source -- must genuinely build)");

			memset(&r, 0, sizeof(r));
			CHECK(cix_client_request(&client, "POST", "/v1/pkg/install",
			                         "{\"name\":\"pushtest\",\"image\":\"imgD\"}", &r) == 0 &&
			              r.status == 202,
			      "POST /v1/pkg/install pushtest@imgD");
			cix_response_free(&r);
			CHECK(wait_for_pkg_state(&client, "pushtest", "imgD", "installed", 300) == 0,
			      "pushtest@imgD reaches state=installed via a real build");

			/* The push is asynchronous by design (it must never block
			 * the event loop), so the arrival is polled, not assumed. */
			snprintf(pushed, sizeof(pushed), "%s/pushtest-1.0-1-%s.cixpkg", push_dir, host_arch());
			snprintf(headers_path, sizeof(headers_path), "%s/pushtest-1.0-1-%s.cixpkg.headers",
			         push_dir, host_arch());
			for (i = 0; i < 100; i++) {
				if (access(headers_path, R_OK) == 0)
					break;
				usleep(200000);
			}
			CHECK(access(pushed, R_OK) == 0,
			      "the freshly built package arrived at the artifact server");

			if (access(pushed, R_OK) == 0) {
				char received_sha[65];
				char declared_sha[128] = { 0 };
				char auth_line[256] = { 0 };
				FILE *hf = fopen(headers_path, "r");

				if (hf != NULL) {
					if (fgets(auth_line, sizeof(auth_line), hf) != NULL)
						auth_line[strcspn(auth_line, "\r\n")] = '\0';
					if (fgets(declared_sha, sizeof(declared_sha), hf) != NULL)
						declared_sha[strcspn(declared_sha, "\r\n")] = '\0';
					fclose(hf);
				}
				CHECK(strcmp(auth_line, "Bearer tok-129") == 0,
				      "the push carried the configured bearer token");

				/* The digest must describe the bytes that actually
				 * arrived -- a header computed from anything else
				 * would make the receiver's corruption check
				 * meaningless. */
				CHECK(compute_file_sha256(pushed, received_sha, sizeof(received_sha)) == 0,
				      "hash the received artifact");
				CHECK(strcmp(declared_sha, received_sha) == 0,
				      "X-Cix-Sha256 matches the bytes that arrived");

				/* And it must be a real archive, not a truncated
				 * upload that merely hashed consistently.
				 *
				 * `cbs extract` rather than `gzip -t`: a CBS recipe
				 * publishes a .cixpkg (ADR-0307), which is CBS's own
				 * container and not a gzip stream. The tool that reads
				 * the format is the only honest validity check for it,
				 * and cixd itself verifies artifacts by forking this
				 * same command (ADR-0305). */
				CHECK(run_cmd("cbs extract '%s' --into '%s/pushcheck' >/dev/null 2>&1", pushed,
				               scratch_dir) == 0,
				      "the received artifact is a valid cixpkg");
			}

			/*
			 * A second install of the SAME package must not re-publish:
			 * it is a cache hit, so its bytes already came from here.
			 * Proven by removing the receiver's copy and confirming
			 * nothing puts it back.
			 */
			run_cmd("rm -f '%s' '%s'", pushed, headers_path);
			memset(&r, 0, sizeof(r));
			cix_client_request(&client, "DELETE", "/v1/pkg/pushtest@imgD", NULL, &r);
			cix_response_free(&r);
			memset(&r, 0, sizeof(r));
			CHECK(cix_client_request(&client, "POST", "/v1/pkg/install",
			                         "{\"name\":\"pushtest\",\"image\":\"imgD\"}", &r) == 0 &&
			              r.status == 202,
			      "POST /v1/pkg/install pushtest@imgD again (expect a cache hit)");
			cix_response_free(&r);
			CHECK(wait_for_pkg_state(&client, "pushtest", "imgD", "installed", 300) == 0,
			      "pushtest@imgD reinstalls from cache");
			usleep(1500000);
			CHECK(access(pushed, R_OK) != 0,
			      "a cache hit does NOT re-publish what it did not build");


			/*
			 * A hostbuild's artifact can be published on request.
			 *
			 * This is the gap that made "cix", "kernel" and
			 * isotools -- everything this platform actually builds
			 * for itself -- silently unpublishable on a real box,
			 * while ordinary source-built packages published
			 * themselves automatically and looked like proof the
			 * mechanism worked. Two distinct defects, both of
			 * which this exercises end to end:
			 *
			 * A hostbuild's artifact is a DIRECTORY assembled on
			 * this host, so nothing ever tarred it into the local
			 * cache the pusher reads from, and the push found
			 * nothing to send. And the publish endpoint only
			 * enqueued -- nothing pumps that queue except a
			 * completing build, so even a package WITH a tarball
			 * answered 202 and then sat there indefinitely.
			 *
			 * Deliberately asserts the bytes ARRIVE rather than
			 * that the request was accepted: 202 was exactly what
			 * the broken endpoint returned.
			 */
			{
				char hb_pushed[PATH_MAX];
				char hb_headers[PATH_MAX];
				char hb_tarball[512];
				char hb_sha256[128];
				int hb_ok = 1;

				if (hb_ok && stage_source_tarball(scratch_dir, "hbpush", "1.0", hb_tarball,
				                                   sizeof(hb_tarball), hb_sha256,
				                                   sizeof(hb_sha256)) != 0)
					hb_ok = 0;
				CHECK(hb_ok, "stage hbpush source tarball");

				if (hb_ok) {
					/* A hostbuild's own install puts its output at the
					 * root of the staged tree, not under usr/bin, so
					 * this one does not use publish_hello_recipe(). */
					hb_ok = publish_cpdl_recipe(
					                &client, "hbpush", "1.0", test_http_src(hb_tarball), hb_sha256, "",
					                "        cd \"${src}/hbpush/hbpush-1.0\" {\n"
					                "            run \"tcc\" {\n"
					                "                \"-o\" \"hello\" \"hello.c\"\n"
					                "            }\n"
					                "        }\n",
					                "        copy \"${src}/hbpush/hbpush-1.0/hello\" to "
					                "\"${dest}/hello\"\n") == 0;
					CHECK(hb_ok, "publish hbpush hostbuild recipe");
				}

				if (hb_ok) {
					memset(&r, 0, sizeof(r));
					CHECK(cix_client_request(&client, "POST", "/v1/pkg/hostbuild",
					                          "{\"name\":\"hbpush\"}",
					                          &r) == 0 &&
					              r.status == 202,
					      "POST /v1/pkg/hostbuild hbpush");
					cix_response_free(&r);
					if (wait_for_pkg_state(&client, "hbpush", "__hostbuild", "installed",
					                        300) != 0)
						hb_ok = 0;
					CHECK(hb_ok, "hbpush reaches state=installed as a hostbuild");
				}

				if (hb_ok) {
					/*
					 * `.cixpkg`, because a hostbuild now exports the
					 * format its recipe declares (#528, fixed).
					 *
					 * This assertion used to read `.tar.gz` and was
					 * the PROOF of that issue rather than an
					 * inconsistency: publish_hostbuild_artifact()
					 * named the destination through
					 * pkg_artifact_cache_path() ->
					 * cache_artifact_path_existing(), a reader whose
					 * fallback when nothing exists is
					 * .tar.gz -- and it only ever
					 * runs when nothing exists. The recipe's declared
					 * format never reached the call, so converting
					 * hbpush's recipe moved the VERSION here (1.0 ->
					 * 1.0-1) and left the suffix untouched.
					 *
					 * What closed it was cbs#247 landing `cbs
					 * package`, which writes a CIXPKG from a tree the
					 * caller assembled -- until then nothing could,
					 * which is why the export tarred unconditionally.
					 */
					snprintf(hb_pushed, sizeof(hb_pushed), "%s/hbpush-1.0-1-%s.cixpkg",
					         push_dir, host_arch());
					snprintf(hb_headers, sizeof(hb_headers),
					         "%s/hbpush-1.0-1-%s.cixpkg.headers", push_dir, host_arch());
					/* Nothing should have published it yet -- a
					 * hostbuild produces no cache tarball, which
					 * is the whole defect. */
					run_cmd("rm -f '%s' '%s'", hb_pushed, hb_headers);

					/*
					 * Retried while the daemon answers 409: the
					 * hostbuild's own automatic publish may still be
					 * exporting, and only one export runs at a time
					 * ("an export of X is already running").
					 *
					 * The race predates #528 and was invisible
					 * because the export was targz_run() over a tiny
					 * tree and finished inside the round trip.
					 * `cbs package` writes a manifest and digests,
					 * so the slot is genuinely still held and this
					 * failed on its first run.
					 */
					{
						int hb_posted = 0;
						int hb_try;

						for (hb_try = 0; hb_try < 200; hb_try++) {
							memset(&r, 0, sizeof(r));
							if (cix_client_request(&client, "POST",
							                        "/v1/pkg/hbpush/artifact/publish", "",
							                        &r) != 0) {
								cix_response_free(&r);
								break;
							}
							if (r.status == 202) {
								hb_posted = 1;
								cix_response_free(&r);
								break;
							}
							if (r.status != 409) {
								cix_response_free(&r);
								break;
							}
							cix_response_free(&r);
							usleep(100000);
						}
						CHECK(hb_posted, "POST /v1/pkg/hbpush/artifact/publish accepted");
					}

					for (i = 0; i < 150; i++) {
						if (access(hb_headers, R_OK) == 0)
							break;
						usleep(200000);
					}
					CHECK(access(hb_pushed, R_OK) == 0,
					      "the hostbuild artifact actually arrived at the "
					      "artifact server");
					/* cbs extract, the way pushtest's already is: a
					 * hostbuild export is a CIXPKG now (#528), so the
					 * engine that writes it is the one that reads it
					 * back. `gzip -t` here was the old shape. */
					CHECK(run_cmd("cbs extract '%s' --into '%s/hbcheck' >/dev/null 2>&1",
					              hb_pushed, scratch_dir) == 0,
					      "the published hostbuild artifact is a valid cixpkg");
				}
			}

			kill(push_pid, SIGTERM);
			waitpid(push_pid, NULL, 0);
		}
	}

	CHECK(test_assert_no_drift(&client, NULL) == 0,
	      "nothing this test changed went unannounced (ADR-0339)");
	stop_daemon(daemon_pid);
	test_data_dir_cleanup(g_data_dir);
	run_cmd("rm -rf '%s'", scratch_dir);

	if (g_failures > 0) {
		fprintf(stderr, "test_pkg_cache: %d failure(s)\n", g_failures);
		return 1;
	}
	fprintf(stderr, "test_pkg_cache: OK\n");
	return 0;
}
