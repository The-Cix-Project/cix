/*
 * ADR-0419 stage 1: the host configuration round-trips, and an apply
 * changes state only through each section's own operation.
 *
 * Daemon A is configured through the ordinary endpoints. Its document is
 * exported, and the converted sections of it are applied into a fresh
 * daemon B. A diff of the same document against B must then find
 * nothing to change. A second apply drops one element from two
 * reconciled sections, so the removals run through their own DELETE
 * operations too.
 *
 * Until this test, nothing in test/ applied a document at all (ADR-0419
 * measured it), which is how package_policies refused every valid
 * policy for as long as it existed: its applier read
 * pkgpolicy_kind_parse()'s 0-on-success the wrong way round.
 *
 * Stage 2: the document applied is the WHOLE export, every section the
 * generated table names, so a section is round-tripped by being in the
 * contract and never by being added to a list here. A state section is
 * shown and never applied and never refuses the rest; a secret field is
 * never in the document, a document that carries one is refused, and an
 * apply leaves a stored secret as it is.
 */
#include "generated/config_sections.h"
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

#define PORT_A 7862
#define PORT_B 7863

/* Every section of the contract, and how it is applied, from the same
 * generated table the daemon's renderer and applier read. */
struct section_row {
	const char *name;
	const char *mode;
};
#define X(name, kind, key, mode, state, secret) { #name, #mode },
static const struct section_row SECTIONS[] = { CIX_CONFIG_SECTIONS(X) };
#undef X
#define N_SECTIONS ((int)(sizeof(SECTIONS) / sizeof(SECTIONS[0])))

static int g_failures;

static void check(int ok, const char *what)
{
	if (!ok) {
		fprintf(stderr, "FAIL: %s\n", what);
		g_failures++;
	}
}

static pid_t start_daemon(const char *data_dir, int port)
{
	static char data_arg[2][PATH_MAX + 11], port_arg[2][32];
	int k = port == PORT_A ? 0 : 1;
	char *dargv[4];
	pid_t pid;

	snprintf(data_arg[k], sizeof(data_arg[k]), "--data-dir=%s", data_dir);
	snprintf(port_arg[k], sizeof(port_arg[k]), "--port=%d", port);
	dargv[0] = "build/cixd";
	dargv[1] = port_arg[k];
	dargv[2] = data_arg[k];
	dargv[3] = NULL;
	pid = fork();
	if (pid < 0)
		return -1;
	if (pid == 0) {
		execve("build/cixd", dargv, environ);
		_exit(127);
	}
	return pid;
}

static int wait_up(const struct cix_client *c)
{
	int i;

	for (i = 0; i < 100; i++) {
		struct cix_response r;

		memset(&r, 0, sizeof(r));
		if (cix_client_request(c, "GET", "/v1/health", NULL, &r) == 0) {
			cix_response_free(&r);
			return 0;
		}
		usleep(100000);
	}
	return -1;
}

static void stop_daemon(pid_t pid)
{
	if (pid <= 0)
		return;
	kill(pid, SIGTERM);
	waitpid(pid, NULL, 0);
}

/* One request whose status must be `want`; the body is shown on a miss. */
static void expect(const struct cix_client *c, const char *method, const char *path,
                   const char *body, int want, const char *what)
{
	struct cix_response r;

	memset(&r, 0, sizeof(r));
	if (cix_client_request(c, method, path, body, &r) != 0 || r.status != want) {
		fprintf(stderr, "FAIL: %s: %s %s expected %d, got %d %.300s\n", what, method, path,
		        want, r.status, r.body != NULL ? r.body : "");
		g_failures++;
	}
	cix_response_free(&r);
}

static int dropped_name(const char *n, const char *const *drop)
{
	for (; drop != NULL && *drop != NULL; drop++)
		if (n != NULL && strcmp(n, *drop) == 0)
			return 1;
	return 0;
}

/*
 * Every section of `doc`, as a document of its own, leaving
 * out every array element whose "name" is in `drop` (NULL-terminated,
 * or NULL for none).
 */
