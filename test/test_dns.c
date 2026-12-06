/*
 * Phase 8 part 1 end-to-end test: proves DNS records
 * (POST/GET/DELETE /v1/dns/records) and DNS server bindings
 * (POST/GET/DELETE /v1/dns/servers) work over real HTTP -- a real
 * dnsmasq container actually answers DNS queries from records managed
 * through this API, verified with the host's own `dig` (real protocol
 * resolution, not a config-file check), including a live update via
 * the SIGHUP-reload mechanism, not just a one-time snapshot at
 * registration.
 */
#include "httpclient.h"
#include "json.h"
#include "test_image_fixture.h"
#include "test_cleanup.h"
#include "elfcheck.h"

#include <errno.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

#define TEST_PORT 7626
#define PORT_ARG "--port=7626"
/* A real, specific loopback alias (not 127.0.0.1) -- deliberately
 * NOT the daemon's own default bind address, since
 * reconcile_instance_dns_record() (ADR-0053) treats "127.0.0.1" as
 * "no address to publish" and skips entirely; this test needs a real
 * address to actually exercise it. 127.0.0.0/8 is entirely loopback on
 * Linux, so this needs no extra host-side setup. */
#define TEST_BIND "127.0.0.2"
#define BIND_ARG "--bind=127.0.0.2"
#define TEST_NETWORK_NAME "dnstestnet"
#define TEST_NETWORK_SUBNET "172.35.0.0"

static char g_data_dir[PATH_MAX];
static char g_dnsmasq_image_root[PATH_MAX];

/*
 * Where dnsmasq is, and which libraries go with it.
 *
 * This used to be a hardcoded twenty-entry list -- the dependency
 * closure of DEBIAN's dnsmasq, as the old comment here said outright
 * ("a real, unmodified Debian package binary"). Cix builds its own
 * dnsmasq now, and it needs exactly two things: libc.so.6 and the
 * loader. So the list was not merely stale, it named libraries this
 * platform has never had -- and the test failed on a Cix host trying to
 * stage a libdbus that nothing here links against. It also told the
 * operator to run `apt-get install dnsmasq`, which is advice from
 * another operating system.
 *
 * A list of libraries maintained beside a binary is the same
 * hand-maintained pair that drifts everywhere else in this project. The
 * binary states its own answer in .dynamic, so elfcheck_needed_libs()
 * reads it and this stages what it finds (#224).
 */
static const char *const DNSMASQ_CANDIDATE_PATHS[] = {
	"/usr/sbin/dnsmasq",
	"/usr/bin/dnsmasq",
	"/sbin/dnsmasq",
};
#define DNSMASQ_CANDIDATE_COUNT \
	(sizeof(DNSMASQ_CANDIDATE_PATHS) / sizeof(DNSMASQ_CANDIDATE_PATHS[0]))

/* Where a soname might live. The loader itself and libc are already
 * staged by test_image_fixture_build(), so a miss on those is not a
 * failure. */
static const char *const LIB_SEARCH_DIRS[] = {
	"/lib/x86_64-linux-gnu",
	"/usr/lib/x86_64-linux-gnu",
	"/lib",
	"/usr/lib",
	"/lib64",
};
#define LIB_SEARCH_DIR_COUNT (sizeof(LIB_SEARCH_DIRS) / sizeof(LIB_SEARCH_DIRS[0]))

static const char *find_dnsmasq(void)
{
	size_t i;

	for (i = 0; i < DNSMASQ_CANDIDATE_COUNT; i++) {
		if (access(DNSMASQ_CANDIDATE_PATHS[i], X_OK) == 0)
			return DNSMASQ_CANDIDATE_PATHS[i];
	}
	return NULL;
}

/* Stages every library the binary declares that is actually present.
 * Returns 0 on success, -1 if a declared library exists somewhere and
 * could not be staged -- a soname that is nowhere on the system is left
 * to the loader to complain about, since the fixture cannot invent it. */
static int stage_declared_libs(const char *image_root, const char *binary)
{
	char needed[32][ELFCHECK_SONAME_MAX];
	int n, i;
	size_t d;

	n = elfcheck_needed_libs(binary, needed, 32);
	if (n < 0) {
		fprintf(stderr, "FAIL: could not read %s's own library list\n", binary);
		return -1;
	}
	for (i = 0; i < n; i++) {
		char path[PATH_MAX];
		int staged = 0;

		for (d = 0; d < LIB_SEARCH_DIR_COUNT; d++) {
			snprintf(path, sizeof(path), "%s/%s", LIB_SEARCH_DIRS[d], needed[i]);
			if (access(path, R_OK) != 0)
				continue;
			if (test_image_fixture_add_lib(image_root, path) != 0) {
				fprintf(stderr, "FAIL: could not stage %s\n", path);
				return -1;
			}
			staged = 1;
			break;
		}
		if (!staged)
			printf("  note: %s declares %s, which is not on this system "
			       "(already staged, or genuinely absent)\n",
			       binary, needed[i]);
	}
	return 0;
}

/*
 * dnsmasq opens /dev/urandom at startup to seed its RNG (and typically
 * expects /dev/null too) -- device nodes, not regular files, so they
 * must be created with mknod() at the real major:minor the kernel
 * driver expects. This project's containers don't mount a devtmpfs
 * (no such feature exists yet), but a plain character-special file
 * still works: device access isn't gated by the mount namespace, only
 * by the node's major:minor and (absent here) any device cgroup
 * restriction, which this project's cgroup setup never applies.
 */
static int ensure_dev_node(const char *image_root, const char *rel_path, dev_t dev)
{
	char path[512];
	char dir[512];
	char *slash;

	if (snprintf(path, sizeof(path), "%s%s", image_root, rel_path) >= (int)sizeof(path))
		return -1;
	snprintf(dir, sizeof(dir), "%s", path);
	slash = strrchr(dir, '/');
	if (slash != NULL) {
		*slash = '\0';
		mkdir(dir, 0755);
	}

	if (mknod(path, S_IFCHR | 0666, dev) != 0 && errno != EEXIST) {
		perror(path);
		return -1;
	}
	return 0;
}

/*
 * dnsmasq's -u/-g resolve the given name via NSS (getpwnam/getgrnam)
 * even when it's already running as that user -- so "-u root -g
 * root" still needs a minimal /etc/passwd + /etc/group with a root
 * entry, which this image otherwise has no reason to carry.
 */
