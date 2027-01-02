/*
 * Phase 9 parts 1-2 end-to-end test: proves the PKI resource family
 * (POST/GET /v1/pki/ca, POST/GET/DELETE /v1/pki/certs -- daemon/src/pki.c)
 * over real HTTP, with real cryptographic verification as the actual
 * payoff -- not a config-file or string check. Actual crypto (keypair
 * generation, CSR signing) is done by the daemon shelling out to the
 * system's real, unmodified openssl binary (ADR-0007: hand-rolled
 * applies to this project's own platform components, not real
 * software it invokes). Part 2 additionally proves automatic
 * per-container cert issuance + delivery into a running container's
 * own filesystem via /proc/<pid>/root/ (ADR-0013).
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
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

#define TEST_PORT 7627
#define PORT_ARG "--port=7627"

static char g_data_dir[PATH_MAX];
static char g_pki_state_dir[PATH_MAX];
static char g_pki_image_root[PATH_MAX];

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
 * #549: the regression gate for container_create() returning only once
 * the child has exec'd (src/container.c, wait_for_child_exec()). A
 * cloned child carries the daemon's comm until it execve()s, and
 * cix-init is exec'd only after pivot_root, so a single read of
 * /proc/<pid>/comm straight after the 201 must already show something
 * other than "cixd". No waiting: waiting is what this used to do (#545),
 * and it hid the race rather than proving it gone -- the race failed
 * the first build of 0.2.57-390 and of 0.2.57-391 here, and then
 * test_console_exec in 0.2.57-396 (#549).
 */
static int container_has_execd(int pid)
{
	char path[64], comm[32];
	FILE *f;
	size_t n;

	snprintf(path, sizeof(path), "/proc/%d/comm", pid);
	f = fopen(path, "r");
	if (f == NULL)
		return 1; /* already gone: the reads that follow report it */
	n = fread(comm, 1, sizeof(comm) - 1, f);
	fclose(f);
	comm[n] = '\0';
	if (strncmp(comm, "cixd", 4) == 0) {
		fprintf(stderr, "FAIL: container pid %d had not exec'd when its 201 arrived "
		                "(comm %s) -- container_create() returned early (#549)\n",
		        pid, comm);
		return 0;
	}
	return 1;
}

static const char *json_str_field(const struct json_value *obj, const char *key)
{
	return json_as_string(json_object_get(obj, key));
}

static int str_eq(const char *a, const char *b)
{
	return a != NULL && b != NULL && strcmp(a, b) == 0;
}

/* The server's own reason, for a failure message that would otherwise be
 * a bare status. A 500 from POST /containers has a cause and printing
 * only the number costs a whole round trip to find it -- which it did,
 * while working out why test_pki could not join the build gate (#417). */
static const char *err_of(const struct cix_response *r)
{
	const char *e = r->json != NULL ? json_str_field(r->json, "error") : NULL;

	return e != NULL ? e : "(no error field in the response)";
}

/*
 * DELETE a container and wait for it to actually be gone (ADR-0180,
 * #417, #413, #421).
 *
 * Teardown is asynchronous: DELETE returns once it is under way, and
 * until it finishes the name is still taken. docs/api/README.md states
 * the protocol in as many words -- "Chain on the settled state, not on
 * the response: poll the container's own GET to 404 (delete) or status
 * \"stopped\" (stop) first" -- and this test was not following it,
 * which is why its delete+recreate round raced.
 *
 * A first attempt at this retried the CREATE past a 409 whose message
 * said "shutting down". That was worse than it looks: it made the test
 * depend on the daemon's error PROSE, and the one time it mattered the
 * message read "already exists" instead, so the retry never fired and
 * the gate failed with the race intact. Polling the resource's own
 * status is what the contract offers; a string in an error body is not
 * an interface.
 *
 * The DELETE's own outcome is CHECKED and printed, which is #421's
 * whole subject: both earlier versions of this discarded it, so every
 * explanation of that 409 had to assume the DELETE was even delivered.
 * It need not have been -- cix_client_request() retries a transport
 * failure three times 250ms apart and then returns -1 having produced
 * no HTTP exchange at all, which on a single-threaded daemon busy
 * elsewhere (this test runs POST /v1/pki/reset, which forks openssl
 * repeatedly) is a real possibility rather than a hypothetical. A
 * container that is simply still there is exactly what "a container
 * with this name already exists" is for.
 *
 * Returns 0 once GET says 404, -1 otherwise -- immediately on a DELETE
 * that did not land, rather than after a 30s wait that names nothing.
 */
static int delete_container_and_wait(const struct cix_client *c, const char *name)
{
	char path[128];
	int waited = 0;

	snprintf(path, sizeof(path), "/v1/containers/%s", name);
	{
		struct cix_response r;
		int rc;

		memset(&r, 0, sizeof(r));
		rc = cix_client_request(c, "DELETE", path, NULL, &r);
		/* One line per delete, unconditionally: the point of #421 is
		 * that this datum was missing when it was needed. */
		fprintf(stderr, "%s: DELETE rc=%d status=%d\n", name, rc, rc == 0 ? r.status : -1);
		if (rc != 0 || (r.status != 204 && r.status != 404)) {
			fprintf(stderr, "FAIL: DELETE %s did not land: rc=%d status=%d: %s\n", name, rc,
			        rc == 0 ? r.status : -1, rc == 0 ? err_of(&r) : "(no response at all)");
			cix_response_free(&r);
			return -1;
		}
		cix_response_free(&r);
	}
	for (;;) {
		struct cix_response r;
		int status = 0, rc;

		memset(&r, 0, sizeof(r));
		rc = cix_client_request(c, "GET", path, NULL, &r);
		if (rc == 0)
			status = r.status;
		if (status == 404) {
			cix_response_free(&r);
			return 0;
		}
		if (waited >= 30000) {
			fprintf(stderr,
			        "%s: still present %dms after a 204 DELETE (GET rc=%d status=%d): %s\n",
			        name, waited, rc, status,
			        rc == 0 && r.body != NULL ? r.body : "(no body)");
			cix_response_free(&r);
			return -1;
		}
		cix_response_free(&r);
		usleep(250000);
		waited += 250;
	}
}

static int json_has_field(const struct json_value *obj, const char *key)
{
	return json_object_get(obj, key) != NULL;
}

static pid_t start_daemon(unsigned int delay_seconds)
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
		if (delay_seconds != 0)
			sleep(delay_seconds);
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

/* Removes any pre-existing CA state so this test is deterministic and
 * rerunnable regardless of what a previous run left behind -- there
 * is no CA-delete endpoint (a deliberate v1 boundary: no CA
 * regeneration), so this is the only way to guarantee a clean slate
 * for the "before bootstrap" assertions on every run. */
static void reset_pki_state_dir(void)
{
	char cmd[PATH_MAX + 16];

	snprintf(cmd, sizeof(cmd), "rm -rf '%s'", g_pki_state_dir);
	system(cmd);
}

/* Runs `openssl <args...>` (NULL-terminated argv after argv[0]) and
 * returns 0 if it exits successfully, -1 otherwise -- used for real
 * cryptographic verification (chain validation, SAN inspection), not
 * a string match against the returned PEM. */
static int run_openssl_argv(char *const argv[])
{
	pid_t pid;
	int status;

	pid = fork();
	if (pid < 0) {
		perror("fork");
		return -1;
	}
	if (pid == 0) {
		execve("/usr/bin/openssl", argv, environ);
		perror("execve openssl");
		_exit(127);
	}
	if (waitpid(pid, &status, 0) != pid)
		return -1;
	return (WIFEXITED(status) && WEXITSTATUS(status) == 0) ? 0 : -1;
}

static int write_file(const char *path, const char *content)
{
	FILE *f = fopen(path, "w");

	if (f == NULL) {
		perror(path);
		return -1;
	}
	if (fputs(content, f) == EOF) {
		fclose(f);
		return -1;
	}
	fclose(f);
	return 0;
}