static char *subset(const struct json_value *doc, const char *const *drop)
{
	struct json_writer w;
	char *out;
	int i;

	jw_init(&w);
	jw_obj_open(&w);
	for (i = 0; i < N_SECTIONS; i++) {
		const struct json_value *v = json_object_get(doc, SECTIONS[i].name);
		size_t k;

		if (v == NULL)
			continue;
		jw_key(&w, SECTIONS[i].name);
		/* The daemon section carries A's own listening port; B keeps
		 * its own, as an operator moving a document between two hosts
		 * on different ports would. Every other field goes as it is. */
		if (strcmp(SECTIONS[i].name, "daemon") == 0 && v->type == JSON_OBJECT) {
			jw_obj_open(&w);
			for (k = 0; k < v->u.object.count; k++) {
				jw_key(&w, v->u.object.keys[k]);
				if (strcmp(v->u.object.keys[k], "port") == 0)
					jw_int(&w, PORT_B);
				else
					jw_value(&w, v->u.object.values[k]);
			}
			jw_obj_close(&w);
			continue;
		}
		if (drop == NULL || v->type != JSON_ARRAY) {
			jw_value(&w, v);
			continue;
		}
		jw_arr_open(&w);
		for (k = 0; k < v->u.array.count; k++)
			if (!dropped_name(json_as_string(json_object_get(v->u.array.items[k], "name")),
			                  drop))
				jw_value(&w, v->u.array.items[k]);
		jw_arr_close(&w);
	}
	jw_obj_close(&w);
	out = strndup(w.buf, w.len);
	jw_free(&w);
	return out;
}

/* How many sections a diff of `doc` against the daemon would change. */
static int sections_changed(const struct cix_client *c, const char *doc)
{
	struct cix_response r;
	const struct json_value *s;
	int n = -1;

	memset(&r, 0, sizeof(r));
	if (cix_client_request(c, "POST", "/v1/config/diff", doc, &r) == 0 && r.status == 200 &&
	    (s = json_object_get(r.json, "summary")) != NULL &&
	    json_object_get(s, "sections_changed") != NULL)
		n = (int)json_as_number(json_object_get(s, "sections_changed"));
	else
		fprintf(stderr, "diff: %d %.400s\n", r.status, r.body != NULL ? r.body : "");
	if (n > 0)
		fprintf(stderr, "diff found changes: %.1500s\n", r.body != NULL ? r.body : "");
	cix_response_free(&r);
	return n;
}

