/*
 * #833: a program in a container opens its own /dev/stdout and
 * /dev/stderr by name, whoever it is running as, and what it writes is
 * captured.
 *
 * On the site box a web server that had stopped being root was refused
 * its log at /dev/stderr and exited, minutes after containers were given
 * those links (#831). Here the same is done by root and by uid 1000, in a
 * container with its own user namespace, the default, and in one without.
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
#include <unistd.h>

extern char **environ;

#define TEST_PORT 7734
#define PORT_ARG "--port=7734"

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

static void destroy(struct cix_client *c, const char *name)
{
	struct cix_response r;
	char path[128];

	snprintf(path, sizeof(path), "/v1/containers/%s", name);
	memset(&r, 0, sizeof(r));
	cix_client_request(c, "DELETE", path, NULL, &r);
	cix_response_free(&r);
}

static int stop_daemon(pid_t pid)
{
	int status;

	kill(pid, SIGTERM);
	return waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0 ? 0
	                                                                                         : -1;
}
static int post(struct cix_client *c, const char *path, const char *body)
{
	struct cix_response r;
	int status = -1;

	memset(&r, 0, sizeof(r));
	if (cix_client_request(c, "POST", path, body, &r) == 0)
		status = r.status;
	if (status < 200 || status > 299)
		fprintf(stderr, "      POST %s: %d %.200s\n", path, status,
		        r.body != NULL ? r.body : "");
	cix_response_free(&r);
	return status;
}

/* Whether the container's log holds `text` within ten seconds; prints the
 * log when it does not. */
static int logged(struct cix_client *c, const char *name, const char *text)
{
	struct cix_response r;
	char path[128];
	int i, found = 0;

	snprintf(path, sizeof(path), "/v1/system/logs?container=%s&tail=50", name);
	for (i = 0; i < 50 && !found; i++) {
		usleep(200000);
		memset(&r, 0, sizeof(r));
		if (cix_client_request(c, "GET", path, NULL, &r) == 0 && r.body != NULL) {
			found = strstr(r.body, text) != NULL;
			if (!found && i == 49)
				fprintf(stderr, "      %s logged: %.1500s\n", name, r.body);
		}
		cix_response_free(&r);
	}
	return found;
}

int main(void)
{
	static const struct {
		const char *name, *userns;
		int uid;
	} runs[] = {
		{ "own-root", "true", 0 },
		{ "own-user", "true", 1000 },
		{ "host-root", "false", 0 },
		{ "host-user", "false", 1000 },
	};
	struct cix_client c;
	char image_dir[PATH_MAX], body[512], want[64], what[128];
	size_t i;
	pid_t d;

	if (test_data_dir_create(g_data_dir, sizeof(g_data_dir)) != 0)
		return 1;
	snprintf(g_image_root, sizeof(g_image_root), "%s/rebuildable/images/stdio/v1/rootfs",
	         g_data_dir);
	snprintf(image_dir, sizeof(image_dir), "%s/rebuildable/images/stdio", g_data_dir);
	if (test_image_fixture_write_manifest(image_dir, "v1") != 0 ||
	    test_image_fixture_build(g_image_root, "build/stdio_child", "stdio_child") != 0) {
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
	for (i = 0; i < sizeof(runs) / sizeof(runs[0]); i++) {
		snprintf(body, sizeof(body),
		         "{\"name\":\"%s\",\"image\":\"stdio\",\"userns\":%s,"
		         "\"services\":[{\"name\":\"main\",\"on_exit\":\"fail-container\","
		         "\"cmd\":[\"/bin/stdio_child\",\"%d\"]}]}",
		         runs[i].name, runs[i].userns, runs[i].uid);
		snprintf(what, sizeof(what), "a container for %s", runs[i].name);
		CHECK(post(&c, "/v1/containers", body) == 201, what);
		snprintf(want, sizeof(want), "stdout by name, uid %d", runs[i].uid);
		snprintf(what, sizeof(what), "%s writes to /dev/stdout by name", runs[i].name);
		CHECK(logged(&c, runs[i].name, want), what);
		snprintf(want, sizeof(want), "stderr by name, uid %d", runs[i].uid);
		snprintf(what, sizeof(what), "%s writes to /dev/stderr by name", runs[i].name);
		CHECK(logged(&c, runs[i].name, want), what);
	}
	for (i = 0; i < sizeof(runs) / sizeof(runs[0]); i++)
		destroy(&c, runs[i].name);
	CHECK(test_assert_no_drift(&c, NULL) == 0, "nothing this test changed went unannounced (ADR-0339)");
	CHECK(stop_daemon(d) == 0, "daemon shut down cleanly");
	test_data_dir_cleanup(g_data_dir);
	printf("test_container_stdio: %s\n", g_failures == 0 ? "PASS" : "FAIL");
	return g_failures == 0 ? 0 : 1;
}