int main(void)
{
	pid_t daemon_pid;
	struct cix_client client;
	int ok = 1;
	struct cix_response r;
	char ca_cert_pem[8192] = { 0 };
	char leaf_cert_pem[8192] = { 0 };

	if (test_data_dir_create(g_data_dir, sizeof(g_data_dir)) != 0)
		return 1;
	snprintf(g_pki_state_dir, sizeof(g_pki_state_dir), "%s/state/pki", g_data_dir);
	snprintf(g_pki_image_root, sizeof(g_pki_image_root), "%s/rebuildable/images/pkitest/v1/rootfs", g_data_dir);

	reset_pki_state_dir();
	{
		char image_dir[PATH_MAX];

		snprintf(image_dir, sizeof(image_dir), "%s/rebuildable/images/pkitest", g_data_dir);
		if (test_image_fixture_write_manifest(image_dir, "v1") != 0) {
			test_data_dir_cleanup(g_data_dir);
			return 1;
		}
	}

	if (test_image_fixture_build(g_pki_image_root, "build/daemon_child", "daemon_child") != 0) {
		fprintf(stderr, "FAIL: could not stage pkitest image\n");
		test_data_dir_cleanup(g_data_dir);
		return 1;
	}

	daemon_pid = start_daemon(0);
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

	/* 1. before bootstrap: GET ca -> 404, POST certs -> 400 */
	memset(&r, 0, sizeof(r));
	if (cix_client_request(&client, "GET", "/v1/pki/ca", NULL, &r) != 0 || r.status != 404) {
		fprintf(stderr, "FAIL: GET /v1/pki/ca before bootstrap expected 404, got %d\n", r.status);
		ok = 0;
	}
	cix_response_free(&r);

	memset(&r, 0, sizeof(r));
	if (cix_client_request(&client, "POST", "/v1/pki/certs", "{\"name\":\"svc\"}", &r) != 0 ||
	    r.status != 400) {
		fprintf(stderr, "FAIL: POST /v1/pki/certs before bootstrap expected 400, got %d\n",
		        r.status);
		ok = 0;
	}
	cix_response_free(&r);

	memset(&r, 0, sizeof(r));
	if (cix_client_request(&client, "POST", "/v1/containers",
	                       "{\"name\":\"earlypki\",\"image\":\"pkitest\","
	                       "\"services\":[{\"name\":\"main\",\"on_exit\":\"fail-container\",\"cmd\":[\"/bin/daemon_child\"]}],\"pki_issue\":true}",
	                       &r) != 0 ||
	    r.status != 400) {
		fprintf(stderr, "FAIL: pki_issue before CA bootstrap expected 400, got %d\n", r.status);
		ok = 0;
	}
	cix_response_free(&r);

	/* 2. bootstrap the CA; confirm subject/serial/dates populated and
	 * cert_pem is real, parseable PEM (round-tripped through openssl
	 * itself, not a string check); a second bootstrap is 409. */
	memset(&r, 0, sizeof(r));
	if (cix_client_request(&client, "POST", "/v1/pki/ca", "{\"common_name\":\"Test Root CA\"}",
	                       &r) != 0 ||
	    r.status != 201 || !str_eq(json_str_field(r.json, "subject"), "CN = Test Root CA") ||
	    json_str_field(r.json, "serial") == NULL || json_str_field(r.json, "not_after") == NULL ||
	    json_str_field(r.json, "cert_pem") == NULL) {
		fprintf(stderr, "FAIL: POST /v1/pki/ca, status=%d\n", r.status);
		ok = 0;
	} else {
		snprintf(ca_cert_pem, sizeof(ca_cert_pem), "%s", json_str_field(r.json, "cert_pem"));
	}
	cix_response_free(&r);

	memset(&r, 0, sizeof(r));
	if (cix_client_request(&client, "POST", "/v1/pki/ca", "{}", &r) != 0 || r.status != 409) {
		fprintf(stderr, "FAIL: second POST /v1/pki/ca expected 409, got %d\n", r.status);
		ok = 0;
	}
	cix_response_free(&r);

	/* ADR-0395: a root made now carries keyUsage, so re-issuing it is
	 * refused -- there is nothing to add. (gibsson-1's root, made before,
	 * lacked it, and Python 3.13 refused every chain under it.) */
	memset(&r, 0, sizeof(r));
	if (cix_client_request(&client, "POST", "/v1/pki/ca/reissue", NULL, &r) != 0 ||
	    r.status != 409) {
		fprintf(stderr, "FAIL: ADR-0395 re-issuing a new root answered %d, expected 409\n",
		        r.status);
		ok = 0;
	}
	cix_response_free(&r);

	if (ca_cert_pem[0] != '\0') {
		char scratch_dir[] = "/tmp/cix_test_pki_XXXXXX";
		char ca_path[128], leaf_path[128];

		if (mkdtemp(scratch_dir) == NULL) {
			fprintf(stderr, "FAIL: mkdtemp\n");
			ok = 0;
		} else {
			snprintf(ca_path, sizeof(ca_path), "%s/ca.crt", scratch_dir);
			write_file(ca_path, ca_cert_pem);

			{
				char *argv[] = { "/usr/bin/openssl", "x509", "-in", ca_path, "-noout",
					          "-subject", NULL };

				if (run_openssl_argv(argv) != 0) {
					fprintf(stderr, "FAIL: CA cert_pem did not parse as a real x509 cert\n");
					ok = 0;
				}
			}

			/* 3. issue a leaf cert with SANs; real crypto proof:
			 * verify it actually chains to the CA and confirm the
			 * SAN list round-trips through openssl. */
			memset(&r, 0, sizeof(r));
			if (cix_client_request(&client, "POST", "/v1/pki/certs",
			                       "{\"name\":\"svc.internal\",\"sans\":[\"svc.internal\",\"svc\"],"
			                       "\"days\":30}",
			                       &r) != 0 ||
			    r.status != 201 || !str_eq(json_str_field(r.json, "name"), "svc.internal") ||
			    json_str_field(r.json, "cert_pem") == NULL ||
			    json_str_field(r.json, "key_pem") == NULL) {
				fprintf(stderr, "FAIL: POST /v1/pki/certs, status=%d\n", r.status);
				ok = 0;
			} else {
				snprintf(leaf_cert_pem, sizeof(leaf_cert_pem), "%s",
				         json_str_field(r.json, "cert_pem"));
			}
			cix_response_free(&r);

			if (leaf_cert_pem[0] != '\0') {
				snprintf(leaf_path, sizeof(leaf_path), "%s/leaf.crt", scratch_dir);
				write_file(leaf_path, leaf_cert_pem);

				{
					char *argv[] = { "/usr/bin/openssl", "verify", "-CAfile", ca_path,
						          leaf_path, NULL };

					if (run_openssl_argv(argv) != 0) {
						fprintf(stderr,
						        "FAIL: leaf cert does not verify against the CA\n");
						ok = 0;
					}
				}
				{
					char sanbuf[256] = { 0 };
					int pipefd[2];
					pid_t pid;
					int status;

					if (pipe(pipefd) == 0 && (pid = fork()) >= 0) {
						if (pid == 0) {
							char *argv[] = { "/usr/bin/openssl", "x509", "-in", leaf_path,
								          "-noout", "-ext", "subjectAltName", NULL };

							close(pipefd[0]);
							dup2(pipefd[1], STDOUT_FILENO);
							close(pipefd[1]);
							execve("/usr/bin/openssl", argv, environ);
							_exit(127);
						}
						close(pipefd[1]);
						read(pipefd[0], sanbuf, sizeof(sanbuf) - 1);
						close(pipefd[0]);
						waitpid(pid, &status, 0);
					}
					if (strstr(sanbuf, "DNS:svc.internal") == NULL ||
					    strstr(sanbuf, "DNS:svc") == NULL) {
						fprintf(stderr,
						        "FAIL: leaf cert SAN list did not round-trip, got: %s\n",
						        sanbuf);
						ok = 0;
					}
				}
			}

			{
				char cmd[192];

				snprintf(cmd, sizeof(cmd), "rm -rf '%s'", scratch_dir);
				system(cmd);
			}
		}
	} else {
		fprintf(stderr, "FAIL: skipping crypto verification, CA cert_pem was never captured\n");
		ok = 0;
	}

	/* 4. duplicate name -> 409; invalid name -> 400 */
	memset(&r, 0, sizeof(r));
	if (cix_client_request(&client, "POST", "/v1/pki/certs", "{\"name\":\"svc.internal\"}", &r) !=
	        0 ||
	    r.status != 409) {
		fprintf(stderr, "FAIL: duplicate cert name expected 409, got %d\n", r.status);
		ok = 0;
	}
	cix_response_free(&r);

	memset(&r, 0, sizeof(r));
	if (cix_client_request(&client, "POST", "/v1/pki/certs", "{\"name\":\"bad..name\"}", &r) != 0 ||
	    r.status != 400) {
		fprintf(stderr, "FAIL: invalid cert name expected 400, got %d\n", r.status);
		ok = 0;
	}
	cix_response_free(&r);

	/* 5. list is metadata-only; single-get has cert_pem but never key_pem */
	memset(&r, 0, sizeof(r));
	if (cix_client_request(&client, "GET", "/v1/pki/certs", NULL, &r) != 0 || r.status != 200) {
		fprintf(stderr, "FAIL: GET /v1/pki/certs, status=%d\n", r.status);
		ok = 0;
	} else {
		const struct json_value *certs = json_object_get(r.json, "certs");
		int found = 0;
		size_t i;

		if (certs != NULL && certs->type == JSON_ARRAY) {
			for (i = 0; i < certs->u.array.count; i++) {
				const struct json_value *item = certs->u.array.items[i];

				if (str_eq(json_str_field(item, "name"), "svc.internal")) {
					found = 1;
					if (json_has_field(item, "key_pem") || json_has_field(item, "cert_pem")) {
						fprintf(stderr,
						        "FAIL: list view leaked cert_pem/key_pem\n");
						ok = 0;
					}
				}
			}
		}
		if (!found) {
			fprintf(stderr, "FAIL: svc.internal missing from GET /v1/pki/certs\n");
			ok = 0;
		}
	}
	cix_response_free(&r);

	memset(&r, 0, sizeof(r));
	if (cix_client_request(&client, "GET", "/v1/pki/certs/svc.internal", NULL, &r) != 0 ||
	    r.status != 200 || json_str_field(r.json, "cert_pem") == NULL) {
		fprintf(stderr, "FAIL: GET /v1/pki/certs/svc.internal, status=%d\n", r.status);
		ok = 0;
	} else if (json_has_field(r.json, "key_pem")) {
		fprintf(stderr, "FAIL: GET single cert leaked key_pem -- the 'shown once' guarantee is broken\n");
		ok = 0;
	}
	cix_response_free(&r);

	/* 6. delete removes both the index entry and the on-disk files */
	memset(&r, 0, sizeof(r));
	if (cix_client_request(&client, "DELETE", "/v1/pki/certs/svc.internal", NULL, &r) != 0 ||
	    r.status != 204) {
		fprintf(stderr, "FAIL: DELETE svc.internal expected 204, got %d\n", r.status);
		ok = 0;
	}
	cix_response_free(&r);

	memset(&r, 0, sizeof(r));
	if (cix_client_request(&client, "GET", "/v1/pki/certs/svc.internal", NULL, &r) != 0 ||
	    r.status != 404) {
		fprintf(stderr, "FAIL: GET svc.internal after delete expected 404, got %d\n", r.status);
		ok = 0;
	}
	cix_response_free(&r);

	{
		struct stat st;
		char key_path[PATH_MAX], crt_path[PATH_MAX];

		snprintf(key_path, sizeof(key_path), "%s/certs/svc.internal.key", g_pki_state_dir);
		snprintf(crt_path, sizeof(crt_path), "%s/certs/svc.internal.crt", g_pki_state_dir);
		if (stat(key_path, &st) == 0 || stat(crt_path, &st) == 0) {
			fprintf(stderr, "FAIL: svc.internal's key/cert files still exist on disk after delete\n");
			ok = 0;
		}
	}

	/*
	 * 6b. Phase 9 part 2: automatic per-container cert issuance +
	 * delivery. A container created with pki_issue:true gets its own
	 * cert (owner == its own name) delivered into its own filesystem
	 * at /etc/cix-tls/{tls.crt,tls.key} -- read directly via
	 * /proc/<pid>/root/, the same privilege the daemon itself uses
	 * (ADR-0013), not just assumed from a 201 response.
	 */
	{
		int webtls_pid = -1;

		memset(&r, 0, sizeof(r));
		if (cix_client_request(&client, "POST", "/v1/containers",
		                       "{\"name\":\"webtls\",\"image\":\"pkitest\","
		                       "\"services\":[{\"name\":\"main\",\"on_exit\":\"fail-container\",\"cmd\":[\"/bin/daemon_child\",\"20\"]}],\"pki_issue\":true}",
		                       &r) != 0 ||
		    r.status != 201) {
			fprintf(stderr, "FAIL: POST webtls (pki_issue), status=%d: %s\n", r.status,
			        err_of(&r));
			ok = 0;
		} else {
			webtls_pid = (int)json_as_number(json_object_get(r.json, "pid"));
		}
		cix_response_free(&r);

		memset(&r, 0, sizeof(r));
		if (cix_client_request(&client, "GET", "/v1/pki/certs/webtls", NULL, &r) != 0 ||
		    r.status != 200 || !str_eq(json_str_field(r.json, "owner"), "webtls")) {
			fprintf(stderr, "FAIL: GET webtls cert, status=%d, owner=%s\n", r.status,
			        json_str_field(r.json, "owner") ? json_str_field(r.json, "owner") : "(null)");
			ok = 0;
		}
		cix_response_free(&r);

		if (webtls_pid > 0) {
			char proc_path[160];
			struct stat st;

			if (!container_has_execd(webtls_pid))
				ok = 0;
			snprintf(proc_path, sizeof(proc_path), "/proc/%d/root/etc/cix-tls/tls.key",
			         webtls_pid);
			if (stat(proc_path, &st) != 0 || (st.st_mode & 0777) != 0600) {
				fprintf(stderr,
				        "FAIL: delivered tls.key missing or not chmod 0600 (path=%s)\n",
				        proc_path);
				ok = 0;
			}

			snprintf(proc_path, sizeof(proc_path), "/proc/%d/root/etc/cix-tls/tls.crt",
			         webtls_pid);
			{
				FILE *f = fopen(proc_path, "r");
				char delivered_pem[8192] = { 0 };
				size_t n = 0;

				if (f == NULL) {
					fprintf(stderr, "FAIL: could not open delivered tls.crt (%s)\n",
					        proc_path);
					ok = 0;
				} else {
					n = fread(delivered_pem, 1, sizeof(delivered_pem) - 1, f);
					fclose(f);
					delivered_pem[n] = '\0';
				}

				if (n > 0 && ca_cert_pem[0] != '\0') {
					char scratch_dir2[] = "/tmp/cix_test_pki2_XXXXXX";

					if (mkdtemp(scratch_dir2) == NULL) {
						fprintf(stderr, "FAIL: mkdtemp (2)\n");
						ok = 0;
					} else {
						char ca_path2[192], leaf_path2[192], cmd2[224];

						snprintf(ca_path2, sizeof(ca_path2), "%s/ca.crt", scratch_dir2);
						snprintf(leaf_path2, sizeof(leaf_path2), "%s/leaf.crt", scratch_dir2);
						write_file(ca_path2, ca_cert_pem);
						write_file(leaf_path2, delivered_pem);

						{
							char *argv[] = { "/usr/bin/openssl", "verify", "-CAfile",
								          ca_path2, leaf_path2, NULL };

							if (run_openssl_argv(argv) != 0) {
								fprintf(stderr,
								        "FAIL: delivered webtls cert does not "
								        "verify against the CA\n");
								ok = 0;
							}
						}
						snprintf(cmd2, sizeof(cmd2), "rm -rf '%s'", scratch_dir2);
						system(cmd2);
					}
				}
			}
		} else {
			fprintf(stderr, "FAIL: webtls never got a pid, skipping delivery checks\n");
			ok = 0;
		}

		/*
		 * #778: pki_names adds extra names to the issued certificate,
		 * needs pki_issue, and a plain restart with the same names
		 * does NOT reissue (the serial stays) -- only a changed name
		 * set does.
		 */
		{
			char serial_before[128] = "", serial_after[128] = "";
			int has_search = 0, has_fqdn = 0;

			memset(&r, 0, sizeof(r));
			if (cix_client_request(&client, "POST", "/v1/containers",
			                       "{\"name\":\"nonames\",\"image\":\"pkitest\","
			                       "\"services\":[{\"name\":\"main\",\"cmd\":[\"/bin/daemon_child\","
			                       "\"20\"]}],\"pki_names\":[\"search\"]}",
			                       &r) != 0 ||
			    r.status != 400 || r.body == NULL || strstr(r.body, "pki_issue") == NULL) {
				fprintf(stderr, "FAIL: #778 pki_names without pki_issue: status=%d %s\n",
				        r.status, err_of(&r));
				ok = 0;
			}
			cix_response_free(&r);

			/* ADR-0406: pki_key_gid needs a certificate to stage, and a
			 * group id in range. */
			memset(&r, 0, sizeof(r));
			if (cix_client_request(&client, "POST", "/v1/containers",
			                       "{\"name\":\"nokeygid\",\"image\":\"pkitest\","
			                       "\"services\":[{\"name\":\"main\",\"cmd\":[\"/bin/daemon_child\","
			                       "\"20\"]}],\"pki_key_gid\":70}",
			                       &r) != 0 ||
			    r.status != 400 || r.body == NULL || strstr(r.body, "pki_key_gid") == NULL) {
				fprintf(stderr, "FAIL: ADR-0406 pki_key_gid without a cert: status=%d %s\n",
				        r.status, err_of(&r));
				ok = 0;
			}
			cix_response_free(&r);
			memset(&r, 0, sizeof(r));
			if (cix_client_request(&client, "POST", "/v1/containers",
			                       "{\"name\":\"badkeygid\",\"image\":\"pkitest\","
			                       "\"services\":[{\"name\":\"main\",\"cmd\":[\"/bin/daemon_child\","
			                       "\"20\"]}],\"pki_issue\":true,\"pki_key_gid\":70000}",
			                       &r) != 0 ||
			    r.status != 400 || r.body == NULL || strstr(r.body, "pki_key_gid") == NULL) {
				fprintf(stderr, "FAIL: ADR-0406 pki_key_gid out of range: status=%d %s\n",
				        r.status, err_of(&r));
				ok = 0;
			}
			cix_response_free(&r);

			memset(&r, 0, sizeof(r));
			if (cix_client_request(&client, "POST", "/v1/containers",
			                       "{\"name\":\"aliastls\",\"image\":\"pkitest\","
			                       "\"services\":[{\"name\":\"main\",\"on_exit\":\"fail-container\","
			                       "\"cmd\":[\"/bin/daemon_child\",\"60\"]}],\"restart\":\"always\","
			                       "\"pki_issue\":true,"
			                       "\"pki_names\":[\"search\",\"search.example.test\"]}",
			                       &r) != 0 ||
			    r.status != 201) {
				fprintf(stderr, "FAIL: #778 POST aliastls, status=%d: %s\n", r.status,
				        err_of(&r));
				ok = 0;
			}
			cix_response_free(&r);

			memset(&r, 0, sizeof(r));
			if (cix_client_request(&client, "GET", "/v1/pki/certs/aliastls", NULL, &r) == 0 &&
			    r.status == 200 && r.json != NULL) {
				const struct json_value *jsans = json_object_get(r.json, "sans");
				size_t k;

				for (k = 0; jsans != NULL && jsans->type == JSON_ARRAY &&
				            k < jsans->u.array.count;
				     k++) {
					const char *s = json_as_string(jsans->u.array.items[k]);

					has_search = has_search || str_eq(s, "search");
					has_fqdn = has_fqdn || str_eq(s, "search.example.test");
				}
				if (json_str_field(r.json, "serial") != NULL)
					snprintf(serial_before, sizeof(serial_before), "%s",
					         json_str_field(r.json, "serial"));
			}
			if (!has_search || !has_fqdn || serial_before[0] == '\0') {
				fprintf(stderr, "FAIL: #778 aliastls cert lacks its pki_names (search=%d "
				                "fqdn=%d serial=%s): %s\n",
				        has_search, has_fqdn, serial_before, r.body != NULL ? r.body : "");
				ok = 0;
			}
			cix_response_free(&r);

			memset(&r, 0, sizeof(r));
			cix_client_request(&client, "POST", "/v1/containers/aliastls/stop", NULL, &r);
			cix_response_free(&r);
			/* The start is refused until the stop has finished, which on a
			 * busy host takes longer than any fixed wait (compile probe
			 * 0.3.0-99: a 409 two seconds after the stop, load 20). A
			 * container is given 15 s to stop. */
			{
				int tries;

				for (tries = 0; tries < 300; tries++) {
					memset(&r, 0, sizeof(r));
					if (cix_client_request(&client, "POST", "/v1/containers/aliastls/start", NULL,
					                       &r) == 0 &&
					    r.status != 409)
						break;
					if (tries < 299)
						cix_response_free(&r);
					usleep(100000);
				}
			}
			if (r.status != 200 && r.status != 201) {
				fprintf(stderr, "FAIL: #778 restart aliastls, status=%d: %s\n", r.status,
				        err_of(&r));
				ok = 0;
			}
			cix_response_free(&r);
			memset(&r, 0, sizeof(r));
			if (cix_client_request(&client, "GET", "/v1/pki/certs/aliastls", NULL, &r) == 0 &&
			    r.json != NULL && json_str_field(r.json, "serial") != NULL)
				snprintf(serial_after, sizeof(serial_after), "%s",
				         json_str_field(r.json, "serial"));
			cix_response_free(&r);
			if (serial_after[0] == '\0' || strcmp(serial_before, serial_after) != 0) {
				fprintf(stderr, "FAIL: #778 a restart with the same names reissued the cert "
				                "(serial %s -> %s)\n",
				        serial_before, serial_after);
				ok = 0;
			}

			memset(&r, 0, sizeof(r));
			cix_client_request(&client, "DELETE", "/v1/containers/aliastls", NULL, &r);
			cix_response_free(&r);
		}

		/*
		 * #778, the path an operator takes: a deployment re-apply that
		 * changes pki_names restarts the container (ADR-0392) and its
		 * certificate is reissued with the new names -- a new serial,
		 * the new name on it, the old one gone.
		 */
		{
			static const char dep_a[] =
			    "{\"name\":\"aliasdep\",\"content\":\"{\\\"name\\\":\\\"aliasdep\\\","
			    "\\\"image\\\":\\\"pkitest\\\",\\\"services\\\":[{\\\"name\\\":\\\"main\\\","
			    "\\\"on_exit\\\":\\\"fail-container\\\",\\\"cmd\\\":[\\\"/bin/daemon_child\\\","
			    "\\\"120\\\"]}],\\\"restart\\\":\\\"always\\\",\\\"pki_issue\\\":true,"
			    "\\\"pki_names\\\":[\\\"alias-a\\\"]}\"}";
			static const char dep_b[] =
			    "{\"name\":\"aliasdep\",\"content\":\"{\\\"name\\\":\\\"aliasdep\\\","
			    "\\\"image\\\":\\\"pkitest\\\",\\\"services\\\":[{\\\"name\\\":\\\"main\\\","
			    "\\\"on_exit\\\":\\\"fail-container\\\",\\\"cmd\\\":[\\\"/bin/daemon_child\\\","
			    "\\\"120\\\"]}],\\\"restart\\\":\\\"always\\\",\\\"pki_issue\\\":true,"
			    "\\\"pki_names\\\":[\\\"alias-b\\\"]}\"}";
			char s1[128] = "", s2[128] = "";
			int has_b = 0, has_a = 1, k2;

			memset(&r, 0, sizeof(r));
			if (cix_client_request(&client, "POST", "/v1/deployments", dep_a, &r) != 0 ||
			    r.status != 204) {
				fprintf(stderr, "FAIL: #778 store aliasdep, status=%d: %s\n", r.status,
				        err_of(&r));
				ok = 0;
			}
			cix_response_free(&r);
			memset(&r, 0, sizeof(r));
			if (cix_client_request(&client, "POST", "/v1/deployments/aliasdep/apply", "{}", &r) !=
			        0 ||
			    r.status != 201) {
				fprintf(stderr, "FAIL: #778 apply aliasdep, status=%d: %s\n", r.status,
				        err_of(&r));
				ok = 0;
			}
			cix_response_free(&r);
			memset(&r, 0, sizeof(r));
			if (cix_client_request(&client, "GET", "/v1/pki/certs/aliasdep", NULL, &r) == 0 &&
			    r.json != NULL && json_str_field(r.json, "serial") != NULL)
				snprintf(s1, sizeof(s1), "%s", json_str_field(r.json, "serial"));
			cix_response_free(&r);

			memset(&r, 0, sizeof(r));
			if (cix_client_request(&client, "POST", "/v1/deployments", dep_b, &r) != 0 ||
			    r.status != 204) {
				fprintf(stderr, "FAIL: #778 store aliasdep with alias-b, status=%d\n", r.status);
				ok = 0;
			}
			cix_response_free(&r);
			memset(&r, 0, sizeof(r));
			if (cix_client_request(&client, "POST", "/v1/deployments/aliasdep/apply", "{}", &r) !=
			        0 ||
			    r.status != 202) {
				fprintf(stderr, "FAIL: #778 re-apply aliasdep, status=%d: %s\n", r.status,
				        err_of(&r));
				ok = 0;
			}
			cix_response_free(&r);

			for (k2 = 0; k2 < 60 && !(has_b && !has_a); k2++) {
				memset(&r, 0, sizeof(r));
				if (cix_client_request(&client, "GET", "/v1/pki/certs/aliasdep", NULL, &r) == 0 &&
				    r.json != NULL) {
					const struct json_value *jsans = json_object_get(r.json, "sans");
					size_t k;

					has_a = has_b = 0;
					for (k = 0; jsans != NULL && jsans->type == JSON_ARRAY &&
					            k < jsans->u.array.count;
					     k++) {
						const char *s = json_as_string(jsans->u.array.items[k]);

						has_a = has_a || str_eq(s, "alias-a");
						has_b = has_b || str_eq(s, "alias-b");
					}
					if (json_str_field(r.json, "serial") != NULL)
						snprintf(s2, sizeof(s2), "%s", json_str_field(r.json, "serial"));
				}
				cix_response_free(&r);
				if (!(has_b && !has_a))
					usleep(500000);
			}
			if (!has_b || has_a || s1[0] == '\0' || strcmp(s1, s2) == 0) {
				fprintf(stderr, "FAIL: #778 the re-apply did not reissue the cert with the new "
				                "names (alias-a=%d alias-b=%d serial %s -> %s)\n",
				        has_a, has_b, s1, s2);
				ok = 0;
			}

			memset(&r, 0, sizeof(r));
			cix_client_request(&client, "DELETE", "/v1/containers/aliasdep", NULL, &r);
			cix_response_free(&r);
		}

		/*
		 * Ownership-scoped cleanup: a manually-created cert sharing a
		 * container's exact name must survive that container's
		 * deletion -- proves pki_cert_forget_owner() checks
		 * owner_container, not just the name. Also exercises the
		 * "issuance best-effort skipped on collision" path: creating
		 * container "shadow3" with pki_issue:true must still succeed
		 * (201) even though a cert named "shadow3" already exists.
		 */
		memset(&r, 0, sizeof(r));
		if (cix_client_request(&client, "POST", "/v1/pki/certs", "{\"name\":\"shadow3\"}", &r) !=
		        0 ||
		    r.status != 201) {
			fprintf(stderr, "FAIL: POST shadow3 (manual), status=%d: %s\n", r.status, err_of(&r));
			ok = 0;
		}
		cix_response_free(&r);

		memset(&r, 0, sizeof(r));
		if (cix_client_request(&client, "POST", "/v1/containers",
		                       "{\"name\":\"shadow3\",\"image\":\"pkitest\","
		                       "\"services\":[{\"name\":\"main\",\"on_exit\":\"fail-container\",\"cmd\":[\"/bin/daemon_child\"]}],\"pki_issue\":true}",
		                       &r) != 0 ||
		    r.status != 201) {
			fprintf(stderr,
			        "FAIL: POST shadow3 container (colliding pki_issue), status=%d: %s\n",
			        r.status, err_of(&r));
			ok = 0;
		}
		cix_response_free(&r);

		cix_client_request(&client, "DELETE", "/v1/containers/shadow3", NULL, &r);
		cix_response_free(&r);

		memset(&r, 0, sizeof(r));
		if (cix_client_request(&client, "GET", "/v1/pki/certs/shadow3", NULL, &r) != 0 ||
		    r.status != 200) {
			fprintf(stderr,
			        "FAIL: manually-created 'shadow3' cert did not survive same-named "
			        "container's deletion, status=%d\n",
			        r.status);
			ok = 0;
		}
		cix_response_free(&r);

		cix_client_request(&client, "DELETE", "/v1/containers/webtls", NULL, &r);
		cix_response_free(&r);

		memset(&r, 0, sizeof(r));
		if (cix_client_request(&client, "GET", "/v1/pki/certs/webtls", NULL, &r) != 0 ||
		    r.status != 404) {
			fprintf(stderr,
			        "FAIL: webtls's auto-issued cert survived container deletion, status=%d\n",
			        r.status);
			ok = 0;
		}
		cix_response_free(&r);
	}

	/* 7. restart-survival: the CA and any remaining cert index entries
	 * must persist across a daemon restart (issue one more cert first,
	 * so there's something in the index to check). */
	memset(&r, 0, sizeof(r));
	if (cix_client_request(&client, "POST", "/v1/pki/certs", "{\"name\":\"persisted.internal\"}",
	                       &r) != 0 ||
	    r.status != 201) {
		fprintf(stderr, "FAIL: POST persisted.internal, status=%d\n", r.status);
		ok = 0;
	}
	cix_response_free(&r);

	if (test_assert_no_drift(&client, NULL) != 0)
		ok = 0;
	if (stop_daemon(daemon_pid) != 0) {
		fprintf(stderr, "FAIL: daemon did not exit cleanly on SIGTERM (first instance)\n");
		ok = 0;
	}

	daemon_pid = start_daemon(0);
	if (daemon_pid < 0)
		return 1;
	if (wait_for_daemon(&client, 50) != 0) {
		fprintf(stderr, "FAIL: restarted daemon never accepted connections\n");
		kill(daemon_pid, SIGKILL);
		waitpid(daemon_pid, NULL, 0);
		return 1;
	}

	memset(&r, 0, sizeof(r));
	if (cix_client_request(&client, "GET", "/v1/pki/ca", NULL, &r) != 0 || r.status != 200) {
		fprintf(stderr, "FAIL: restarted daemon forgot the CA, status=%d\n", r.status);
		ok = 0;
	}
	cix_response_free(&r);

	memset(&r, 0, sizeof(r));
	if (cix_client_request(&client, "GET", "/v1/pki/certs/persisted.internal", NULL, &r) != 0 ||
	    r.status != 200) {
		fprintf(stderr, "FAIL: restarted daemon forgot persisted.internal, status=%d\n", r.status);
		ok = 0;
	}
	cix_response_free(&r);

	/*
	 * Part 3 (ADR-0047): a real intermediate CA -- signed BY the root
	 * (not self-signed), leaf issuance transparently switches to it
	 * once bootstrapped, and the resulting 3-tier chain genuinely
	 * verifies with openssl, not just "cert_pem is non-empty." Reuses
	 * this same already-restarted daemon (persistence for THIS state
	 * relies on the exact same persist_atomic_write()/persist_read_file()
	 * primitive the root CA/certs state above already proved survives a
	 * restart -- not re-proven a second time here to keep this test's
	 * own wall-clock cost proportionate).
	 */
	{
		char intermediate_cert_pem[8192] = { 0 };
		char chainleaf_cert_pem[8192] = { 0 };

		memset(&r, 0, sizeof(r));
		if (cix_client_request(&client, "GET", "/v1/pki/intermediate", NULL, &r) != 0 ||
		    r.status != 404) {
			fprintf(stderr, "FAIL: GET intermediate before bootstrap expected 404, got %d\n",
			        r.status);
			ok = 0;
		}
		cix_response_free(&r);

		memset(&r, 0, sizeof(r));
		if (cix_client_request(&client, "POST", "/v1/pki/intermediate", "{}", &r) != 0 ||
		    r.status != 201 ||
		    !str_eq(json_str_field(r.json, "subject"), "CN = Cix Intermediate CA") ||
		    json_str_field(r.json, "cert_pem") == NULL) {
			fprintf(stderr, "FAIL: POST /v1/pki/intermediate, status=%d\n", r.status);
			ok = 0;
		} else {
			snprintf(intermediate_cert_pem, sizeof(intermediate_cert_pem), "%s",
			         json_str_field(r.json, "cert_pem"));
		}
		cix_response_free(&r);

		memset(&r, 0, sizeof(r));
		if (cix_client_request(&client, "POST", "/v1/pki/intermediate", "{}", &r) != 0 ||
		    r.status != 409) {
			fprintf(stderr, "FAIL: second POST /v1/pki/intermediate expected 409, got %d\n",
			        r.status);
			ok = 0;
		}
		cix_response_free(&r);

		if (intermediate_cert_pem[0] != '\0' && ca_cert_pem[0] != '\0') {
			char scratch_dir[] = "/tmp/cix_test_pki_intermediate_XXXXXX";
			char root_path[160], intermediate_path[160], chainleaf_path[160];

			if (mkdtemp(scratch_dir) == NULL) {
				fprintf(stderr, "FAIL: mkdtemp (intermediate scratch)\n");
				ok = 0;
			} else {
				snprintf(root_path, sizeof(root_path), "%s/root.crt", scratch_dir);
				snprintf(intermediate_path, sizeof(intermediate_path), "%s/intermediate.crt",
				         scratch_dir);
				write_file(root_path, ca_cert_pem);
				write_file(intermediate_path, intermediate_cert_pem);

				/* Real proof #1: the intermediate genuinely chains to
				 * the root -- it was actually signed by it, not just
				 * self-signed with CA:TRUE. */
				{
					char *argv[] = { "/usr/bin/openssl", "verify", "-CAfile", root_path,
						          intermediate_path, NULL };

					if (run_openssl_argv(argv) != 0) {
						fprintf(stderr,
						        "FAIL: intermediate cert does not verify against the root\n");
						ok = 0;
					}
				}

				/* A leaf issued NOW must be signed by the intermediate,
				 * transparently -- pki_cert_create()'s own call
				 * signature/response shape is unchanged. */
				memset(&r, 0, sizeof(r));
				if (cix_client_request(&client, "POST", "/v1/pki/certs",
				                       "{\"name\":\"chainleaf\",\"sans\":[\"chainleaf\"]}",
				                       &r) != 0 ||
				    r.status != 201 || json_str_field(r.json, "cert_pem") == NULL) {
					fprintf(stderr, "FAIL: POST chainleaf, status=%d\n", r.status);
					ok = 0;
				} else {
					snprintf(chainleaf_cert_pem, sizeof(chainleaf_cert_pem), "%s",
					         json_str_field(r.json, "cert_pem"));
				}
				cix_response_free(&r);

				if (chainleaf_cert_pem[0] != '\0') {
					snprintf(chainleaf_path, sizeof(chainleaf_path), "%s/chainleaf.crt",
					         scratch_dir);
					write_file(chainleaf_path, chainleaf_cert_pem);

					/* Real proof #2: chainleaf does NOT verify against
					 * the root alone (it was signed by the
					 * intermediate, not the root)... */
					{
						char *argv[] = { "/usr/bin/openssl", "verify", "-CAfile", root_path,
							          chainleaf_path, NULL };

						if (run_openssl_argv(argv) == 0) {
							fprintf(stderr,
							        "FAIL: chainleaf verified against the root alone -- "
							        "it should only verify with the intermediate completing "
							        "the chain, meaning it was NOT actually signed by the "
							        "intermediate\n");
							ok = 0;
						}
					}
					/* ...but DOES verify once the intermediate is
					 * supplied to complete the chain -- the actual,
					 * end-to-end trust-chain proof this whole ADR
					 * exists to deliver. */
					{
						char *argv[] = { "/usr/bin/openssl", "verify", "-CAfile", root_path,
							          "-untrusted", intermediate_path, chainleaf_path,
							          NULL };

						if (run_openssl_argv(argv) != 0) {
							fprintf(stderr,
							        "FAIL: chainleaf does not verify against root+intermediate\n");
							ok = 0;
						}
					}
				}

				{
					char cmd[224];

					snprintf(cmd, sizeof(cmd), "rm -rf '%s'", scratch_dir);
					system(cmd);
				}
			}
		} else {
			fprintf(stderr, "FAIL: skipping intermediate chain verification, "
			                "cert_pem was never captured\n");
			ok = 0;
		}

		cix_client_request(&client, "DELETE", "/v1/pki/certs/chainleaf", NULL, &r);
		cix_response_free(&r);
	}

	/*
	 * Part 4 (ADR-0046): site config -- real defaults, a real PUT round
	 * trip, and real validation (not just "the daemon didn't crash").
	 */
	{
		memset(&r, 0, sizeof(r));
		if (cix_client_request(&client, "GET", "/v1/system/site", NULL, &r) != 0 ||
		    r.status != 200 || !str_eq(json_str_field(r.json, "instance_name"), "cix") ||
		    !str_eq(json_str_field(r.json, "domain_suffix"), "internal")) {
			fprintf(stderr, "FAIL: GET /v1/system/site defaults, status=%d\n", r.status);
			ok = 0;
		}
		cix_response_free(&r);

		memset(&r, 0, sizeof(r));
		if (cix_client_request(&client, "PUT", "/v1/system/site",
		                       "{\"instance_name\":\"cix1\",\"site_name\":\"lab1\","
		                       "\"domain_suffix\":\"corp.internal\"}",
		                       &r) != 0 ||
		    r.status != 200 || !str_eq(json_str_field(r.json, "instance_name"), "cix1") ||
		    !str_eq(json_str_field(r.json, "site_name"), "lab1") ||
		    !str_eq(json_str_field(r.json, "domain_suffix"), "corp.internal")) {
			fprintf(stderr, "FAIL: PUT /v1/system/site, status=%d\n", r.status);
			ok = 0;
		}
		cix_response_free(&r);

		memset(&r, 0, sizeof(r));
		if (cix_client_request(&client, "GET", "/v1/system/site", NULL, &r) != 0 ||
		    r.status != 200 || !str_eq(json_str_field(r.json, "instance_name"), "cix1") ||
		    !str_eq(json_str_field(r.json, "site_name"), "lab1")) {
			fprintf(stderr, "FAIL: GET /v1/system/site after PUT did not stick, status=%d\n",
			        r.status);
			ok = 0;
		}
		cix_response_free(&r);

		/*
		 * ADR-0050: the site PUT above must have (re)issued this
		 * install's own "host" leaf -- SAN reflects the FQDN just set,
		 * fixed record name, owner "__host" (a reserved sentinel, ADR-0128
		 * -- never a real container name, distinguishing "not owned by
		 * any container" from "owned by a container literally named
		 * host").
		 */
		{
			char first_serial[128] = { 0 };

			memset(&r, 0, sizeof(r));
			if (cix_client_request(&client, "GET", "/v1/pki/certs/host", NULL, &r) != 0 ||
			    r.status != 200) {
				fprintf(stderr, "FAIL: GET host cert after site PUT, status=%d\n", r.status);
				ok = 0;
			} else {
				const struct json_value *sans = json_object_get(r.json, "sans");
				int has_fqdn = 0;
				size_t i;

				if (sans != NULL && sans->type == JSON_ARRAY) {
					for (i = 0; i < sans->u.array.count; i++) {
						if (str_eq(json_as_string(sans->u.array.items[i]),
						           "cix1.lab1.corp.internal"))
							has_fqdn = 1;
					}
				}
				if (!has_fqdn) {
					fprintf(stderr,
					        "FAIL: host cert SAN missing cix1.lab1.corp.internal\n");
					ok = 0;
				}
				if (!str_eq(json_str_field(r.json, "owner"), "__host")) {
					fprintf(stderr, "FAIL: host cert should have owner=\"__host\", got %s\n",
					        json_str_field(r.json, "owner") ? json_str_field(r.json, "owner")
					                                          : "(null)");
					ok = 0;
				}
				snprintf(first_serial, sizeof(first_serial), "%s",
				         json_str_field(r.json, "serial"));
			}
			cix_response_free(&r);

			/*
			 * #727: with a site set, a pki_issue container's cert also
			 * carries the site-qualified name, the one dns_register
			 * publishes -- nas.uk.home.arpa failed verification by name
			 * on gibsson-1 (2026-11-22) because the cert carried only
			 * "nas" and its address.
			 */
			memset(&r, 0, sizeof(r));
			if (cix_client_request(&client, "POST", "/v1/containers",
			                       "{\"name\":\"fqdntls\",\"image\":\"pkitest\","
			                       "\"services\":[{\"name\":\"main\",\"on_exit\":\"fail-container\","
			                       "\"cmd\":[\"/bin/daemon_child\",\"20\"]}],\"pki_issue\":true}",
			                       &r) != 0 ||
			    r.status != 201) {
				fprintf(stderr, "FAIL: POST fqdntls (pki_issue with a site), status=%d: %s\n",
				        r.status, err_of(&r));
				ok = 0;
			}
			cix_response_free(&r);

			memset(&r, 0, sizeof(r));
			if (cix_client_request(&client, "GET", "/v1/pki/certs/fqdntls", NULL, &r) != 0 ||
			    r.status != 200) {
				fprintf(stderr, "FAIL: GET fqdntls cert, status=%d\n", r.status);
				ok = 0;
			} else {
				const struct json_value *sans = json_object_get(r.json, "sans");
				int has_bare = 0, has_fqdn = 0;
				size_t i;

				if (sans != NULL && sans->type == JSON_ARRAY) {
					for (i = 0; i < sans->u.array.count; i++) {
						const char *s = json_as_string(sans->u.array.items[i]);

						if (str_eq(s, "fqdntls"))
							has_bare = 1;
						if (str_eq(s, "fqdntls.lab1.corp.internal"))
							has_fqdn = 1;
					}
				}
				if (!has_bare || !has_fqdn) {
					fprintf(stderr,
					        "FAIL: fqdntls cert SANs: bare=%d qualified=%d, want both\n",
					        has_bare, has_fqdn);
					ok = 0;
				}
			}
			cix_response_free(&r);

			cix_client_request(&client, "DELETE", "/v1/containers/fqdntls", NULL, &r);
			cix_response_free(&r);

			/* Changing instance_name must genuinely reissue "host" --
			 * new SAN, new serial, not left stale. */
			memset(&r, 0, sizeof(r));
			if (cix_client_request(&client, "PUT", "/v1/system/site",
			                       "{\"instance_name\":\"cix2\",\"site_name\":\"lab1\","
			                       "\"domain_suffix\":\"corp.internal\"}",
			                       &r) != 0 ||
			    r.status != 200) {
				fprintf(stderr, "FAIL: PUT site (rename instance), status=%d\n", r.status);
				ok = 0;
			}
			cix_response_free(&r);

			memset(&r, 0, sizeof(r));
			if (cix_client_request(&client, "GET", "/v1/pki/certs/host", NULL, &r) != 0 ||
			    r.status != 200) {
				fprintf(stderr, "FAIL: GET host cert after rename, status=%d\n", r.status);
				ok = 0;
			} else {
				const struct json_value *sans = json_object_get(r.json, "sans");
				int has_new_fqdn = 0;
				size_t i;

				if (sans != NULL && sans->type == JSON_ARRAY) {
					for (i = 0; i < sans->u.array.count; i++) {
						if (str_eq(json_as_string(sans->u.array.items[i]),
						           "cix2.lab1.corp.internal"))
							has_new_fqdn = 1;
					}
				}
				if (!has_new_fqdn) {
					fprintf(stderr,
					        "FAIL: host cert SAN did not follow instance_name rename\n");
					ok = 0;
				}
				if (first_serial[0] != '\0' &&
				    str_eq(json_str_field(r.json, "serial"), first_serial)) {
					fprintf(stderr,
					        "FAIL: host cert has the SAME serial after rename -- not "
					        "actually reissued\n");
					ok = 0;
				}
			}
			cix_response_free(&r);

			/* Restore instance_name to what the rest of this test
			 * expects below. */
			memset(&r, 0, sizeof(r));
			cix_client_request(&client, "PUT", "/v1/system/site",
			                   "{\"instance_name\":\"cix1\",\"site_name\":\"lab1\","
			                   "\"domain_suffix\":\"corp.internal\"}",
			                   &r);
			cix_response_free(&r);
		}

		memset(&r, 0, sizeof(r));
		if (cix_client_request(&client, "PUT", "/v1/system/site",
		                       "{\"instance_name\":\"cix1\",\"site_name\":\"lab1\","
		                       "\"domain_suffix\":\"bad/suffix\"}",
		                       &r) != 0 ||
		    r.status != 400) {
			fprintf(stderr, "FAIL: PUT invalid domain_suffix expected 400, got %d\n", r.status);
			ok = 0;
		}
		cix_response_free(&r);

		memset(&r, 0, sizeof(r));
		if (cix_client_request(&client, "PUT", "/v1/system/site",
		                       "{\"instance_name\":\"bad/name\",\"site_name\":\"lab1\","
		                       "\"domain_suffix\":\"internal\"}",
		                       &r) != 0 ||
		    r.status != 400) {
			fprintf(stderr, "FAIL: PUT invalid instance_name expected 400, got %d\n", r.status);
			ok = 0;
		}
		cix_response_free(&r);

		memset(&r, 0, sizeof(r));
		if (cix_client_request(&client, "PUT", "/v1/system/site",
		                       "{\"site_name\":\"lab1\",\"domain_suffix\":\"internal\"}", &r) !=
		        0 ||
		    r.status != 400) {
			fprintf(stderr, "FAIL: PUT missing instance_name expected 400, got %d\n", r.status);
			ok = 0;
		}
		cix_response_free(&r);

		/*
		 * ADR-0052: server-side default qualification for POST
		 * /v1/pki/certs -- site_name is still "lab1" at this point
		 * (the last successful PUT above). A bare name gets the CN
		 * qualified (and the default SAN, since none is supplied
		 * here); an explicit sans[] entry is left untouched.
		 */
		memset(&r, 0, sizeof(r));
		if (cix_client_request(&client, "POST", "/v1/pki/certs", "{\"name\":\"bareleaf\"}", &r) !=
		        0 ||
		    r.status != 201 || !str_eq(json_str_field(r.json, "name"), "bareleaf.lab1.corp.internal")) {
			fprintf(stderr, "FAIL: bare PKI cert name not qualified, got name=%s status=%d\n",
			        json_str_field(r.json, "name") ? json_str_field(r.json, "name") : "(null)",
			        r.status);
			ok = 0;
		} else {
			const struct json_value *sans = json_object_get(r.json, "sans");
			int has_qualified_san = 0;
			size_t i;

			if (sans != NULL && sans->type == JSON_ARRAY) {
				for (i = 0; i < sans->u.array.count; i++) {
					if (str_eq(json_as_string(sans->u.array.items[i]),
					           "bareleaf.lab1.corp.internal"))
						has_qualified_san = 1;
				}
			}
			if (!has_qualified_san) {
				fprintf(stderr, "FAIL: bare PKI cert's default SAN was not qualified\n");
				ok = 0;
			}
		}
		cix_response_free(&r);
		cix_client_request(&client, "DELETE", "/v1/pki/certs/bareleaf.lab1.corp.internal", NULL, &r);
		cix_response_free(&r);

		memset(&r, 0, sizeof(r));
		if (cix_client_request(&client, "POST", "/v1/pki/certs",
		                       "{\"name\":\"explicit.other\",\"sans\":[\"explicit.other\"]}",
		                       &r) != 0 ||
		    r.status != 201 || !str_eq(json_str_field(r.json, "name"), "explicit.other")) {
			fprintf(stderr, "FAIL: dotted PKI cert name was qualified when it shouldn't be\n");
			ok = 0;
		}
		cix_response_free(&r);
		cix_client_request(&client, "DELETE", "/v1/pki/certs/explicit.other", NULL, &r);
		cix_response_free(&r);

		/* #734: explicit sans that leave out the certificate's own
		 * (qualified) name still get it, first; an entry equal to it
		 * is not repeated; and twenty-three others plus the name is the most (eight before #778)
		 * that fits. */
		memset(&r, 0, sizeof(r));
		if (cix_client_request(&client, "POST", "/v1/pki/certs",
		                       "{\"name\":\"own734\",\"sans\":[\"own734.alias\",\"10.7.3.4\","
		                       "\"OWN734.lab1.corp.internal\"]}",
		                       &r) != 0 || r.status != 201) {
			fprintf(stderr, "FAIL: #734 cert with explicit sans: status=%d\n", r.status);
			ok = 0;
		} else {
			const struct json_value *sans = json_object_get(r.json, "sans");

			if (sans == NULL || sans->type != JSON_ARRAY || sans->u.array.count != 3 ||
			    !str_eq(json_as_string(sans->u.array.items[0]), "own734.lab1.corp.internal") ||
			    !str_eq(json_as_string(sans->u.array.items[1]), "own734.alias") ||
			    !str_eq(json_as_string(sans->u.array.items[2]), "10.7.3.4")) {
				fprintf(stderr, "FAIL: #734 a cert's own name is not its first SAN, exactly once\n");
				ok = 0;
			}
		}
		cix_response_free(&r);
		cix_client_request(&client, "DELETE", "/v1/pki/certs/own734.lab1.corp.internal", NULL, &r);
		cix_response_free(&r);

		memset(&r, 0, sizeof(r));
		if (cix_client_request(&client, "POST", "/v1/pki/certs",
		                       "{\"name\":\"full734\",\"sans\":[\"a1\",\"a2\",\"a3\",\"a4\",\"a5\","
		                       "\"a6\",\"a7\",\"a8\",\"a9\",\"a10\",\"a11\",\"a12\",\"a13\",\"a14\","
		                       "\"a15\",\"a16\",\"a17\",\"a18\",\"a19\",\"a20\",\"a21\",\"a22\","
		                       "\"a23\",\"a24\"]}",
		                       &r) != 0 || r.status != 400) {
			fprintf(stderr, "FAIL: #734 twenty-four others plus the name were not refused "
			                "(PKI_MAX_SANS is 24 since #778): status=%d\n",
			        r.status);
			ok = 0;
		}
		cix_response_free(&r);

		/* ADR-0052: siteconfig_qualify() is gated on site_name being
		 * non-empty -- reset it to "" here (keeping instance_name/
		 * domain_suffix, which Part 5 below still needs) so the bare
		 * PKI cert names Part 5/6 create below ("resettest", ...)
		 * store literally, exactly as their own assertions expect,
		 * rather than getting silently qualified into
		 * "resettest.lab1.corp.internal" the way Part 4's own
		 * successful PUT above would otherwise leave site_name set to
		 * cause. */
		memset(&r, 0, sizeof(r));
		cix_client_request(&client, "PUT", "/v1/system/site",
		                   "{\"instance_name\":\"cix1\",\"site_name\":\"\","
		                   "\"domain_suffix\":\"corp.internal\"}",
		                   &r);
		cix_response_free(&r);
	}

	/*
	 * Part 5 (ADR-0049): CA reset -- real reissue, not just "the
	 * response looked plausible." The intermediate is already
	 * bootstrapped (Part 3) and domain_suffix is already "corp.internal"
	 * (Part 4's successful PUT above), so a bare POST /v1/pki/reset with
	 * no body exercises both the domain_suffix-based default naming and
	 * the "only re-create an intermediate if one already existed" rule
	 * in one shot.
	 */
	{
		char old_root_cert_pem[8192] = { 0 };
		char old_leaf_cert_pem[8192] = { 0 };
		char old_leaf_serial[128] = { 0 };
		char new_leaf_serial[128] = { 0 };
		char old_delivered_pem[8192] = { 0 };
		int resetlive_pid = 0;

		memset(&r, 0, sizeof(r));
		if (cix_client_request(&client, "GET", "/v1/pki/ca", NULL, &r) == 0 && r.status == 200) {
			snprintf(old_root_cert_pem, sizeof(old_root_cert_pem), "%s",
			         json_str_field(r.json, "cert_pem"));
		}
		cix_response_free(&r);

		memset(&r, 0, sizeof(r));
		if (cix_client_request(&client, "POST", "/v1/pki/certs",
		                       "{\"name\":\"resettest\",\"sans\":[\"resettest\"]}", &r) != 0 ||
		    r.status != 201) {
			fprintf(stderr, "FAIL: POST resettest, status=%d\n", r.status);
			ok = 0;
		} else {
			snprintf(old_leaf_cert_pem, sizeof(old_leaf_cert_pem), "%s",
			         json_str_field(r.json, "cert_pem"));
			snprintf(old_leaf_serial, sizeof(old_leaf_serial), "%s",
			         json_str_field(r.json, "serial"));
		}
		cix_response_free(&r);

		memset(&r, 0, sizeof(r));
		if (cix_client_request(&client, "POST", "/v1/containers",
		                       "{\"name\":\"resetlive\",\"image\":\"pkitest\","
		                       "\"services\":[{\"name\":\"main\",\"on_exit\":\"fail-container\",\"cmd\":[\"/bin/daemon_child\",\"60\"]}],\"pki_issue\":true}",
		                       &r) != 0 ||
		    r.status != 201) {
			fprintf(stderr, "FAIL: POST resetlive, status=%d: %s\n", r.status, err_of(&r));
			ok = 0;
		} else {
			resetlive_pid = (int)json_as_number(json_object_get(r.json, "pid"));
		}
		cix_response_free(&r);

		if (resetlive_pid > 0) {
			char proc_path[160];
			FILE *f;

			if (!container_has_execd(resetlive_pid))
				ok = 0;
			snprintf(proc_path, sizeof(proc_path), "/proc/%d/root/etc/cix-tls/tls.crt",
			         resetlive_pid);
			f = fopen(proc_path, "r");
			if (f != NULL) {
				size_t n = fread(old_delivered_pem, 1, sizeof(old_delivered_pem) - 1, f);

				old_delivered_pem[n] = '\0';
				fclose(f);
			}
		}
		if (old_delivered_pem[0] == '\0') {
			fprintf(stderr, "FAIL: could not read resetlive's pre-reset delivered cert\n");
			ok = 0;
		}

		memset(&r, 0, sizeof(r));
		if (cix_client_request(&client, "POST", "/v1/pki/reset", "{}", &r) != 0 || r.status != 200) {
			fprintf(stderr, "FAIL: POST /v1/pki/reset, status=%d\n", r.status);
			ok = 0;
		} else {
			const struct json_value *root_obj = json_object_get(r.json, "root");
			const struct json_value *intermediate_obj = json_object_get(r.json, "intermediate");
			const struct json_value *reissued = json_object_get(r.json, "reissued");
			const char *root_subject = root_obj != NULL ? json_str_field(root_obj, "subject") :
			                                               NULL;
			int found_resettest = 0, found_resetlive = 0;
			size_t i;

			if (root_subject == NULL || strstr(root_subject, "corp.internal") == NULL) {
				fprintf(stderr, "FAIL: reset root subject missing domain_suffix, got %s\n",
				        root_subject != NULL ? root_subject : "(null)");
				ok = 0;
			}
			if (intermediate_obj == NULL || intermediate_obj->type != JSON_OBJECT ||
			    json_str_field(intermediate_obj, "subject") == NULL ||
			    strstr(json_str_field(intermediate_obj, "subject"), "corp.internal") == NULL) {
				fprintf(stderr, "FAIL: reset intermediate missing/wrong -- an intermediate "
				                "existed before reset, so one must exist after\n");
				ok = 0;
			}
			if (reissued == NULL || reissued->type != JSON_ARRAY) {
				fprintf(stderr, "FAIL: reset response missing reissued array\n");
				ok = 0;
			} else {
				for (i = 0; i < reissued->u.array.count; i++) {
					const struct json_value *item = reissued->u.array.items[i];
					const char *name = json_str_field(item, "name");

					if (str_eq(name, "resettest")) {
						found_resettest = 1;
						snprintf(new_leaf_serial, sizeof(new_leaf_serial), "%s",
						         json_str_field(item, "serial"));
						if (json_str_field(item, "cert_pem") == NULL ||
						    json_str_field(item, "key_pem") == NULL) {
							fprintf(stderr,
							        "FAIL: reissued resettest missing cert_pem/key_pem\n");
							ok = 0;
						}
						if (str_eq(new_leaf_serial, old_leaf_serial)) {
							fprintf(stderr,
							        "FAIL: reissued resettest has the SAME serial as "
							        "before -- not actually reissued\n");
							ok = 0;
						}
					}
					if (str_eq(name, "resetlive"))
						found_resetlive = 1;
				}
			}
			if (!found_resettest) {
				fprintf(stderr, "FAIL: resettest not present in reissued array\n");
				ok = 0;
			}
			if (!found_resetlive) {
				fprintf(stderr, "FAIL: resetlive (auto-issued via pki_issue) not present "
				                "in reissued array\n");
				ok = 0;
			}

			/* Real proof: the OLD leaf cert no longer verifies against
			 * the NEW root -- its actual signer is gone, not just
			 * relabeled. */
			if (old_root_cert_pem[0] != '\0' && old_leaf_cert_pem[0] != '\0') {
				char scratch_dir[] = "/tmp/cix_test_pki_reset_XXXXXX";

				if (mkdtemp(scratch_dir) != NULL) {
					char new_root_path[160], old_leaf_path[160];
					const char *new_root_pem =
					    root_obj != NULL ? json_str_field(root_obj, "cert_pem") : NULL;

					snprintf(new_root_path, sizeof(new_root_path), "%s/new_root.crt",
					         scratch_dir);
					snprintf(old_leaf_path, sizeof(old_leaf_path), "%s/old_leaf.crt",
					         scratch_dir);
					if (new_root_pem != NULL) {
						char *argv[] = { "/usr/bin/openssl", "verify", "-CAfile",
							          new_root_path, old_leaf_path, NULL };

						write_file(new_root_path, new_root_pem);
						write_file(old_leaf_path, old_leaf_cert_pem);
						if (run_openssl_argv(argv) == 0) {
							fprintf(stderr,
							        "FAIL: old resettest cert still verifies against "
							        "the NEW root -- reset did not actually replace "
							        "the signing chain\n");
							ok = 0;
						}
					}
					{
						char cmd[224];

						snprintf(cmd, sizeof(cmd), "rm -rf '%s'", scratch_dir);
						system(cmd);
					}
				}
			}
		}
		cix_response_free(&r);

		/* GET must reflect the new serial, not a stale index entry. */
		memset(&r, 0, sizeof(r));
		if (cix_client_request(&client, "GET", "/v1/pki/certs/resettest", NULL, &r) != 0 ||
		    r.status != 200 || new_leaf_serial[0] == '\0' ||
		    !str_eq(json_str_field(r.json, "serial"), new_leaf_serial)) {
			fprintf(stderr, "FAIL: GET resettest after reset does not reflect the new serial\n");
			ok = 0;
		}
		cix_response_free(&r);

		/* Redelivery proof: resetlive's own delivered tls.crt on disk
		 * must have actually changed -- not left stale after the leaf
		 * that owns it was reissued. */
		if (resetlive_pid > 0 && old_delivered_pem[0] != '\0') {
			char proc_path[160];
			char new_delivered_pem[8192] = { 0 };
			FILE *f;

			snprintf(proc_path, sizeof(proc_path), "/proc/%d/root/etc/cix-tls/tls.crt",
			         resetlive_pid);
			f = fopen(proc_path, "r");
			if (f != NULL) {
				size_t n = fread(new_delivered_pem, 1, sizeof(new_delivered_pem) - 1, f);

				new_delivered_pem[n] = '\0';
				fclose(f);
			}
			if (new_delivered_pem[0] == '\0' ||
			    strcmp(new_delivered_pem, old_delivered_pem) == 0) {
				fprintf(stderr,
				        "FAIL: resetlive's delivered tls.crt was not redelivered after reset\n");
				ok = 0;
			}
		}

		cix_client_request(&client, "DELETE", "/v1/containers/resetlive", NULL, &r);
		cix_response_free(&r);
		cix_client_request(&client, "DELETE", "/v1/pki/certs/resettest", NULL, &r);
		cix_response_free(&r);
	}

	/*
	 * Part 6 (ADR-0051): CA trust chain staged into a freshly created
	 * image -- read straight off disk (staging is a pkg_seed_image_
	 * baseline() side effect of image creation, not its own API), and
	 * proven as a real, working trust anchor via openssl verify against
	 * the currently-live "host" leaf, not just "the file exists."
	 */
	{
		char bundle_path[PATH_MAX];
		struct stat st;

		memset(&r, 0, sizeof(r));
		if (cix_client_request(&client, "POST", "/v1/images", "{\"name\":\"imgtrust\"}", &r) != 0 ||
		    r.status != 201) {
			fprintf(stderr, "FAIL: POST /v1/images imgtrust, status=%d\n", r.status);
			ok = 0;
		}
		cix_response_free(&r);

		/*
		 * ADR-0333: THE BUNDLE IS A CONTAINER'S, NOT AN IMAGE'S.
		 *
		 * This used to read it out of the freshly created imgtrust
		 * image, because the image baseline wrote it there. An image's
		 * content now comes only from its packages -- the bundle is
		 * this host's own PEM, so it was never image content -- and
		 * stage_container_platform_files() writes it for each
		 * container. Both halves are asserted: the image must NOT have
		 * it, and a real container must.
		 *
		 * The openssl chain verification below is unchanged and is the
		 * point of the whole block: that the assembled bundle actually
		 * validates the host leaf. Only where the file is read from
		 * moved.
		 */
		{
			char image_dir[PATH_MAX], version[128], image_bundle[PATH_MAX];

			snprintf(image_dir, sizeof(image_dir), "%s/rebuildable/images/imgtrust", g_data_dir);
			if (test_image_fixture_read_current_version(image_dir, version, sizeof(version)) != 0)
				version[0] = '\0';
			snprintf(image_bundle, sizeof(image_bundle),
			         "%s/%s/rootfs/etc/ssl/certs/cix-ca-bundle.pem", image_dir, version);
			if (stat(image_bundle, &st) == 0) {
				fprintf(stderr,
				        "FAIL: a freshly created image carries cix-ca-bundle.pem at %s -- the "
				        "bundle is this host's own PEM and belongs to a container, not an "
				        "image (ADR-0333)\n",
				        image_bundle);
				ok = 0;
			}
		}

		memset(&r, 0, sizeof(r));
		if (cix_client_request(&client, "POST", "/v1/containers",
		                       "{\"name\":\"trustc\",\"image\":\"pkitest\","
		                       "\"services\":[{\"name\":\"main\",\"on_exit\":\"fail-container\","
		                       "\"cmd\":[\"/bin/daemon_child\",\"20\"]}]}",
		                       &r) != 0 ||
		    r.status != 201) {
			/* err_of() rather than the bare status: the first version of
			 * this used on_exit "ignore", which is not a value the
			 * contract has, and a 400 with no body printed says nothing
			 * about which field was wrong. */
			fprintf(stderr, "FAIL: POST trustc for the trust-bundle check, status=%d: %s\n",
			        r.status, err_of(&r));
			ok = 0;
		}
		cix_response_free(&r);

		test_container_tree_path(g_data_dir, "trustc", "/etc/ssl/certs/cix-ca-bundle.pem",
		                         bundle_path, sizeof(bundle_path));

		if (stat(bundle_path, &st) != 0 || st.st_size == 0) {
			fprintf(stderr, "FAIL: cix-ca-bundle.pem missing or empty at %s -- "
			                "stage_container_platform_files() must write it for every "
			                "container (ADR-0333)\n",
			        bundle_path);
			ok = 0;
		} else {
			char host_cert_pem[8192] = { 0 };

			memset(&r, 0, sizeof(r));
			if (cix_client_request(&client, "GET", "/v1/pki/certs/host", NULL, &r) == 0 &&
			    r.status == 200) {
				snprintf(host_cert_pem, sizeof(host_cert_pem), "%s",
				         json_str_field(r.json, "cert_pem"));
			}
			cix_response_free(&r);

			if (host_cert_pem[0] == '\0') {
				fprintf(stderr,
				        "FAIL: could not fetch host cert_pem for trust bundle check\n");
				ok = 0;
			} else {
				char scratch_dir[] = "/tmp/cix_test_pki_trust_XXXXXX";

				if (mkdtemp(scratch_dir) == NULL) {
					fprintf(stderr, "FAIL: mkdtemp (trust bundle scratch)\n");
					ok = 0;
				} else {
					char leaf_path[192];
					char *argv[] = { "/usr/bin/openssl", "verify", "-CAfile", bundle_path,
						          leaf_path, NULL };
					char cmd[224];

					snprintf(leaf_path, sizeof(leaf_path), "%s/host.crt", scratch_dir);
					write_file(leaf_path, host_cert_pem);
					if (run_openssl_argv(argv) != 0) {
						fprintf(stderr,
						        "FAIL: host cert does not verify against the "
						        "trust bundle staged into a container\n");
						ok = 0;
					}
					snprintf(cmd, sizeof(cmd), "rm -rf '%s'", scratch_dir);
					system(cmd);
				}
			}
		}

		memset(&r, 0, sizeof(r));
		cix_client_request(&client, "DELETE", "/v1/containers/trustc", NULL, &r);
		cix_response_free(&r);
		memset(&r, 0, sizeof(r));
		cix_client_request(&client, "DELETE", "/v1/images/imgtrust", NULL, &r);
		cix_response_free(&r);
	}

	/*
	 * #414: an IPv4 SAN must be emitted as IP:, not DNS:.
	 *
	 * A TLS client checks the name it DIALLED against the matching SAN
	 * type -- an address dialled as an address is never matched against
	 * a DNS: SAN however identical the string looks. This function
	 * emitted DNS: for everything, which was invisible while every cert
	 * was verified by hostname and is exactly what stopped LDAPS
	 * working: ldap_effective_client_uri() hands clients the registered
	 * servers' live IPs.
	 *
	 * Asserted against openssl's own parse of the issued certificate,
	 * not against the string we built -- the string being right and the
	 * certificate being wrong is a real outcome (a malformed
	 * subjectAltName is silently dropped by openssl rather than
	 * refused), and the certificate is what a client sees.
	 */
	{
		memset(&r, 0, sizeof(r));
		if (cix_client_request(&client, "POST", "/v1/pki/certs",
		                       "{\"name\":\"sanmix\",\"sans\":[\"sanmix\",\"10.11.12.13\",\"sanmix.example\"]}",
		                       &r) != 0 ||
		    r.status != 201) {
			fprintf(stderr, "FAIL: POST sanmix cert, status=%d\n", r.status);
			ok = 0;
		}
		cix_response_free(&r);

		{
			char crt_path[PATH_MAX];
			char out[8192] = { 0 };
			FILE *f;
			size_t n = 0;

			snprintf(crt_path, sizeof(crt_path), "%s/certs/sanmix.crt", g_pki_state_dir);
			{
				char cmd[PATH_MAX + 96];

				snprintf(cmd, sizeof(cmd),
				         "/usr/bin/openssl x509 -in '%s' -noout -ext subjectAltName 2>&1",
				         crt_path);
				f = popen(cmd, "r");
				if (f == NULL) {
					fprintf(stderr, "FAIL: could not run openssl for sanmix\n");
					ok = 0;
				} else {
					n = fread(out, 1, sizeof(out) - 1, f);
					pclose(f);
					out[n] = '\0';
				}
			}
			if (n > 0) {
				if (strstr(out, "IP Address:10.11.12.13") == NULL) {
					fprintf(stderr,
					        "FAIL: 10.11.12.13 is not an IP SAN -- a client dialling "
					        "that address cannot verify this cert. openssl says: %s\n",
					        out);
					ok = 0;
				}
				if (strstr(out, "DNS:sanmix.example") == NULL ||
				    strstr(out, "DNS:sanmix,") == NULL) {
					fprintf(stderr,
					        "FAIL: the non-numeric SANs are not DNS SANs. openssl says: %s\n",
					        out);
					ok = 0;
				}
				/* The address must not ALSO appear as a DNS SAN: that is
				 * what the old unconditional DNS: emission produced, and
				 * it verifies against nothing. */
				if (strstr(out, "DNS:10.11.12.13") != NULL) {
					fprintf(stderr,
					        "FAIL: 10.11.12.13 emitted as a DNS SAN. openssl says: %s\n",
					        out);
					ok = 0;
				}
			}
		}

		memset(&r, 0, sizeof(r));
		cix_client_request(&client, "DELETE", "/v1/pki/certs/sanmix", NULL, &r);
		cix_response_free(&r);
	}

	/*
	 * ADR-0280/#397: a container may be given an identity it does NOT
	 * own, and that identity survives the container.
	 *
	 * The assertion that actually matters here is the last one: the
	 * delivered key bytes must be IDENTICAL across a delete+recreate.
	 * That is the whole point of the field -- an SSH host key is pinned
	 * by every client that has ever connected, so "a cert was delivered"
	 * proves nothing on its own. pki_issue fails exactly this check by
	 * design (its cert is shredded with the container by
	 * pki_cert_forget_owner()), which is what made jump's host key
	 * rotate on every rolling rebuild: measured on 192.168.15.95,
	 * 2026-09-12, 2048 SHA256:nCR2Epsa... -> 2048 SHA256:H8urRHcL...
	 * across one rebuild.
	 *
	 * The cert is named "durable-id" and the container "durablehost", and
	 * that difference is LOAD-BEARING -- do not tidy them into matching
	 * names. pki_cert_deliver() took one `name` parameter and used it both
	 * to find the certificate and to locate the container's tree, a
	 * conflation invisible for the whole life of the function because
	 * every caller before ADR-0280 named the cert after the container.
	 * With differing names it wrote to the host path of a container that
	 * does not exist and delivered nothing. This test's names would have
	 * caught it; it shipped because the test did not run as a gate.
	 *
	 * This IS a release gate now (#417). It was excluded on the belief
	 * that a build container cannot create a container (#224); the real
	 * reason every create in here failed was that `make selftest` did
	 * not build cix-init, which container_create() refuses outright
	 * without. Three real defects had shipped behind that exclusion,
	 * including the conflation this block's own differing names were
	 * written to catch.
	 */
	{
		char first_key[8192] = { 0 };
		char second_key[8192] = { 0 };

		/* An unowned cert: created directly, tied to no container. */
		memset(&r, 0, sizeof(r));
		if (cix_client_request(&client, "POST", "/v1/pki/certs",
		                       "{\"name\":\"durable-id\",\"sans\":[\"durable-id\"]}", &r) != 0 ||
		    r.status != 201 || json_object_get(r.json, "owner") == NULL ||
		    json_object_get(r.json, "owner")->type != JSON_NULL) {
			fprintf(stderr, "FAIL: POST durable-id cert, status=%d\n", r.status);
			ok = 0;
		}
		cix_response_free(&r);

		/* Both fields at once is a conflict, not a precedence question. */
		memset(&r, 0, sizeof(r));
		if (cix_client_request(&client, "POST", "/v1/containers",
		                       "{\"name\":\"bothpki\",\"image\":\"pkitest\","
		                       "\"services\":[{\"name\":\"main\",\"on_exit\":\"fail-container\",\"cmd\":[\"/bin/daemon_child\"]}],"
		                       "\"pki_issue\":true,\"pki_cert\":\"durable-id\"}",
		                       &r) != 0 ||
		    r.status != 400) {
			fprintf(stderr, "FAIL: pki_cert + pki_issue expected 400, got %d\n", r.status);
			ok = 0;
		}
		cix_response_free(&r);

		/* A cert that does not exist is refused before the container is
		 * created, not discovered at delivery time (where a failure is
		 * best-effort and would leave a running container silently
		 * missing the identity it asked for). */
		memset(&r, 0, sizeof(r));
		if (cix_client_request(&client, "POST", "/v1/containers",
		                       "{\"name\":\"nosuchpki\",\"image\":\"pkitest\","
		                       "\"services\":[{\"name\":\"main\",\"on_exit\":\"fail-container\",\"cmd\":[\"/bin/daemon_child\"]}],"
		                       "\"pki_cert\":\"no-such-cert\"}",
		                       &r) != 0 ||
		    r.status != 400) {
			fprintf(stderr, "FAIL: pki_cert naming a missing cert expected 400, got %d\n",
			        r.status);
			ok = 0;
		}
		cix_response_free(&r);
		memset(&r, 0, sizeof(r));
		if (cix_client_request(&client, "GET", "/v1/containers/nosuchpki", NULL, &r) == 0 &&
		    r.status == 200) {
			fprintf(stderr, "FAIL: nosuchpki was created despite the 400\n");
			ok = 0;
		}
		cix_response_free(&r);

		/* Round 1: deliver it, and read the key back through
		 * /proc/<pid>/root/ rather than trusting the 201. */
		memset(&r, 0, sizeof(r));
		if (cix_client_request(&client, "POST", "/v1/containers",
		                       "{\"name\":\"durablehost\",\"image\":\"pkitest\","
		                       "\"services\":[{\"name\":\"main\",\"on_exit\":\"fail-container\",\"cmd\":[\"/bin/daemon_child\",\"20\"]}],"
		                       "\"pki_cert\":\"durable-id\"}",
		                       &r) != 0 ||
		    r.status != 201) {
			fprintf(stderr, "FAIL: POST durablehost (pki_cert), status=%d: %s\n", r.status,
			        err_of(&r));
			ok = 0;
		} else {
			int pid = (int)json_as_number(json_object_get(r.json, "pid"));
			char proc_path[160];
			struct stat st;
			FILE *f;

			if (!container_has_execd(pid))
				ok = 0;
			snprintf(proc_path, sizeof(proc_path), "/proc/%d/root/etc/cix-tls/tls.key", pid);
			if (stat(proc_path, &st) != 0 || (st.st_mode & 0777) != 0600) {
				fprintf(stderr, "FAIL: pki_cert tls.key missing or not 0600 (%s)\n",
				        proc_path);
				ok = 0;
			}
			f = fopen(proc_path, "r");
			if (f == NULL) {
				fprintf(stderr, "FAIL: could not read delivered pki_cert key\n");
				ok = 0;
			} else {
				size_t n = fread(first_key, 1, sizeof(first_key) - 1, f);

				fclose(f);
				first_key[n] = '\0';
			}
		}
		cix_response_free(&r);

		/* The cert must NOT have been adopted: delivery never sets an
		 * owner, which is precisely what keeps it alive below. */
		memset(&r, 0, sizeof(r));
		if (cix_client_request(&client, "GET", "/v1/pki/certs/durable-id", NULL, &r) != 0 ||
		    r.status != 200 || json_object_get(r.json, "owner") == NULL ||
		    json_object_get(r.json, "owner")->type != JSON_NULL) {
			fprintf(stderr, "FAIL: durable-id gained an owner from delivery\n");
			ok = 0;
		}
		cix_response_free(&r);

		/* Delete the container -- the delete+recreate a rolling rebuild
		 * performs, and the exact point at which an owned cert dies.
		 * Waited out to 404 rather than fired and forgotten: the
		 * recreate below needs the name actually free (#413). */
		if (delete_container_and_wait(&client, "durablehost") != 0) {
			fprintf(stderr, "FAIL: durablehost did not go away after DELETE\n");
			ok = 0;
		}

		memset(&r, 0, sizeof(r));
		if (cix_client_request(&client, "GET", "/v1/pki/certs/durable-id", NULL, &r) != 0 ||
		    r.status != 200) {
			fprintf(stderr,
			        "FAIL: durable-id did not survive its container's deletion (status=%d)\n",
			        r.status);
			ok = 0;
		}
		cix_response_free(&r);

		/* Round 2: the same identity, byte for byte. */
		memset(&r, 0, sizeof(r));
		if (cix_client_request(&client, "POST", "/v1/containers",
		                       "{\"name\":\"durablehost\",\"image\":\"pkitest\","
		                       "\"services\":[{\"name\":\"main\",\"on_exit\":\"fail-container\",\"cmd\":[\"/bin/daemon_child\",\"20\"]}],"
		                       "\"pki_cert\":\"durable-id\"}",
		                       &r) != 0 ||
		    r.status != 201) {
			fprintf(stderr, "FAIL: POST durablehost round 2, status=%d: %s\n", r.status,
			        err_of(&r));
			ok = 0;
		} else {
			int pid = (int)json_as_number(json_object_get(r.json, "pid"));
			char proc_path[160];
			FILE *f;

			if (!container_has_execd(pid))
				ok = 0;
			snprintf(proc_path, sizeof(proc_path), "/proc/%d/root/etc/cix-tls/tls.key", pid);
			f = fopen(proc_path, "r");
			if (f == NULL) {
				fprintf(stderr, "FAIL: pki_cert key not redelivered on recreate\n");
				ok = 0;
			} else {
				size_t n = fread(second_key, 1, sizeof(second_key) - 1, f);

				fclose(f);
				second_key[n] = '\0';
			}
		}
		cix_response_free(&r);

		if (first_key[0] == '\0' || second_key[0] == '\0') {
			fprintf(stderr, "FAIL: pki_cert key not captured on both rounds\n");
			ok = 0;
		} else if (strcmp(first_key, second_key) != 0) {
			fprintf(stderr,
			        "FAIL: pki_cert key CHANGED across delete+recreate -- the identity is "
			        "not durable, which is the entire purpose of the field\n");
			ok = 0;
		}

		memset(&r, 0, sizeof(r));
		cix_client_request(&client, "DELETE", "/v1/containers/durablehost", NULL, &r);
		cix_response_free(&r);
		memset(&r, 0, sizeof(r));
		cix_client_request(&client, "DELETE", "/v1/pki/certs/durable-id", NULL, &r);
		cix_response_free(&r);
	}

	/*
	 * #415/ADR-0281: the store survives leaving the box and coming back.
	 *
	 * The assertion that matters is the last one -- every restored
	 * certificate's SERIAL matches what was there before. A restore that
	 * produced a working CA with freshly generated leaves would satisfy
	 * "certs are present" and still have rotated every identity, which
	 * is the exact failure ADR-0280 exists to prevent.
	 *
	 * The wrong-passphrase case is checked too, because AES-256-CBC has
	 * no integrity tag: a wrong passphrase decrypts to garbage rather
	 * than failing, so import validating what it decoded is load-bearing
	 * rather than defensive.
	 */
	{
		/* static: a bundle carrying a dozen leaves is a couple of
		 * hundred KB of base64, which does not belong on the stack.
		 * Sizes are literals rather than pki.h constants -- this test
		 * links the CLIENT sources, not the daemon's, so it has no
		 * pki.h; a serial is 40 hex chars and a DNS name 253. */
		static char bundle[262144];
		char serial_before[8][128];
		char name_before[8][256];
		int n_before = 0;
		int i;

		/* What is in the store right now, to compare against. */
		memset(&r, 0, sizeof(r));
		if (cix_client_request(&client, "GET", "/v1/pki/certs", NULL, &r) != 0 ||
		    r.status != 200) {
			fprintf(stderr, "FAIL: GET /v1/pki/certs before export, status=%d\n", r.status);
			ok = 0;
		} else {
			const struct json_value *arr = json_object_get(r.json, "certs");
			size_t k;

			if (arr != NULL && arr->type == JSON_ARRAY) {
				for (k = 0; k < arr->u.array.count && n_before < 8; k++) {
					const char *nm =
					    json_str_field(arr->u.array.items[k], "name");
					const char *se =
					    json_str_field(arr->u.array.items[k], "serial");

					if (nm == NULL || se == NULL)
						continue;
					snprintf(name_before[n_before], sizeof(name_before[0]), "%s", nm);
					snprintf(serial_before[n_before], sizeof(serial_before[0]), "%s",
					         se);
					n_before++;
				}
			}
		}
		cix_response_free(&r);
		if (n_before == 0) {
			fprintf(stderr, "FAIL: no certs to export -- the test cannot prove a restore\n");
			ok = 0;
		}

		/* An empty passphrase is refused: it is the only thing
		 * protecting the CA key in the bundle. */
		memset(&r, 0, sizeof(r));
		if (cix_client_request(&client, "POST", "/v1/pki/export", "{\"passphrase\":\"\"}",
		                       &r) != 0 ||
		    r.status != 400) {
			fprintf(stderr, "FAIL: export with an empty passphrase expected 400, got %d\n",
			        r.status);
			ok = 0;
		}
		cix_response_free(&r);

		bundle[0] = '\0';
		memset(&r, 0, sizeof(r));
		if (cix_client_request(&client, "POST", "/v1/pki/export",
		                       "{\"passphrase\":\"correct horse battery staple\"}", &r) != 0 ||
		    r.status != 200) {
			fprintf(stderr, "FAIL: POST /v1/pki/export, status=%d\n", r.status);
			ok = 0;
		} else {
			const char *b = json_str_field(r.json, "bundle");

			if (b == NULL || strlen(b) >= sizeof(bundle)) {
				fprintf(stderr, "FAIL: export bundle missing or too large\n");
				ok = 0;
			} else {
				snprintf(bundle, sizeof(bundle), "%s", b);
			}
		}
		cix_response_free(&r);

		/* Importing over a live CA is refused -- replacing a trust root
		 * would invalidate every cert this install has issued. */
		if (bundle[0] != '\0') {
			struct json_writer bw;

			jw_init(&bw);
			jw_obj_open(&bw);
			jw_key(&bw, "passphrase");
			jw_str(&bw, "correct horse battery staple");
			jw_key(&bw, "bundle");
			jw_str(&bw, bundle);
			jw_obj_close(&bw);
			bw.buf[bw.len] = '\0';

			memset(&r, 0, sizeof(r));
			if (cix_client_request(&client, "POST", "/v1/pki/import", bw.buf, &r) != 0 ||
			    r.status != 409) {
				fprintf(stderr,
				        "FAIL: import over a bootstrapped CA expected 409, got %d\n",
				        r.status);
				ok = 0;
			}
			cix_response_free(&r);

			/*
			 * Now the real thing: stop the daemon, remove the store,
			 * restart, and import. Done through the daemon's own
			 * lifecycle rather than by deleting certs over the API,
			 * because "a fresh install" is the case this exists for and
			 * an empty PKI_DIR is what that actually looks like.
			 */
			if (test_assert_no_drift(&client, NULL) != 0)
				ok = 0;
			if (stop_daemon(daemon_pid) != 0) {
				fprintf(stderr, "FAIL: daemon did not stop cleanly before wipe\n");
				ok = 0;
			} else {
				char cmd[PATH_MAX + 32];

				snprintf(cmd, sizeof(cmd), "rm -rf '%s'", g_pki_state_dir);
				if (system(cmd) != 0)
					fprintf(stderr, "note: could not remove %s\n", g_pki_state_dir);
				/* Keep the listener down past the plain client's three
				 * connect attempts (two 250 ms gaps). Without the health
				 * check the wrong-passphrase POST exhausts its retries. */
				daemon_pid = start_daemon(2);
				if (daemon_pid <= 0) {
					fprintf(stderr, "FAIL: daemon did not restart after wipe\n");
					jw_free(&bw);
					ok = 0;
					goto pki_import_done;
				}

				/* The first import must reach the daemon even on a slow restart. */
				if (wait_for_daemon(&client, 50) != 0) {
					fprintf(stderr, "FAIL: daemon never accepted connections after wipe\n");
					jw_free(&bw);
					ok = 0;
					goto pki_import_done;
				}

				/* A wrong passphrase must be refused, not half-applied. */
				{
					struct json_writer badw;

					jw_init(&badw);
					jw_obj_open(&badw);
					jw_key(&badw, "passphrase");
					jw_str(&badw, "not the passphrase");
					jw_key(&badw, "bundle");
					jw_str(&badw, bundle);
					jw_obj_close(&badw);
					badw.buf[badw.len] = '\0';
					memset(&r, 0, sizeof(r));
					if (cix_client_request(&client, "POST", "/v1/pki/import",
					                        badw.buf, &r) != 0 ||
					    r.status != 400) {
						fprintf(stderr,
						        "FAIL: import with a wrong passphrase expected 400, got status %d "
						        "(0 means no HTTP status parsed)\n",
						        r.status);
						ok = 0;
					}
					cix_response_free(&r);
					jw_free(&badw);
				}
				/* And must have left nothing behind -- a failed import
				 * that bootstrapped the CA would make the retry below
				 * a 409. */
				memset(&r, 0, sizeof(r));
				if (cix_client_request(&client, "POST", "/v1/pki/import", bw.buf, &r) != 0 ||
				    r.status != 200) {
					fprintf(stderr, "FAIL: POST /v1/pki/import, status=%d\n", r.status);
					ok = 0;
				} else if ((int)json_as_number(json_object_get(r.json, "certs_restored")) !=
				            n_before) {
					fprintf(stderr, "FAIL: import restored %d certs, expected %d\n",
					        (int)json_as_number(json_object_get(r.json, "certs_restored")),
					        n_before);
					ok = 0;
				}
				cix_response_free(&r);

				/* Served immediately, from the reloaded index -- not
				 * only after the next restart. */
				memset(&r, 0, sizeof(r));
				if (cix_client_request(&client, "GET", "/v1/pki/certs", NULL, &r) != 0 ||
				    r.status != 200) {
					fprintf(stderr, "FAIL: GET /v1/pki/certs after import, status=%d\n",
					        r.status);
					ok = 0;
				} else {
					const struct json_value *arr = json_object_get(r.json, "certs");

					for (i = 0; i < n_before; i++) {
						const char *got = NULL;
						size_t k;

						if (arr == NULL || arr->type != JSON_ARRAY)
							break;
						for (k = 0; k < arr->u.array.count; k++) {
							const char *nm =
							    json_str_field(arr->u.array.items[k], "name");

							if (nm != NULL && strcmp(nm, name_before[i]) == 0) {
								got = json_str_field(arr->u.array.items[k],
								                      "serial");
								break;
							}
						}
						if (got == NULL) {
							fprintf(stderr,
							        "FAIL: cert %s absent after import\n",
							        name_before[i]);
							ok = 0;
						} else if (strcmp(got, serial_before[i]) != 0) {
							fprintf(stderr,
							        "FAIL: cert %s serial changed across export/import "
							        "(%s -> %s) -- the identity was regenerated, not "
							        "restored\n",
							        name_before[i], serial_before[i], got);
							ok = 0;
						}
					}
				}
				cix_response_free(&r);
			}
			jw_free(&bw);
		}
	}
pki_import_done:

	/* cleanup */
	cix_client_request(&client, "DELETE", "/v1/pki/certs/persisted.internal", NULL, &r);
	cix_response_free(&r);
	cix_client_request(&client, "DELETE", "/v1/pki/certs/shadow3", NULL, &r);
	cix_response_free(&r);

	if (test_assert_no_drift(&client, NULL) != 0)
		ok = 0;
	if (stop_daemon(daemon_pid) != 0) {
		fprintf(stderr, "FAIL: daemon did not exit cleanly on SIGTERM (second instance)\n");
		ok = 0;
	}

	test_data_dir_cleanup(g_data_dir);
	printf(ok ? "PKI RESULT: PASS\n" : "PKI RESULT: FAIL\n");
	return ok ? 0 : 1;
}
