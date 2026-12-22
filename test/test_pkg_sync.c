/*
 * Proves Part 2 of the pkg/ redesign (task #767, ADR-0121) end to end:
 * the recipe sources API (ADR-0324: partial updates, a token never
 * echoed back) and POST/GET /v1/pkg/sync (async fetch + merge/additive
 * recipe import). Kept hermetic like test_pkg.c's own fetch tests: the
 * shared loopback server (test_image_fixture.c) stands in for a gitea
 * instance, serving a hand-built tarball at the exact path
 * build_sync_fetch_request()'s
 * own gitea branch computes (/api/v1/repos/<owner>/<repo>/archive/
 * <ref>.tar.gz) -- the real curl subprocess and real tar-extraction
 * code paths run unmocked, only the forge itself is a stand-in.
 */
#include "httpclient.h"
#include "json.h"
#include "persist.h"
#include "recipe_format.h"
#include "test_image_fixture.h"
#include "test_drift.h"

#include <limits.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

#define TEST_PORT 7647
#define PORT_ARG "--port=7647"
static int g_http_port; /* assigned by test_http_server_start() */

static char g_data_dir[PATH_MAX];
static char g_pkg_state_dir[PATH_MAX];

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

/* Serves scratch_dir/api/v1/repos/... as a stand-in gitea REST archive
 * endpoint -- plain static file serving matches exactly since
 * build_sync_fetch_request()'s gitea branch computes a fixed path. */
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

/* Builds <scratch>/api/v1/repos/testowner/testrepo/archive/master.tar.gz,
 * a real git-archive-shaped tarball (single top-level "testrepo-master/"
 * prefix) containing one package recipe at
 * recipes/package/synctest@1.0-1.cbs and one image recipe at
 * recipes/image/synctest-image@1.0.0.json (#505's flat layout,
 * ADR-0149's unified
 * layout) -- also stages a stale, lower-versioned image recipe
 * directory (0.9.0) alongside the real one to prove sync picks the
 * highest version per name, the same selection rule find_recipe_path()
 * already uses for an unpinned package install. */
