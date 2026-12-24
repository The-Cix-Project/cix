/*
 * Proves ADR-0151: deployments -- a git-syncable, reproducible
 * template for a real POST /v1/containers body (cmd/files/network/
 * restart-policy/sysctls, everything an image recipe deliberately
 * doesn't cover), and the {{SECRET:KEY}} substitution mechanism that
 * lets a recipe's own staged file content reference a credential
 * without ever committing the real value to git.
 */
#include "httpclient.h"
#include "test_cleanup.h"
#include "json.h"
#include "test_image_fixture.h"
#include "test_drift.h"

#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

#define TEST_PORT 7654
#define PORT_ARG "--port=7654"

static char g_data_dir[PATH_MAX];
static int g_failures;

#define CHECK(cond, msg) \
	do { \
		if (!(cond)) { \
			fprintf(stderr, "FAIL: %s\n", msg); \
			g_failures++; \
		} \
	} while (0)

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

/*
 * ADR-0180: DELETE returns as soon as the intent is durable; the name
 * is only free once the registry slot is released and a GET 404s. Wait
 * for that before reusing the name.
 *
 * #309: three byte-identical copies of this loop lived inline here and
 * each gave up SILENTLY after 5 s, so a teardown slower than the budget
 * surfaced as the NEXT create returning 409 -- a failure naming the
 * create, in a machine that was merely busy. One helper, a budget that
 * suits a loaded build host, and a report from the step that actually
 * failed.
 */
static int wait_container_gone(const struct cix_client *c, const char *name)
{
	char path[128];
	struct cix_response r;
	int last_status = -1;
	int i;

	snprintf(path, sizeof(path), "/v1/containers/%s", name);
	for (i = 0; i < TEST_SETTLE_ATTEMPTS; i++) {
		memset(&r, 0, sizeof(r));
		if (cix_client_request(c, "GET", path, NULL, &r) == 0) {
			last_status = r.status;
			if (r.status == 404) {
				cix_response_free(&r);
				return 0;
			}
		}
		cix_response_free(&r);
		usleep(TEST_SETTLE_INTERVAL_US);
	}
	fprintf(stderr, "FAIL: %s did not finish tearing down in time (last GET status %d)\n", name,
	        last_status);
	return -1;
}