int main(void)
{
	char dir_a[PATH_MAX], dir_b[PATH_MAX];
	struct cix_client a, b;
	struct cix_response r;
	char *doc = NULL, *dropped = NULL;
	pid_t pa = -1, pb = -1;
	int i;

	if (test_data_dir_create(dir_a, sizeof(dir_a)) != 0)
		return 1;
	if (test_data_dir_create(dir_b, sizeof(dir_b)) != 0) {
		test_data_dir_cleanup(dir_a);
		return 1;
	}
	pa = start_daemon(dir_a, PORT_A);
	pb = start_daemon(dir_b, PORT_B);
	cix_client_init(&a, "127.0.0.1", PORT_A);
	cix_client_init(&b, "127.0.0.1", PORT_B);
	if (pa < 0 || pb < 0 || wait_up(&a) != 0 || wait_up(&b) != 0) {
		fprintf(stderr, "FAIL: a daemon never came up\n");
		g_failures++;
		goto out;
	}

	/* A, configured the ordinary way. Every value differs from a fresh
	 * daemon's, so a section that did not apply shows in the diff. */
	expect(&a, "PUT", "/v1/system/site",
	       "{\"instance_name\":\"rt-a\",\"site_name\":\"rtsite\",\"domain_suffix\":\"example\"}",
	       200, "site");
	expect(&a, "PUT", "/v1/system/resolv", "{\"nameservers\":[\"192.0.2.53\"]}", 200,
	       "resolver");
	expect(&a, "PUT", "/v1/system/ntp", "{\"upstream\":[\"192.0.2.123\"]}", 200, "time");
	expect(&a, "PUT", "/v1/dns/forwarders",
	       "{\"forwarders\":[\"192.0.2.1\",\"198.51.100.1\"]}", 200, "forwarders");
	expect(&a, "POST", "/v1/dns/records",
	       "{\"name\":\"rt1.example.test\",\"ip\":\"192.0.2.10\",\"ptr\":true}", 201,
	       "a record with its PTR");
	expect(&a, "POST", "/v1/dns/records", "{\"name\":\"rt2.example.test\",\"ip\":\"192.0.2.11\"}",
	       201, "a second record");
	expect(&a, "PUT", "/v1/pkg/policies/zlib", "{\"policy\":\"pinned\",\"version\":\"1.3.1-1\"}",
	       200, "a pinned policy");
	expect(&a, "PUT", "/v1/pkg/policies/curl", "{\"policy\":\"newest\"}", 200,
	       "a newest policy");
	expect(&a, "POST", "/v1/pkg/sources",
	       "{\"name\":\"rtsrc\",\"url\":\"https://git.example.test/o/r\",\"kind\":\"gitea\","
	       "\"ref\":\"main\"}",
	       201, "a recipe source");
	expect(&a, "POST", "/v1/pkg/repositories",
	       "{\"name\":\"rtrepo\",\"url\":\"http://192.0.2.80:8080\"}", 201, "a repository");
	/* A secret (ADR-0419): the export reports token_set, never the token. */
	expect(&a, "PUT", "/v1/pkg/sources/rtsrc",
	       "{\"url\":\"https://git.example.test/o/r\",\"kind\":\"gitea\",\"ref\":\"main\","
	       "\"token\":\"rt-not-a-real-token\"}",
	       200, "a source's token");
	/* The quota mode only persists (ADR-0359): flip A to whichever mode
	 * it is not in, so the test does not depend on the default. */
	memset(&r, 0, sizeof(r));
	if (cix_client_request(&a, "GET", "/v1/storage/quota", NULL, &r) == 0 && r.status == 200) {
		const char *m = json_as_string(json_object_get(r.json, "mode"));

		expect(&a, "PUT", "/v1/storage/quota",
		       m != NULL && strcmp(m, "full") == 0 ? "{\"mode\":\"simple\"}"
		                                           : "{\"mode\":\"full\"}",
		       200, "the quota mode");
	} else {
		check(0, "A's quota mode reads");
	}
	cix_response_free(&r);
	/* A sysctl, persisted at the value the kernel already has, so the
	 * apply into B writes the host's kernel a value it already holds
	 * (test_sysctl's own pattern); and a module's saved configuration,
	 * which loads nothing (test_kmod's). */
	memset(&r, 0, sizeof(r));
	if (cix_client_request(&a, "GET", "/v1/system/sysctl/net.ipv4.ip_forward", NULL, &r) == 0 &&
	    r.status == 200 && json_as_string(json_object_get(r.json, "value")) != NULL) {
		char body[96];

		snprintf(body, sizeof(body), "{\"value\":\"%s\"}",
		         json_as_string(json_object_get(r.json, "value")));
		expect(&a, "PUT", "/v1/system/sysctl/net.ipv4.ip_forward", body, 200, "a sysctl");
	} else {
		check(0, "A reads net.ipv4.ip_forward");
	}
	cix_response_free(&r);
	expect(&a, "PUT", "/v1/system/kmod/config/e1000e",
	       "{\"default_options\":{\"debug\":\"1\"},\"autoload\":true}", 200,
	       "a module's configuration");
	/* #789: the daemon section, through putDaemonConfig. No certificate
	 * exists here, so the HTTPS listener is not up and its port only
	 * persists; userns_default changes nothing running. */
	expect(&a, "PUT", "/v1/system/daemon-config", "{\"https_port\":8443,\"userns_default\":false}",
	       200, "the daemon's https port and userns default");
	/* ADR-0419: a kept route (ADR-0387). Both daemons share this host's
	 * kernel, so B's apply meets the route already in force with the
	 * same gateway, and keeps it as applied. */
	expect(&a, "POST", "/v1/system/routes",
	       "{\"dest\":\"198.51.100.0\",\"prefix\":24,\"gateway\":\"127.0.0.1\"}", 204,
	       "a kept route");
	/* ADR-0419: a declared network, with an allocation window. Both
	 * daemons share this host's kernel and a network is a bridge named
	 * after it, so A's is removed once exported (below), before B
	 * creates it from the document. */
	expect(&a, "POST", "/v1/networks",
	       "{\"name\":\"rtnet\",\"subnet\":\"192.0.2.0\",\"prefix_len\":24,"
	       "\"address\":\"192.0.2.1\"}",
	       201, "a network");
	expect(&a, "PUT", "/v1/networks/rtnet",
	       "{\"alloc_start\":\"192.0.2.101\",\"alloc_end\":\"192.0.2.110\"}", 200,
	       "the network's allocation window");
	/* ADR-0419: a declared DHCP range on it, disabled, so it needs no
	 * registered server, and two reservations outside its pool. */
	expect(&a, "PUT", "/v1/dhcp/networks/rtnet",
	       "{\"enabled\":false,\"range_start\":\"192.0.2.120\",\"range_end\":\"192.0.2.130\","
	       "\"lease_seconds\":7200,\"router\":\"192.0.2.1\",\"dns_servers\":[\"192.0.2.53\"]}",
	       200, "a DHCP range");
	expect(&a, "POST", "/v1/dhcp/static",
	       "{\"mac\":\"02:00:00:00:00:01\",\"ip\":\"192.0.2.50\",\"hostname\":\"rtres\"}", 201,
	       "a DHCP reservation with a hostname");
	expect(&a, "POST", "/v1/dhcp/static", "{\"mac\":\"02:00:00:00:00:02\",\"ip\":\"192.0.2.51\"}",
	       201, "a DHCP reservation without one");
	/* ADR-0419: a directory user with a password, whose password the
	 * document never carries, in a group the document also carries. */
	expect(&a, "POST", "/v1/ldap/groups", "{\"name\":\"rtgroup\",\"gidnumber\":7701}", 201,
	       "a directory group");
	expect(&a, "POST", "/v1/ldap/users",
	       "{\"name\":\"rtuser\",\"uidnumber\":7711,\"primarygroup\":7701,"
	       "\"givenname\":\"Round\",\"password\":\"never in the document\"}",
	       201, "a directory user with a password");

	memset(&r, 0, sizeof(r));
	if (cix_client_request(&a, "GET", "/v1/config", NULL, &r) != 0 || r.status != 200 ||
	    r.json == NULL) {
		fprintf(stderr, "FAIL: export from A: %d\n", r.status);
		g_failures++;
		cix_response_free(&r);
		goto out;
	}
	{
		/* curl's policy and the second record: one removal in each of
		 * two reconciled sections. */
		static const char *const drop[] = { "curl", "rt2.example.test", NULL };

		doc = subset(r.json, NULL);
		dropped = subset(r.json, drop);
	}
	cix_response_free(&r);
	expect(&a, "DELETE", "/v1/networks/rtnet", NULL, 204,
	       "A's network leaves the shared kernel before B creates it");
	check(doc != NULL && dropped != NULL, "the converted sections can be written out");
	if (doc == NULL || dropped == NULL)
		goto out;

	/* B starts different, applies A's document, and then matches it. */
	i = sections_changed(&b, doc);
	check(i > 0, "a fresh daemon differs from A before the apply");
	expect(&b, "POST", "/v1/config", doc, 200, "applying A's document into B");
	check(sections_changed(&b, doc) == 0,
	      "after the apply, a diff of A's document against B finds nothing (ADR-0419)");
	expect(&b, "GET", "/v1/pkg/policies", NULL, 200, "B's policies read back");
	expect(&b, "GET", "/v1/dns/records/rt1.example.test", NULL, 200, "B has A's record");
	memset(&r, 0, sizeof(r));
	check(cix_client_request(&b, "GET", "/v1/system/routes", NULL, &r) == 0 && r.body != NULL &&
	          strstr(r.body, "\"saved\":[{\"dest\":\"198.51.100.0\",\"prefix\":24,"
	                         "\"gateway\":\"127.0.0.1\",\"state\":\"applied\",\"in_use\":true}]") != NULL,
	      "B keeps A's route, applied (ADR-0419)");
	cix_response_free(&r);
	memset(&r, 0, sizeof(r));
	check(cix_client_request(&b, "GET", "/v1/networks/rtnet", NULL, &r) == 0 && r.status == 200 &&
	          r.body != NULL && strstr(r.body, "\"alloc_start_host\":101") != NULL &&
	          strstr(r.body, "\"alloc_end_host\":110") != NULL &&
	          strstr(r.body, "\"address\":\"192.0.2.1\"") != NULL,
	      "B has A's network, its address and its window (ADR-0419)");
	cix_response_free(&r);
	memset(&r, 0, sizeof(r));
	check(cix_client_request(&b, "GET", "/v1/dhcp", NULL, &r) == 0 && r.status == 200 &&
	          r.body != NULL &&
	          strstr(r.body, "\"network\":\"rtnet\",\"enabled\":false,"
	                         "\"range_start\":\"192.0.2.120\",\"range_end\":\"192.0.2.130\","
	                         "\"lease_seconds\":7200,\"servers\":[],\"relays\":[],"
	                         "\"router\":\"192.0.2.1\",\"dns_servers\":[\"192.0.2.53\"]") != NULL &&
	          strstr(r.body, "{\"mac\":\"02:00:00:00:00:01\",\"ip\":\"192.0.2.50\","
	                         "\"hostname\":\"rtres\"}") != NULL &&
	          strstr(r.body, "{\"mac\":\"02:00:00:00:00:02\",\"ip\":\"192.0.2.51\","
	                         "\"hostname\":null}") != NULL,
	      "B has A's DHCP range and both reservations (ADR-0419)");
	cix_response_free(&r);
	memset(&r, 0, sizeof(r));
	check(cix_client_request(&b, "GET", "/v1/ldap/users/rtuser", NULL, &r) == 0 &&
	          r.status == 200 && r.body != NULL &&
	          strstr(r.body, "\"givenname\":\"Round\"") != NULL &&
	          strstr(r.body, "\"password_set\":false") != NULL,
	      "B has A's user, without the password the document never carried (ADR-0419)");
	cix_response_free(&r);

	/*
	 * ADR-0419 stage 2. Every state section of the whole document is in
	 * the plan as "state", and none of them refused the apply above.
	 */
	memset(&r, 0, sizeof(r));
	if (cix_client_request(&b, "POST", "/v1/config/diff", doc, &r) == 0 && r.status == 200) {
		const struct json_value *secs = json_object_get(r.json, "sections");
		int k, states = 0, seen = 0;

		for (k = 0; k < N_SECTIONS; k++) {
			size_t e;

			if (strcmp(SECTIONS[k].mode, "CONFIG_APPLY_STATE") != 0)
				continue;
			states++;
			for (e = 0; secs != NULL && secs->type == JSON_ARRAY && e < secs->u.array.count; e++) {
				const struct json_value *s = secs->u.array.items[e];
				const char *nm = json_as_string(json_object_get(s, "name"));
				const char *ap = json_as_string(json_object_get(s, "apply"));

				if (nm != NULL && strcmp(nm, SECTIONS[k].name) == 0 && ap != NULL &&
				    strcmp(ap, "state") == 0)
					seen++;
			}
		}
		check(states > 0 && seen == states,
		      "every state section of the whole document is planned as state");
		check(json_as_number(json_object_get(json_object_get(r.json, "summary"), "blocked")) ==
		          0,
		      "no section of the whole document is blocked");
	} else {
		check(0, "the whole document diffs against B");
	}
	cix_response_free(&r);

	/* The token stayed on A: B has the source, without a token. */
	memset(&r, 0, sizeof(r));
	check(cix_client_request(&b, "GET", "/v1/pkg/sources", NULL, &r) == 0 && r.body != NULL &&
	          strstr(r.body, "rt-not-a-real-token") == NULL &&
	          strstr(r.body, "\"rtsrc\"") != NULL,
	      "B has A's source and no token, which the document never carried");
	cix_response_free(&r);

	/* A document that carries a secret is refused, naming it. */
	memset(&r, 0, sizeof(r));
	check(cix_client_request(&b, "POST", "/v1/config",
	                         "{\"package_sources\":[{\"name\":\"rtsrc\",\"url\":"
	                         "\"https://git.example.test/o/r\",\"kind\":\"gitea\",\"ref\":\"main\","
	                         "\"write\":false,\"trust_keys\":false,\"catalogue_key\":\"\","
	                         "\"token\":\"x\"}]}",
	                         &r) == 0 &&
	          r.status == 400 && json_as_string(json_object_get(r.json, "error")) != NULL &&
	          strstr(json_as_string(json_object_get(r.json, "error")), "\"token\"") != NULL &&
	          strstr(json_as_string(json_object_get(r.json, "error")), "ADR-0419") != NULL,
	      "a document carrying a token is refused, naming the field");
	cix_response_free(&r);

	/* An apply that changes A's source keeps A's stored token. */
	expect(&a, "POST", "/v1/config",
	       "{\"package_sources\":[{\"name\":\"rtsrc\",\"url\":\"https://git.example.test/o/r\","
	       "\"kind\":\"gitea\",\"ref\":\"dev\",\"write\":false,\"trust_keys\":false,"
	       "\"catalogue_key\":\"\"}]}",
	       200, "changing A's source through the document");
	memset(&r, 0, sizeof(r));
	check(cix_client_request(&a, "GET", "/v1/pkg/sources", NULL, &r) == 0 && r.body != NULL &&
	          strstr(r.body, "\"ref\":\"dev\"") != NULL &&
	          strstr(r.body, "\"token_set\":true") != NULL,
	      "A's source changed and kept its token");
	cix_response_free(&r);

	/* Removals go through their own DELETE operations. */
	{
		expect(&b, "POST", "/v1/config", dropped, 200, "applying a document that drops two");
		check(sections_changed(&b, dropped) == 0,
		      "after the second apply, a diff finds nothing");
		expect(&b, "GET", "/v1/dns/records/rt2.example.test", NULL, 404,
		       "the dropped record is gone");
		memset(&r, 0, sizeof(r));
		check(cix_client_request(&b, "GET", "/v1/pkg/policies", NULL, &r) == 0 &&
		          r.body != NULL && strstr(r.body, "\"curl\"") == NULL &&
		          strstr(r.body, "\"zlib\"") != NULL,
		      "the dropped policy is gone and the other stays");
		cix_response_free(&r);
	}

	/* DHCP update and removal (ADR-0419): null clears a range's start
	 * and router; a reservation whose address and hostname changed is
	 * removed and added again; the other is removed. Then both lists
	 * go empty. */
	expect(&b, "POST", "/v1/config",
	       "{\"dhcp_ranges\":[{\"network\":\"rtnet\",\"enabled\":false,\"range_start\":null,"
	       "\"range_end\":\"192.0.2.130\",\"lease_seconds\":7200,\"servers\":[],\"relays\":[],"
	       "\"router\":null,\"dns_servers\":[]}],"
	       "\"dhcp_reservations\":[{\"mac\":\"02:00:00:00:00:01\",\"ip\":\"192.0.2.52\","
	       "\"hostname\":null}]}",
	       200, "a document changing the DHCP range and reservations");
	memset(&r, 0, sizeof(r));
	check(cix_client_request(&b, "GET", "/v1/dhcp", NULL, &r) == 0 && r.status == 200 &&
	          r.body != NULL &&
	          strstr(r.body, "\"network\":\"rtnet\",\"enabled\":false,\"range_start\":null,"
	                         "\"range_end\":\"192.0.2.130\",\"lease_seconds\":7200,"
	                         "\"servers\":[],\"relays\":[],\"router\":null,"
	                         "\"dns_servers\":[]") != NULL &&
	          strstr(r.body, "\"static\":[{\"mac\":\"02:00:00:00:00:01\",\"ip\":\"192.0.2.52\","
	                         "\"hostname\":null}]") != NULL,
	      "null cleared the range's start and router, and the reservations follow the document");
	cix_response_free(&r);
	expect(&b, "POST", "/v1/config", "{\"dhcp_ranges\":[],\"dhcp_reservations\":[]}", 200,
	       "a document with no DHCP range or reservation");
	memset(&r, 0, sizeof(r));
	check(cix_client_request(&b, "GET", "/v1/dhcp", NULL, &r) == 0 && r.body != NULL &&
	          strstr(r.body, "\"networks\":[],\"static\":[]") != NULL,
	      "the DHCP range and reservation are removed");
	cix_response_free(&r);

	/* A user's update keeps the password set on this host; a removal
	 * goes through the user's own DELETE (ADR-0419). */
	expect(&b, "PUT", "/v1/ldap/users/rtuser",
	       "{\"name\":\"rtuser\",\"uidnumber\":7711,\"primarygroup\":7701,"
	       "\"givenname\":\"Round\",\"password\":\"set on B\"}",
	       200, "B gives its copy of the user a password");
	expect(&b, "POST", "/v1/config",
	       "{\"ldap_users\":[{\"name\":\"rtuser\",\"uidnumber\":7711,\"primarygroup\":7701,"
	       "\"secondary_groups\":[],\"givenname\":\"Trip\",\"sn\":\"\",\"mail\":\"\","
	       "\"loginshell\":\"\",\"homedirectory\":\"\",\"ssh_public_key\":\"\","
	       "\"can_search\":false,\"disabled\":false}]}",
	       200, "a document changing the user's given name");
	memset(&r, 0, sizeof(r));
	check(cix_client_request(&b, "GET", "/v1/ldap/users/rtuser", NULL, &r) == 0 &&
	          r.status == 200 && r.body != NULL &&
	          strstr(r.body, "\"givenname\":\"Trip\"") != NULL &&
	          strstr(r.body, "\"password_set\":true") != NULL,
	      "the update changed the user in place and kept B's password");
	cix_response_free(&r);
	expect(&b, "POST", "/v1/config",
	       "{\"ldap_users\":[{\"name\":\"rtuser\",\"password\":\"x\"}]}", 400,
	       "a document carrying a user's password is refused");
	expect(&b, "POST", "/v1/config", "{\"ldap_users\":[]}", 200,
	       "a document with no directory user");
	expect(&b, "GET", "/v1/ldap/users/rtuser", NULL, 404, "the user is removed");

	/* Every write above, on either daemon, was announced (ADR-0339). */
	check(test_assert_no_drift(&a, NULL) == 0, "A's reads were all announced");
	check(test_assert_no_drift(&b, NULL) == 0, "B's reads were all announced");

	/* The declared network leaves the shared kernel too. */
	memset(&r, 0, sizeof(r));
	(void)cix_client_request(&b, "DELETE", "/v1/networks/rtnet", NULL, &r);
	cix_response_free(&r);
	memset(&r, 0, sizeof(r));
	(void)cix_client_request(&a, "DELETE", "/v1/networks/rtnet", NULL, &r);
	cix_response_free(&r);
	/* The kept route leaves the shared kernel and both lists. */
	memset(&r, 0, sizeof(r));
	(void)cix_client_request(&a, "DELETE", "/v1/system/routes",
	                         "{\"dest\":\"198.51.100.0\",\"prefix\":24}", &r);
	cix_response_free(&r);
	memset(&r, 0, sizeof(r));
	(void)cix_client_request(&b, "DELETE", "/v1/system/routes",
	                         "{\"dest\":\"198.51.100.0\",\"prefix\":24}", &r);
	cix_response_free(&r);
out:
	free(doc);
	free(dropped);
	stop_daemon(pa);
	stop_daemon(pb);
	test_data_dir_cleanup(dir_a);
	test_data_dir_cleanup(dir_b);
	if (g_failures != 0) {
		fprintf(stderr, "CONFIG ROUNDTRIP: FAIL (%d)\n", g_failures);
		return 1;
	}
	printf("CONFIG ROUNDTRIP: PASS\n");
	return 0;
}