static int stage_fixture_archive(const char *scratch_dir)
{
	char stage_dir[PATH_MAX], recipe_dir[PATH_MAX], recipe_path[PATH_MAX];
	char image_dir[PATH_MAX], image_path[PATH_MAX];
	char stale_image_dir[PATH_MAX], stale_image_path[PATH_MAX];
	char archive_dir[PATH_MAX], archive_path[PATH_MAX];
	FILE *f;

	snprintf(stage_dir, sizeof(stage_dir), "%s/stage/testrepo-master", scratch_dir);
	/* #505: the repository layout is flat -- one file per recipe,
	 * "<name>@<version>.<ext>" -- so the synthetic repo this test
	 * builds has to be flat too, or it would be testing a shape the
	 * sync walker no longer reads. */
	snprintf(recipe_dir, sizeof(recipe_dir), "%s/recipes/package", stage_dir);
	if (run_cmd("mkdir -p '%s'", recipe_dir) != 0)
		return -1;

	/* CPDL: shell recipes do not exist (cix#569). Published by the sync
	 * through `cbs explain` like any other recipe, so it has to be a
	 * whole, valid one; the source is never fetched. */
	snprintf(recipe_path, sizeof(recipe_path), "%s/synctest@1.0-1.cbs", recipe_dir);
	f = fopen(recipe_path, "w");
	if (f == NULL)
		return -1;
	fprintf(f,
	        "package \"synctest\" {\n"
	        "    version \"1.0\"\n"
	        "    release 1\n"
	        "    format \"cixpkg\"\n"
	        "\n"
	        "    sources {\n"
	        "        main \"synctest\" {\n"
	        "            url \"%s\"\n"
	        "            sha256 \"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\"\n"
	        "        }\n"
	        "    }\n"
	        "\n"
	        "    requires {\n"
	        "        build {\n"
	        "            tool \"bash\"\n"
	        "        }\n"
	        "    }\n"
	        "\n"
	        "    build {\n"
	        "        run \"true\" {\n"
	        "        }\n"
	        "    }\n"
	        "\n"
	        "    install {\n"
	        "        mkdir \"${dest}/usr/share/synctest\" parents\n"
	        "    }\n"
	        "}\n",
	        test_http_src("/nonexistent/synctest-1.0.tar"));
	fclose(f);

	/* #505: flat here too. Two versions of one image recipe, so the
	 * walk's "highest version wins" rule still has something to
	 * choose between -- which is the whole point of this pair. */
	snprintf(stale_image_dir, sizeof(stale_image_dir), "%s/recipes/image", stage_dir);
	if (run_cmd("mkdir -p '%s'", stale_image_dir) != 0)
		return -1;
	snprintf(stale_image_path, sizeof(stale_image_path), "%s/synctest-image@0.9.0.json",
	         stale_image_dir);
	f = fopen(stale_image_path, "w");
	if (f == NULL)
		return -1;
	fprintf(f, "{\"image\": \"synctest-image\", \"version\": \"0.9.0\", \"packages\": "
	           "[{\"package\": \"synctest\", \"mode\": \"pinned\", \"version\": \"0.9-1\"}]}\n");
	fclose(f);

	snprintf(image_dir, sizeof(image_dir), "%s/recipes/image", stage_dir);
	if (run_cmd("mkdir -p '%s'", image_dir) != 0)
		return -1;
	snprintf(image_path, sizeof(image_path), "%s/synctest-image@1.0.0.json", image_dir);
	f = fopen(image_path, "w");
	if (f == NULL)
		return -1;
	fprintf(f, "{\"image\": \"synctest-image\", \"version\": \"1.0.0\", \"packages\": "
	           "[{\"package\": \"synctest\", \"mode\": \"rolling\", \"version\": \"1.0-1\"}]}\n");
	fclose(f);

	snprintf(archive_dir, sizeof(archive_dir), "%s/api/v1/repos/testowner/testrepo/archive",
	         scratch_dir);
	if (run_cmd("mkdir -p '%s'", archive_dir) != 0)
		return -1;
	snprintf(archive_path, sizeof(archive_path), "%s/master.tar.gz", archive_dir);

	return run_cmd("tar -C '%s/stage' -czf '%s' testrepo-master", scratch_dir, archive_path);
}

/* Polls GET /v1/pkg/sync until state leaves "running". */
static int poll_sync(const struct cix_client *c, struct cix_response *out)
{
	int i;

	for (i = 0; i < 100; i++) {
		const char *state;

		memset(out, 0, sizeof(*out));
		if (cix_client_request(c, "GET", "/v1/pkg/sync", NULL, out) != 0 || out->status != 200)
			return -1;
		state = json_str_field(out->json, "state");
		if (state == NULL || strcmp(state, "running") != 0) {
			/* The daemon's reason, when a sync did not succeed: the
			 * report said only "first sync succeeds" FAILED (cix-tests
			 * v2.57.251-1, 2026-09-23). */
			if (state != NULL && strcmp(state, "success") != 0) {
				const char *err = json_str_field(out->json, "error");

				fprintf(stderr, "    sync state %s: %s\n", state,
				        err != NULL ? err : "(no error field)");
			}
			return 0;
		}
		cix_response_free(out);
		usleep(100000);
	}
	return -1;
}