int main(void)
{
	pid_t daemon_pid;
	struct cix_client client;
	struct cix_response r;

	if (test_data_dir_create(g_data_dir, sizeof(g_data_dir)) != 0)
		return 1;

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

	/* ADR-0210: the daemon materializes the default image at boot, so
	 * it already exists here -- creating it again is a duplicate, not
	 * a fresh 201. This used to be the test's own job precisely
	 * because nothing else did it, which was the bug. */
	CHECK(cix_client_request(&client, "POST", "/v1/images", "{\"name\":\"base\"}", &r) == 0 &&
	          r.status == 409,
	      "the default image already exists at boot");
	cix_response_free(&r);

	/*
	 * Give that image a real C runtime before anything is run out of
	 * it (#186, ADR-0216). Containers here are created with
	 * cmd=/bin/true, and until the glibc floor was closed both the
	 * loader and libc arrived by being copied into every image off the
	 * build host -- so this test was creating containers from an image
	 * that had a runtime nobody had put there, and /bin/true never
	 * existed at all. POST /v1/containers now refuses an image with no
	 * loader, which is what surfaced it.
	 *
	 * Staged with the same fixture helper every other container test
	 * uses, so there is one answer to "how does a test image become
	 * runnable" rather than a second one written here: it places a
	 * real binary at /bin/<name> alongside the ld.so + libc pair it
	 * needs. daemon_child with no arguments exits immediately, which
	 * is the behaviour /bin/true is standing in for.
	 */
	{
		char image_dir[PATH_MAX];
		char version[128];
		char rootfs[PATH_MAX];

		snprintf(image_dir, sizeof(image_dir), "%s/rebuildable/images/base", g_data_dir);
		if (test_image_fixture_read_current_version(image_dir, version, sizeof(version)) != 0) {
			fprintf(stderr, "FAIL: could not read the base image's current version\n");
			g_failures++;
		} else {
			snprintf(rootfs, sizeof(rootfs), "%s/%s/rootfs", image_dir, version);
			if (test_image_fixture_build(rootfs, "build/daemon_child", "true") != 0) {
				fprintf(stderr, "FAIL: could not stage a C runtime into the base image\n");
				g_failures++;
			}
		}
	}

	/* --- scenario 1: fresh recipe list is empty --- */
	memset(&r, 0, sizeof(r));
	CHECK(cix_client_request(&client, "GET", "/v1/deployments", NULL, &r) == 0 &&
	          r.status == 200,
	      "GET /v1/deployments (fresh)");
	if (r.json != NULL) {
		const struct json_value *recipes = json_object_get(r.json, "recipes");

		CHECK(recipes != NULL && recipes->type == JSON_ARRAY && recipes->u.array.count == 0,
		      "fresh recipe list is empty");
	}
	cix_response_free(&r);

	/* --- scenario 2: name mismatch between the upload name and the
	 * content's own "name" field is rejected (mirrors pkg_recipe_add()'s
	 * package-name contract). --- */
	memset(&r, 0, sizeof(r));
	CHECK(cix_client_request(&client, "POST", "/v1/deployments",
	                         "{\"name\":\"crtest\",\"content\":\"{\\\"name\\\":\\\"different\\\"}\"}",
	                         &r) == 0 &&
	          r.status == 400,
	      "name mismatch between upload name and content's own name is rejected");
	cix_response_free(&r);

	/* --- scenario 3: malformed JSON content is rejected --- */
	memset(&r, 0, sizeof(r));
	CHECK(cix_client_request(&client, "POST", "/v1/deployments",
	                         "{\"name\":\"crtest\",\"content\":\"not json at all\"}", &r) == 0 &&
	          r.status == 400,
	      "non-JSON content is rejected");
	cix_response_free(&r);

	/* --- #800: a deployment is refused only by the names its own
	 * collection reserves. `cache` sits beside /pkg/{name}, not beside
	 * /deployments/{name}, and was refused as a package name would be. --- */
	memset(&r, 0, sizeof(r));
	CHECK(cix_client_request(&client, "POST", "/v1/deployments",
	                         "{\"name\":\"cache\",\"content\":\"{\\\"name\\\":\\\"cache\\\","
	                         "\\\"image\\\":\\\"base\\\",\\\"services\\\":[{\\\"name\\\":\\\"main\\\","
	                         "\\\"on_exit\\\":\\\"fail-container\\\",\\\"cmd\\\":[\\\"/bin/true\\\"]}]}\"}",
	                         &r) == 0 &&
	          r.status == 204,
	      "#800 a deployment named cache is accepted");
	cix_response_free(&r);
	memset(&r, 0, sizeof(r));
	CHECK(cix_client_request(&client, "GET", "/v1/deployments/cache", NULL, &r) == 0 &&
	          r.status == 200,
	      "#800 a deployment named cache reads back");
	cix_response_free(&r);
	memset(&r, 0, sizeof(r));
	CHECK(cix_client_request(&client, "DELETE", "/v1/deployments/cache", NULL, &r) == 0 &&
	          (r.status == 204 || r.status == 200),
	      "#800 a deployment named cache is deleted");
	cix_response_free(&r);

	/*
	 * --- issue #301: a recipe may declare the server role its
	 * container provides ---
	 *
	 * A recipe is only a faithful record of a container if it can
	 * carry everything a create can. handle_create() was taught to
	 * register a declared dns_server/ntp_server/syslog_target/
	 * ldap_server, and the four fields were not added to the shared
	 * allowlist -- so that code was unreachable. Measured against a
	 * real daemon (v2.53.71 on 192.168.15.95): POST /v1/containers
	 * with a dns_server block returned {"error":"unknown field:
	 * dns_server"}, and deployment add refused the same field
	 * with "unknown field in recipe content: dns_server". The feature
	 * never fired and nothing said so.
	 *
	 * Asserted at recipe-ADD time deliberately: this is where issue
	 * #68 puts the check, so a field the catalog will not accept is
	 * refused now rather than sitting latent until some future apply
	 * silently drops it. One allowlist serves both the recipe check
	 * and create_container_persisted(), so accepting it here is the
	 * same statement as accepting it on a create.
	 */
	memset(&r, 0, sizeof(r));
	CHECK(cix_client_request(&client, "POST", "/v1/deployments",
	                         "{\"name\":\"crroles\",\"content\":\"{\\\"name\\\":\\\"crroles\\\","
	                         "\\\"image\\\":\\\"base\\\",\\\"services\\\":[{\\\"name\\\":\\\"main\\\",\\\"on_exit\\\":\\\"fail-container\\\",\\\"cmd\\\":[\\\"/bin/true\\\"]}],"
	                         "\\\"dns_server\\\":{\\\"hosts_path\\\":\\\"/etc/hosts\\\"},"
	                         "\\\"ntp_server\\\":true,\\\"syslog_target\\\":true,"
	                         "\\\"ldap_server\\\":{\\\"config_path\\\":\\\"/etc/glauth.cfg\\\"}}\"}",
	                         &r) == 0 &&
	          r.status == 204,
	      "#301 a recipe may declare dns_server/ntp_server/syslog_target/ldap_server");
	cix_response_free(&r);
	memset(&r, 0, sizeof(r));
	cix_client_request(&client, "DELETE", "/v1/deployments/crroles", NULL, &r);
	cix_response_free(&r);

	/* --- scenario 4: real add, with a {{SECRET:PW}} token embedded in
	 * staged file content --- */
	{
		struct json_writer w;
		const char *content =
		    "{\"name\":\"crtest\",\"image\":\"base\",\"services\":[{\"name\":\"main\",\"on_exit\":\"fail-container\",\"cmd\":[\"/bin/true\"]}],\"restart\":\"no\","
		    "\"files\":[{\"path\":\"/etc/secret.conf\",\"content\":\"password={{SECRET:PW}}\\n\"}]}";

		jw_init(&w);
		jw_obj_open(&w);
		jw_key(&w, "name");
		jw_str(&w, "crtest");
		jw_key(&w, "content");
		jw_str(&w, content);
		jw_obj_close(&w);
		w.buf[w.len] = '\0';
		CHECK(cix_client_request(&client, "POST", "/v1/deployments", w.buf, &r) == 0 &&
		          r.status == 204,
		      "POST /v1/deployments (crtest)");
		jw_free(&w);
		cix_response_free(&r);
	}

	memset(&r, 0, sizeof(r));
	CHECK(cix_client_request(&client, "GET", "/v1/deployments", NULL, &r) == 0 &&
	          r.status == 200,
	      "GET /v1/deployments (one entry)");
	if (r.json != NULL) {
		const struct json_value *recipes = json_object_get(r.json, "recipes");

		CHECK(recipes != NULL && recipes->type == JSON_ARRAY && recipes->u.array.count == 1,
		      "recipe list has exactly one entry after add");
	}
	cix_response_free(&r);

	memset(&r, 0, sizeof(r));
	CHECK(cix_client_request(&client, "GET", "/v1/deployments/crtest", NULL, &r) == 0 &&
	          r.status == 200,
	      "GET /v1/deployments/crtest");
	if (r.json != NULL) {
		const char *c = json_str_field(r.json, "content");

		CHECK(c != NULL && strstr(c, "{{SECRET:PW}}") != NULL,
		      "raw recipe content shows the unsubstituted placeholder, never a guess");
	}
	cix_response_free(&r);

	/* --- scenario 5: apply with the secret supplied -- real container
	 * created, real substitution, correctly JSON-escaped (the value
	 * deliberately contains a double quote). --- */
	memset(&r, 0, sizeof(r));
	CHECK(cix_client_request(&client, "POST", "/v1/deployments/crtest/apply",
	                         "{\"secrets\":{\"PW\":\"hunter\\\"2\"}}", &r) == 0 &&
	          r.status == 201,
	      "apply-recipe with the secret supplied creates a real container (201)");
	cix_response_free(&r);

	memset(&r, 0, sizeof(r));
	CHECK(cix_client_request(&client, "GET", "/v1/containers/crtest/files?path=/etc/secret.conf",
	                         NULL, &r) == 0 &&
	          r.status == 200,
	      "GET the staged file back out of the real container");
	CHECK(r.body != NULL && strstr(r.body, "password=hunter\"2") != NULL,
	      "secret was substituted, correctly JSON-escaped through the pipeline");
	cix_response_free(&r);

	/* --- scenario 5b (ADR-0392, #724): re-applying a deployment whose
	 * container exists needs no secret typed again, changes nothing when
	 * nothing changed, and takes a change to a field only a create used to
	 * read (#842). After `container rm`, an apply with no secrets uses the kept
	 * ones. vpn-1/vpn-2 needed both secrets retyped for one argument. --- */
	memset(&r, 0, sizeof(r));
	CHECK(cix_client_request(&client, "POST", "/v1/deployments/crtest/apply", "{}", &r) == 0 &&
	          r.status == 200 && r.body != NULL && strstr(r.body, "\"unchanged\"") != NULL,
	      "#724: re-applying an unchanged deployment with no secrets is 200 unchanged");
	if (r.status != 200)
		fprintf(stderr, "  re-apply said: status=%d body=%s\n", r.status,
		        r.body != NULL ? r.body : "(null)");
	cix_response_free(&r);
	memset(&r, 0, sizeof(r));
	CHECK(cix_client_request(&client, "POST", "/v1/deployments/crtest/apply", "{\"check\":true}",
	                         &r) == 0 &&
	          r.status == 200 && r.body != NULL && strstr(r.body, "\"unchanged\"") != NULL &&
	          strstr(r.body, "\"changes\":[]") != NULL,
	      "a check of an unchanged deployment says so, with no changes");
	cix_response_free(&r);
	{
		static const char changed[] =
		    "{\"name\":\"crtest\",\"content\":\"{\\\"name\\\":\\\"crtest\\\",\\\"image\\\":"
		    "\\\"base\\\",\\\"services\\\":[{\\\"name\\\":\\\"main\\\",\\\"on_exit\\\":"
		    "\\\"fail-container\\\",\\\"cmd\\\":[\\\"/bin/true\\\"]}],\\\"restart\\\":"
		    "\\\"on-failure\\\",\\\"files\\\":[{\\\"path\\\":\\\"/etc/secret.conf\\\","
		    "\\\"content\\\":\\\"password={{SECRET:PW}}\\\\n\\\"}]}\"}";

		memset(&r, 0, sizeof(r));
		CHECK(cix_client_request(&client, "POST", "/v1/deployments", changed, &r) == 0 &&
		          r.status == 204,
		      "change crtest's restart policy in its deployment");
		cix_response_free(&r);
		memset(&r, 0, sizeof(r));
		CHECK(cix_client_request(&client, "POST", "/v1/deployments/crtest/apply", "{}", &r) ==
		              0 &&
		          (r.status == 200 || r.status == 202),
		      "#842: a re-apply changing the restart policy is taken in place");
		cix_response_free(&r);
		/* The policy is what the daemon acts on now, not only what the
		 * body says: a later start reads it from the definition. */
		memset(&r, 0, sizeof(r));
		CHECK(cix_client_request(&client, "GET", "/v1/containers/crtest", NULL, &r) == 0 &&
		          r.json != NULL && json_str_field(r.json, "restart") != NULL &&
		          strcmp(json_str_field(r.json, "restart"), "on-failure") == 0,
		      "#842: and the container reports the new restart policy");
		if (r.json == NULL || json_str_field(r.json, "restart") == NULL)
			fprintf(stderr, "  GET crtest said: status=%d body=%.300s\n", r.status,
			        r.body != NULL ? r.body : "(null)");
		cix_response_free(&r);
	}

	CHECK(cix_client_request(&client, "DELETE", "/v1/containers/crtest", NULL, &r) == 0,
	      "rm crtest to apply its deployment again from nothing");
	cix_response_free(&r);
	CHECK(wait_container_gone(&client, "crtest") == 0,
	      "the deleted crtest finishes tearing down, freeing its name");
	memset(&r, 0, sizeof(r));
	CHECK(cix_client_request(&client, "POST", "/v1/deployments/crtest/apply", "{}", &r) == 0 &&
	          r.status == 201,
	      "#724: after container rm, applying with no secrets uses the kept one (201)");
	cix_response_free(&r);
	memset(&r, 0, sizeof(r));
	CHECK(cix_client_request(&client, "GET", "/v1/containers/crtest/files?path=/etc/secret.conf",
	                         NULL, &r) == 0 &&
	          r.status == 200 && r.body != NULL && strstr(r.body, "password=hunter\"2") != NULL,
	      "#724: the kept secret is the value first given");
	cix_response_free(&r);
	CHECK(cix_client_request(&client, "DELETE", "/v1/containers/crtest", NULL, &r) == 0,
	      "rm crtest to free the name for scenario 6");
	cix_response_free(&r);
	CHECK(wait_container_gone(&client, "crtest") == 0,
	      "the deleted crtest finishes tearing down, freeing its name");

	/* --- scenario 5b2 (#748): a value rendered from a secret into env is
	 * never returned by a container read; the token is, in its place,
	 * in the create's own response, GET and the list. --- */
	{
		static const char dep[] =
		    "{\"name\":\"sectest\",\"content\":\"{\\\"name\\\":\\\"sectest\\\",\\\"image\\\":"
		    "\\\"base\\\",\\\"services\\\":[{\\\"name\\\":\\\"main\\\",\\\"on_exit\\\":"
		    "\\\"fail-container\\\",\\\"cmd\\\":[\\\"/bin/true\\\",\\\"600\\\",\\\"0\\\"]}],"
		    "\\\"restart\\\":\\\"on-failure\\\",\\\"env\\\":{\\\"PASS\\\":"
		    "\\\"key={{SECRET:SP}}\\\"}}\"}";

		memset(&r, 0, sizeof(r));
		CHECK(cix_client_request(&client, "POST", "/v1/deployments", dep, &r) == 0 &&
		          r.status == 204,
		      "#748: a deployment rendering a secret into env is stored");
		cix_response_free(&r);
		memset(&r, 0, sizeof(r));
		CHECK(cix_client_request(&client, "POST", "/v1/deployments/sectest/apply",
		                         "{\"secrets\":{\"SP\":\"zebra-7731-quartz\"}}", &r) == 0 &&
		          r.status == 201 && r.body != NULL &&
		          strstr(r.body, "zebra-7731-quartz") == NULL &&
		          strstr(r.body, "key={{SECRET:SP}}") != NULL,
		      "#748: the apply's response carries the token, not the secret");
		cix_response_free(&r);
		memset(&r, 0, sizeof(r));
		CHECK(cix_client_request(&client, "GET", "/v1/containers/sectest", NULL, &r) == 0 &&
		          r.status == 200 && r.body != NULL &&
		          strstr(r.body, "zebra-7731-quartz") == NULL &&
		          strstr(r.body, "key={{SECRET:SP}}") != NULL,
		      "#748: GET /v1/containers/sectest carries the token, not the secret");
		cix_response_free(&r);
		memset(&r, 0, sizeof(r));
		CHECK(cix_client_request(&client, "GET", "/v1/containers", NULL, &r) == 0 &&
		          r.status == 200 && r.body != NULL &&
		          strstr(r.body, "zebra-7731-quartz") == NULL,
		      "#748: the container list never carries the secret");
		cix_response_free(&r);
		CHECK(cix_client_request(&client, "DELETE", "/v1/containers/sectest", NULL, &r) == 0,
		      "rm sectest");
		cix_response_free(&r);
		CHECK(wait_container_gone(&client, "sectest") == 0, "sectest finishes tearing down");
		memset(&r, 0, sizeof(r));
		CHECK(cix_client_request(&client, "DELETE", "/v1/deployments/sectest", NULL, &r) == 0,
		      "forget sectest's deployment and its kept secret");
		cix_response_free(&r);
	}

	/* --- scenario 5c (ADR-0399): a container read carries its category
	 * and roll group from the stored definition; a re-apply changing
	 * only those stores them with no restart (the pid stays); and a
	 * category the create would refuse is refused before anything is
	 * stored. /bin/true is daemon_child here, alive for argv[1] s. --- */
	{
		static const char first[] =
		    "{\"name\":\"labeltest\",\"content\":\"{\\\"name\\\":\\\"labeltest\\\",\\\"image\\\":"
		    "\\\"base\\\",\\\"services\\\":[{\\\"name\\\":\\\"main\\\",\\\"on_exit\\\":"
		    "\\\"fail-container\\\",\\\"cmd\\\":[\\\"/bin/true\\\",\\\"600\\\",\\\"0\\\"]}],"
		    "\\\"restart\\\":\\\"on-failure\\\",\\\"category\\\":\\\"net/core\\\"}\"}";
		static const char relabelled[] =
		    "{\"name\":\"labeltest\",\"content\":\"{\\\"name\\\":\\\"labeltest\\\",\\\"image\\\":"
		    "\\\"base\\\",\\\"services\\\":[{\\\"name\\\":\\\"main\\\",\\\"on_exit\\\":"
		    "\\\"fail-container\\\",\\\"cmd\\\":[\\\"/bin/true\\\",\\\"600\\\",\\\"0\\\"]}],"
		    "\\\"restart\\\":\\\"on-failure\\\",\\\"category\\\":\\\"net/edge\\\","
		    "\\\"roll_group\\\":\\\"pair\\\"}\"}";
		static const char badlabel[] =
		    "{\"name\":\"labeltest\",\"content\":\"{\\\"name\\\":\\\"labeltest\\\",\\\"image\\\":"
		    "\\\"base\\\",\\\"services\\\":[{\\\"name\\\":\\\"main\\\",\\\"on_exit\\\":"
		    "\\\"fail-container\\\",\\\"cmd\\\":[\\\"/bin/true\\\",\\\"600\\\",\\\"0\\\"]}],"
		    "\\\"restart\\\":\\\"on-failure\\\",\\\"category\\\":\\\"net//edge\\\"}\"}";
		long pid_before = -1, pid_after = -2;
		const char *cat;

		memset(&r, 0, sizeof(r));
		CHECK(cix_client_request(&client, "POST", "/v1/deployments", first, &r) == 0 &&
		          r.status == 204,
		      "ADR-0399: a deployment with a category is stored");
		cix_response_free(&r);
		memset(&r, 0, sizeof(r));
		CHECK(cix_client_request(&client, "POST", "/v1/deployments/labeltest/apply", "{}", &r) ==
		              0 &&
		          r.status == 201,
		      "ADR-0399: applying it creates the container (201)");
		cix_response_free(&r);

		memset(&r, 0, sizeof(r));
		CHECK(cix_client_request(&client, "GET", "/v1/containers/labeltest", NULL, &r) == 0 &&
		          r.status == 200 && r.json != NULL,
		      "GET /v1/containers/labeltest");
		cat = r.json != NULL ? json_str_field(r.json, "category") : NULL;
		CHECK(cat != NULL && strcmp(cat, "net/core") == 0,
		      "ADR-0399: the read carries the stored category");
		CHECK(r.json != NULL && json_object_get(r.json, "roll_group") != NULL &&
		          json_object_get(r.json, "roll_group")->type == JSON_NULL,
		      "ADR-0399: roll_group is null when none is declared");
		if (r.json != NULL)
			pid_before = (long)json_as_number(json_object_get(r.json, "pid"));
		cix_response_free(&r);

		memset(&r, 0, sizeof(r));
		CHECK(cix_client_request(&client, "POST", "/v1/deployments", relabelled, &r) == 0 &&
		          r.status == 204,
		      "ADR-0399: change only the category and add a roll group");
		cix_response_free(&r);
		memset(&r, 0, sizeof(r));
		CHECK(cix_client_request(&client, "POST", "/v1/deployments/labeltest/apply", "{}", &r) ==
		              0 &&
		          r.status == 200 && r.body != NULL && strstr(r.body, "\"updated\"") != NULL,
		      "ADR-0399: a re-apply changing only labels is 200 updated, not 202 restarting");
		if (r.status != 200)
			fprintf(stderr, "  re-apply said: status=%d body=%s\n", r.status,
			        r.body != NULL ? r.body : "(null)");
		cix_response_free(&r);

		memset(&r, 0, sizeof(r));
		CHECK(cix_client_request(&client, "GET", "/v1/containers/labeltest", NULL, &r) == 0 &&
		          r.status == 200 && r.json != NULL,
		      "GET /v1/containers/labeltest after the re-apply");
		if (r.json != NULL) {
			const char *rg = json_str_field(r.json, "roll_group");

			cat = json_str_field(r.json, "category");
			pid_after = (long)json_as_number(json_object_get(r.json, "pid"));
			CHECK(cat != NULL && strcmp(cat, "net/edge") == 0 && rg != NULL &&
			          strcmp(rg, "pair") == 0,
			      "ADR-0399: the read carries the new labels at once");
		}
		CHECK(pid_before > 0 && pid_after == pid_before,
		      "ADR-0399: the container was not restarted (the pid is the same)");
		if (pid_after != pid_before)
			fprintf(stderr, "  pid %ld before the re-apply, %ld after\n", pid_before, pid_after);
		cix_response_free(&r);

		memset(&r, 0, sizeof(r));
		CHECK(cix_client_request(&client, "POST", "/v1/deployments", badlabel, &r) == 0 &&
		          r.status == 204,
		      "ADR-0399: store a deployment whose category has an empty segment");
		cix_response_free(&r);
		memset(&r, 0, sizeof(r));
		CHECK(cix_client_request(&client, "POST", "/v1/deployments/labeltest/apply", "{}", &r) ==
		              0 &&
		          r.status == 400,
		      "ADR-0399: a re-apply with a category the create would refuse is 400");
		cix_response_free(&r);
		memset(&r, 0, sizeof(r));
		CHECK(cix_client_request(&client, "GET", "/v1/containers/labeltest", NULL, &r) == 0 &&
		          r.json != NULL && json_str_field(r.json, "category") != NULL &&
		          strcmp(json_str_field(r.json, "category"), "net/edge") == 0,
		      "ADR-0399: and nothing was stored");
		cix_response_free(&r);

		/*
		 * #775: a changed definition the create would refuse -- here a
		 * ready timeout above the 1-300 range -- is this request's 400,
		 * and the running container is never stopped. On 2026-11-28 the
		 * same mistake stopped a VPN exit for three minutes. A valid
		 * change still restarts it, so the check refuses nothing the
		 * create accepts for a running container.
		 */
		{
			static const char badready[] =
			    "{\"name\":\"labeltest\",\"content\":\"{\\\"name\\\":\\\"labeltest\\\","
			    "\\\"image\\\":\\\"base\\\",\\\"services\\\":[{\\\"name\\\":\\\"main\\\","
			    "\\\"on_exit\\\":\\\"fail-container\\\",\\\"cmd\\\":[\\\"/bin/true\\\","
			    "\\\"600\\\",\\\"0\\\"],\\\"ready\\\":{\\\"command\\\":[\\\"/bin/true\\\","
			    "\\\"0\\\",\\\"0\\\"],\\\"timeout_seconds\\\":600}}],\\\"restart\\\":"
			    "\\\"on-failure\\\",\\\"category\\\":\\\"net/edge\\\",\\\"roll_group\\\":"
			    "\\\"pair\\\"}\"}";
			static const char goodready[] =
			    "{\"name\":\"labeltest\",\"content\":\"{\\\"name\\\":\\\"labeltest\\\","
			    "\\\"image\\\":\\\"base\\\",\\\"services\\\":[{\\\"name\\\":\\\"main\\\","
			    "\\\"on_exit\\\":\\\"fail-container\\\",\\\"cmd\\\":[\\\"/bin/true\\\","
			    "\\\"600\\\",\\\"0\\\"],\\\"ready\\\":{\\\"command\\\":[\\\"/bin/true\\\","
			    "\\\"0\\\",\\\"0\\\"],\\\"timeout_seconds\\\":300}}],\\\"restart\\\":"
			    "\\\"on-failure\\\",\\\"category\\\":\\\"net/edge\\\",\\\"roll_group\\\":"
			    "\\\"pair\\\"}\"}";
			long pid_now = -3;

			memset(&r, 0, sizeof(r));
			CHECK(cix_client_request(&client, "POST", "/v1/deployments", badready, &r) == 0 &&
			          r.status == 204,
			      "#775: store a deployment whose ready timeout is 600");
			cix_response_free(&r);
			memset(&r, 0, sizeof(r));
			CHECK(cix_client_request(&client, "POST", "/v1/deployments/labeltest/apply", "{}",
			                         &r) == 0 &&
			          r.status == 400 && r.body != NULL &&
			          strstr(r.body, "timeout_seconds") != NULL,
			      "#775: re-applying it is 400, naming timeout_seconds");
			if (r.status != 400)
				fprintf(stderr, "  re-apply said: status=%d body=%s\n", r.status,
				        r.body != NULL ? r.body : "(null)");
			cix_response_free(&r);
			sleep(2);
			memset(&r, 0, sizeof(r));
			CHECK(cix_client_request(&client, "GET", "/v1/containers/labeltest", NULL, &r) == 0 &&
			          r.json != NULL,
			      "GET labeltest after the refused re-apply");
			if (r.json != NULL)
				pid_now = (long)json_as_number(json_object_get(r.json, "pid"));
			CHECK(pid_now == pid_before && r.json != NULL &&
			          json_str_field(r.json, "status") != NULL &&
			          strcmp(json_str_field(r.json, "status"), "running") == 0,
			      "#775: and the container was never stopped (same pid, running)");
			if (pid_now != pid_before)
				fprintf(stderr, "  pid %ld before, %ld after the refused re-apply\n",
				        pid_before, pid_now);
			cix_response_free(&r);

			/*
			 * #794: a re-apply that changes the image. The old body's
			 * image_version (a version of the OLD image) used to be
			 * carried across, so the create looked for it under the
			 * new image and refused every such change with "image
			 * rootfs does not exist". An image with nothing runnable
			 * is refused by name and the container is untouched; once
			 * the image can run, the re-apply restarts the container
			 * on that image's current version.
			 */
			{
				static const char altimage[] =
				    "{\"name\":\"labeltest\",\"content\":\"{\\\"name\\\":\\\"labeltest\\\","
				    "\\\"image\\\":\\\"alt\\\",\\\"services\\\":[{\\\"name\\\":\\\"main\\\","
				    "\\\"on_exit\\\":\\\"fail-container\\\",\\\"cmd\\\":[\\\"/bin/true\\\","
				    "\\\"600\\\",\\\"0\\\"],\\\"ready\\\":{\\\"command\\\":[\\\"/bin/true\\\","
				    "\\\"0\\\",\\\"0\\\"],\\\"timeout_seconds\\\":300}}],\\\"restart\\\":"
				    "\\\"on-failure\\\",\\\"category\\\":\\\"net/edge\\\",\\\"roll_group\\\":"
				    "\\\"pair\\\"}\"}";
				char alt_dir[PATH_MAX], alt_version[128] = "", alt_rootfs[PATH_MAX];
				int k, moved = 0;

				memset(&r, 0, sizeof(r));
				CHECK(cix_client_request(&client, "POST", "/v1/images", "{\"name\":\"alt\"}",
				                         &r) == 0 &&
				          r.status == 201,
				      "#794: create image alt, empty");
				cix_response_free(&r);
				memset(&r, 0, sizeof(r));
				CHECK(cix_client_request(&client, "POST", "/v1/deployments", altimage, &r) ==
				              0 &&
				          r.status == 204,
				      "#794: store labeltest on image alt");
				cix_response_free(&r);
				memset(&r, 0, sizeof(r));
				CHECK(cix_client_request(&client, "POST", "/v1/deployments/labeltest/apply",
				                         "{}", &r) == 0 &&
				          r.status == 409 && r.body != NULL &&
				          strstr(r.body, "image alt has no version") != NULL,
				      "#794: re-applying onto an image with nothing runnable is 409, naming it");
				if (r.status != 409)
					fprintf(stderr, "  re-apply said: status=%d body=%s\n", r.status,
					        r.body != NULL ? r.body : "(null)");
				cix_response_free(&r);
				memset(&r, 0, sizeof(r));
				CHECK(cix_client_request(&client, "GET", "/v1/containers/labeltest", NULL,
				                         &r) == 0 &&
				          r.json != NULL &&
				          (long)json_as_number(json_object_get(r.json, "pid")) == pid_before &&
				          json_str_field(r.json, "image") != NULL &&
				          strcmp(json_str_field(r.json, "image"), "base") == 0,
				      "#794: and the container still runs on base, never stopped");
				cix_response_free(&r);

				snprintf(alt_dir, sizeof(alt_dir), "%s/rebuildable/images/alt", g_data_dir);
				if (test_image_fixture_read_current_version(alt_dir, alt_version,
				                                            sizeof(alt_version)) != 0) {
					fprintf(stderr, "FAIL: could not read image alt's current version\n");
					g_failures++;
				} else {
					snprintf(alt_rootfs, sizeof(alt_rootfs), "%s/%s/rootfs", alt_dir,
					         alt_version);
					CHECK(test_image_fixture_build(alt_rootfs, "build/daemon_child",
					                               "true") == 0,
					      "#794: make image alt runnable");
				}
				memset(&r, 0, sizeof(r));
				CHECK(cix_client_request(&client, "POST", "/v1/deployments/labeltest/apply",
				                         "{}", &r) == 0 &&
				          r.status == 202,
				      "#794: once alt can run, the re-apply restarts the container (202)");
				if (r.status != 202)
					fprintf(stderr, "  re-apply said: status=%d body=%s\n", r.status,
					        r.body != NULL ? r.body : "(null)");
				cix_response_free(&r);
				for (k = 0; k < 180 && !moved; k++) { /* 90 s: the restart is jittered within 60 s */
					memset(&r, 0, sizeof(r));
					if (cix_client_request(&client, "GET", "/v1/containers/labeltest", NULL,
					                       &r) == 0 &&
					    r.json != NULL && json_str_field(r.json, "image") != NULL &&
					    strcmp(json_str_field(r.json, "image"), "alt") == 0 &&
					    json_str_field(r.json, "status") != NULL &&
					    strcmp(json_str_field(r.json, "status"), "running") == 0 &&
					    json_str_field(r.json, "image_version") != NULL &&
					    strcmp(json_str_field(r.json, "image_version"), alt_version) == 0)
						moved = 1;
					cix_response_free(&r);
					if (!moved)
						usleep(500000);
				}
				CHECK(moved, "#794: labeltest runs on alt, at alt's current version");

				/*
				 * #842: the same deployment again, after its image got a
				 * new version. The container does not follow its image, and
				 * the re-apply takes the new version, which used to be kept
				 * back without a word. follow_rolling is turned on by a
				 * re-apply too, where it used to need a remove.
				 */
				if (moved) {
					static const char follow[] =
					    "{\"name\":\"labeltest\",\"content\":\"{\\\"name\\\":\\\"labeltest\\\","
					    "\\\"image\\\":\\\"alt\\\",\\\"services\\\":[{\\\"name\\\":\\\"main\\\","
					    "\\\"on_exit\\\":\\\"fail-container\\\",\\\"cmd\\\":[\\\"/bin/true\\\","
					    "\\\"600\\\",\\\"0\\\"],\\\"ready\\\":{\\\"command\\\":[\\\"/bin/true\\\","
					    "\\\"0\\\",\\\"0\\\"],\\\"timeout_seconds\\\":300}}],\\\"restart\\\":"
					    "\\\"on-failure\\\",\\\"follow_rolling\\\":true,"
					    "\\\"category\\\":\\\"net/edge\\\",\\\"roll_group\\\":\\\"pair\\\"}\"}";
					char newer[128] = "", rootfs2[PATH_MAX];
					int on_newer = 0;

					/* A second version that runs the same: what is under test is
					 * which one the re-apply names. */
					snprintf(newer, sizeof(newer), "%s", alt_version);
					newer[0] = newer[0] == 'a' ? 'b' : 'a';
					snprintf(rootfs2, sizeof(rootfs2), "%s/%s/rootfs", alt_dir, newer);
					CHECK(test_image_fixture_build(rootfs2, "build/daemon_child", "true") == 0 &&
					          test_image_fixture_write_manifest(alt_dir, newer) == 0,
					      "#842: a new version of alt");
					memset(&r, 0, sizeof(r));
					CHECK(cix_client_request(&client, "POST", "/v1/deployments", follow, &r) ==
					              0 &&
					          r.status == 204,
					      "#842: store labeltest following its image");
					cix_response_free(&r);
					memset(&r, 0, sizeof(r));
					CHECK(cix_client_request(&client, "POST",
					                         "/v1/deployments/labeltest/apply", "{}", &r) == 0 &&
					          r.status == 202 && r.json != NULL &&
					          json_str_field(r.json, "image_version") != NULL &&
					          strcmp(json_str_field(r.json, "image_version"), newer) == 0,
					      "#842: the re-apply names alt's new version (202)");
					if (r.status != 202)
						fprintf(stderr, "  re-apply said: status=%d body=%s\n", r.status,
						        r.body != NULL ? r.body : "(null)");
					cix_response_free(&r);
					for (k = 0; k < 180 && !on_newer; k++) {
						memset(&r, 0, sizeof(r));
						if (cix_client_request(&client, "GET", "/v1/containers/labeltest", NULL,
						                       &r) == 0 &&
						    r.json != NULL && json_str_field(r.json, "image_version") != NULL &&
						    strcmp(json_str_field(r.json, "image_version"), newer) == 0 &&
						    json_str_field(r.json, "status") != NULL &&
						    strcmp(json_str_field(r.json, "status"), "running") == 0 &&
						    json_object_get(r.json, "follow_rolling") != NULL &&
						    json_object_get(r.json, "follow_rolling")->type == JSON_BOOL &&
						    json_object_get(r.json, "follow_rolling")->u.boolean)
							on_newer = 1;
						cix_response_free(&r);
						if (!on_newer)
							usleep(500000);
					}
					CHECK(on_newer, "#842: labeltest runs on it, and follows its image");
				}
			}

			memset(&r, 0, sizeof(r));
			CHECK(cix_client_request(&client, "POST", "/v1/deployments", goodready, &r) == 0 &&
			          r.status == 204,
			      "#775: store the same deployment with timeout 300");
			cix_response_free(&r);
			/* Asked first what that would do: a restart, and for which
			 * fields. Nothing is stored, so the apply after it still has
			 * all of it to do. */
			memset(&r, 0, sizeof(r));
			CHECK(cix_client_request(&client, "POST", "/v1/deployments/labeltest/apply",
			                         "{\"check\":true}", &r) == 0 &&
			          r.status == 200 && r.body != NULL &&
			          strstr(r.body, "\"restarting\"") != NULL &&
			          strstr(r.body, "\"check\":true") != NULL &&
			          strstr(r.body, "\"image\"") != NULL,
			      "a check says the apply would restart it, and names the changed fields");
			if (r.status != 200)
				fprintf(stderr, "  check said: status=%d body=%s\n", r.status,
				        r.body != NULL ? r.body : "(null)");
			cix_response_free(&r);
			memset(&r, 0, sizeof(r));
			CHECK(cix_client_request(&client, "POST", "/v1/deployments/labeltest/apply", "{}",
			                         &r) == 0 &&
			          r.status == 202 && r.body != NULL &&
			          strstr(r.body, "\"restarting\"") != NULL,
			      "#775: a valid change to the running container still restarts it (202)");
			if (r.status != 202)
				fprintf(stderr, "  re-apply said: status=%d body=%s\n", r.status,
				        r.body != NULL ? r.body : "(null)");
			cix_response_free(&r);
		}

		CHECK(cix_client_request(&client, "DELETE", "/v1/containers/labeltest", NULL, &r) == 0,
		      "rm labeltest");
		cix_response_free(&r);
		CHECK(wait_container_gone(&client, "labeltest") == 0,
		      "the deleted labeltest finishes tearing down");
	}

	/* --- scenario 6 (#696): apply with a secret neither given nor kept
	 * is refused, naming the missing key, and creates nothing. It used
	 * to create the container with the literal placeholder in its file
	 * -- which is how two cores on 192.168.15.95 ran with
	 * "{{SECRET:RIP_PASSWORD}}" as their RIP password and lost every
	 * route back to their networks. A deployment never given its secret,
	 * since crtest's is kept. --- */
	{
		static const char nosec[] =
		    "{\"name\":\"crnosec\",\"content\":\"{\\\"name\\\":\\\"crnosec\\\",\\\"image\\\":"
		    "\\\"base\\\",\\\"services\\\":[{\\\"name\\\":\\\"main\\\",\\\"on_exit\\\":"
		    "\\\"fail-container\\\",\\\"cmd\\\":[\\\"/bin/true\\\"]}],\\\"restart\\\":\\\"no\\\","
		    "\\\"files\\\":[{\\\"path\\\":\\\"/etc/secret.conf\\\",\\\"content\\\":"
		    "\\\"password={{SECRET:QW}}\\\\n\\\"}]}\"}";

		memset(&r, 0, sizeof(r));
		CHECK(cix_client_request(&client, "POST", "/v1/deployments", nosec, &r) == 0 &&
		          r.status == 204,
		      "add crnosec, a deployment never given its secret");
		cix_response_free(&r);
	}
	memset(&r, 0, sizeof(r));
	CHECK(cix_client_request(&client, "POST", "/v1/deployments/crnosec/apply", "{}", &r) == 0 &&
	          r.status == 400 && r.body != NULL && strstr(r.body, "QW") != NULL,
	      "apply-recipe with a secret missing is refused, naming it (400)");
	cix_response_free(&r);

	memset(&r, 0, sizeof(r));
	CHECK(cix_client_request(&client, "GET", "/v1/containers/crnosec", NULL, &r) == 0 &&
	          r.status == 404,
	      "and no container was created");
	cix_response_free(&r);
	memset(&r, 0, sizeof(r));
	CHECK(cix_client_request(&client, "DELETE", "/v1/deployments/crnosec", NULL, &r) == 0 &&
	          r.status == 204,
	      "remove crnosec again");
	cix_response_free(&r);

	/* --- scenario 6.5 (issue #66): {{LDAP:FIELD}} tokens resolve from
	 * the daemon's own LDAP client config -- no per-apply secret, no
	 * copied values in the recipe. Also proves the two token families
	 * coexist in one file and the bind credential flows only into the
	 * rendered container, never out of GET /ldap/config. --- */
	CHECK(cix_client_request(&client, "DELETE", "/v1/containers/crtest", NULL, &r) == 0,
	      "rm crtest to free the name for the LDAP-token scenario");
	cix_response_free(&r);
	CHECK(wait_container_gone(&client, "crtest") == 0,
	      "the deleted crtest finishes tearing down, freeing its name");
	memset(&r, 0, sizeof(r));
	CHECK(cix_client_request(&client, "PUT", "/v1/ldap/config",
	                         "{\"client_uri\":\"ldap://10.9.9.9:3893/\","
	                         "\"base_dn\":\"dc=crt,dc=local\","
	                         "\"bind_dn\":\"cn=svc,dc=crt,dc=local\","
	                         "\"bind_password\":\"tokpw\"}", &r) == 0 &&
	          r.status == 200,
	      "PUT ldap client config for token substitution");
	cix_response_free(&r);
	{
		static const char ldap_recipe_body[] =
		    "{\"name\":\"crtest\",\"content\":\"{"
		    "\\\"name\\\":\\\"crtest\\\",\\\"image\\\":\\\"base\\\","
		    "\\\"services\\\":[{\\\"name\\\":\\\"main\\\",\\\"on_exit\\\":\\\"fail-container\\\",\\\"cmd\\\":[\\\"/bin/true\\\"]}],"
		    "\\\"files\\\":[{\\\"path\\\":\\\"/etc/nslcd.conf\\\","
		    "\\\"content\\\":\\\"uri {{LDAP:URI}}\\\\nbase {{LDAP:BASE_DN}}\\\\n"
		    "binddn {{LDAP:BIND_DN}}\\\\nbindpw {{LDAP:BIND_PASSWORD}}\\\\n\\\"}]}\"}";

		memset(&r, 0, sizeof(r));
		CHECK(cix_client_request(&client, "POST", "/v1/deployments", ldap_recipe_body,
		                         &r) == 0 &&
		          (r.status == 204 || r.status == 201),
		      "add recipe carrying {{LDAP:*}} tokens");
		cix_response_free(&r);
	}
	memset(&r, 0, sizeof(r));
	CHECK(cix_client_request(&client, "POST", "/v1/deployments/crtest/apply", "{}", &r) ==
	              0 &&
	          r.status == 201,
	      "apply the LDAP-token recipe with NO secrets at all (201)");
	if (r.status != 201)
		fprintf(stderr, "  apply said: status=%d body=%s\n", r.status,
		        r.body != NULL ? r.body : "(null)");
	cix_response_free(&r);
	memset(&r, 0, sizeof(r));
	CHECK(cix_client_request(&client, "GET", "/v1/containers/crtest/files?path=/etc/nslcd.conf",
	                         NULL, &r) == 0 &&
	          r.status == 200,
	      "GET the rendered nslcd.conf back out of the real container");
	CHECK(r.body != NULL && strstr(r.body, "uri ldap://10.9.9.9:3893/") != NULL &&
	          strstr(r.body, "base dc=crt,dc=local") != NULL &&
	          strstr(r.body, "bindpw tokpw") != NULL,
	      "all four {{LDAP:*}} tokens substituted from daemon config");
	cix_response_free(&r);

	/* --- scenario 6.6 (#327): {{LDAP:URI}} is DERIVED from the
	 * registered LDAP servers, not read straight off client_uri.
	 *
	 * Scenario 6.5 above sets an explicit client_uri, so it only ever
	 * exercised the branch that already worked -- which is exactly why
	 * this shipped. With no explicit list, the daemon's own nslcd.conf
	 * rendering used ldap_effective_client_uri() while the token path
	 * read the raw (empty) field and left "{{LDAP:URI}}" verbatim, so
	 * one container create produced two files disagreeing about the
	 * same servers. That is #66's own spec unmet: the token is meant to
	 * be "rendered from the registered-servers list".
	 *
	 * The failure it caused was narrow and misleading rather than loud:
	 * nslcd holds the good value, so password and NSS lookups work,
	 * while sshd's AuthorizedKeysCommand sources the token file and
	 * searches a nonsense URI -- reporting no keys for the user instead
	 * of a broken configuration. --- */
	memset(&r, 0, sizeof(r));
	CHECK(cix_client_request(&client, "DELETE", "/v1/containers/crtest", NULL, &r) == 0,
	      "rm crtest to free the name for the derived-URI scenario");
	cix_response_free(&r);
	CHECK(wait_container_gone(&client, "crtest") == 0,
	      "the deleted crtest finishes tearing down, freeing its name");
	memset(&r, 0, sizeof(r));
	CHECK(cix_client_request(&client, "POST", "/v1/networks",
	                         "{\"name\":\"crtnet\",\"subnet\":\"172.41.0.0\",\"prefix_len\":24}",
	                         &r) == 0 &&
	          r.status == 201,
	      "create a network, so a registered server has a real address to be derived from");
	cix_response_free(&r);
	memset(&r, 0, sizeof(r));
	CHECK(cix_client_request(&client, "POST", "/v1/containers",
	                         "{\"name\":\"crtldap\",\"image\":\"base\","
	                         "\"services\":[{\"name\":\"main\",\"on_exit\":\"fail-container\",\"cmd\":[\"/bin/true\",\"60\"]}],"
	                         "\"networks\":[\"crtnet\"]}",
	                         &r) == 0 &&
	          r.status == 201,
	      "create a container that stays up long enough to serve as an LDAP server");
	cix_response_free(&r);
	memset(&r, 0, sizeof(r));
	CHECK(cix_client_request(&client, "POST", "/v1/ldap/servers",
	                         "{\"container\":\"crtldap\","
	                         "\"config_path\":\"/etc/glauth/glauth.cfg\"}",
	                         &r) == 0 &&
	          r.status == 201,
	      "register that container as an LDAP server");
	cix_response_free(&r);
	memset(&r, 0, sizeof(r));
	CHECK(cix_client_request(&client, "PUT", "/v1/ldap/config", "{\"client_uri\":\"\"}", &r) == 0 &&
	          r.status == 200,
	      "clear client_uri -- the registered server is now the only thing naming the URI");
	cix_response_free(&r);
	memset(&r, 0, sizeof(r));
	CHECK(cix_client_request(&client, "POST", "/v1/deployments/crtest/apply", "{}", &r) ==
	              0 &&
	          r.status == 201,
	      "re-apply the LDAP-token recipe with no explicit client_uri");
	cix_response_free(&r);
	memset(&r, 0, sizeof(r));
	CHECK(cix_client_request(&client, "GET", "/v1/containers/crtest/files?path=/etc/nslcd.conf",
	                         NULL, &r) == 0 &&
	          r.status == 200,
	      "GET the rendered nslcd.conf for the derived case");
	CHECK(r.body != NULL && strstr(r.body, "{{LDAP:URI}}") == NULL,
	      "{{LDAP:URI}} is not left verbatim when only a registered server names the URI");
	CHECK(r.body != NULL && strstr(r.body, "uri ldap://172.41.0.") != NULL &&
	          strstr(r.body, ":3893/") != NULL,
	      "{{LDAP:URI}} resolved to the registered server's own live address");
	if (r.body != NULL && strstr(r.body, "uri ldap://172.41.0.") == NULL)
		fprintf(stderr, "  rendered nslcd.conf was: %s\n", r.body);
	cix_response_free(&r);

	/* --- scenario 7: apply on a name with no stored recipe is 404 --- */
	memset(&r, 0, sizeof(r));
	CHECK(cix_client_request(&client, "POST", "/v1/deployments/noexist/apply", "{}", &r) ==
	              0 &&
	          r.status == 404,
	      "apply-recipe on an unknown recipe name is 404");
	cix_response_free(&r);

	/* --- scenario 8: recipe rm --- */
	memset(&r, 0, sizeof(r));
	CHECK(cix_client_request(&client, "DELETE", "/v1/deployments/crtest", NULL, &r) == 0 &&
	          r.status == 204,
	      "DELETE /v1/deployments/crtest");
	cix_response_free(&r);
	memset(&r, 0, sizeof(r));
	CHECK(cix_client_request(&client, "GET", "/v1/deployments/crtest", NULL, &r) == 0 &&
	          r.status == 404,
	      "GET removed recipe is 404");
	cix_response_free(&r);

	/*
	 * --- scenario 9 (ADR-0270): a deployment whose image is not built
	 * waits for it, and the wait survives a daemon restart ---
	 *
	 * The restart is the whole point of this scenario, not decoration.
	 * A pending deployment is an INTENT, and an intent that evaporates
	 * on a daemon restart is worse than a refusal: the operator was
	 * told 202 and nothing will ever happen. The in-memory rebuild
	 * queue this leans on (#373) is genuinely lost across a restart,
	 * so the definition has to re-enqueue its own image on the way
	 * back up -- which is only observable by actually restarting.
	 */
	{
		const char *pend_content =
		    "{\"name\":\"pendtest\",\"image\":\"pendimg\",\"services\":[{\"name\":\"main\","
		    "\"on_exit\":\"fail-container\",\"cmd\":[\"/bin/true\"]}],\"restart\":\"no\"}";
		struct json_writer pw;

		/* A freshly created image is UNREALIZED but has a perfectly
		 * valid current version -- the hash of its own empty manifest
		 * (#109). That is exactly the trap this feature had to avoid,
		 * so it is exactly what the test deploys against. */
		memset(&r, 0, sizeof(r));
		CHECK(cix_client_request(&client, "POST", "/v1/images", "{\"name\":\"pendimg\"}", &r) == 0 &&
		          r.status == 201,
		      "POST /v1/images pendimg (empty, unrealized)");
		cix_response_free(&r);

		/* An empty manifest with no image recipe has nothing to
		 * converge toward, so it is refused rather than left waiting
		 * on something that can never arrive. */
		memset(&r, 0, sizeof(r));
		jw_init(&pw);
		jw_obj_open(&pw);
		jw_key(&pw, "name");
		jw_str(&pw, "pendtest");
		jw_key(&pw, "content");
		jw_str(&pw, pend_content);
		jw_obj_close(&pw);
		pw.buf[pw.len] = '\0';
		CHECK(cix_client_request(&client, "POST", "/v1/deployments", pw.buf, &r) == 0 &&
		          r.status == 204,
		      "POST /v1/deployments pendtest");
		jw_free(&pw);
		cix_response_free(&r);

		memset(&r, 0, sizeof(r));
		CHECK(cix_client_request(&client, "POST", "/v1/deployments/pendtest/apply", "", &r) == 0 &&
		          r.status == 400,
		      "apply against an empty image with no recipe is 400, not a wait");
		cix_response_free(&r);

		/* Declare something into the manifest. Now there IS a target
		 * to converge toward, so the same apply waits instead. */
		memset(&r, 0, sizeof(r));
		CHECK(cix_client_request(&client, "POST", "/v1/images/pendimg/manifest",
		                          "{\"package\":\"nosuchpkg\",\"mode\":\"pinned\","
		                          "\"version\":\"1.0-1\"}", &r) == 0 &&
		          r.status == 204,
		      "POST pendimg manifest declares a package");
		cix_response_free(&r);

		memset(&r, 0, sizeof(r));
		CHECK(cix_client_request(&client, "POST", "/v1/deployments/pendtest/apply", "", &r) == 0 &&
		          r.status == 202,
		      "apply against an unrealized image is 202, not 400");
		if (r.json != NULL) {
			CHECK(json_str_field(r.json, "state") != NULL &&
			          strcmp(json_str_field(r.json, "state"), "awaiting-image") == 0,
			      "202 body says awaiting-image");
			CHECK(json_str_field(r.json, "awaiting_image") != NULL &&
			          strcmp(json_str_field(r.json, "awaiting_image"), "pendimg") == 0,
			      "202 body names the image it is waiting for");
		}
		cix_response_free(&r);

		/*
		 * No container is RUNNING -- waiting is not a half-create.
		 *
		 * Not a 404: since ADR-0181 every definition is persisted and
		 * GET /v1/containers/{name} answers from it, so a waiting
		 * deployment reports as a defined, not-running container. What
		 * it must not do is report as "stopped" with no reason, which
		 * for something that has never started once would be true and
		 * useless -- so awaiting_image is what is actually asserted.
		 */
		memset(&r, 0, sizeof(r));
		CHECK(cix_client_request(&client, "GET", "/v1/containers/pendtest", NULL, &r) == 0 &&
		          r.status == 200,
		      "a waiting deployment is visible as a defined container");
		if (r.json != NULL) {
			CHECK(json_str_field(r.json, "status") != NULL &&
			          strcmp(json_str_field(r.json, "status"), "stopped") == 0,
			      "it is not running");
			CHECK(json_str_field(r.json, "awaiting_image") != NULL &&
			          strcmp(json_str_field(r.json, "awaiting_image"), "pendimg") == 0,
			      "and it says WHICH image it is waiting for, not just that it is stopped");
		}
		cix_response_free(&r);

		/* The pipeline reports it at acquire/blocked, naming the image
		 * -- this read-time join IS the failure propagation path
		 * (ADR-0256: status is derived, never stored). */
		memset(&r, 0, sizeof(r));
		if (cix_client_request(&client, "GET", "/v1/pipeline", NULL, &r) == 0 && r.status == 200 &&
		    r.json != NULL) {
			const struct json_value *deps = json_object_get(r.json, "deployments");
			int found = 0;
			size_t k;

			for (k = 0; deps != NULL && deps->type == JSON_ARRAY && k < deps->u.array.count; k++) {
				const struct json_value *d = deps->u.array.items[k];
				const char *dn = json_str_field(d, "name");
				const struct json_value *bo;

				if (dn == NULL || strcmp(dn, "pendtest") != 0)
					continue;
				found = 1;
				CHECK(json_str_field(d, "stage") != NULL &&
				          strcmp(json_str_field(d, "stage"), "acquire") == 0,
				      "pipeline puts the waiting deployment at acquire");
				CHECK(json_str_field(d, "status") != NULL &&
				          strcmp(json_str_field(d, "status"), "blocked") == 0,
				      "pipeline reports it blocked");
				bo = json_object_get(d, "blocked_on");
				CHECK(bo != NULL && json_str_field(bo, "kind") != NULL &&
				          strcmp(json_str_field(bo, "kind"), "image") == 0 &&
				          json_str_field(bo, "name") != NULL &&
				          strcmp(json_str_field(bo, "name"), "pendimg") == 0,
				      "pipeline names the image it is blocked on");
			}
			CHECK(found, "the waiting deployment appears in the pipeline");
		} else {
			CHECK(0, "GET /v1/pipeline while a deployment waits");
		}
		cix_response_free(&r);

		/* The restart. */
		CHECK(test_assert_no_drift(&client, NULL) == 0,
		      "nothing this test changed went unannounced (ADR-0339)");
		CHECK(stop_daemon(daemon_pid) == 0, "daemon stopped for the pending-survives-restart check");
		daemon_pid = start_daemon();
		CHECK(daemon_pid > 0, "daemon restarted");
		CHECK(wait_for_daemon(&client, 100) == 0, "restarted daemon is serving");

		memset(&r, 0, sizeof(r));
		if (cix_client_request(&client, "GET", "/v1/pipeline", NULL, &r) == 0 && r.status == 200 &&
		    r.json != NULL) {
			const struct json_value *deps = json_object_get(r.json, "deployments");
			int still_waiting = 0;
			size_t k;

			for (k = 0; deps != NULL && deps->type == JSON_ARRAY && k < deps->u.array.count; k++) {
				const struct json_value *d = deps->u.array.items[k];
				const char *dn = json_str_field(d, "name");
				const char *st = json_str_field(d, "status");
				const char *sg = json_str_field(d, "stage");

				if (dn != NULL && strcmp(dn, "pendtest") == 0 && st != NULL && sg != NULL &&
				    strcmp(st, "blocked") == 0 && strcmp(sg, "acquire") == 0)
					still_waiting = 1;
			}
			CHECK(still_waiting, "the deployment is STILL waiting after a daemon restart");
		} else {
			CHECK(0, "GET /v1/pipeline after the restart");
		}
		cix_response_free(&r);

		/* Still no container, and the definition did not quietly become
		 * an ordinary stopped one. */
		memset(&r, 0, sizeof(r));
		if (cix_client_request(&client, "GET", "/v1/containers/pendtest", NULL, &r) == 0 &&
		    r.status == 200 && r.json != NULL) {
			CHECK(json_str_field(r.json, "awaiting_image") != NULL &&
			          strcmp(json_str_field(r.json, "awaiting_image"), "pendimg") == 0,
			      "the persisted definition still names its image after the restart");
		} else {
			CHECK(0, "GET the waiting deployment after the restart");
		}
		cix_response_free(&r);

		memset(&r, 0, sizeof(r));
		cix_client_request(&client, "DELETE", "/v1/deployments/pendtest", NULL, &r);
		cix_response_free(&r);
	}

	/* Enumerated cleanup, never a hand-kept list: a leaked bridge makes
	 * the NEXT run's network create fail with a 500 that reads exactly
	 * like a code regression (test_cleanup.h). */
	CHECK(test_cleanup_containers_and_network(&client, "crtnet") == 0,
	      "containers and crtnet removed, leaving no host bridge behind");

	CHECK(test_assert_no_drift(&client, NULL) == 0,
	      "nothing this test changed went unannounced (ADR-0339)");
	CHECK(stop_daemon(daemon_pid) == 0, "daemon shut down cleanly");
	test_data_dir_cleanup(g_data_dir);

	if (g_failures > 0) {
		fprintf(stderr, "test_deployment: %d failure(s)\n", g_failures);
		return 1;
	}
	printf("test_deployment: OK\n");
	return 0;
}
