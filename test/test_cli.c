/*
 * Phase 4 end-to-end test: proves the real, shipped cixctl binary
 * works against a real daemon over real HTTP -- not just that
 * client/src/httpclient.c works (that's already exercised by
 * test_daemon.c). Stages the same shared test image, forks the
 * daemon, then forks+execve's build/cixctl itself for each check,
 * capturing its stdout/stderr and exit code.
 */
#include "httpclient.h"
#include "../cli/src/pressure.h"
#include "test_image_fixture.h"
#include "test_drift.h"

#include <errno.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

#define TEST_PORT 7622
#define PORT_ARG "--port=7622"

static char g_data_dir[PATH_MAX];
static char g_image_root[PATH_MAX];

static int wait_for_daemon(int max_attempts)
{
	struct cix_client c;
	struct cix_response r;
	int i;

	cix_client_init(&c, "127.0.0.1", TEST_PORT);
	for (i = 0; i < max_attempts; i++) {
		if (cix_client_request(&c, "GET", "/v1/health", NULL, &r) == 0) {
			cix_response_free(&r);
			return 0;
		}
		usleep(100000);
	}
	return -1;
}

static int run_cli(char *const argv[], char *out, size_t out_size, int *exit_code)
{
	int pipefd[2];
	pid_t pid;
	ssize_t n;
	size_t total = 0;
	int status;

	if (pipe(pipefd) != 0) {
		perror("pipe");
		return -1;
	}

	pid = fork();
	if (pid < 0) {
		perror("fork");
		close(pipefd[0]);
		close(pipefd[1]);
		return -1;
	}
	if (pid == 0) {
		close(pipefd[0]);
		dup2(pipefd[1], STDOUT_FILENO);
		dup2(pipefd[1], STDERR_FILENO);
		close(pipefd[1]);
		execve("build/cixctl", argv, environ);
		perror("execve build/cixctl");
		_exit(127);
	}

	close(pipefd[1]);
	while (total + 1 < out_size) {
		n = read(pipefd[0], out + total, out_size - total - 1);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			break;
		}
		if (n == 0)
			break;
		total += (size_t)n;
	}
	out[total] = '\0';
	/* The rest is read and dropped: closing a pipe that is still written to
	 * kills cixctl, and `process ls` is longer than any buffer on a host
	 * with its own kernel threads (2026-12-27, in a virtual machine). */
	for (;;) {
		char rest[4096];

		n = read(pipefd[0], rest, sizeof(rest));
		if (n == 0 || (n < 0 && errno != EINTR))
			break;
	}
	close(pipefd[0]);

	if (waitpid(pid, &status, 0) != pid) {
		perror("waitpid");
		return -1;
	}
	*exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
	return 0;
}

static long parse_pid(const char *out)
{
	const char *p = strstr(out, "pid=");

	if (p == NULL)
		return -1;
	return atol(p + 4);
}

/* ADR-0180: rm of a running container is asynchronous -- settle-poll
 * (via inspect exiting nonzero once the name 404s) before deleting a
 * network the container was attached to, or the network rm can
 * transiently 409 off the not-yet-reaped attachment. */
/*
 * Waits for a removed container to actually be gone, so what follows --
 * removing the network it was attached to -- does not race it.
 *
 * The budget has to exceed the daemon's OWN stop grace, and it did not:
 * 50 x 100ms is 5 seconds against container_stop_grace_seconds(), which
 * is max(10, longest stop_timeout) + 5 and therefore 15 seconds by
 * default. So this returned while the container was still stopping and
 * the next call got "network is still in use by a container" (409) --
 * an intermittent that reads as a CLI bug and is arithmetic.
 *
 * Exactly the same mistake test_cleanup.c had (2 seconds against the
 * same 15), and for the same reason: a container that is asked to stop
 * within a few milliseconds of being created can take the full grace,
 * because a signal sent to a pid-namespace init before it installs a
 * handler is discarded rather than queued (ADR-0260). How long this
 * takes is a property of the container's age, not of the code under
 * test, which is what makes it look random.
 *
 * 200 x 100ms is 20 seconds: the grace plus margin. It still returns
 * the moment the container is gone, so a healthy run costs nothing.
 */
