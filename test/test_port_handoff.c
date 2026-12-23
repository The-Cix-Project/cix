/*
 * #827: a container that comes back takes its address with it at once.
 *
 * On the site box a rolled container's old port outlived it by 137 s,
 * with its address and nothing listening, and part of its clients were
 * refused. The kernel keeps a network namespace for as long as a TCP
 * socket in it has unsent data, and cixd left the port to the kernel. Nor
 * did anything tell a neighbour that the address had a new MAC.
 *
 * Here a client connects and never reads, so the container dies with
 * unsent data, and a second container is the neighbour: its ARP table says
 * which MAC it would send to, and it sends nothing after meeting the first
 * once.
 */
#include "httpclient.h"
#include "json.h"
#include "test_image_fixture.h"
#include "test_drift.h"

#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

extern char **environ;

#define TEST_PORT 7733
#define PORT_ARG "--port=7733"
#define CHILD_PORT 17733
#define CHILD_IP "172.47.0.20"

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

static long now_ms(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return (long)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

/* How many container ports the host has. */
static int host_ports(void)
{
	DIR *d = opendir("/sys/class/net");
	struct dirent *de;
	int n = 0;

	while (d != NULL && (de = readdir(d)) != NULL)
		if (strncmp(de->d_name, "vh", 2) == 0)
			n++;
	if (d != NULL)
		closedir(d);
	return n;
}

/* The MAC the second container has for CHILD_IP, "" for none. It is the
 * neighbour here and not the host: a bridge takes a new MAC when its
 * ports change, and the host then forgets every address on it. */
static void arp_mac(pid_t in, char *out, size_t size)
{
	char path[64], line[256], ip[64], hw[16], flags[16], mac[32];
	FILE *f;

	out[0] = '\0';
	snprintf(path, sizeof(path), "/proc/%d/net/arp", (int)in);
	f = fopen(path, "r");
	while (f != NULL && fgets(line, sizeof(line), f) != NULL)
		if (sscanf(line, "%63s %15s %15s %31s", ip, hw, flags, mac) == 4 &&
		    strcmp(ip, CHILD_IP) == 0 && strcmp(flags, "0x0") != 0)
			snprintf(out, size, "%s", mac);
	if (f != NULL)
		fclose(f);
}

/* Connects and reads one byte within ms. The descriptor, or -1. */
static int talk(int ms)
{
	struct sockaddr_in a;
	struct pollfd p;
	int fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0), err = 0;
	socklen_t len = sizeof(err);
	char b;

	memset(&a, 0, sizeof(a));
	a.sin_family = AF_INET;
	a.sin_port = htons(CHILD_PORT);
	inet_pton(AF_INET, CHILD_IP, &a.sin_addr);
	if (connect(fd, (struct sockaddr *)&a, sizeof(a)) != 0 && errno != EINPROGRESS) {
		close(fd);
		return -1;
	}
	p.fd = fd;
	p.events = POLLOUT;
	if (poll(&p, 1, ms) == 1 && getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len) == 0 && err == 0) {
		p.events = POLLIN;
		if (poll(&p, 1, ms) == 1 && recv(fd, &b, 1, 0) == 1)
			return fd;
	}
	close(fd);
	return -1;
}

