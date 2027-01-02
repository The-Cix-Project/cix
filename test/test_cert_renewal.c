/*
 * ADR-0431: certificates renew themselves, and whatever runs on one is put
 * on the new one. The daemon is told to take the date to be 300 days on at
 * its first look (--test-cert-renewal), so every year-long certificate is
 * in the last third of its life then, once. The first look waits for a file
 * the test makes when it has noted what it compares with, so a slow setup
 * cannot make the look come first; the setup is delayed on purpose to prove it.
 *
 *   - a cert no container owns, and one a container was issued, both get
 *     a new certificate for the same key;
 *   - so does the intermediate CA, for the same key and name;
 *   - both containers restart onto it, once;
 *   - a container that is never restarted by the daemon keeps running.
 */
#include "httpclient.h"
#include "json.h"
#include "test_drift.h"
#include "test_image_fixture.h"

#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

#define TEST_PORT 7857
#define PORT_ARG "--port=7857"
/* Exercise the timer while setup is still in progress. Delay the baseline
 * past even the original 12-second deadline (#865). Only the ready file
 * permits renewal, however long setup actually takes. */
#define FIRST_LOOK_SECONDS 5
#define SETUP_DELAY_SECONDS 13
#define READY_FILE "test-cert-renewal-ready"

static char g_data_dir[PATH_MAX];
static int g_failures;

#define CHECK(cond, ...) \
	do { \
		if (!(cond)) { \
			fprintf(stderr, "FAIL: "); \
			fprintf(stderr, __VA_ARGS__); \
			fprintf(stderr, "\n"); \
			g_failures++; \
		} \
	} while (0)

static pid_t start_daemon(void)
{
	static char data_dir_arg[PATH_MAX + 11];
	static char look_arg[40];
	char *dargv[5];
	pid_t pid;

	snprintf(data_dir_arg, sizeof(data_dir_arg), "--data-dir=%s", g_data_dir);
	snprintf(look_arg, sizeof(look_arg), "--test-cert-renewal=%d", FIRST_LOOK_SECONDS);
	dargv[0] = "build/cixd";
	dargv[1] = PORT_ARG;
	dargv[2] = data_dir_arg;
	dargv[3] = look_arg;
	dargv[4] = NULL;
	pid = fork();
	if (pid == 0) {
		execve("build/cixd", dargv, environ);
		perror("execve build/cixd");
		_exit(127);
	}
	return pid;
}

/* One request whose status must be `want`; a string field of the answer
 * goes to out when field is given. */
static void ask(const struct cix_client *c, const char *method, const char *path, const char *body,
                int want, const char *field, char *out, size_t out_size)
{
	struct cix_response r;
	const char *v;

	if (out != NULL)
		out[0] = '\0';
	memset(&r, 0, sizeof(r));
	if (cix_client_request(c, method, path, body, &r) != 0 || r.status != want) {
		CHECK(0, "%s %s: status %d, wanted %d: %.300s", method, path, r.status, want,
		      r.body != NULL ? r.body : "");
	} else if (field != NULL) {
		v = json_as_string(json_object_get(r.json, field));
		snprintf(out, out_size, "%s", v != NULL ? v : "");
	}
	cix_response_free(&r);
}

static long pid_of(const struct cix_client *c, const char *name)
{
	struct cix_response r;
	char path[128];
	long pid = -1;

	snprintf(path, sizeof(path), "/v1/containers/%s", name);
	memset(&r, 0, sizeof(r));
	if (cix_client_request(c, "GET", path, NULL, &r) == 0 && r.status == 200) {
		const char *status = json_as_string(json_object_get(r.json, "status"));

		if (status != NULL && strcmp(status, "running") == 0)
			pid = (long)json_as_number(json_object_get(r.json, "pid"));
	}
	cix_response_free(&r);
	return pid;
}

static void read_key(const char *name, char *out, size_t out_size)
{
	char path[PATH_MAX];
	FILE *f;
	size_t n;

	out[0] = '\0';
	snprintf(path, sizeof(path), "%s/state/pki/certs/%s.key", g_data_dir, name);
	f = fopen(path, "r");
	if (f == NULL) {
		CHECK(0, "cannot open %s", path);
		return;
	}
	n = fread(out, 1, out_size - 1, f);
	out[n] = '\0';
	fclose(f);
}