static int write_minimal_passwd_group(const char *image_root)
{
	char path[512];
	FILE *f;

	if (snprintf(path, sizeof(path), "%s/etc", image_root) >= (int)sizeof(path))
		return -1;
	mkdir(path, 0755);

	snprintf(path, sizeof(path), "%s/etc/passwd", image_root);
	f = fopen(path, "w");
	if (f == NULL) {
		perror(path);
		return -1;
	}
	fprintf(f, "root:x:0:0:root:/root:/bin/sh\n");
	fclose(f);

	snprintf(path, sizeof(path), "%s/etc/group", image_root);
	f = fopen(path, "w");
	if (f == NULL) {
		perror(path);
		return -1;
	}
	fprintf(f, "root:x:0:\n");
	fclose(f);

	return 0;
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

static const char *json_str_field(const struct json_value *obj, const char *key)
{
	return json_as_string(json_object_get(obj, key));
}

static int str_eq(const char *a, const char *b)
{
	return a != NULL && b != NULL && strcmp(a, b) == 0;
}

/* Finds {"name": network_name, "ip": ...} inside a Container response's
 * "networks" array -- same helper as test_daemon_net.c. */
static const char *network_ip_in_response(const struct json_value *container,
                                           const char *network_name)
{
	const struct json_value *networks = json_object_get(container, "networks");
	size_t i;

	if (networks == NULL || networks->type != JSON_ARRAY)
		return NULL;
	for (i = 0; i < networks->u.array.count; i++) {
		const struct json_value *item = networks->u.array.items[i];

		if (str_eq(json_str_field(item, "name"), network_name))
			return json_str_field(item, "ip");
	}
	return NULL;
}

/*
 * Runs `dig @server_ip qname +short` and captures its stdout. Real
 * protocol-level DNS resolution, not a check of dnsmasq's config or
 * hosts file -- the actual payoff of this whole test. dig's own
 * +time/+tries handle the "container just execve'd, dnsmasq hasn't
 * reached listen() yet" startup race, the same category of async-wait
 * every other connectivity check in this project already retries for.
 */
static int run_dig(const char *server_ip, const char *qname, char *out, size_t out_size)
{
	int pipefd[2];
	pid_t pid;
	ssize_t n;
	size_t total = 0;
	int status;
	char at_server[80];

	snprintf(at_server, sizeof(at_server), "@%s", server_ip);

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
		char *argv[] = { "dig",   at_server, (char *)qname, "+short",
			          "+time=2", "+tries=5", NULL };

		close(pipefd[0]);
		dup2(pipefd[1], STDOUT_FILENO);
		dup2(pipefd[1], STDERR_FILENO);
		close(pipefd[1]);
		execve("/usr/bin/dig", argv, environ);
		perror("execve dig");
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
	close(pipefd[0]);

	waitpid(pid, &status, 0);
	return 0;
}

int main(void)
{
	const char *dnsmasq_bin;
	pid_t daemon_pid;
	char *dargv[5];
	char data_dir_arg[PATH_MAX + 11];
	struct cix_client client;
	int ok = 1;
	struct cix_response r;
	char server_ip[64] = { 0 };
	char dig_out[256];

	if (test_data_dir_create(g_data_dir, sizeof(g_data_dir)) != 0)
		return 1;
	snprintf(g_dnsmasq_image_root, sizeof(g_dnsmasq_image_root), "%s/rebuildable/images/dnstest/v1/rootfs",
	         g_data_dir);
	{
		char image_dir[PATH_MAX];

		snprintf(image_dir, sizeof(image_dir), "%s/rebuildable/images/dnstest", g_data_dir);
		if (test_image_fixture_write_manifest(image_dir, "v1") != 0) {
			test_data_dir_cleanup(g_data_dir);
			return 1;
		}
	}

	dnsmasq_bin = find_dnsmasq();
	if (dnsmasq_bin == NULL) {
		fprintf(stderr, "FAIL: no dnsmasq binary found -- install the dnsmasq package\n");
		test_data_dir_cleanup(g_data_dir);
		return 1;
	}
	if (test_image_fixture_build(g_dnsmasq_image_root, dnsmasq_bin, "dnsmasq") != 0) {
		fprintf(stderr, "FAIL: could not stage %s\n", dnsmasq_bin);
		test_data_dir_cleanup(g_data_dir);
		return 1;
	}
	if (stage_declared_libs(g_dnsmasq_image_root, dnsmasq_bin) != 0) {
		test_data_dir_cleanup(g_data_dir);
		return 1;
	}
	if (ensure_dev_node(g_dnsmasq_image_root, "/dev/urandom", makedev(1, 9)) != 0 ||
	    ensure_dev_node(g_dnsmasq_image_root, "/dev/null", makedev(1, 3)) != 0) {
		fprintf(stderr, "FAIL: could not create /dev nodes in dnsmasq image\n");
		test_data_dir_cleanup(g_data_dir);
		return 1;
	}
	if (write_minimal_passwd_group(g_dnsmasq_image_root) != 0) {
		fprintf(stderr, "FAIL: could not write /etc/passwd,group in dnsmasq image\n");
		test_data_dir_cleanup(g_data_dir);
		return 1;
	}

	snprintf(data_dir_arg, sizeof(data_dir_arg), "--data-dir=%s", g_data_dir);
	dargv[0] = "build/cixd";
	dargv[1] = PORT_ARG;
	dargv[2] = data_dir_arg;
	dargv[3] = BIND_ARG;
	dargv[4] = NULL;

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

	cix_client_init(&client, TEST_BIND, TEST_PORT);
	if (wait_for_daemon(&client, 50) != 0) {
		fprintf(stderr, "FAIL: daemon never accepted connections\n");
		kill(daemon_pid, SIGKILL);
		waitpid(daemon_pid, NULL, 0);
		test_data_dir_cleanup(g_data_dir);
		return 1;
	}

	/*
	 * 0. ADR-0053: reconcile_instance_dns_record() runs once at daemon
	 * startup -- with a real, specific --bind= address (TEST_BIND, not
	 * the default 127.0.0.1 this function deliberately skips), a
	 * record for the default FQDN ("cix.internal" -- default
	 * instance_name/domain_suffix, no site config touched yet) must
	 * already exist without any PUT ever happening.
	 */
	memset(&r, 0, sizeof(r));
	if (cix_client_request(&client, "GET", "/v1/dns/records/cix.internal", NULL, &r) != 0 ||
	    r.status != 200 || !str_eq(json_str_field(r.json, "ip"), TEST_BIND)) {
		fprintf(stderr,
		        "FAIL: instance DNS record for default FQDN missing at startup, status=%d\n",
		        r.status);
		ok = 0;
	}
	cix_response_free(&r);

	/* A live rename must delete the old record and create the new one
	 * -- not leave both, not leave neither. */
	memset(&r, 0, sizeof(r));
	if (cix_client_request(&client, "PUT", "/v1/system/site",
	                       "{\"instance_name\":\"dnstesthost2\",\"site_name\":\"\","
	                       "\"domain_suffix\":\"internal\"}",
	                       &r) != 0 ||
	    r.status != 200) {
		fprintf(stderr, "FAIL: PUT site config (instance rename), status=%d\n", r.status);
		ok = 0;
	}
	cix_response_free(&r);

	memset(&r, 0, sizeof(r));
	if (cix_client_request(&client, "GET", "/v1/dns/records/dnstesthost2.internal", NULL, &r) !=
	        0 ||
	    r.status != 200 || !str_eq(json_str_field(r.json, "ip"), TEST_BIND)) {
		fprintf(stderr, "FAIL: instance DNS record did not follow rename, status=%d\n", r.status);
		ok = 0;
	}
	cix_response_free(&r);

	memset(&r, 0, sizeof(r));
	if (cix_client_request(&client, "GET", "/v1/dns/records/cix.internal", NULL, &r) != 0 ||
	    r.status != 404) {
		fprintf(stderr, "FAIL: old instance DNS record still present after rename, status=%d\n",
		        r.status);
		ok = 0;
	}
	cix_response_free(&r);

	cix_client_request(&client, "DELETE", "/v1/dns/records/dnstesthost2.internal", NULL, &r);
	cix_response_free(&r);

	/* 1. records CRUD + hostname/ip validation */
	memset(&r, 0, sizeof(r));
	if (cix_client_request(&client, "POST", "/v1/dns/records",
	                       "{\"name\":\"svc.test\",\"ip\":\"10.9.9.9\"}", &r) != 0 ||
	    r.status != 201) {
		fprintf(stderr, "FAIL: POST svc.test, status=%d\n", r.status);
		ok = 0;
	}
	cix_response_free(&r);

	memset(&r, 0, sizeof(r));
	if (cix_client_request(&client, "GET", "/v1/dns/records/svc.test", NULL, &r) != 0 ||
	    r.status != 200 || !str_eq(json_str_field(r.json, "ip"), "10.9.9.9")) {
		fprintf(stderr, "FAIL: GET svc.test, status=%d\n", r.status);
		ok = 0;
	}
	cix_response_free(&r);

	memset(&r, 0, sizeof(r));
	if (cix_client_request(&client, "POST", "/v1/dns/records",
	                       "{\"name\":\"svc.test\",\"ip\":\"10.9.9.9\"}", &r) != 0 ||
	    r.status != 409) {
		fprintf(stderr, "FAIL: duplicate record expected 409, got %d\n", r.status);
		ok = 0;
	}
	cix_response_free(&r);

	memset(&r, 0, sizeof(r));
	if (cix_client_request(&client, "POST", "/v1/dns/records",
	                       "{\"name\":\"bad..name\",\"ip\":\"10.9.9.9\"}", &r) != 0 ||
	    r.status != 400) {
		fprintf(stderr, "FAIL: invalid hostname expected 400, got %d\n", r.status);
		ok = 0;
	}
	cix_response_free(&r);

	memset(&r, 0, sizeof(r));
	if (cix_client_request(&client, "POST", "/v1/dns/records",
	                       "{\"name\":\"bad.test\",\"ip\":\"not-an-ip\"}", &r) != 0 ||
	    r.status != 400) {
		fprintf(stderr, "FAIL: invalid ip expected 400, got %d\n", r.status);
		ok = 0;
	}
	cix_response_free(&r);

	/*
	 * 1a (task #749): PUT edits an existing record's ip in place --
	 * name stays authoritative from the URL path, not re-qualified. A
	 * dedicated scratch record ("editme.test"), not svc.test -- a
	 * later real dnsmasq/dig check (step 7-ish below) still expects
	 * svc.test's own original 10.9.9.9, and this step shouldn't couple
	 * to that.
	 */
	memset(&r, 0, sizeof(r));
	if (cix_client_request(&client, "POST", "/v1/dns/records",
	                       "{\"name\":\"editme.test\",\"ip\":\"10.9.9.50\"}", &r) != 0 ||
	    r.status != 201) {
		fprintf(stderr, "FAIL: POST editme.test, status=%d\n", r.status);
		ok = 0;
	}
	cix_response_free(&r);

	memset(&r, 0, sizeof(r));
	if (cix_client_request(&client, "PUT", "/v1/dns/records/editme.test", "{\"ip\":\"10.9.9.77\"}",
	                       &r) != 0 ||
	    r.status != 200 || !str_eq(json_str_field(r.json, "ip"), "10.9.9.77") ||
	    !str_eq(json_str_field(r.json, "name"), "editme.test")) {
		fprintf(stderr, "FAIL: PUT editme.test update, status=%d\n", r.status);
		ok = 0;
	}
	cix_response_free(&r);

	memset(&r, 0, sizeof(r));
	if (cix_client_request(&client, "GET", "/v1/dns/records/editme.test", NULL, &r) != 0 ||
	    r.status != 200 || !str_eq(json_str_field(r.json, "ip"), "10.9.9.77")) {
		fprintf(stderr, "FAIL: GET editme.test after update, status=%d\n", r.status);
		ok = 0;
	}
	cix_response_free(&r);

	memset(&r, 0, sizeof(r));
	if (cix_client_request(&client, "PUT", "/v1/dns/records/editme.test", "{\"ip\":\"not-an-ip\"}",
	                       &r) != 0 ||
	    r.status != 400) {
		fprintf(stderr, "FAIL: PUT editme.test with invalid ip expected 400, got %d\n", r.status);
		ok = 0;
	}
	cix_response_free(&r);

	memset(&r, 0, sizeof(r));
	if (cix_client_request(&client, "PUT", "/v1/dns/records/no-such-record.test",
	                       "{\"ip\":\"10.9.9.1\"}", &r) != 0 ||
	    r.status != 404) {
		fprintf(stderr, "FAIL: PUT nonexistent record expected 404, got %d\n", r.status);
		ok = 0;
	}
	cix_response_free(&r);

	cix_client_request(&client, "DELETE", "/v1/dns/records/editme.test", NULL, &r);
	cix_response_free(&r);

	/*
	 * 1b (ADR-0052): server-side default name qualification -- a bare
	 * label (no dot) gets this site's suffix appended; a name that
	 * already has a dot (like "svc.test" above) is left exactly as
	 * typed, confirmed by that same earlier assertion never expecting
	 * anything but "svc.test" back.
	 */
	memset(&r, 0, sizeof(r));
	if (cix_client_request(&client, "PUT", "/v1/system/site",
	                       "{\"instance_name\":\"dnstesthost\",\"site_name\":\"lab9\","
	                       "\"domain_suffix\":\"qualify.test\"}",
	                       &r) != 0 ||
	    r.status != 200) {
		fprintf(stderr, "FAIL: PUT site config for qualification test, status=%d\n", r.status);
		ok = 0;
	}
	cix_response_free(&r);

	memset(&r, 0, sizeof(r));
	if (cix_client_request(&client, "POST", "/v1/dns/records",
	                       "{\"name\":\"bareweb\",\"ip\":\"10.9.9.30\"}", &r) != 0 ||
	    r.status != 201 ||
	    !str_eq(json_str_field(r.json, "name"), "bareweb.lab9.qualify.test")) {
		fprintf(stderr, "FAIL: bare name not qualified, got name=%s status=%d\n",
		        json_str_field(r.json, "name") ? json_str_field(r.json, "name") : "(null)",
		        r.status);
		ok = 0;
	}
	cix_response_free(&r);

	memset(&r, 0, sizeof(r));
	if (cix_client_request(&client, "POST", "/v1/dns/records",
	                       "{\"name\":\"explicit.other\",\"ip\":\"10.9.9.31\"}", &r) != 0 ||
	    r.status != 201 || !str_eq(json_str_field(r.json, "name"), "explicit.other")) {
		fprintf(stderr, "FAIL: dotted name was qualified when it shouldn't be, got name=%s\n",
		        json_str_field(r.json, "name") ? json_str_field(r.json, "name") : "(null)");
		ok = 0;
	}
	cix_response_free(&r);

	/*
	 * task #760: GET/PUT/DELETE-by-name used to require the caller
	 * already know the full site-qualified FQDN ("bareweb.lab9.
	 * qualify.test") even though POST /v1/dns/records happily accepts
	 * (and auto-qualifies) the bare label -- dns_record_find()'s own
	 * exact strcmp() against the record's stored, already-qualified
	 * name meant a GET/PUT/DELETE using the same bare "bareweb" the
	 * caller just created it with 404'd. Found live during the task
	 * #760 sweep against 192.168.15.95. Fixed by applying the same
	 * siteconfig_qualify() the create path already used to the read
	 * side too -- these three calls, using the bare name throughout,
	 * are the real regression coverage for that fix.
	 */
	memset(&r, 0, sizeof(r));
	if (cix_client_request(&client, "GET", "/v1/dns/records/bareweb", NULL, &r) != 0 ||
	    r.status != 200 ||
	    !str_eq(json_str_field(r.json, "name"), "bareweb.lab9.qualify.test")) {
		fprintf(stderr, "FAIL: GET by bare name didn't find the qualified record, status=%d\n",
		        r.status);
		ok = 0;
	}
	cix_response_free(&r);

	memset(&r, 0, sizeof(r));
	if (cix_client_request(&client, "PUT", "/v1/dns/records/bareweb", "{\"ip\":\"10.9.9.99\"}",
	                       &r) != 0 ||
	    r.status != 200) {
		fprintf(stderr, "FAIL: PUT by bare name didn't find the qualified record, status=%d\n",
		        r.status);
		ok = 0;
	}
	cix_response_free(&r);

	memset(&r, 0, sizeof(r));
	if (cix_client_request(&client, "DELETE", "/v1/dns/records/bareweb", NULL, &r) != 0 ||
	    r.status != 204) {
		fprintf(stderr, "FAIL: DELETE by bare name didn't find the qualified record, status=%d\n",
		        r.status);
		ok = 0;
	}
	cix_response_free(&r);

	cix_client_request(&client, "DELETE", "/v1/dns/records/explicit.other", NULL, &r);
	cix_response_free(&r);

	/* Restore site_name to "" (no site tier) -- every bare name the
	 * rest of this test creates below expects to be stored literally,
	 * exactly like before ADR-0052 existed. */
	memset(&r, 0, sizeof(r));
	cix_client_request(&client, "PUT", "/v1/system/site",
	                   "{\"instance_name\":\"dnstesthost\",\"site_name\":\"\","
	                   "\"domain_suffix\":\"internal\"}",
	                   &r);
	cix_response_free(&r);

	/* 2. create the network the dnsmasq container lives on. Explicit
	 * --address= (ADR-0037, renamed by ADR-0067): this test's own
	 * verification methodology runs `dig` from the HOST straight at a
	 * container's IP, which needs the host to have a real route into
	 * this subnet at all -- on the new address-less default, the
	 * bridge carries no host-owned address, so the host has no such
	 * route (correct, intended behavior for the new default, not a
	 * bug: this project's own routing model no longer assumes the
	 * host is ever a participant on a network unless explicitly asked
	 * to be, ADR-0037). */
	memset(&r, 0, sizeof(r));
	if (cix_client_request(&client, "POST", "/v1/networks",
	                       "{\"name\":\"" TEST_NETWORK_NAME "\",\"subnet\":\"" TEST_NETWORK_SUBNET
	                       "\",\"prefix_len\":24,\"address\":\"172.35.0.1\"}",
	                       &r) != 0 ||
	    r.status != 201) {
		fprintf(stderr, "FAIL: POST /v1/networks, status=%d\n", r.status);
		ok = 0;
	}
	cix_response_free(&r);

	/* 2b. dns_register requires networks -- 400 without it (Phase 8 part 2) */
	memset(&r, 0, sizeof(r));
	if (cix_client_request(&client, "POST", "/v1/containers",
	                       "{\"name\":\"badreg\",\"image\":\"dnstest\",\"services\":[{\"name\":\"main\",\"on_exit\":\"fail-container\",\"cmd\":[\"/bin/dnsmasq\"]}],"
	                       "\"dns_register\":true}",
	                       &r) != 0 ||
	    r.status != 400) {
		fprintf(stderr, "FAIL: dns_register without networks expected 400, got %d\n", r.status);
		ok = 0;
	}
	cix_response_free(&r);

	/* 3. create the real dnsmasq container */
	memset(&r, 0, sizeof(r));
	if (cix_client_request(&client, "POST", "/v1/containers",
	                       "{\"name\":\"dnsserver\",\"image\":\"dnstest\","
	                       "\"services\":[{\"name\":\"main\",\"on_exit\":\"fail-container\",\"cmd\":[\"/bin/dnsmasq\",\"-k\",\"-u\",\"root\",\"-g\",\"root\","
	                       "\"-p\",\"53\",\"-H\",\"/etc/dnsmasq-hosts\",\"-R\",\"-h\","
	                       "\"-x\",\"/etc/dnsmasq.pid\"]}],"
	                       "\"memory_max\":67108864,\"pids_max\":32,"
	                       "\"networks\":[\"" TEST_NETWORK_NAME "\"]}",
	                       &r) != 0 ||
	    r.status != 201) {
		fprintf(stderr, "FAIL: POST dnsserver, status=%d\n", r.status);
		ok = 0;
	} else {
		const char *ip = network_ip_in_response(r.json, TEST_NETWORK_NAME);

		if (ip == NULL) {
			fprintf(stderr, "FAIL: dnsserver has no ip\n");
			ok = 0;
		} else {
			snprintf(server_ip, sizeof(server_ip), "%s", ip);
		}
	}
	cix_response_free(&r);

	/* 4. register it as a DNS server; 404/400/409 validation first */
	memset(&r, 0, sizeof(r));
	if (cix_client_request(&client, "POST", "/v1/dns/servers",
	                       "{\"container\":\"no-such-container\",\"hosts_path\":\"/etc/x\"}",
	                       &r) != 0 ||
	    r.status != 404) {
		fprintf(stderr, "FAIL: register nonexistent container expected 404, got %d\n", r.status);
		ok = 0;
	}
	cix_response_free(&r);

	memset(&r, 0, sizeof(r));
	if (cix_client_request(&client, "POST", "/v1/dns/servers",
	                       "{\"container\":\"dnsserver\",\"hosts_path\":\"etc/x\"}", &r) != 0 ||
	    r.status != 400) {
		fprintf(stderr, "FAIL: non-absolute hosts_path expected 400, got %d\n", r.status);
		ok = 0;
	}
	cix_response_free(&r);

	memset(&r, 0, sizeof(r));
	/*
	 * Issue #134: forwarders are set BEFORE this registration on
	 * purpose. A server being registered has to receive the current
	 * list at that moment -- not merely on the next PUT -- because the
	 * value is already stored and already reported by GET, so an
	 * operator has every reason to believe it is in effect. This
	 * regressed exactly that way on a real host: GET reported both
	 * forwarders correctly while the container's own servers-file was
	 * empty, leaving DNS authoritative-only with nothing saying so.
	 */
	memset(&r, 0, sizeof(r));
	if (cix_client_request(&client, "PUT", "/v1/dns/forwarders",
	                       "{\"forwarders\":[\"10.7.7.7\",\"10.7.7.8\"]}", &r) != 0 ||
	    r.status != 200) {
		fprintf(stderr, "FAIL: PUT forwarders before registration, status=%d\n", r.status);
		ok = 0;
	}
	cix_response_free(&r);

	if (cix_client_request(&client, "POST", "/v1/dns/servers",
	                       "{\"container\":\"dnsserver\",\"hosts_path\":\"/etc/dnsmasq-hosts\"}",
	                       &r) != 0 ||
	    r.status != 201) {
		fprintf(stderr, "FAIL: register dnsserver, status=%d\n", r.status);
		ok = 0;
	}
	cix_response_free(&r);

	/* The registration above must have written the forwarder list into
	 * the container itself, not just stored it daemon-side. */
	memset(&r, 0, sizeof(r));
	if (cix_client_request(&client, "GET",
	                       "/v1/containers/dnsserver/files?path=/etc/dnsmasq-servers", NULL,
	                       &r) != 0 ||
	    r.status != 200) {
		fprintf(stderr, "FAIL: read dnsmasq-servers from container, status=%d\n", r.status);
		ok = 0;
	} else if (r.body == NULL || strstr(r.body, "10.7.7.7") == NULL ||
	           strstr(r.body, "10.7.7.8") == NULL) {
		fprintf(stderr,
		        "FAIL: registration did not sync forwarders into the container; "
		        "servers-file is: %s\n",
		        r.body != NULL ? r.body : "(null)");
		ok = 0;
	} else if (strncmp(r.body, "server=/localhost/\n", 19) != 0) {
		/* RFC 6761: the localhost zone is answered locally and never
		 * forwarded -- an upstream that does not answer it left a
		 * container with no /etc/hosts unable to reach itself. */
		fprintf(stderr, "FAIL: servers-file does not start with server=/localhost/: %s\n",
		        r.body);
		ok = 0;
	}
	cix_response_free(&r);

	/* And the answer itself, in the hosts file the server reads. */
	memset(&r, 0, sizeof(r));
	if (cix_client_request(&client, "GET",
	                       "/v1/containers/dnsserver/files?path=/etc/dnsmasq-hosts", NULL,
	                       &r) != 0 ||
	    r.status != 200) {
		fprintf(stderr, "FAIL: read dnsmasq-hosts from container, status=%d\n", r.status);
		ok = 0;
	} else if (r.body == NULL || strstr(r.body, "127.0.0.1 localhost\n") == NULL ||
	           strstr(r.body, "::1 localhost\n") == NULL) {
		fprintf(stderr, "FAIL: hosts file does not answer localhost: %s\n",
		        r.body != NULL ? r.body : "(null)");
		ok = 0;
	}
	cix_response_free(&r);

	/* #760: one record per address answers its PTR, and the hosts file
	 * lists it first for that address, since dnsmasq answers a PTR with
	 * the first name it read. A second PTR is 409 and writes nothing. */
	{
		const char *old_at, *new_at;

		memset(&r, 0, sizeof(r));
		if (cix_client_request(&client, "POST", "/v1/dns/records",
		                       "{\"name\":\"ptrold.test\",\"ip\":\"10.8.8.8\"}", &r) != 0 ||
		    r.status != 201) {
			fprintf(stderr, "FAIL: #760 POST ptrold.test, status=%d\n", r.status);
			ok = 0;
		}
		cix_response_free(&r);
		memset(&r, 0, sizeof(r));
		if (cix_client_request(&client, "POST", "/v1/dns/records",
		                       "{\"name\":\"ptrnew.test\",\"ip\":\"10.8.8.8\",\"ptr\":true}", &r) != 0 ||
		    r.status != 201 || r.body == NULL || strstr(r.body, "\"ptr\":true") == NULL) {
			fprintf(stderr, "FAIL: #760 POST ptrnew.test with ptr, status=%d %s\n", r.status,
			        r.body != NULL ? r.body : "");
			ok = 0;
		}
		cix_response_free(&r);
		memset(&r, 0, sizeof(r));
		if (cix_client_request(&client, "POST", "/v1/dns/records",
		                       "{\"name\":\"ptrdup.test\",\"ip\":\"10.8.8.8\",\"ptr\":true}", &r) != 0 ||
		    r.status != 409) {
			fprintf(stderr, "FAIL: #760 a second PTR for one address expected 409, got %d\n",
			        r.status);
			ok = 0;
		}
		cix_response_free(&r);
		memset(&r, 0, sizeof(r));
		if (cix_client_request(&client, "GET", "/v1/dns/records/ptrdup.test", NULL, &r) != 0 ||
		    r.status != 404) {
			fprintf(stderr, "FAIL: #760 the refused PTR record was created anyway (%d)\n", r.status);
			ok = 0;
		}
		cix_response_free(&r);
		memset(&r, 0, sizeof(r));
		if (cix_client_request(&client, "PUT", "/v1/dns/records/ptrold.test",
		                       "{\"ip\":\"10.8.8.8\",\"ptr\":true}", &r) != 0 ||
		    r.status != 409) {
			fprintf(stderr, "FAIL: #760 marking a second PTR by update expected 409, got %d\n",
			        r.status);
			ok = 0;
		}
		cix_response_free(&r);
		memset(&r, 0, sizeof(r));
		if (cix_client_request(&client, "GET",
		                       "/v1/containers/dnsserver/files?path=/etc/dnsmasq-hosts", NULL,
		                       &r) != 0 ||
		    r.status != 200 || r.body == NULL) {
			fprintf(stderr, "FAIL: #760 read dnsmasq-hosts, status=%d\n", r.status);
			ok = 0;
		} else {
			old_at = strstr(r.body, "10.8.8.8 ptrold.test\n");
			new_at = strstr(r.body, "10.8.8.8 ptrnew.test\n");
			if (old_at == NULL || new_at == NULL || new_at > old_at) {
				fprintf(stderr,
				        "FAIL: #760 the PTR record ptrnew.test must come before ptrold.test: %s\n",
				        r.body);
				ok = 0;
			}
		}
		cix_response_free(&r);
		memset(&r, 0, sizeof(r));
		cix_client_request(&client, "DELETE", "/v1/dns/records/ptrold.test", NULL, &r);
		cix_response_free(&r);
		memset(&r, 0, sizeof(r));
		cix_client_request(&client, "DELETE", "/v1/dns/records/ptrnew.test", NULL, &r);
		cix_response_free(&r);
	}

	/* Round-trip through the endpoint, and the validation rules. */
	memset(&r, 0, sizeof(r));
	if (cix_client_request(&client, "GET", "/v1/dns/forwarders", NULL, &r) != 0 ||
	    r.status != 200 || r.body == NULL || strstr(r.body, "10.7.7.7") == NULL) {
		fprintf(stderr, "FAIL: GET forwarders round-trip, status=%d body=%s\n", r.status,
		        r.body != NULL ? r.body : "(null)");
		ok = 0;
	}
	cix_response_free(&r);

	memset(&r, 0, sizeof(r));
	if (cix_client_request(&client, "PUT", "/v1/dns/forwarders",
	                       "{\"forwarders\":[\"not-an-ip\"]}", &r) != 0 ||
	    r.status != 400) {
		fprintf(stderr, "FAIL: non-IPv4 forwarder expected 400, got %d\n", r.status);
		ok = 0;
	}
	cix_response_free(&r);

	memset(&r, 0, sizeof(r));
	if (cix_client_request(&client, "PUT", "/v1/dns/forwarders", "{\"forwarders\":\"1.1.1.1\"}",
	                       &r) != 0 ||
	    r.status != 400) {
		fprintf(stderr, "FAIL: non-array forwarders expected 400, got %d\n", r.status);
		ok = 0;
	}
	cix_response_free(&r);

	/* An empty list is legal and means authoritative-only -- it must
	 * clear, not be rejected as "no forwarders given". */
	memset(&r, 0, sizeof(r));
	if (cix_client_request(&client, "PUT", "/v1/dns/forwarders", "{\"forwarders\":[]}", &r) != 0 ||
	    r.status != 200) {
		fprintf(stderr, "FAIL: empty forwarder list expected 200, got %d\n", r.status);
		ok = 0;
	}
	cix_response_free(&r);

	memset(&r, 0, sizeof(r));
	if (cix_client_request(&client, "PUT", "/v1/dns/forwarders",
	                       "{\"forwarders\":[\"10.7.7.7\",\"10.7.7.8\"]}", &r) != 0 ||
	    r.status != 200) {
		fprintf(stderr, "FAIL: restore forwarders, status=%d\n", r.status);
		ok = 0;
	}
	cix_response_free(&r);

	memset(&r, 0, sizeof(r));
	if (cix_client_request(&client, "POST", "/v1/dns/servers",
	                       "{\"container\":\"dnsserver\",\"hosts_path\":\"/etc/dnsmasq-hosts\"}",
	                       &r) != 0 ||
	    r.status != 409) {
		fprintf(stderr, "FAIL: duplicate registration expected 409, got %d\n", r.status);
		ok = 0;
	}
	cix_response_free(&r);

	/* 5. the actual payoff: real DNS resolution via the host's own dig */
	if (server_ip[0] != '\0') {
		if (run_dig(server_ip, "svc.test", dig_out, sizeof(dig_out)) != 0 ||
		    strstr(dig_out, "10.9.9.9") == NULL) {
			fprintf(stderr, "FAIL: dig svc.test @%s did not resolve to 10.9.9.9, got: %s\n",
			        server_ip, dig_out);
			ok = 0;
		}

		/* 6. live update: a new record while dnsmasq keeps running,
		 * proving the SIGHUP-reload path, not just the initial
		 * bake-in at registration time */
		memset(&r, 0, sizeof(r));
		if (cix_client_request(&client, "POST", "/v1/dns/records",
		                       "{\"name\":\"svc2.test\",\"ip\":\"10.9.9.10\"}", &r) != 0 ||
		    r.status != 201) {
			fprintf(stderr, "FAIL: POST svc2.test, status=%d\n", r.status);
			ok = 0;
		}
		cix_response_free(&r);

		if (run_dig(server_ip, "svc2.test", dig_out, sizeof(dig_out)) != 0 ||
		    strstr(dig_out, "10.9.9.10") == NULL) {
			fprintf(stderr,
			        "FAIL: dig svc2.test @%s did not resolve to 10.9.9.10 after live "
			        "update, got: %s\n",
			        server_ip, dig_out);
			ok = 0;
		}

		/*
		 * 6b. Phase 8 part 2: automatic container DNS registration.
		 * A container created with dns_register:true gets its own
		 * record (owner == its own name) with no separate POST
		 * /v1/dns/records call, picked up by the already-running,
		 * already-registered dnsmasq container the same way a
		 * manual record is (dns_record_create() already calls
		 * dns_server_sync_all() internally).
		 */
		{
			char webapp_ip[64] = { 0 };

			memset(&r, 0, sizeof(r));
			if (cix_client_request(&client, "POST", "/v1/containers",
			                       "{\"name\":\"webapp\",\"image\":\"dnstest\","
			                       "\"services\":[{\"name\":\"main\",\"on_exit\":\"fail-container\",\"cmd\":[\"/bin/dnsmasq\",\"-k\",\"-u\",\"root\",\"-g\",\"root\","
			                       "\"-p\",\"53\",\"-H\",\"/etc/dnsmasq-hosts\",\"-R\",\"-h\","
			                       "\"-x\",\"/etc/dnsmasq.pid\"]}],"
			                       "\"networks\":[\"" TEST_NETWORK_NAME "\"],"
			                       "\"dns_register\":true}",
			                       &r) != 0 ||
			    r.status != 201) {
				fprintf(stderr, "FAIL: POST webapp (dns_register), status=%d\n", r.status);
				ok = 0;
			} else {
				const char *ip = network_ip_in_response(r.json, TEST_NETWORK_NAME);

				if (ip == NULL) {
					fprintf(stderr, "FAIL: webapp has no ip\n");
					ok = 0;
				} else {
					snprintf(webapp_ip, sizeof(webapp_ip), "%s", ip);
				}
			}
			cix_response_free(&r);

			memset(&r, 0, sizeof(r));
			if (cix_client_request(&client, "GET", "/v1/dns/records/webapp", NULL, &r) != 0 ||
			    r.status != 200 || !str_eq(json_str_field(r.json, "ip"), webapp_ip) ||
			    !str_eq(json_str_field(r.json, "owner"), "webapp")) {
				fprintf(stderr,
				        "FAIL: GET webapp record, status=%d, ip=%s (want %s), owner=%s "
				        "(want webapp)\n",
				        r.status, json_str_field(r.json, "ip") ? json_str_field(r.json, "ip") : "?",
				        webapp_ip,
				        json_str_field(r.json, "owner") ? json_str_field(r.json, "owner") : "(null)");
				ok = 0;
			}
			cix_response_free(&r);

			if (webapp_ip[0] != '\0') {
				if (run_dig(server_ip, "webapp", dig_out, sizeof(dig_out)) != 0 ||
				    strstr(dig_out, webapp_ip) == NULL) {
					fprintf(stderr,
					        "FAIL: dig webapp @%s did not resolve to %s, got: %s\n",
					        server_ip, webapp_ip, dig_out);
					ok = 0;
				}
			}

			/*
			 * 6c. ownership-scoped cleanup: a manually-created
			 * record sharing a container's exact name must
			 * survive that container's deletion -- proves
			 * dns_record_forget_owner() checks owner_container,
			 * not just the name. Also exercises the
			 * "registration best-effort skipped on collision"
			 * path: creating container "shadow" with
			 * dns_register:true must still succeed (201) even
			 * though a record named "shadow" already exists.
			 */
			memset(&r, 0, sizeof(r));
			if (cix_client_request(&client, "POST", "/v1/dns/records",
			                       "{\"name\":\"shadow\",\"ip\":\"10.9.9.20\"}", &r) != 0 ||
			    r.status != 201) {
				fprintf(stderr, "FAIL: POST shadow (manual), status=%d\n", r.status);
				ok = 0;
			}
			cix_response_free(&r);

			memset(&r, 0, sizeof(r));
			if (cix_client_request(&client, "POST", "/v1/containers",
			                       "{\"name\":\"shadow\",\"image\":\"dnstest\","
			                       "\"services\":[{\"name\":\"main\",\"on_exit\":\"fail-container\",\"cmd\":[\"/bin/dnsmasq\",\"-k\",\"-u\",\"root\",\"-g\",\"root\","
			                       "\"-p\",\"53\",\"-H\",\"/etc/dnsmasq-hosts\",\"-R\",\"-h\","
			                       "\"-x\",\"/etc/dnsmasq.pid\"]}],"
			                       "\"networks\":[\"" TEST_NETWORK_NAME "\"],"
			                       "\"dns_register\":true}",
			                       &r) != 0 ||
			    r.status != 201) {
				fprintf(stderr,
				        "FAIL: POST shadow container (colliding dns_register), status=%d\n",
				        r.status);
				ok = 0;
			}
			cix_response_free(&r);

			cix_client_request(&client, "DELETE", "/v1/containers/shadow", NULL, &r);
			cix_response_free(&r);

			memset(&r, 0, sizeof(r));
			if (cix_client_request(&client, "GET", "/v1/dns/records/shadow", NULL, &r) != 0 ||
			    r.status != 200 || !str_eq(json_str_field(r.json, "ip"), "10.9.9.20")) {
				fprintf(stderr,
				        "FAIL: manually-created 'shadow' record did not survive "
				        "same-named container's deletion, status=%d\n",
				        r.status);
				ok = 0;
			}
			cix_response_free(&r);

			cix_client_request(&client, "DELETE", "/v1/containers/webapp", NULL, &r);
			cix_response_free(&r);

			memset(&r, 0, sizeof(r));
			if (cix_client_request(&client, "GET", "/v1/dns/records/webapp", NULL, &r) != 0 ||
			    r.status != 404) {
				fprintf(stderr,
				        "FAIL: webapp's auto-registered record survived container "
				        "deletion, status=%d\n",
				        r.status);
				ok = 0;
			}
			cix_response_free(&r);
		}
	} else {
		fprintf(stderr, "FAIL: skipping dig checks, dnsserver never got an ip\n");
		ok = 0;
	}

	/* #760: an alias is listed, rendered into /etc/dnsmasq-cnames in the
	 * registered server (read before the restart the change arms), and a
	 * name that is already an alias or a record is refused. */
	memset(&r, 0, sizeof(r));
	if (cix_client_request(&client, "POST", "/v1/dns/cnames",
	                       "{\"name\":\"alias.test\",\"target\":\"svc.test\"}", &r) != 0 ||
	    r.status != 201) {
		fprintf(stderr, "FAIL: #760 POST alias.test, status=%d %s\n", r.status,
		        r.body != NULL ? r.body : "");
		ok = 0;
	}
	cix_response_free(&r);
	memset(&r, 0, sizeof(r));
	if (cix_client_request(&client, "GET",
	                       "/v1/containers/dnsserver/files?path=/etc/dnsmasq-cnames", NULL, &r) !=
	            0 ||
	    r.status != 200 || r.body == NULL || strstr(r.body, "cname=alias.test,svc.test\n") == NULL) {
		fprintf(stderr, "FAIL: #760 dnsmasq-cnames lacks the alias, status=%d: %s\n", r.status,
		        r.body != NULL ? r.body : "(none)");
		ok = 0;
	}
	cix_response_free(&r);
	memset(&r, 0, sizeof(r));
	if (cix_client_request(&client, "POST", "/v1/dns/cnames",
	                       "{\"name\":\"alias.test\",\"target\":\"other.test\"}", &r) != 0 ||
	    r.status != 409) {
		fprintf(stderr, "FAIL: #760 a second alias of one name expected 409, got %d\n", r.status);
		ok = 0;
	}
	cix_response_free(&r);
	memset(&r, 0, sizeof(r));
	if (cix_client_request(&client, "POST", "/v1/dns/cnames",
	                       "{\"name\":\"shadow\",\"target\":\"svc.test\"}", &r) != 0 ||
	    r.status != 409) {
		fprintf(stderr, "FAIL: #760 an alias named as a record expected 409, got %d\n", r.status);
		ok = 0;
	}
	cix_response_free(&r);
	memset(&r, 0, sizeof(r));
	if (cix_client_request(&client, "GET", "/v1/dns/cnames", NULL, &r) != 0 || r.status != 200 ||
	    r.body == NULL || strstr(r.body, "\"name\":\"alias.test\"") == NULL) {
		fprintf(stderr, "FAIL: #760 GET /v1/dns/cnames lacks alias.test, status=%d\n", r.status);
		ok = 0;
	}
	cix_response_free(&r);
	memset(&r, 0, sizeof(r));
	if (cix_client_request(&client, "DELETE", "/v1/dns/cnames/alias.test", NULL, &r) != 0 ||
	    r.status != 204) {
		fprintf(stderr, "FAIL: #760 DELETE alias.test expected 204, got %d\n", r.status);
		ok = 0;
	}
	cix_response_free(&r);
	memset(&r, 0, sizeof(r));
	if (cix_client_request(&client, "DELETE", "/v1/dns/cnames/alias.test", NULL, &r) != 0 ||
	    r.status != 404) {
		fprintf(stderr, "FAIL: #760 deleting it again expected 404, got %d\n", r.status);
		ok = 0;
	}
	cix_response_free(&r);

	/* 7. deleting the container cleans up its dns_server binding */
	cix_client_request(&client, "DELETE", "/v1/containers/dnsserver", NULL, &r);
	cix_response_free(&r);

	memset(&r, 0, sizeof(r));
	if (cix_client_request(&client, "GET", "/v1/dns/servers", NULL, &r) != 0 || r.status != 200) {
		fprintf(stderr, "FAIL: GET /v1/dns/servers\n");
		ok = 0;
	} else {
		const struct json_value *servers = json_object_get(r.json, "servers");
		size_t j;
		int still_there = 0;

		if (servers != NULL && servers->type == JSON_ARRAY) {
			for (j = 0; j < servers->u.array.count; j++) {
				if (str_eq(json_str_field(servers->u.array.items[j], "container"), "dnsserver"))
					still_there = 1;
			}
		}
		if (still_there) {
			fprintf(stderr, "FAIL: dns server binding survived container deletion\n");
			ok = 0;
		}
	}
	cix_response_free(&r);

	/* cleanup */
	cix_client_request(&client, "DELETE", "/v1/dns/records/svc.test", NULL, &r);
	cix_response_free(&r);
	cix_client_request(&client, "DELETE", "/v1/dns/records/svc2.test", NULL, &r);
	cix_response_free(&r);
	cix_client_request(&client, "DELETE", "/v1/dns/records/shadow", NULL, &r);
	cix_response_free(&r);

	/* cleanup -- enumerate rather than name, see test_cleanup.h */
	if (test_cleanup_containers_and_network(&client, TEST_NETWORK_NAME) != 0)
		ok = 0;

	kill(daemon_pid, SIGTERM);
	{
		int status;
		pid_t w = waitpid(daemon_pid, &status, 0);

		if (w != daemon_pid || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
			fprintf(stderr, "FAIL: daemon did not exit cleanly on SIGTERM\n");
			ok = 0;
		}
	}

	test_data_dir_cleanup(g_data_dir);
	printf(ok ? "DNS RESULT: PASS\n" : "DNS RESULT: FAIL\n");
	return ok ? 0 : 1;
}