int main(void)
{
	static const char body[] =
	    "{\"name\":\"hand1\",\"image\":\"handoff\",\"restart\":\"always\","
	    "\"restart_delay_seconds\":1,\"networks\":[{\"name\":\"hand\",\"ip\":\"" CHILD_IP "\"}],"
	    "\"services\":[{\"name\":\"main\",\"on_exit\":\"fail-container\","
	    "\"cmd\":[\"/bin/handoff_child\",\"17733\"]}]}";
	static const char other[] =
	    "{\"name\":\"hand2\",\"image\":\"handoff\",\"networks\":[{\"name\":\"hand\",\"ip\":"
	    "\"172.47.0.21\"}],\"services\":[{\"name\":\"main\",\"on_exit\":\"fail-container\","
	    "\"cmd\":[\"/bin/handoff_child\",\"17733\",\"" CHILD_IP "\"]}]}";
	struct cix_client c;
	struct cix_response r;
	char image_dir[PATH_MAX], old_mac[32], mac[32];
	long pid, next = 0, t0, t1;
	int i, held, again;
	pid_t d, watcher;

	if (test_data_dir_create(g_data_dir, sizeof(g_data_dir)) != 0)
		return 1;
	snprintf(g_image_root, sizeof(g_image_root), "%s/rebuildable/images/handoff/v1/rootfs",
	         g_data_dir);
	snprintf(image_dir, sizeof(image_dir), "%s/rebuildable/images/handoff", g_data_dir);
	if (test_image_fixture_write_manifest(image_dir, "v1") != 0 ||
	    test_image_fixture_build(g_image_root, "build/handoff_child", "handoff_child") != 0) {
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
	CHECK(post(&c, "/v1/networks",
	           "{\"name\":\"hand\",\"subnet\":\"172.47.0.0\",\"prefix_len\":24,"
	           "\"address\":\"172.47.0.1\"}") == 201,
	      "a network the host has an address on");
	CHECK(post(&c, "/v1/containers", body) == 201, "a container on it");
	pid = container_pid(&c, "hand1");
	held = -1;
	for (i = 0; i < 50 && held < 0; i++) {
		held = talk(1000);
		if (held < 0)
			usleep(200000);
	}
	CHECK(held >= 0, "a client connects and reads one byte, then no more");
	CHECK(post(&c, "/v1/containers", other) == 201, "a second container, which meets the first");
	watcher = (pid_t)container_pid(&c, "hand2");
	old_mac[0] = '\0';
	for (i = 0; i < 50 && old_mac[0] == '\0'; i++) {
		usleep(100000);
		arp_mac(watcher, old_mac, sizeof(old_mac));
	}
	sleep(2); /* the first fills its client, the second has gone quiet */
	CHECK(old_mac[0] != '\0' && host_ports() == 2,
	      "the second container knows the first's MAC, and each has one port");

	CHECK(pid > 1 && kill((pid_t)pid, SIGKILL) == 0, "kill the first");
	t0 = now_ms();
	for (i = 0; i < 300 && (next <= 0 || next == pid); i++) {
		usleep(50000);
		next = container_pid(&c, "hand1");
	}
	t1 = now_ms();
	CHECK(next > 0 && next != pid, "it comes back");
	usleep(300000);
	i = host_ports();
	CHECK(i == 2, "its old port is gone when the new one is up");
	if (i != 2)
		fprintf(stderr, "      the host has %d container ports\n", i);
	for (i = 0; i < 30; i++) {
		arp_mac(watcher, mac, sizeof(mac));
		if (mac[0] != '\0' && strcmp(mac, old_mac) != 0)
			break;
		usleep(100000);
	}
	CHECK(mac[0] != '\0' && strcmp(mac, old_mac) != 0,
	      "a neighbour that sends nothing is told the address has moved");
	fprintf(stderr, "      back after %ld ms; %ld ms later the neighbour has %s, had %s\n", t1 - t0,
	        now_ms() - t1, mac, old_mac);
	again = talk(3000);
	CHECK(again >= 0, "a new client reaches it at the first attempt");
	if (again >= 0)
		close(again);
	if (held >= 0)
		close(held);

	destroy(&c, "hand1");
	destroy(&c, "hand2");
	for (i = 0; i < 100 && host_ports() != 0; i++)
		usleep(100000);
	CHECK(host_ports() == 0, "a deleted container leaves no port");
	CHECK(test_assert_no_drift(&c, NULL) == 0, "nothing this test changed went unannounced (ADR-0339)");
	memset(&r, 0, sizeof(r));
	cix_client_request(&c, "DELETE", "/v1/networks/hand", NULL, &r);
	cix_response_free(&r);
	CHECK(stop_daemon(d) == 0, "daemon shut down cleanly");
	test_data_dir_cleanup(g_data_dir);
	printf("test_port_handoff: %s\n", g_failures == 0 ? "PASS" : "FAIL");
	return g_failures == 0 ? 0 : 1;
}