static void make_container(const struct cix_client *c, const char *name, const char *tls,
                           const char *restart)
{
	char body[512];

	snprintf(body, sizeof(body),
	         "{\"name\":\"%s\",\"image\":\"base\",\"restart\":\"%s\",%s,\"services\":[{"
	         "\"name\":\"main\",\"on_exit\":\"fail-container\","
	         "\"cmd\":[\"/bin/true\",\"600\",\"0\"]}]}",
	         name, restart, tls);
	ask(c, "POST", "/v1/containers", body, 201, NULL, NULL, 0);
}

int main(void)
{
	static const char *const names[3] = { "issued", "uses", "once" };
	static const char *const certs[2] = { "issued", "shared" };
	struct cix_client client;
	char before[2][80], after[2][80], key_before[2][4096], key_after[2][4096];
	char image_dir[PATH_MAX], version[128], rootfs[PATH_MAX], path[128], shared_name[256];
	long pid_before[3], pid_new[3] = { -1, -1, -1 };
	pid_t daemon_pid;
	char issuer_before[80], issuer_after[80], issuer_subject[160];
	int i, k, status;

	if (test_data_dir_create(g_data_dir, sizeof(g_data_dir)) != 0)
		return 1;
	daemon_pid = start_daemon();
	if (daemon_pid < 0)
		return 1;
	cix_client_init(&client, "127.0.0.1", TEST_PORT);
	for (i = 0; i < 100; i++) {
		struct cix_response r;

		memset(&r, 0, sizeof(r));
		k = cix_client_request(&client, "GET", "/v1/health", NULL, &r);
		cix_response_free(&r);
		if (k == 0)
			break;
		usleep(100000);
	}

	snprintf(image_dir, sizeof(image_dir), "%s/rebuildable/images/base", g_data_dir);
	CHECK(test_image_fixture_read_current_version(image_dir, version, sizeof(version)) == 0,
	      "read the base image's version");
	snprintf(rootfs, sizeof(rootfs), "%s/%s/rootfs", image_dir, version);
	CHECK(test_image_fixture_build(rootfs, "build/daemon_child", "true") == 0,
	      "make the base image runnable");

	ask(&client, "POST", "/v1/pki/ca", "{}", 201, NULL, NULL, 0);
	/* #844: a year long, so it is due at that look like the rest. */
	ask(&client, "POST", "/v1/pki/intermediate", "{\"common_name\":\"Test Issuing CA\",\"days\":365}", 201,
	    "serial", issuer_before, sizeof(issuer_before));
	/* The name it is stored under: the daemon qualifies a bare one. */
	ask(&client, "POST", "/v1/pki/certs", "{\"name\":\"shared\"}", 201, "name", shared_name,
	    sizeof(shared_name));
	make_container(&client, "issued", "\"pki_issue\":true", "always");
	make_container(&client, "uses", "\"pki_cert\":\"shared\"", "always");
	make_container(&client, "once", "\"pki_cert\":\"shared\"", "no");

	/* A slow machine, made on purpose: the first look is past due before the
	 * serials below are noted. The daemon must still wait for the ready file. */
	sleep(SETUP_DELAY_SECONDS);

	for (i = 0; i < 2; i++) {
		const char *cert = i == 0 ? certs[0] : shared_name;

		snprintf(path, sizeof(path), "/v1/pki/certs/%s", cert);
		ask(&client, "GET", path, NULL, 200, "serial", before[i], sizeof(before[i]));
		read_key(cert, key_before[i], sizeof(key_before[i]));
	}
	for (i = 0; i < 3; i++) {
		pid_before[i] = pid_of(&client, names[i]);
		CHECK(pid_before[i] > 0, "%s runs", names[i]);
	}

	/* The intermediate was due at the simulated date. Its original serial
	 * must still be visible immediately before we permit the first look. */
	{
		char current[sizeof(issuer_before)];
		char ready_path[PATH_MAX + sizeof(READY_FILE) + 1];

		ask(&client, "GET", "/v1/pki/intermediate", NULL, 200, "serial", current, sizeof(current));
		CHECK(current[0] != '\0' && strcmp(current, issuer_before) == 0,
		      "the intermediate CA keeps its original serial until setup is ready");

		snprintf(ready_path, sizeof(ready_path), "%s/%s", g_data_dir, READY_FILE);
		FILE *ready = fopen(ready_path, "w");

		CHECK(ready != NULL && fclose(ready) == 0, "make the ready file");
	}

	/* The look comes within a second of that, and a restart within 60 s of it. */
	for (k = 0; k < 220; k++) {
		pid_new[0] = pid_of(&client, names[0]);
		pid_new[1] = pid_of(&client, names[1]);
		if (pid_new[0] > 0 && pid_new[0] != pid_before[0] && pid_new[1] > 0 &&
		    pid_new[1] != pid_before[1])
			break;
		usleep(500000);
	}
	for (i = 0; i < 2; i++) {
		const char *cert = i == 0 ? certs[0] : shared_name;

		CHECK(pid_new[i] > 0 && pid_new[i] != pid_before[i],
		      "%s restarted onto its new certificate (pid %ld, then %ld)", names[i],
		      pid_before[i], pid_new[i]);
		snprintf(path, sizeof(path), "/v1/pki/certs/%s", cert);
		ask(&client, "GET", path, NULL, 200, "serial", after[i], sizeof(after[i]));
		CHECK(after[i][0] != '\0' && strcmp(before[i], after[i]) != 0,
		      "%s has a new certificate (serial %s, then %s)", cert, before[i], after[i]);
		read_key(cert, key_after[i], sizeof(key_after[i]));
		CHECK(key_after[i][0] != '\0' && strcmp(key_before[i], key_after[i]) == 0,
		      "%s keeps its key", cert);
	}

	ask(&client, "GET", "/v1/pki/intermediate", NULL, 200, "serial", issuer_after, sizeof(issuer_after));
	ask(&client, "GET", "/v1/pki/intermediate", NULL, 200, "subject", issuer_subject,
	    sizeof(issuer_subject));
	CHECK(issuer_after[0] != '\0' && strcmp(issuer_before, issuer_after) != 0 &&
	          strstr(issuer_subject, "Test Issuing CA") != NULL,
	      "the intermediate CA is renewed too (serial %s, then %s, subject %s)", issuer_before,
	      issuer_after, issuer_subject);

	/* What the restarted container was given is the new certificate. */
	{
		struct cix_response r, f;
		const char *pem;

		snprintf(path, sizeof(path), "/v1/pki/certs/%s", shared_name);
		memset(&r, 0, sizeof(r));
		memset(&f, 0, sizeof(f));
		CHECK(cix_client_request(&client, "GET", path, NULL, &r) == 0 &&
		          cix_client_request(&client, "GET",
		                             "/v1/containers/uses/files?path=/etc/cix-tls/tls.crt", NULL,
		                             &f) == 0,
		      "read the certificate and the container's copy");
		pem = r.json != NULL ? json_as_string(json_object_get(r.json, "cert_pem")) : NULL;
		CHECK(pem != NULL && f.body != NULL && strstr(f.body, pem) != NULL,
		      "the container's tls.crt is the new certificate");
		cix_response_free(&r);
		memset(&r, 0, sizeof(r));
		pem = NULL;
		if (cix_client_request(&client, "GET", "/v1/pki/intermediate", NULL, &r) == 0 && r.json != NULL)
			pem = json_as_string(json_object_get(r.json, "cert_pem"));
		CHECK(pem != NULL && f.body != NULL && strstr(f.body, pem) != NULL,
		      "and carries the new intermediate after it");
		cix_response_free(&r);
		cix_response_free(&f);
	}

	/* Two more looks, and every restart they could have armed (60 s):
	 * nothing is due, so nothing restarts again. */
	sleep(2 * FIRST_LOOK_SECONDS + 62);
	CHECK(pid_of(&client, names[0]) == pid_new[0] && pid_of(&client, names[1]) == pid_new[1],
	      "neither is restarted a second time");
	CHECK(pid_of(&client, names[2]) == pid_before[2],
	      "a container with restart \"no\" is left running");

	for (i = 0; i < 3; i++) {
		snprintf(path, sizeof(path), "/v1/containers/%s", names[i]);
		ask(&client, "DELETE", path, NULL, 204, NULL, NULL, 0);
	}
	if (test_assert_no_drift(&client, NULL) != 0)
		g_failures++;
	kill(daemon_pid, SIGTERM);
	CHECK(waitpid(daemon_pid, &status, 0) == daemon_pid && WIFEXITED(status) &&
	          WEXITSTATUS(status) == 0,
	      "the daemon exits cleanly");
	test_data_dir_cleanup(g_data_dir);
	if (g_failures > 0) {
		fprintf(stderr, "test_cert_renewal: %d failure(s)\n", g_failures);
		return 1;
	}
	printf("test_cert_renewal: OK\n");
	return 0;
}