static void wait_rm_settled(const char *name)
{
	char *inspect_argv[] = { "cixctl", PORT_ARG, "container", "inspect", (char *)name, NULL };
	char out[4096];
	int rc, i;

	for (i = 0; i < TEST_SETTLE_ATTEMPTS; i++) {
		if (run_cli(inspect_argv, out, sizeof(out), &rc) == 0 && rc != 0)
			return;
		usleep(100 * 1000);
	}
	fprintf(stderr, "  wait_rm_settled(%s): still present after 20s -- the next step will "
	                "probably fail, and this line is why\n", name);
}

/* Feed stats bodies to the same formatter used by both CLI commands,
 * independently of which PSI files the test kernel provides. */
static int check_pressure(const char *body, const char *expected)
{
	struct json_value *cpu = json_parse(body, strlen(body));
	char *out = NULL;
	size_t len = 0;
	FILE *stream = open_memstream(&out, &len);
	int ok = 0;

	if (stream) {
		fprint_pressure_line(stream, "cpu", json_object_get(cpu, "pressure"));
		ok = fclose(stream) == 0 && cpu && out && strcmp(out, expected) == 0;
	}
	if (!ok)
		fprintf(stderr, "FAIL: expected %sreceived %s\n", expected, out ? out : "(no output)");
	free(out);
	json_free(cpu);
	return ok;
}