int main(void)
{
	pid_t daemon_pid, http_pid;
	struct cix_client client;
	struct cix_response r;
	char scratch_dir[] = "/tmp/cix_test_pkgsync_XXXXXX";
	char put_body[512];
	char repo_url[128];
	char recipe_check_path[PATH_MAX];
	char foreign_staged[PATH_MAX + 64], stale_staged[PATH_MAX + 64];
	char *content;
	size_t content_len;

	if (test_data_dir_create(g_data_dir, sizeof(g_data_dir)) != 0)
		return 1;
	snprintf(g_pkg_state_dir, sizeof(g_pkg_state_dir), "%s/rebuildable/pkg", g_data_dir);

	if (mkdtemp(scratch_dir) == NULL) {
		fprintf(stderr, "FAIL: mkdtemp\n");
		test_data_dir_cleanup(g_data_dir);
		return 1;
	}
	if (stage_fixture_archive(scratch_dir) != 0) {
		fprintf(stderr, "FAIL: could not stage fixture archive\n");
		test_data_dir_cleanup(g_data_dir);
		return 1;
	}

	http_pid = start_http_server(scratch_dir);
	if (http_pid < 0) {
		test_data_dir_cleanup(g_data_dir);
		return 1;
	}
	usleep(300000); /* give http.server a moment to bind before curl hits it */

	/* #825: left by a publisher killed part way, before this start. */
	snprintf(stale_staged, sizeof(stale_staged),
	         "%s/recipes/.gone.recipe.new.99" PKG_RECIPE_CBS_SUFFIX, g_pkg_state_dir);
	CHECK(run_cmd("mkdir -p '%s/recipes' && echo stale > '%s'", g_pkg_state_dir, stale_staged) == 0,
	      "#825: a stale staging file");

	daemon_pid = start_daemon();
	if (daemon_pid < 0) {
		stop_http_server(http_pid);
		test_data_dir_cleanup(g_data_dir);
		return 1;
	}

	cix_client_init(&client, "127.0.0.1", TEST_PORT);
	if (wait_for_daemon(&client, 50) != 0) {
		fprintf(stderr, "FAIL: daemon never became healthy\n");
		kill(daemon_pid, SIGKILL);
		waitpid(daemon_pid, NULL, 0);
		stop_http_server(http_pid);
		test_data_dir_cleanup(g_data_dir);
		return 1;
	}

	/* --- scenario 1: fresh daemon, no source configured (ADR-0324) --- */
	memset(&r, 0, sizeof(r));
	CHECK(cix_client_request(&client, "GET", "/v1/pkg/sources", NULL, &r) == 0 && r.status == 200,
	      "GET /v1/pkg/sources (fresh)");
	CHECK(r.body != NULL && strstr(r.body, "\"sources\":[]") != NULL,
	      "a cleared test host has no sources");
	cix_response_free(&r);

	/* --- scenario 2: POST /v1/pkg/sync with nothing configured -> 400 --- */
	memset(&r, 0, sizeof(r));
	CHECK(cix_client_request(&client, "POST", "/v1/pkg/sync", NULL, &r) == 0 && r.status == 400,
	      "POST /v1/pkg/sync with no source configured must 400");
	cix_response_free(&r);

	/* --- scenario 3: a source, and partial updates of it --- */
	snprintf(repo_url, sizeof(repo_url), "http://127.0.0.1:%d/testowner/testrepo", g_http_port);
	snprintf(put_body, sizeof(put_body),
	         "{\"name\":\"test\",\"url\":\"%s\",\"kind\":\"gitea\",\"ref\":\"master\","
	         "\"token\":\"scratch-token\"}",
	         repo_url);
	memset(&r, 0, sizeof(r));
	CHECK(cix_client_request(&client, "POST", "/v1/pkg/sources", put_body, &r) == 0 &&
	              r.status == 201,
	      "POST /v1/pkg/sources (initial)");
	CHECK(r.body != NULL && strstr(r.body, repo_url) != NULL &&
	              strstr(r.body, "\"kind\":\"gitea\"") != NULL &&
	              strstr(r.body, "\"token_set\":true") != NULL,
	      "the source is listed with its url, kind and token_set");
	CHECK(r.body != NULL && strstr(r.body, "scratch-token") == NULL,
	      "the raw token is never echoed back");
	cix_response_free(&r);

	/* Partial update: only the ref; url and token are left as they were. */
	memset(&r, 0, sizeof(r));
	CHECK(cix_client_request(&client, "PUT", "/v1/pkg/sources/test", "{\"ref\":\"main\"}", &r) ==
	                      0 &&
	              r.status == 200,
	      "PUT /v1/pkg/sources/test (partial: ref only)");
	CHECK(r.body != NULL && strstr(r.body, repo_url) != NULL &&
	              strstr(r.body, "\"ref\":\"main\"") != NULL &&
	              strstr(r.body, "\"token_set\":true") != NULL,
	      "url and token untouched by a partial update, ref applied");
	cix_response_free(&r);

	/* An explicit empty token clears it. */
	memset(&r, 0, sizeof(r));
	CHECK(cix_client_request(&client, "PUT", "/v1/pkg/sources/test", "{\"token\":\"\"}", &r) == 0 &&
	              r.status == 200,
	      "PUT /v1/pkg/sources/test (clear token)");
	CHECK(r.body != NULL && strstr(r.body, "\"token_set\":false") != NULL,
	      "token_set false after an explicit clear");
	cix_response_free(&r);

	/*
	 * No "disable the periodic timer" step here any more: there is no
	 * periodic sync timer to race the explicit POSTs below. Nothing
	 * syncs unless a schedule says so (ADR-0257).
	 */
	/* --- scenario 4: real fetch + merge against the stand-in http server --- */
	/*
	 * Name the ref the fixture archive is staged under. Scenario 3's
	 * partial update left it at "main", so every sync below fetched
	 * archive/main.tar.gz and 404'd against the staged master.tar.gz
	 * (probe-cix-testreport@5-1, 192.168.15.95, 2026-09-23).
	 */
	memset(&r, 0, sizeof(r));
	CHECK(cix_client_request(&client, "PUT", "/v1/pkg/sources/test", "{\"ref\":\"master\"}", &r) ==
	                      0 &&
	              r.status == 200,
	      "PUT /v1/pkg/sources/test (ref of the staged fixture archive)");
	cix_response_free(&r);

	/*
	 * #669: the image the staged recipe describes exists before the
	 * sync, following its recipe and converging, so the sync applies
	 * the recipe -- in its helper child, whose own enqueue dies with
	 * it -- and the daemon's re-derivation afterwards must queue the
	 * converge. The staged entry is ROLLING and not installed, the case
	 * the re-derivation skipped.
	 */
	memset(&r, 0, sizeof(r));
	CHECK(cix_client_request(&client, "POST", "/v1/images", "{\"name\":\"synctest-image\"}",
	                         &r) == 0 &&
	              r.status == 201,
	      "POST /v1/images synctest-image");
	cix_response_free(&r);
	memset(&r, 0, sizeof(r));
	CHECK(cix_client_request(&client, "PUT", "/v1/images/synctest-image/policy",
	                         "{\"recipe\":\"follow\",\"apply\":\"converge\"}", &r) == 0 &&
	              r.status == 200,
	      "PUT /v1/images/synctest-image/policy follow/converge");
	cix_response_free(&r);

	snprintf(foreign_staged, sizeof(foreign_staged),
	         "%s/recipes/.synctest.recipe.new" PKG_RECIPE_CBS_SUFFIX, g_pkg_state_dir);
	CHECK(run_cmd("echo 'another publisher' > '%s'", foreign_staged) == 0,
	      "#825: another publisher's staging file");

	memset(&r, 0, sizeof(r));
	CHECK(cix_client_request(&client, "POST", "/v1/pkg/sync", NULL, &r) == 0 && r.status == 202,
	      "POST /v1/pkg/sync accepted (202)");
	cix_response_free(&r);

	memset(&r, 0, sizeof(r));
	CHECK(poll_sync(&client, &r) == 0, "sync leaves running state before timeout");
	if (r.json != NULL) {
		const char *state = json_str_field(r.json, "state");
		long added = (long)json_as_number(json_object_get(r.json, "added"));
		long skipped = (long)json_as_number(json_object_get(r.json, "skipped"));

		CHECK(state != NULL && strcmp(state, "success") == 0, "first sync succeeds");
		CHECK(added == 2, "first sync adds the package recipe and the image recipe");
		CHECK(skipped == 0, "first sync skips nothing (nothing pre-existing)");
	}
	cix_response_free(&r);

	snprintf(recipe_check_path, sizeof(recipe_check_path),
	         "%s/recipes/synctest/1.0-1/" PKG_RECIPE_CBS_FILE,
	         g_pkg_state_dir);
	CHECK(persist_read_file(recipe_check_path, &content, &content_len) == 0 && content != NULL,
	      "synced recipe actually landed on disk");
	if (content != NULL) {
		CHECK(strstr(content, "package \"synctest\"") != NULL,
		      "synced recipe content matches the fixture");
		free(content);
	}

	/*
	 * #825: a sync and the daemon publish from two processes, so neither
	 * may use a staging file the other could be using. The file left
	 * here before the sync stands for another publisher's, under the
	 * name every publisher used to share.
	 */
	content = NULL;
	CHECK(persist_read_file(foreign_staged, &content, &content_len) == 0 && content != NULL &&
	          strcmp(content, "another publisher\n") == 0,
	      "#825: the sync left another publisher's staged recipe alone");
	free(content);
	CHECK(access(stale_staged, F_OK) != 0,
	      "#825: a staging file an earlier process left is removed at start");

	/* Image recipe sync (ADR-0149): landed via the real API, and the
	 * higher of the two staged versions (1.0.0, not the stale 0.9.0)
	 * won. */
	memset(&r, 0, sizeof(r));
	CHECK(cix_client_request(&client, "GET", "/v1/images/recipes/synctest-image", NULL, &r) == 0 &&
	              r.status == 200,
	      "synced image recipe reachable via GET /v1/images/recipes/{name}");
	if (r.json != NULL) {
		const char *recipe_content = json_str_field(r.json, "content");

		CHECK(recipe_content != NULL && strstr(recipe_content, "\"1.0-1\"") != NULL &&
		              strstr(recipe_content, "\"0.9-1\"") == NULL,
		      "synced image recipe picked the higher of the two staged versions (1.0.0)");
	}
	cix_response_free(&r);

	/* #669: the converge started by itself. The install cannot succeed
	 * (the fixture's source is unfetchable); its entry existing is what
	 * shows the image was queued. */
	{
		int k, exists = 0;

		for (k = 0; k < 60 && !exists; k++) {
			memset(&r, 0, sizeof(r));
			if (cix_client_request(&client, "GET", "/v1/pkg/synctest@synctest-image", NULL,
			                       &r) == 0 &&
			    r.status == 200)
				exists = 1;
			cix_response_free(&r);
			if (!exists)
				usleep(500000);
		}
		CHECK(exists, "a sync-applied recipe's rolling, uninstalled entry starts converging "
		              "with no further request (#669)");
	}

	/* --- scenario 5: re-sync is additive/merge, not destructive -- the
	 * same recipe is skipped as a duplicate, not re-added or rejected. */
	memset(&r, 0, sizeof(r));
	CHECK(cix_client_request(&client, "POST", "/v1/pkg/sync", NULL, &r) == 0 && r.status == 202,
	      "second POST /v1/pkg/sync accepted (202)");
	cix_response_free(&r);

	memset(&r, 0, sizeof(r));
	CHECK(poll_sync(&client, &r) == 0, "second sync leaves running state before timeout");
	if (r.json != NULL) {
		const char *state = json_str_field(r.json, "state");
		long added = (long)json_as_number(json_object_get(r.json, "added"));
		long skipped = (long)json_as_number(json_object_get(r.json, "skipped"));

		CHECK(state != NULL && strcmp(state, "success") == 0, "second sync succeeds");
		CHECK(added == 0,
		      "second sync adds nothing: the image recipe is unchanged, so it is skipped too");
		CHECK(skipped == 2,
		      "second sync skips the package recipe and the unchanged image recipe");
	}
	cix_response_free(&r);

	/* --- scenario 5b: parse_repo_url() ignores anything past the repo
	 * segment (ADR-0133) -- an operator pasting a real forge browse URL
	 * (e.g. gitea's own "<repo>/src/branch/<ref>/<path>", exactly what
	 * a browser address bar shows while looking at the repo) must still
	 * resolve to the same owner/repo, not silently mis-parse into a
	 * garbage owner and a bogus fetch URL (confirmed live: this exact
	 * shape 404'd with no clue the URL itself was the problem, before
	 * this fix). Re-pointed at the identical stand-in repo via a URL
	 * with a browse-style suffix appended -- sync must still find and
	 * correctly skip the same already-present fixture recipe. */
	memset(&r, 0, sizeof(r));
	snprintf(put_body, sizeof(put_body),
	         "{\"url\":\"http://127.0.0.1:%d/testowner/testrepo/src/branch/master/recipes/"
	         "package\"}",
	         g_http_port);
	CHECK(cix_client_request(&client, "PUT", "/v1/pkg/sources/test", put_body, &r) == 0 &&
	              r.status == 200,
	      "PUT /v1/pkg/sources/test (browse-URL-style suffix)");
	cix_response_free(&r);

	memset(&r, 0, sizeof(r));
	CHECK(cix_client_request(&client, "POST", "/v1/pkg/sync", NULL, &r) == 0 && r.status == 202,
	      "POST /v1/pkg/sync accepted (browse-URL-style suffix)");
	cix_response_free(&r);

	memset(&r, 0, sizeof(r));
	CHECK(poll_sync(&client, &r) == 0, "browse-URL-suffix sync leaves running state before timeout");
	if (r.json != NULL) {
		const char *state = json_str_field(r.json, "state");
		long added = (long)json_as_number(json_object_get(r.json, "added"));
		long skipped = (long)json_as_number(json_object_get(r.json, "skipped"));

		CHECK(state != NULL && strcmp(state, "success") == 0,
		      "sync with a browse-URL-style suffix still succeeds (owner/repo correctly parsed)");
		CHECK(added == 0 && skipped == 2,
		      "browse-URL-suffix sync resolves to the SAME repo as the bare owner/repo URL did");
	}
	cix_response_free(&r);

	/* --- scenario 6: a real fetch failure (unknown repo path -> curl
	 * exit) reports state=failed with a real error, not a silent hang. */
	memset(&r, 0, sizeof(r));
	snprintf(put_body, sizeof(put_body), "{\"url\":\"http://127.0.0.1:%d/testowner/nosuch\"}",
	         g_http_port);
	CHECK(cix_client_request(&client, "PUT", "/v1/pkg/sources/test", put_body, &r) == 0 &&
	              r.status == 200,
	      "PUT /v1/pkg/sources/test (repoint at a nonexistent repo)");
	cix_response_free(&r);

	memset(&r, 0, sizeof(r));
	CHECK(cix_client_request(&client, "POST", "/v1/pkg/sync", NULL, &r) == 0 && r.status == 202,
	      "POST /v1/pkg/sync accepted even though the target 404s (async, fails later)");
	cix_response_free(&r);

	memset(&r, 0, sizeof(r));
	CHECK(poll_sync(&client, &r) == 0, "failing sync leaves running state before timeout");
	if (r.json != NULL) {
		const char *state = json_str_field(r.json, "state");
		const char *error = json_str_field(r.json, "error");

		CHECK(state != NULL && strcmp(state, "failed") == 0, "sync against a 404 reports failed");
		CHECK(error != NULL && error[0] != '\0', "a failed sync carries a real error message");
	}
	cix_response_free(&r);

	CHECK(test_assert_no_drift(&client, NULL) == 0,
	      "nothing this test changed went unannounced (ADR-0339)");
	stop_daemon(daemon_pid);
	stop_http_server(http_pid);
	test_data_dir_cleanup(g_data_dir);
	run_cmd("rm -rf '%s'", scratch_dir);

	if (g_failures > 0) {
		fprintf(stderr, "test_pkg_sync: %d failure(s)\n", g_failures);
		return 1;
	}
	fprintf(stderr, "test_pkg_sync: OK\n");
	return 0;
}