int main(void)
{
	pid_t daemon_pid;
	char *dargv[4];
	char data_dir_arg[PATH_MAX + 11];
	char out[4096];
	int rc;
	int ok = 1;

	ok &= check_pressure("{}", "cpu.pressure not measured\n");
	ok &= check_pressure("{\"pressure\":{\"some\":{\"avg10\":0,\"avg60\":0,\"avg300\":0}}}",
	                     "cpu.pressure some.avg10=0.00 some.avg60=0.00 some.avg300=0.00\n");
	ok &= check_pressure("{\"pressure\":{\"some\":{\"avg10\":1,\"avg60\":2,\"avg300\":3},"
	                     "\"full\":{\"avg10\":0,\"avg60\":0,\"avg300\":0}}}",
	                     "cpu.pressure some.avg10=1.00 some.avg60=2.00 some.avg300=3.00 "
	                     "full.avg10=0.00 full.avg60=0.00 full.avg300=0.00\n");

	if (test_data_dir_create(g_data_dir, sizeof(g_data_dir)) != 0)
		return 1;
	snprintf(g_image_root, sizeof(g_image_root), "%s/rebuildable/images/test/v1/rootfs", g_data_dir);
	{
		char image_dir[PATH_MAX];

		snprintf(image_dir, sizeof(image_dir), "%s/rebuildable/images/test", g_data_dir);
		if (test_image_fixture_write_manifest(image_dir, "v1") != 0) {
			test_data_dir_cleanup(g_data_dir);
			return 1;
		}
	}

	if (test_image_fixture_build(g_image_root, "build/daemon_child", "daemon_child") != 0) {
		test_data_dir_cleanup(g_data_dir);
		return 1;
	}
	if (test_image_fixture_build(g_image_root, "build/net_child", "net_child") != 0) {
		test_data_dir_cleanup(g_data_dir);
		return 1;
	}

	snprintf(data_dir_arg, sizeof(data_dir_arg), "--data-dir=%s", g_data_dir);
	dargv[0] = "build/cixd";
	dargv[1] = PORT_ARG;
	dargv[2] = data_dir_arg;
	dargv[3] = NULL;

	daemon_pid = fork();
	if (daemon_pid < 0) {
		perror("fork");
		test_data_dir_cleanup(g_data_dir);
		return 1;
	}
	if (daemon_pid == 0) {
		execve("build/cixd", dargv, environ);
		perror("execve build/cixd");
		_exit(127);
	}

	if (wait_for_daemon(50) != 0) {
		fprintf(stderr, "FAIL: daemon never accepted connections\n");
		kill(daemon_pid, SIGKILL);
		waitpid(daemon_pid, NULL, 0);
		test_data_dir_cleanup(g_data_dir);
		return 1;
	}

	/* 1. health */
	{
		char *argv[] = { "cixctl", PORT_ARG, "health", NULL };

		if (run_cli(argv, out, sizeof(out), &rc) != 0 || rc != 0) {
			fprintf(stderr, "FAIL: cixctl health, rc=%d out=%s\n", rc, out);
			ok = 0;
		}
	}

	/*
	 * 1b. help (#438): `cixctl help` is the group list, short enough to
	 * read, and `cixctl help WORDS` prints just those entries. Both read
	 * the one USAGE_TEXT. It used to be no command at all: "unknown
	 * command 'help'" and then every line.
	 */
	{
		char *argv[] = { "cixctl", "help", NULL };
		int lines = 0;
		const char *c;

		if (run_cli(argv, out, sizeof(out), &rc) != 0 || rc != 0) {
			fprintf(stderr, "FAIL: #438 cixctl help, rc=%d\n", rc);
			ok = 0;
		}
		for (c = out; *c != '\0'; c++)
			lines += *c == '\n';
		/* `container` as a word: the list is wrapped, so it may end a
		 * line (it did once ADR-0418 removed eight hyphenated names). */
		if (lines > 30 || (strstr(out, " container ") == NULL && strstr(out, " container\n") == NULL) ||
		    strstr(out, "--name=") != NULL) {
			fprintf(stderr, "FAIL: #438 cixctl help is not the short group list (%d lines)\n",
			        lines);
			ok = 0;
		}
	}
	{
		char *argv[] = { "cixctl", "help", "network", NULL };

		if (run_cli(argv, out, sizeof(out), &rc) != 0 || rc != 0 ||
		    strstr(out, "  network create ") == NULL || strstr(out, "  container ") != NULL) {
			fprintf(stderr, "FAIL: #438 cixctl help network, rc=%d out=%.300s\n", rc, out);
			ok = 0;
		}
	}
	{
		char *argv[] = { "cixctl", "help", "nosuch", NULL };

		if (run_cli(argv, out, sizeof(out), &rc) != 0 || rc != 2 ||
		    strstr(out, "no help for 'nosuch'") == NULL) {
			fprintf(stderr, "FAIL: #438 cixctl help nosuch expected rc 2, got %d\n", rc);
			ok = 0;
		}
	}

	/*
	 * ADR-0422: the generated executor, through `cixctl __request`, which
	 * prints what a generated command would send and sends nothing. Each
	 * case is the argv after `__request`, the exit code, and text the
	 * output must hold. Offline: no daemon is asked.
	 */
	{
		char secret_path[] = "/tmp/cix_test_opexec_XXXXXX";
		char doc_path[] = "/tmp/cix_test_opexec_XXXXXX";
		char secret_arg[64], doc_arg[64];
		int sfd = mkstemp(secret_path), dfd = mkstemp(doc_path);
		struct {
			const char *args[8];
			int rc;
			const char *want;
		} cases[] = {
			/* types: integer, boolean, and body order is the schema's */
			{ { "daemon-config", "set", "--http-enabled=false", "--port=8080" }, 0,
			  "PUT /v1/system/daemon-config\n{\"port\":8080,\"http_enabled\":false}\n" },
			{ { "daemon-config", "set", "--port=eighty" }, 2, "\"eighty\" is not an integer" },
			{ { "daemon-config", "set", "--http-enabled=maybe" }, 2,
			  "\"maybe\" is not true or false" },
			/* null for a nullable field */
			{ { "wireless", "set", "--country=null" }, 0, "{\"country\":null}" },
			/* enum */
			{ { "kernel-policy", "set", "--channel=weekly" }, 2,
			  "is not one of pinned|longterm|stable|mainline" },
			/* a required field, an unknown flag, a flag twice */
			{ { "wireless", "set" }, 2, "wireless set needs --country" },
			{ { "wireless", "set", "--country=GB", "--bogus=1" }, 2, "does not take --bogus" },
			{ { "wireless", "set", "--country=GB", "--country=FR" }, 2, "given twice" },
			/* arrays: a comma list of integers, a bad item, JSON */
			{ { "ldap", "user", "add", "--name=a", "--primarygroup=5", "--secondary-groups=7,8" },
			  0, "\"secondary_groups\":[7,8]" },
			{ { "ldap", "user", "add", "--name=a", "--primarygroup=5", "--secondary-groups=7,x" },
			  2, "\"x\" is not an integer" },
			{ { "ldap", "user", "add", "--name=a", "--primarygroup=5",
			    "--secondary-groups=[1,2]" },
			  0, "\"secondary_groups\":[1,2]" },
			/* a secret is never a literal; from a file it loses its newline */
			{ { "ldap", "user", "add", "--name=a", "--primarygroup=5", "--password=hunter2" }, 2,
			  "--password is a secret" },
			{ { "ldap", "user", "add", "--name=a", "--primarygroup=5", secret_arg }, 0,
			  "\"password\":\"s3cret\"}" },
			/* a document from a file keeps every byte */
			{ { "pkg", "recipe", "add", "--name=x", doc_arg }, 0,
			  "\"content\":\"line1\\nline2\\n\"" },
			/* a path parameter, and query parameters encoded */
			{ { "container", "show", "web-1" }, 0, "GET /v1/containers/web-1\n" },
			{ { "logs", "show", "--container=web-1", "--regex=listening on" }, 0,
			  "GET /v1/system/logs?container=web-1&regex=listening%20on\n" },
			/* a body that is not a set of fields is refused, never sent as {} */
			{ { "container", "sysctls", "web-1" }, 2, "is not a set of fields" },
		};
		size_t k;

		snprintf(secret_arg, sizeof(secret_arg), "--password=@%s", secret_path);
		snprintf(doc_arg, sizeof(doc_arg), "--content=@%s", doc_path);
		if (sfd < 0 || dfd < 0 || write(sfd, "s3cret\n", 7) != 7 ||
		    write(dfd, "line1\nline2\n", 12) != 12) {
			fprintf(stderr, "FAIL: ADR-0422 could not write the @PATH fixtures\n");
			ok = 0;
		}
		for (k = 0; k < sizeof(cases) / sizeof(cases[0]); k++) {
			char *argv[12] = { "cixctl", "__request" };
			int a;

			for (a = 0; cases[k].args[a] != NULL; a++)
				argv[2 + a] = (char *)cases[k].args[a];
			argv[2 + a] = NULL;
			if (run_cli(argv, out, sizeof(out), &rc) != 0 || rc != cases[k].rc ||
			    strstr(out, cases[k].want) == NULL) {
				fprintf(stderr, "FAIL: ADR-0422 __request %s %s ... expected rc %d and "
				                "\"%s\", got rc %d: %.300s\n",
				        cases[k].args[0], cases[k].args[1], cases[k].rc, cases[k].want, rc,
				        out);
				ok = 0;
			}
		}
		if (sfd >= 0) {
			close(sfd);
			unlink(secret_path);
		}
		if (dfd >= 0) {
			close(dfd);
			unlink(doc_path);
		}
	}

	/*
	 * ADR-0422 stage 2: the generated families, against this test's own
	 * daemon. Every family's show answers through its formatter; a set
	 * runs only where it changes nothing outside the daemon's state
	 * (the others write /sys, nl80211 or cgroups, which a test daemon
	 * must not). An old spelling is an unknown flag.
	 */
	{
		struct {
			const char *args[6];
			int rc;
			const char *want;
		} live[] = {
			{ { "control-plane-reservation", "show" }, 0, "enabled=" },
			{ { "kernel-policy", "show" }, 0, "channel:" },
			{ { "kernel-policy", "set", "--channel=pinned" }, 0, "channel:  pinned" },
			{ { "ksm", "show" }, 0, "configured :" },
			{ { "mcp", "set", "--enabled=true" }, 0, "mcp: on" },
			{ { "mcp", "show" }, 0, "mcp: on" },
			{ { "modeswitch", "set", "--mode=off" }, 0, "mode: off" },
			{ { "tls-throttle", "set", "--threshold=7" }, 0, "threshold=7" },
			{ { "tls-throttle", "status", "show" }, 0, "" },
			{ { "wireless", "show" }, 0, "configured:" },
			{ { "zswap", "show" }, 0, "configured:" },
			{ { "daemon-config", "show" }, 0, "http_enabled=" },
			{ { "management-address", "show" }, 0, "" },
			{ { "pkg-build-config", "set", "--max-concurrent-jobs=3" }, 0,
			  "max_concurrent_jobs=3" },
			{ { "process", "ls" }, 0, "cmd=" },
			{ { "resolv", "set", "--nameservers=192.0.2.53" }, 0, "nameserver 192.0.2.53" },
			{ { "resolv", "set", "--nameservers=" }, 0, "(no nameservers configured)" },
			{ { "rolling-config", "set", "--jitter-window-seconds=5" }, 0,
			  "jitter_window_seconds=5" },
			{ { "time", "show" }, 0, "unixtime=" },
			{ { "ntp", "set", "--upstream=192.0.2.123" }, 0, "server 192.0.2.123" },
			{ { "ntp", "set", "--upstream=" }, 0, "(no upstream NTP servers configured)" },
			{ { "ntp", "status", "show" }, 0, "state=" },
			{ { "ntp", "server", "ls" }, 0, "" },
			{ { "syslog", "target", "ls" }, 0, "" },
			{ { "process", "kill", "1" }, 2, "" },
			{ { "zswap", "set", "--enable" }, 2, "a flag takes a value" },
			{ { "wireless" }, 2, "wireless set --country=" },
		};
		size_t k;

		for (k = 0; k < sizeof(live) / sizeof(live[0]); k++) {
			char *argv[10] = { "cixctl", PORT_ARG };
			int a;

			for (a = 0; live[k].args[a] != NULL; a++)
				argv[2 + a] = (char *)live[k].args[a];
			argv[2 + a] = NULL;
			if (run_cli(argv, out, sizeof(out), &rc) != 0 || rc != live[k].rc ||
			    strstr(out, live[k].want) == NULL) {
				fprintf(stderr, "FAIL: ADR-0422 cixctl %s %s expected rc %d and \"%s\", "
				                "got rc %d: %.300s\n",
				        live[k].args[0], live[k].args[1] != NULL ? live[k].args[1] : "",
				        live[k].rc, live[k].want, rc, out);
				ok = 0;
			}
		}
	}

	/* 2. run c1, exits quickly with code 5 */
	{
		char *argv[] = { "cixctl",  PORT_ARG,
			          "container", "run", "--name=c1",
			          "--image=test",
			          "--service=main=/bin/daemon_child 0 5",
			          "--on-exit=main:fail-container", NULL };

		if (run_cli(argv, out, sizeof(out), &rc) != 0 || rc != 0 ||
		    strstr(out, "running") == NULL) {
			fprintf(stderr, "FAIL: cixctl run c1, rc=%d out=%s\n", rc, out);
			ok = 0;
		}
	}

	/* 3. container ls lists it */
	{
		char *argv[] = { "cixctl", PORT_ARG, "container", "ls", NULL };

		if (run_cli(argv, out, sizeof(out), &rc) != 0 || rc != 0 ||
		    strstr(out, "c1") == NULL) {
			fprintf(stderr, "FAIL: cixctl container ls, rc=%d out=%s\n", rc, out);
			ok = 0;
		}
	}

	/* 4. poll inspect c1 until exited, check exit_status */
	{
		char *argv[] = { "cixctl", PORT_ARG, "container", "inspect", "c1", NULL };
		int i;
		int seen = 0;

		/*
		 * Waits for exit_status=5, the thing checked below, never for
		 * the word "exited": the services column reads "main:exited" as
		 * soon as the service ends, before the container's own exit is
		 * recorded, so matching the word anywhere broke out of this loop
		 * while c1 still read running. That failed the 0.2.57-685 release
		 * selftest on 192.168.15.95 (2026-11-15) after compile probe 757
		 * had passed the same commit: the two runs fell either side of
		 * that gap.
		 */
		for (i = 0; i < 50; i++) {
			if (run_cli(argv, out, sizeof(out), &rc) == 0 && rc == 0 &&
			    strstr(out, "exit_status=5") != NULL) {
				seen = 1;
				break;
			}
			usleep(100000);
		}
		if (!seen || strstr(out, " exited ") == NULL) {
			fprintf(stderr, "FAIL: cixctl inspect c1 never showed exited/exit_status=5, out=%s\n",
			        out);
			ok = 0;
		}
	}

	/* 5. run c2 (long-running), rm it while running, confirm PID gone */
	{
		char *run_argv[] = { "cixctl",  PORT_ARG,
			              "container", "run", "--name=c2",
			              "--image=test",
			              "--service=main=/bin/daemon_child 30 0",
			              "--on-exit=main:fail-container", NULL };
		char *rm_argv[] = { "cixctl", PORT_ARG, "container", "rm", "c2", NULL };
		char *inspect_argv[] = { "cixctl", PORT_ARG, "container", "inspect", "c2", NULL };
		long pid;
		char proc_path[64];
		struct stat st;

		if (run_cli(run_argv, out, sizeof(out), &rc) != 0 || rc != 0) {
			fprintf(stderr, "FAIL: cixctl run c2, rc=%d out=%s\n", rc, out);
			ok = 0;
		}
		pid = parse_pid(out);

		if (run_cli(rm_argv, out, sizeof(out), &rc) != 0 || rc != 0) {
			fprintf(stderr, "FAIL: cixctl rm c2, rc=%d out=%s\n", rc, out);
			ok = 0;
		}

		/*
		 * ADR-0180: rm of a running container is asynchronous --
		 * settle-poll until the process is reaped and the name 404s.
		 *
		 * 200 x 100ms, matching wait_rm_settled() above rather than
		 * contradicting it. This bound said ">5s for a SIGKILLed child
		 * is a regression" while its neighbour in this same file
		 * documented, correctly, that a container asked to stop within
		 * milliseconds of being created can take the FULL 15-second
		 * grace -- a signal to a pid-namespace init that has not yet
		 * installed a handler is discarded rather than queued
		 * (ADR-0260). Two waits on the same event, one asserting five
		 * seconds and one twenty, and the five-second one failed a
		 * release build (#309).
		 *
		 * This is not a timeout raised to quiet a race. It is a bound
		 * that asserted something the platform deliberately does not
		 * promise, corrected to what the design actually guarantees.
		 * It still returns the instant the container is gone, so a
		 * healthy run costs nothing.
		 */
		{
			int i, torn_down = 0;

			snprintf(proc_path, sizeof(proc_path), "/proc/%ld", pid);
			for (i = 0; i < TEST_SETTLE_ATTEMPTS; i++) {
				if ((pid <= 0 || stat(proc_path, &st) != 0) &&
				    (run_cli(inspect_argv, out, sizeof(out), &rc) == 0 && rc != 0)) {
					torn_down = 1;
					break;
				}
				usleep(100 * 1000);
			}
			if (!torn_down) {
				fprintf(stderr, "FAIL: c2 (pid %ld) never fully torn down 20s after rm -- "
				                "longer than the 15s SIGKILL grace, so this is a real stall\n",
				        pid);
				ok = 0;
			}
		}
	}

	/* 6. duplicate name -> nonzero exit, error on output */
	{
		char *argv[] = { "cixctl",  PORT_ARG,
			          "container", "run", "--name=c1",
			          "--image=test",
			          "--service=main=/bin/daemon_child 0 1",
			          "--on-exit=main:fail-container", NULL };

		if (run_cli(argv, out, sizeof(out), &rc) != 0 || rc == 0 ||
		    strstr(out, "cixctl:") == NULL) {
			fprintf(stderr, "FAIL: duplicate name should fail with an error, rc=%d out=%s\n",
			        rc, out);
			ok = 0;
		}
	}

	/* 7. unreachable daemon -> nonzero exit, no crash */
	{
		char *argv[] = { "cixctl", "--port=1", "health", NULL };

		if (run_cli(argv, out, sizeof(out), &rc) != 0 || rc != 1) {
			fprintf(stderr, "FAIL: unreachable daemon should exit 1, rc=%d out=%s\n", rc, out);
			ok = 0;
		}
	}

	/* 8. network create, then --network= shows a real assigned ip */
	{
		char *net_create_argv[] = { "cixctl",      PORT_ARG,          "network",
			                     "create",         "--name=clitest",  "--subnet=172.32.0.0",
			                     "--prefix=24",    NULL };
		char *run_argv[] = { "cixctl", PORT_ARG, "container", "run",
			              "--name=c3", "--image=test", "--network=clitest",
			              "--service=main=/bin/net_child",
			              "--on-exit=main:fail-container", NULL };
		char *rm_argv[] = { "cixctl", PORT_ARG, "container", "rm", "c3", NULL };
		char *net_rm_argv[] = { "cixctl", PORT_ARG, "network", "rm", "clitest", NULL };

		if (run_cli(net_create_argv, out, sizeof(out), &rc) != 0 || rc != 0) {
			fprintf(stderr, "FAIL: cixctl network create clitest, rc=%d out=%s\n", rc, out);
			ok = 0;
		}
		if (run_cli(run_argv, out, sizeof(out), &rc) != 0 || rc != 0 ||
		    strstr(out, "networks=-") != NULL || strstr(out, "networks=clitest:172.32.0.") == NULL) {
			fprintf(stderr, "FAIL: cixctl run c3 --network=clitest, rc=%d out=%s\n", rc, out);
			ok = 0;
		}
		if (run_cli(rm_argv, out, sizeof(out), &rc) != 0 || rc != 0) {
			fprintf(stderr, "FAIL: cixctl rm c3, rc=%d out=%s\n", rc, out);
			ok = 0;
		}
		wait_rm_settled("c3");
		if (run_cli(net_rm_argv, out, sizeof(out), &rc) != 0 || rc != 0) {
			fprintf(stderr, "FAIL: cixctl network rm clitest, rc=%d out=%s\n", rc, out);
			ok = 0;
		}
	}

	/* 9. repeated --network= flags -> a container attached to two
	 * networks at once, Phase 7 part 2's multi-homing, driven through
	 * the real cixctl binary */
	{
		char *net_create_a_argv[] = { "cixctl",       PORT_ARG,           "network",
			                       "create",          "--name=climulti1", "--subnet=172.36.0.0",
			                       "--prefix=24",     NULL };
		char *net_create_b_argv[] = { "cixctl",       PORT_ARG,           "network",
			                       "create",          "--name=climulti2", "--subnet=172.37.0.0",
			                       "--prefix=24",     NULL };
		char *run_argv[] = { "cixctl",         PORT_ARG,
			              "container", "run", "--name=c4",
			              "--image=test",      "--network=climulti1",
			              "--network=climulti2",
			              "--service=main=/bin/net_child 2",
			              "--on-exit=main:fail-container", NULL };
		char *rm_argv[] = { "cixctl", PORT_ARG, "container", "rm", "c4", NULL };
		char *net_rm_a_argv[] = { "cixctl", PORT_ARG, "network", "rm", "climulti1", NULL };
		char *net_rm_b_argv[] = { "cixctl", PORT_ARG, "network", "rm", "climulti2", NULL };

		if (run_cli(net_create_a_argv, out, sizeof(out), &rc) != 0 || rc != 0) {
			fprintf(stderr, "FAIL: cixctl network create climulti1, rc=%d out=%s\n", rc, out);
			ok = 0;
		}
		if (run_cli(net_create_b_argv, out, sizeof(out), &rc) != 0 || rc != 0) {
			fprintf(stderr, "FAIL: cixctl network create climulti2, rc=%d out=%s\n", rc, out);
			ok = 0;
		}
		if (run_cli(run_argv, out, sizeof(out), &rc) != 0 || rc != 0 ||
		    strstr(out, "networks=climulti1:172.36.0.") == NULL ||
		    strstr(out, "climulti2:172.37.0.") == NULL) {
			fprintf(stderr, "FAIL: cixctl run c4 with two --network= flags, rc=%d out=%s\n", rc,
			        out);
			ok = 0;
		}
		if (run_cli(rm_argv, out, sizeof(out), &rc) != 0 || rc != 0) {
			fprintf(stderr, "FAIL: cixctl rm c4, rc=%d out=%s\n", rc, out);
			ok = 0;
		}
		wait_rm_settled("c4");
		if (run_cli(net_rm_a_argv, out, sizeof(out), &rc) != 0 || rc != 0) {
			fprintf(stderr, "FAIL: cixctl network rm climulti1, rc=%d out=%s\n", rc, out);
			ok = 0;
		}
		if (run_cli(net_rm_b_argv, out, sizeof(out), &rc) != 0 || rc != 0) {
			fprintf(stderr, "FAIL: cixctl network rm climulti2, rc=%d out=%s\n", rc, out);
			ok = 0;
		}
	}

	/* 10. --ip-forward and --route= are accepted and plumbed through
	 * to the daemon -- the full 3-container proof that packets are
	 * actually forwarded already lives in test_daemon_net.c; this just
	 * confirms the real cixctl binary sends these fields correctly */
	{
		char *net_create_argv[] = { "cixctl",      PORT_ARG,          "network",
			                     "create",         "--name=clifwd",   "--subnet=172.38.0.0",
			                     "--prefix=24",    NULL };
		char *run_argv[] = { "cixctl",     PORT_ARG,
			              "container", "run", "--name=c5",
			              "--image=test",  "--network=clifwd",
			              "--ip-forward",  "--route=10.0.0.0/24:172.38.0.1",
			              "--service=main=/bin/net_child",
			              "--on-exit=main:fail-container", NULL };
		char *rm_argv[] = { "cixctl", PORT_ARG, "container", "rm", "c5", NULL };
		char *net_rm_argv[] = { "cixctl", PORT_ARG, "network", "rm", "clifwd", NULL };

		if (run_cli(net_create_argv, out, sizeof(out), &rc) != 0 || rc != 0) {
			fprintf(stderr, "FAIL: cixctl network create clifwd, rc=%d out=%s\n", rc, out);
			ok = 0;
		}
		if (run_cli(run_argv, out, sizeof(out), &rc) != 0 || rc != 0 ||
		    strstr(out, "fwd=yes") == NULL) {
			fprintf(stderr, "FAIL: cixctl run c5 --ip-forward --route=, rc=%d out=%s\n", rc,
			        out);
			ok = 0;
		}
		if (run_cli(rm_argv, out, sizeof(out), &rc) != 0 || rc != 0) {
			fprintf(stderr, "FAIL: cixctl rm c5, rc=%d out=%s\n", rc, out);
			ok = 0;
		}
		wait_rm_settled("c5");
		if (run_cli(net_rm_argv, out, sizeof(out), &rc) != 0 || rc != 0) {
			fprintf(stderr, "FAIL: cixctl network rm clifwd, rc=%d out=%s\n", rc, out);
			ok = 0;
		}
	}

	/* 11. rolling-config set --jitter-window-seconds=N (ADR-0124) -- a
	 * real CLI-level round trip through the actual argv parser, not
	 * just the REST layer test_rolling_restart.c already covers; this
	 * caught a real off-by-one in the "--jitter-window-seconds="
	 * prefix length once (24 chars, not 25) that a REST-only test
	 * could never have seen. */
	{
		char *set0_argv[] = { "cixctl", PORT_ARG, "rolling-config", "set",
			               "--jitter-window-seconds=0", NULL };
		char *show_argv[] = { "cixctl", PORT_ARG, "rolling-config", "show", NULL };
		char *set_back_argv[] = { "cixctl", PORT_ARG, "rolling-config", "set",
			                   "--jitter-window-seconds=60", NULL };

		if (run_cli(set0_argv, out, sizeof(out), &rc) != 0 || rc != 0 ||
		    strstr(out, "jitter_window_seconds=0") == NULL) {
			fprintf(stderr, "FAIL: cixctl rolling-config set --jitter-window-seconds=0, rc=%d out=%s\n",
			        rc, out);
			ok = 0;
		}
		if (run_cli(show_argv, out, sizeof(out), &rc) != 0 || rc != 0 ||
		    strstr(out, "jitter_window_seconds=0") == NULL) {
			fprintf(stderr, "FAIL: cixctl rolling-config show after set 0, rc=%d out=%s\n",
			        rc, out);
			ok = 0;
		}
		if (run_cli(set_back_argv, out, sizeof(out), &rc) != 0 || rc != 0 ||
		    strstr(out, "jitter_window_seconds=60") == NULL) {
			fprintf(stderr, "FAIL: cixctl rolling-config set --jitter-window-seconds=60, rc=%d out=%s\n",
			        rc, out);
			ok = 0;
		}
	}

	/* ADR-0339 point 8 (#607). Everything above goes through cixctl,
	 * so this is the test's one client of its own. */
	{
		struct cix_client dc;

		cix_client_init(&dc, "127.0.0.1", TEST_PORT);
		if (test_assert_no_drift(&dc, NULL) != 0)
			ok = 0;
	}
	kill(daemon_pid, SIGTERM);
	waitpid(daemon_pid, NULL, 0);
	test_data_dir_cleanup(g_data_dir);

	printf(ok ? "CLI RESULT: PASS\n" : "CLI RESULT: FAIL\n");
	return ok ? 0 : 1;
}
