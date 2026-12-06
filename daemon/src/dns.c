#include "dns.h"
#include "containerpath.h"
#include "linux_compat.h"
#include "persist.h"
#include "registry.h"
#include "containerreload.h"

#include <arpa/inet.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static struct dns_record g_records[DNS_MAX_RECORDS];
static char g_state_path[PATH_MAX];
static struct dns_server_binding g_bindings[DNS_SERVER_MAX];
#define DNS_FORWARDERS_MAX 8
#define DNS_FORWARDER_LEN 64
#define DNS_SERVERS_FILE_PATH "/etc/dnsmasq-servers"

static char g_forwarders[DNS_FORWARDERS_MAX][DNS_FORWARDER_LEN];
static int g_forwarder_count;
static char g_servers_state_path[PATH_MAX];
/* Issue #134: forwarders persist in their own file rather than inside
 * the server-binding list, whose on-disk shape is a bare JSON array --
 * adding a sibling key would have meant changing that shape and
 * migrating every existing box for no gain. */
static char g_forwarders_state_path[PATH_MAX];
/* #760: CNAME records, in their own file for the same reason. */
static char g_cnames_state_path[PATH_MAX];
static struct dns_cname g_cnames[DNS_MAX_CNAMES];
static void load_cnames_state(void);

/*
 * The forwarders' and CNAMEs' files live beside the servers file, so
 * their paths are derived from it, at init and again at a repoint: a
 * storage-placement move used to repoint the records and servers files
 * and leave the forwarders' file where it was.
 */
static void derive_sibling_paths(const char *servers_state_path)
{
	static const struct {
		char *out;
		const char *leaf;
	} sib[] = {{g_forwarders_state_path, "dns_forwarders.json"},
	           {g_cnames_state_path, "dns_cnames.json"}};
	size_t k;

	for (k = 0; k < sizeof(sib) / sizeof(sib[0]); k++) {
		char *slash;

		snprintf(sib[k].out, PATH_MAX, "%s", servers_state_path);
		slash = strrchr(sib[k].out, '/');
		if (slash != NULL)
			snprintf(slash + 1, PATH_MAX - (size_t)(slash + 1 - sib[k].out), "%s",
			         sib[k].leaf);
	}
}

static int hosts_path_is_valid(const char *path);

int dns_name_is_valid(const char *name)
{
	size_t i;
	size_t label_len = 0;
	size_t total_len;

	if (name == NULL || name[0] == '\0')
		return 0;
	total_len = strlen(name);
	if (total_len >= DNS_NAME_MAX)
		return 0;

	for (i = 0; name[i] != '\0'; i++) {
		char c = name[i];

		if (c == '.') {
			if (label_len == 0)
				return 0; /* empty label, e.g. leading/double dot */
			label_len = 0;
			continue;
		}
		if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
		      c == '-'))
			return 0;
		label_len++;
		if (label_len > 63)
			return 0;
	}
	if (label_len == 0)
		return 0; /* trailing dot */
	return 1;
}

static int save_state(void)
{
	struct json_writer w;
	int rc;

	jw_init(&w);
	dns_write_json_list(&w);
	rc = persist_atomic_write(g_state_path, w.buf, w.len);
	jw_free(&w);
	return rc;
}

static int parse_persisted_entry(const struct json_value *item, struct dns_record *slot, int idx)
{
	const char *name = json_as_string(json_object_get(item, "name"));
	const char *ip = json_as_string(json_object_get(item, "ip"));
	const char *owner = json_as_string(json_object_get(item, "owner"));
	struct in_addr addr;
	int i;

	if (!dns_name_is_valid(name) || ip == NULL || inet_pton(AF_INET, ip, &addr) != 1)
		return -1;

	for (i = 0; i < idx; i++) {
		if (strcmp(g_records[i].name, name) == 0)
			return -1;
	}

	memset(slot, 0, sizeof(*slot));
	strncpy(slot->name, name, sizeof(slot->name) - 1);
	slot->ip_be = addr.s_addr;
	if (owner != NULL)
		strncpy(slot->owner_container, owner, sizeof(slot->owner_container) - 1);
	{
		const struct json_value *p = json_object_get(item, "ptr"); /* #760 */

		slot->ptr = p != NULL && p->type == JSON_BOOL && p->u.boolean;
	}
	return 0;
}

static int load_state(void)
{
	char *buf;
	size_t len;
	struct json_value *root;
	size_t i;
	int rc = 0;
	int count = 0;

	if (persist_read_file(g_state_path, &buf, &len) != 0)
		return -1;
	if (buf == NULL)
		return 0; /* no persisted state yet -- first-ever startup */

	root = json_parse(buf, len);
	free(buf);
	if (root == NULL || root->type != JSON_ARRAY) {
		json_free(root);
		fprintf(stderr, "%s: malformed persisted DNS record state\n", g_state_path);
		return -1;
	}
	if (root->u.array.count > DNS_MAX_RECORDS) {
		json_free(root);
		fprintf(stderr, "%s: more records persisted than DNS_MAX_RECORDS\n", g_state_path);
		return -1;
	}

	for (i = 0; i < root->u.array.count; i++) {
		if (parse_persisted_entry(root->u.array.items[i], &g_records[count], count) != 0) {
			fprintf(stderr, "%s: invalid entry at index %zu\n", g_state_path, i);
			rc = -1;
			break;
		}
		count++;
	}
	json_free(root);
	return rc;
}

/*
 * Persistence for dns_server_register()'s own bindings -- confirmed a
 * real, previously-undiscovered gap (ADR-0091): g_bindings[] was
 * purely in-memory, so every registration was silently lost on the
 * next daemon restart/reboot, with no error or warning anywhere --
 * GET /v1/dns/servers would just quietly come back empty, and no
 * subsequent dns record create/delete would ever reach that server
 * again until it was manually re-registered. Same JSON-array-file
 * shape as g_records' own save_state()/load_state() above.
 */
static int save_server_state(void)
{
	struct json_writer w;
	int rc;

	jw_init(&w);
	dns_server_write_json_list(&w);
	rc = persist_atomic_write(g_servers_state_path, w.buf, w.len);
	jw_free(&w);
	return rc;
}

static int load_server_state(void)
{
	char *buf;
	size_t len;
	struct json_value *root;
	size_t i;
	int count = 0;

	if (persist_read_file(g_servers_state_path, &buf, &len) != 0)
		return -1;
	if (buf == NULL)
		return 0; /* no persisted state yet -- first-ever startup */

	root = json_parse(buf, len);
	free(buf);
	if (root == NULL || root->type != JSON_ARRAY) {
		json_free(root);
		fprintf(stderr, "%s: malformed persisted DNS server binding state\n",
		        g_servers_state_path);
		return -1;
	}

	for (i = 0; i < root->u.array.count && count < DNS_SERVER_MAX; i++) {
		const struct json_value *item = root->u.array.items[i];
		const char *container = json_as_string(json_object_get(item, "container"));
		const char *hosts_path = json_as_string(json_object_get(item, "hosts_path"));

		if (container == NULL || container[0] == '\0' || !hosts_path_is_valid(hosts_path))
			continue; /* skip a corrupt entry rather than fail the whole load */

		memset(&g_bindings[count], 0, sizeof(g_bindings[count]));
		strncpy(g_bindings[count].container_name, container,
		        sizeof(g_bindings[count].container_name) - 1);
		strncpy(g_bindings[count].hosts_path, hosts_path,
		        sizeof(g_bindings[count].hosts_path) - 1);
		count++;
	}
	json_free(root);
	return 0;
}

void dns_repoint(const char *new_state_path, const char *new_servers_state_path)
{
	snprintf(g_state_path, sizeof(g_state_path), "%s", new_state_path);
	snprintf(g_servers_state_path, sizeof(g_servers_state_path), "%s", new_servers_state_path);
	derive_sibling_paths(new_servers_state_path);
}

static int save_forwarders_state(void)
{
	struct json_writer w;
	int rc, i;

	jw_init(&w);
	jw_arr_open(&w);
	for (i = 0; i < g_forwarder_count; i++)
		jw_str(&w, g_forwarders[i]);
	jw_arr_close(&w);
	w.buf[w.len] = '\0';
	rc = persist_atomic_write(g_forwarders_state_path, w.buf, w.len);
	jw_free(&w);
	return rc;
}

static void load_forwarders_state(void)
{
	char *buf;
	size_t len;
	struct json_value *root;
	size_t i;

	if (persist_read_file(g_forwarders_state_path, &buf, &len) != 0 || buf == NULL)
		return; /* never configured -- an empty list is a valid state */
	root = json_parse(buf, len);
	free(buf);
	if (root == NULL || root->type != JSON_ARRAY) {
		json_free(root);
		return;
	}
	for (i = 0; i < root->u.array.count && g_forwarder_count < DNS_FORWARDERS_MAX; i++) {
		const char *v = json_as_string(root->u.array.items[i]);

		if (v != NULL && v[0] != '\0')
			snprintf(g_forwarders[g_forwarder_count++], DNS_FORWARDER_LEN, "%s", v);
	}
	json_free(root);
}

int dns_init(const char *state_path, const char *servers_state_path)
{
	if (snprintf(g_state_path, sizeof(g_state_path), "%s", state_path) >= (int)sizeof(g_state_path))
		return -1;
	if (snprintf(g_servers_state_path, sizeof(g_servers_state_path), "%s", servers_state_path) >=
	    (int)sizeof(g_servers_state_path))
		return -1;

	/* Derived from the servers path so no new init argument (and no new
	 * call-site plumbing) is needed for what is genuinely the same
	 * subsystem's state. */
	derive_sibling_paths(servers_state_path);

	memset(g_records, 0, sizeof(g_records));
	memset(g_bindings, 0, sizeof(g_bindings));
	memset(g_forwarders, 0, sizeof(g_forwarders));
	g_forwarder_count = 0;
	load_forwarders_state();
	memset(g_cnames, 0, sizeof(g_cnames));
	load_cnames_state(); /* #760 */
	if (load_state() != 0)
		return -1;
	/* Bindings loaded here are not yet synced to any real container --
	 * no container has started at this point in daemon startup. The
	 * caller is responsible for calling dns_server_sync_all() once
	 * autostart finishes (see main.c). */
	return load_server_state();
}

struct dns_record *dns_record_find(const char *name)
{
	int i;

	for (i = 0; i < DNS_MAX_RECORDS; i++) {
		if (g_records[i].name[0] != '\0' && strcmp(g_records[i].name, name) == 0)
			return &g_records[i];
	}
	return NULL;
}

enum dns_error dns_record_create(const char *name, uint32_t ip_be, const char *owner_container,
                                  struct dns_record **out)
{
	int i, slot = -1;
	struct dns_record *e;

	if (!dns_name_is_valid(name))
		return DNS_ERR_INVALID_NAME;
	/* #760: a name is a record or an alias, never both. */
	if (dns_record_find(name) != NULL || dns_cname_find(name) != NULL)
		return DNS_ERR_DUPLICATE;

	for (i = 0; i < DNS_MAX_RECORDS; i++) {
		if (g_records[i].name[0] == '\0') {
			slot = i;
			break;
		}
	}
	if (slot < 0)
		return DNS_ERR_FULL;

	e = &g_records[slot];
	memset(e, 0, sizeof(*e));
	strncpy(e->name, name, sizeof(e->name) - 1);
	e->ip_be = ip_be;
	if (owner_container != NULL)
		strncpy(e->owner_container, owner_container, sizeof(e->owner_container) - 1);

	if (save_state() != 0) {
		memset(e, 0, sizeof(*e));
		return DNS_ERR_PERSIST_FAILED;
	}

	dns_server_sync_all();
	if (out != NULL) /* api_config.c passes NULL (config apply) */
		*out = e;
	return DNS_OK;
}

enum dns_error dns_record_delete(const char *name)
{
	struct dns_record *e = dns_record_find(name);

	if (e == NULL)
		return DNS_ERR_NOT_FOUND;

	memset(e, 0, sizeof(*e));
	if (save_state() != 0)
		return DNS_ERR_PERSIST_FAILED;

	dns_server_sync_all();
	return DNS_OK;
}

enum dns_error dns_record_update(const char *name, uint32_t ip_be, struct dns_record **out)
{
	struct dns_record *e = dns_record_find(name);
	uint32_t old_ip_be;

	if (e == NULL)
		return DNS_ERR_NOT_FOUND;
	/* #760: a PTR record cannot move onto an address another answers. */
	if (e->ptr && ip_be != e->ip_be && dns_ptr_holder(ip_be, name) != NULL)
		return DNS_ERR_PTR_TAKEN;

	old_ip_be = e->ip_be;
	e->ip_be = ip_be;

	if (save_state() != 0) {
		e->ip_be = old_ip_be;
		return DNS_ERR_PERSIST_FAILED;
	}

	dns_server_sync_all();
	if (out != NULL)
		*out = e;
	return DNS_OK;
}

const struct dns_record *dns_ptr_holder(uint32_t ip_be, const char *except)
{
	int i;

	for (i = 0; i < DNS_MAX_RECORDS; i++)
		if (g_records[i].name[0] != '\0' && g_records[i].ptr && g_records[i].ip_be == ip_be &&
		    (except == NULL || strcmp(g_records[i].name, except) != 0))
			return &g_records[i];
	return NULL;
}

enum dns_error dns_record_set_ptr(const char *name, int ptr)
{
	struct dns_record *e = dns_record_find(name);
	int old;

	if (e == NULL)
		return DNS_ERR_NOT_FOUND;
	if (ptr && dns_ptr_holder(e->ip_be, name) != NULL)
		return DNS_ERR_PTR_TAKEN;
	if (e->ptr == (ptr != 0))
		return DNS_OK;
	old = e->ptr;
	e->ptr = ptr != 0;
	if (save_state() != 0) {
		e->ptr = old;
		return DNS_ERR_PERSIST_FAILED;
	}
	dns_server_sync_all();
	return DNS_OK;
}

void dns_record_forget_owner(const char *container_name)
{
	/*
	 * Searches by owner_container, not dns_record_find(container_name)
	 * -- that lookup-by-name shortcut relied on name == container_name,
	 * true before ADR-0092's siteconfig_qualify() fix started
	 * qualifying auto-registered names (e.g. "dns-1" -> "dns-1.uk.
	 * home.arpa"). Searching by the field this function is actually
	 * about is correct regardless of what qualification does to the
	 * name, and was always the more honest approach.
	 */
	int i;

	for (i = 0; i < DNS_MAX_RECORDS; i++) {
		if (g_records[i].name[0] != '\0' &&
		    strcmp(g_records[i].owner_container, container_name) == 0) {
			memset(&g_records[i], 0, sizeof(g_records[i]));
			save_state();
			dns_server_sync_all();
			return;
		}
	}
}

void dns_write_json_one(const struct dns_record *rec, struct json_writer *w)
{
	struct in_addr a;
	char ipstr[INET_ADDRSTRLEN];

	jw_obj_open(w);
	jw_key(w, "name");
	jw_str(w, rec->name);
	a.s_addr = rec->ip_be;
	inet_ntop(AF_INET, &a, ipstr, sizeof(ipstr));
	jw_key(w, "ip");
	jw_str(w, ipstr);
	jw_key(w, "owner");
	if (rec->owner_container[0] != '\0')
		jw_str(w, rec->owner_container);
	else
		jw_null(w);
	jw_key(w, "ptr");
	jw_bool(w, rec->ptr);
	jw_obj_close(w);
}

void dns_write_json_list(struct json_writer *w)
{
	int i;

	jw_arr_open(w);
	for (i = 0; i < DNS_MAX_RECORDS; i++) {
		if (g_records[i].name[0] != '\0')
			dns_write_json_one(&g_records[i], w);
	}
	jw_arr_close(w);
}

/*
 * Issue #134: upstream forwarders, owned by the daemon rather than
 * frozen into a container's command line.
 *
 * They used to be literal --server= arguments an operator typed at
 * container-creation time, which is wrong three ways: changing one
 * meant deleting and recreating a piece of core infrastructure,
 * replicas could silently disagree, and no endpoint could answer "what
 * does this platform forward to?" -- the answer lived in a cmd array.
 *
 * dnsmasq re-reads --servers-file= on SIGHUP, exactly like the
 * addn-hosts file records already use, so this rides the same
 * mechanism rather than inventing a second one: write the rendered
 * file into each registered server's own filesystem view and signal
 * it. Same write path, same signal, same liveness guarantee.
 */
int dns_forwarders_get(char out[][DNS_FORWARDER_LEN], int max)
{
	int i;

	for (i = 0; i < g_forwarder_count && i < max; i++)
		snprintf(out[i], DNS_FORWARDER_LEN, "%s", g_forwarders[i]);
	return (g_forwarder_count < max) ? g_forwarder_count : max;
}

/* Renders dnsmasq's own servers-file format: one "server=<ip>" per
 * line. An empty forwarder list renders no server= line with an
 * address, which is meaningful -- it means "no recursion", not
 * "unchanged". Bytes, or -1 when it did not fit.
 *
 * The first line is always `server=/localhost/`: answer the localhost
 * zone from local data only, never forward it (RFC 6761 6.3, the form
 * dnsmasq documents for --local). The answers themselves are in the
 * hosts file, from dns_render_hosts(). Measured on gibsson-1,
 * 2026-11-28: dnsmasq forwarded `localhost` upstream, Quad9 answers it
 * with 127.0.0.1 and Google with NXDOMAIN, so a container with no
 * /etc/hosts resolved localhost or not depending on which upstream its
 * DNS server last used. The forge's push hook, which calls
 * https://localhost:443, failed from 15:41 UTC. */
int dns_render_servers(char *out, size_t out_size)
{
	size_t off = 0;
	int i, n;

	if (out_size == 0)
		return -1;
	out[0] = '\0';
	n = snprintf(out, out_size, "server=/localhost/\n");
	if (n < 0 || (size_t)n >= out_size)
		return -1;
	off = (size_t)n;
	for (i = 0; i < g_forwarder_count; i++) {
		n = snprintf(out + off, out_size - off, "server=%s\n", g_forwarders[i]);
		if (n < 0 || (size_t)n >= out_size - off)
			return -1;
		off += (size_t)n;
	}
	return (int)off;
}

/*
 * #697: writes a rendered file into a container only when it differs
 * from what is there, creating its parent directories first (a minimal
 * image may have no /etc). 1 written, 0 already identical, -1 failed.
 * In place, not a rename (#276). A caller signals only on 1, so a
 * resync after every container start reloads nothing that has not
 * changed.
 */
static int write_if_changed(const char *abs_path, const char *buf, size_t len)
{
	char parent[DNS_SERVER_PATH_MAX + 32];
	char *slash, *cur = NULL;
	size_t cur_len = 0;
	int same;

	if (snprintf(parent, sizeof(parent), "%s", abs_path) >= (int)sizeof(parent))
		return -1;
	slash = strrchr(parent, '/');
	if (slash != NULL && slash != parent) {
		*slash = '\0';
		if (persist_mkdir_p(parent) != 0)
			return -1;
	}
	same = persist_read_file(abs_path, &cur, &cur_len) == 0 && cur != NULL && cur_len == len &&
	       memcmp(cur, buf, len) == 0;
	free(cur);
	if (same)
		return 0;
	return persist_write_file_inplace(abs_path, buf, len) == 0 ? 1 : -1;
}

static int dns_write_servers_file(const char *abs_path)
{
	char buf[DNS_SERVERS_RENDER_MAX];
	int n = dns_render_servers(buf, sizeof(buf));

	return n < 0 ? -1 : write_if_changed(abs_path, buf, (size_t)n);
}

/*
 * Pushes the current forwarder list into every registered, running DNS
 * server and signals it -- the exact shape dns_server_sync_all() uses
 * for records.
 */
void dns_forwarders_sync_all(void)
{
	int i;

	for (i = 0; i < DNS_SERVER_MAX; i++) {
		char full_path[DNS_SERVER_PATH_MAX + 32];
		struct registry_entry *entry;

		if (g_bindings[i].container_name[0] == '\0')
			continue;
		entry = registry_find(g_bindings[i].container_name);
		if (entry == NULL || !entry->running)
			continue;
		/* Host-side path, not the container's own id-mapped view (#269). */
		container_file_host_path(g_bindings[i].container_name,
		                          DNS_SERVERS_FILE_PATH, full_path, sizeof(full_path));
		if (dns_write_servers_file(full_path) <= 0) /* unchanged: nothing to reload (#697) */
			continue;
		container_reload(g_bindings[i].container_name); /* ADR-0384 */
	}
}

/* ---------- #760: CNAME records ---------- */

static int save_cnames_state(void)
{
	struct json_writer w;
	int rc;

	jw_init(&w);
	dns_cnames_write_json_list(&w);
	w.buf[w.len] = '\0';
	rc = persist_atomic_write(g_cnames_state_path, w.buf, w.len);
	jw_free(&w);
	return rc;
}

static void load_cnames_state(void)
{
	char *buf;
	size_t len;
	struct json_value *root;
	size_t i;
	int n = 0;

	if (persist_read_file(g_cnames_state_path, &buf, &len) != 0 || buf == NULL)
		return; /* none ever made */
	root = json_parse(buf, len);
	free(buf);
	if (root == NULL || root->type != JSON_ARRAY) {
		json_free(root);
		return;
	}
	for (i = 0; i < root->u.array.count && n < DNS_MAX_CNAMES; i++) {
		const char *name = json_as_string(json_object_get(root->u.array.items[i], "name"));
		const char *target = json_as_string(json_object_get(root->u.array.items[i], "target"));

		if (!dns_name_is_valid(name) || !dns_name_is_valid(target))
			continue;
		snprintf(g_cnames[n].name, sizeof(g_cnames[n].name), "%s", name);
		snprintf(g_cnames[n].target, sizeof(g_cnames[n].target), "%s", target);
		n++;
	}
	json_free(root);
}

const struct dns_cname *dns_cname_find(const char *name)
{
	int i;

	for (i = 0; i < DNS_MAX_CNAMES; i++)
		if (g_cnames[i].name[0] != '\0' && strcmp(g_cnames[i].name, name) == 0)
			return &g_cnames[i];
	return NULL;
}

enum dns_error dns_cname_create(const char *name, const char *target)
{
	int i, slot = -1;

	if (!dns_name_is_valid(name) || !dns_name_is_valid(target) || strcmp(name, target) == 0)
		return DNS_ERR_INVALID_NAME;
	if (dns_cname_find(name) != NULL || dns_record_find(name) != NULL)
		return DNS_ERR_DUPLICATE;
	for (i = 0; i < DNS_MAX_CNAMES && slot < 0; i++)
		if (g_cnames[i].name[0] == '\0')
			slot = i;
	if (slot < 0)
		return DNS_ERR_FULL;
	snprintf(g_cnames[slot].name, sizeof(g_cnames[slot].name), "%s", name);
	snprintf(g_cnames[slot].target, sizeof(g_cnames[slot].target), "%s", target);
	if (save_cnames_state() != 0) {
		memset(&g_cnames[slot], 0, sizeof(g_cnames[slot]));
		return DNS_ERR_PERSIST_FAILED;
	}
	return DNS_OK;
}

enum dns_error dns_cname_delete(const char *name)
{
	struct dns_cname *c = (struct dns_cname *)dns_cname_find(name);
	struct dns_cname saved;

	if (c == NULL)
		return DNS_ERR_NOT_FOUND;
	saved = *c;
	memset(c, 0, sizeof(*c));
	if (save_cnames_state() != 0) {
		*c = saved;
		return DNS_ERR_PERSIST_FAILED;
	}
	return DNS_OK;
}

void dns_cname_write_json_one(const struct dns_cname *c, struct json_writer *w)
{
	jw_obj_open(w);
	jw_key(w, "name");
	jw_str(w, c->name);
	jw_key(w, "target");
	jw_str(w, c->target);
	jw_obj_close(w);
}

void dns_cnames_write_json_list(struct json_writer *w)
{
	int i;

	jw_arr_open(w);
	for (i = 0; i < DNS_MAX_CNAMES; i++)
		if (g_cnames[i].name[0] != '\0')
			dns_cname_write_json_one(&g_cnames[i], w);
	jw_arr_close(w);
}

int dns_render_cnames(char *out, size_t out_size)
{
	size_t off = 0;
	int i;

	if (out_size == 0)
		return -1;
	out[0] = '\0';
	for (i = 0; i < DNS_MAX_CNAMES; i++) {
		int n;

		if (g_cnames[i].name[0] == '\0')
			continue;
		n = snprintf(out + off, out_size - off, "cname=%s,%s\n", g_cnames[i].name,
		             g_cnames[i].target);
		if (n < 0 || (size_t)n >= out_size - off) {
			out[off] = '\0';
			return -1;
		}
		off += (size_t)n;
	}
	return (int)off;
}

int dns_write_cnames_file(const char *abs_path)
{
	static char buf[DNS_CNAMES_RENDER_MAX];
	int n = dns_render_cnames(buf, sizeof(buf));

	return n < 0 ? -1 : write_if_changed(abs_path, buf, (size_t)n);
}

void dns_cnames_sync_all(char names[][DNS_SERVER_NAME_MAX], int max, int *count)
{
	int i;

	*count = 0;
	for (i = 0; i < DNS_SERVER_MAX; i++) {
		char full_path[DNS_SERVER_PATH_MAX + 32];
		struct registry_entry *entry;

		if (g_bindings[i].container_name[0] == '\0')
			continue;
		entry = registry_find(g_bindings[i].container_name);
		if (entry == NULL || !entry->running)
			continue;
		/* Host-side path, not the container's own id-mapped view (#269). */
		container_file_host_path(g_bindings[i].container_name, DNS_CNAMES_FILE_PATH, full_path,
		                         sizeof(full_path));
		/* Unchanged: dnsmasq already started with it (#697). */
		if (dns_write_cnames_file(full_path) <= 0 || *count >= max)
			continue;
		snprintf(names[(*count)++], DNS_SERVER_NAME_MAX, "%s", g_bindings[i].container_name);
	}
}

int dns_render_hosts(char *buf, size_t buf_size)
{
	size_t off = 0;
	int i, pass, full = 0;

	if (buf_size == 0)
		return -1;
	buf[0] = '\0';
	/* localhost first, as every /etc/hosts carries it: with
	 * dns_render_servers()'s `server=/localhost/`, a DNS server answers
	 * localhost itself and forwards nothing of that zone. */
	{
		static const char loopback[] = "127.0.0.1 localhost\n::1 localhost\n";

		if (sizeof(loopback) > buf_size)
			return -1;
		memcpy(buf, loopback, sizeof(loopback));
		off = sizeof(loopback) - 1;
	}
	/*
	 * #760: two passes, the PTR records first. dnsmasq answers an
	 * address's PTR with the first name it read for it, so slot order
	 * made the oldest record the PTR whatever anyone wanted.
	 */
	for (pass = 0; pass < 2 && !full; pass++)
	for (i = 0; i < DNS_MAX_RECORDS && !full; i++) {
		struct in_addr a;
		char ipstr[INET_ADDRSTRLEN];
		int written;

		if (g_records[i].name[0] == '\0' || g_records[i].ptr != (pass == 0))
			continue;
		a.s_addr = g_records[i].ip_be;
		inet_ntop(AF_INET, &a, ipstr, sizeof(ipstr));
		written = snprintf(buf + off, buf_size - off, "%s %s\n", ipstr, g_records[i].name);
		if (written < 0 || (size_t)written >= buf_size - off) {
			buf[off] = '\0';
			full = 1; /* record set too large for the buffer; truncate gracefully */
			break;
		}
		off += (size_t)written;
	}
	return (int)off;
}

int dns_write_hosts_file(const char *abs_path)
{
	/*
	 * DNS_MAX_RECORDS * (dotted-quad + space + DNS_NAME_MAX + newline)
	 * is at most ~256 * 270 =~ 69KB; sized comfortably above that so
	 * the truncation guard in dns_render_hosts() is a defensive
	 * backstop, not a real, silent record-dropping path.
	 */
	static char buf[DNS_HOSTS_RENDER_MAX];
	int n = dns_render_hosts(buf, sizeof(buf));

	/* In place, not a rename (#276), and only on a difference (#697). */
	return n < 0 ? -1 : write_if_changed(abs_path, buf, (size_t)n);
}

const char *dns_server_hosts_path(const char *container_name)
{
	int i;

	for (i = 0; i < DNS_SERVER_MAX; i++)
		if (g_bindings[i].container_name[0] != '\0' &&
		    strcmp(g_bindings[i].container_name, container_name) == 0)
			return g_bindings[i].hosts_path;
	return NULL;
}

static struct dns_server_binding *binding_find(const char *container_name)
{
	int i;

	for (i = 0; i < DNS_SERVER_MAX; i++) {
		if (g_bindings[i].container_name[0] != '\0' &&
		    strcmp(g_bindings[i].container_name, container_name) == 0)
			return &g_bindings[i];
	}
	return NULL;
}

static int hosts_path_is_valid(const char *path)
{
	return path != NULL && path[0] == '/' && strstr(path, "..") == NULL;
}

enum dns_server_error dns_server_register(const char *container_name,
                                           const char *hosts_path)
{
	char full_path[DNS_SERVER_PATH_MAX + 32];
	char servers_full_path[DNS_SERVER_PATH_MAX + 32];
	int i, slot = -1;

	if (!hosts_path_is_valid(hosts_path))
		return DNS_SERVER_ERR_INVALID_PATH;
	if (binding_find(container_name) != NULL)
		return DNS_SERVER_ERR_DUPLICATE;

	for (i = 0; i < DNS_SERVER_MAX; i++) {
		if (g_bindings[i].container_name[0] == '\0') {
			slot = i;
			break;
		}
	}
	if (slot < 0)
		return DNS_SERVER_ERR_FULL;

	{
		/* Host-side path (#269): the container's rootfs, by name. */
		container_file_host_path(container_name, hosts_path,
		                          full_path, sizeof(full_path));
	}

	if (dns_write_hosts_file(full_path) < 0)
		return DNS_SERVER_ERR_WRITE_FAILED;

	/*
	 * A server being registered has to receive the current forwarder
	 * list here, not merely on the next PUT /v1/dns/forwarders. Without
	 * this it comes up authoritative-only until someone happens to set
	 * forwarders again -- and since the value is already stored and
	 * reported by GET /v1/dns/forwarders, the operator has every reason
	 * to believe it is in effect. Found exactly that way on a real host
	 * (issue #134): dns-1 was recreated from its recipe and registered,
	 * GET reported both forwarders correctly, and the container's own
	 * servers-file was empty.
	 *
	 * Written before the binding is recorded, so a failure here cannot
	 * leave a half-registered server; both files are in place, or the
	 * registration does not happen at all.
	 */
	{
		container_file_host_path(container_name,
		                          DNS_SERVERS_FILE_PATH, servers_full_path,
		                          sizeof(servers_full_path));
	}
	if (dns_write_servers_file(servers_full_path) < 0)
		return DNS_SERVER_ERR_WRITE_FAILED;
	/* #760: and the CNAMEs, which its dnsmasq reads at start. */
	container_file_host_path(container_name, DNS_CNAMES_FILE_PATH, servers_full_path,
	                         sizeof(servers_full_path));
	if (dns_write_cnames_file(servers_full_path) < 0)
		return DNS_SERVER_ERR_WRITE_FAILED;

	container_reload(container_name); /* ADR-0384 */

	memset(&g_bindings[slot], 0, sizeof(g_bindings[slot]));
	strncpy(g_bindings[slot].container_name, container_name,
	        sizeof(g_bindings[slot].container_name) - 1);
	strncpy(g_bindings[slot].hosts_path, hosts_path, sizeof(g_bindings[slot].hosts_path) - 1);
	save_server_state();
	return DNS_SERVER_OK;
}

int dns_server_is_registered(const char *container_name)
{
	return container_name != NULL && container_name[0] != '\0' &&
	       binding_find(container_name) != NULL;
}

enum dns_server_error dns_server_unregister(const char *container_name)
{
	struct dns_server_binding *b = binding_find(container_name);

	if (b == NULL)
		return DNS_SERVER_ERR_NOT_FOUND;
	memset(b, 0, sizeof(*b));
	save_server_state();
	return DNS_SERVER_OK;
}

void dns_server_forget(const char *container_name)
{
	struct dns_server_binding *b = binding_find(container_name);

	if (b != NULL) {
		memset(b, 0, sizeof(*b));
		save_server_state();
	}
}

/*
 * Issue #134: replaces the forwarder list wholesale and pushes it to
 * every registered server immediately. Wholesale rather than
 * incremental because a forwarder list is a single operator decision
 * -- "resolve upstream through these" -- and merging two half-states
 * is how replicas drift apart.
 */
enum dns_server_error dns_forwarders_set(const char list[][DNS_FORWARDER_LEN], int count)
{
	int i;

	if (count < 0 || count > DNS_FORWARDERS_MAX)
		return DNS_SERVER_ERR_INVALID_PATH;
	for (i = 0; i < count; i++) {
		struct in_addr a;

		if (list[i][0] == '\0' || inet_pton(AF_INET, list[i], &a) != 1)
			return DNS_SERVER_ERR_INVALID_PATH;
	}
	memset(g_forwarders, 0, sizeof(g_forwarders));
	for (i = 0; i < count; i++)
		snprintf(g_forwarders[i], DNS_FORWARDER_LEN, "%s", list[i]);
	g_forwarder_count = count;
	save_forwarders_state();
	dns_forwarders_sync_all();
	return DNS_SERVER_OK;
}

void dns_server_sync_all(void)
{
	int i;

	for (i = 0; i < DNS_SERVER_MAX; i++) {
		char full_path[DNS_SERVER_PATH_MAX + 32];
		struct registry_entry *entry;

		if (g_bindings[i].container_name[0] == '\0')
			continue;
		entry = registry_find(g_bindings[i].container_name);
		if (entry == NULL || !entry->running)
			continue;

		/* Host-side path, not the container's own id-mapped view (#269). */
		container_file_host_path(g_bindings[i].container_name,
		                          g_bindings[i].hosts_path, full_path, sizeof(full_path));
		if (dns_write_hosts_file(full_path) <= 0) /* unchanged: nothing to reload (#697) */
			continue;
		container_reload(g_bindings[i].container_name); /* ADR-0384 */
	}
	/* ADR-0386: a record changed, so a lease name it now shadows, or
	 * stops shadowing, changes too. */
	dns_leases_sync_all();
}

void dns_server_write_json_one(const struct dns_server_binding *binding, struct json_writer *w)
{
	jw_obj_open(w);
	jw_key(w, "container");
	jw_str(w, binding->container_name);
	jw_key(w, "hosts_path");
	jw_str(w, binding->hosts_path);
	jw_obj_close(w);
}

/* Issue #81: uniform enumerator so the shared server-health prober can
 * walk this kind's registered servers exactly as it walks the others --
 * same shape ldap_server_list_containers() already had. */
/* Issue #83: how many records Cix is currently managing. Used to detect
 * the silent-failure state where records exist but no server is registered
 * to receive them -- exactly how the internal zone resolved nothing on a
 * real box for as long as it existed. */
int dns_record_count(void)
{
	int i, n = 0;

	for (i = 0; i < DNS_MAX_RECORDS; i++) {
		if (g_records[i].name[0] != '\0')
			n++;
	}
	return n;
}

int dns_server_list_containers(char out[][DNS_SERVER_NAME_MAX], int max)
{
	int i, n = 0;

	for (i = 0; i < DNS_SERVER_MAX && n < max; i++) {
		if (g_bindings[i].container_name[0] != '\0')
			snprintf(out[n++], DNS_SERVER_NAME_MAX, "%s", g_bindings[i].container_name);
	}
	return n;
}

void dns_server_write_json_list(struct json_writer *w)
{
	int i;

	jw_arr_open(w);
	for (i = 0; i < DNS_SERVER_MAX; i++) {
		if (g_bindings[i].container_name[0] != '\0')
			dns_server_write_json_one(&g_bindings[i], w);
	}
	jw_arr_close(w);
}

/* ---- ADR-0386: the names DHCP handed out ---- */

static struct dns_lease_name g_lease_raw[DNS_LEASE_NAMES_MAX];
static int g_lease_raw_count;

/* One DNS label, lower-cased into out; 0 when it is not one. */
static int lease_label(const char *in, char *out, size_t out_size)
{
	size_t i, n = strlen(in);

	if (n == 0 || n > 63 || n >= out_size || in[0] == '-' || in[n - 1] == '-')
		return 0;
	for (i = 0; i < n; i++) {
		char c = in[i];

		if (c >= 'A' && c <= 'Z')
			c = (char)(c - 'A' + 'a');
		if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-'))
			return 0;
		out[i] = c;
	}
	out[n] = '\0';
	return 1;
}

/* Kept as given and filtered at every render, so a record created or
 * deleted since is honoured at the next sync, not the next lease scan. */
void dns_lease_names_set(const struct dns_lease_name *v, int n)
{
	int i;

	g_lease_raw_count = 0;
	for (i = 0; i < n && g_lease_raw_count < DNS_LEASE_NAMES_MAX; i++)
		g_lease_raw[g_lease_raw_count++] = v[i];
	dns_leases_sync_all();
}

int dns_render_leases(char *out, size_t out_size)
{
	static char kept[DNS_LEASE_NAMES_MAX][64];
	size_t off = 0;
	int kept_count = 0;
	int i, k;

	if (out_size == 0)
		return -1;
	out[0] = '\0';
	for (i = 0; i < g_lease_raw_count; i++) {
		struct in_addr a;
		char ipstr[INET_ADDRSTRLEN];
		char label[64];
		int n, dup = 0;

		if (g_lease_raw[i].ip_be == 0 || !lease_label(g_lease_raw[i].name, label, sizeof(label)))
			continue;
		if (dns_record_find(label) != NULL)
			continue; /* a record or a container name wins */
		for (k = 0; k < kept_count; k++)
			if (strcmp(kept[k], label) == 0)
				dup = 1;
		if (dup)
			continue;
		snprintf(kept[kept_count++], sizeof(kept[0]), "%s", label);
		a.s_addr = g_lease_raw[i].ip_be;
		inet_ntop(AF_INET, &a, ipstr, sizeof(ipstr));
		n = snprintf(out + off, out_size - off, "%s %s\n", ipstr, label);
		if (n < 0 || (size_t)n >= out_size - off)
			return -1;
		off += (size_t)n;
	}
	return (int)off;
}

void dns_leases_sync_all(void)
{
	static char buf[DNS_LEASE_NAMES_MAX * (INET_ADDRSTRLEN + 66)];
	int n = dns_render_leases(buf, sizeof(buf));
	int i;

	if (n < 0)
		return;
	for (i = 0; i < DNS_SERVER_MAX; i++) {
		char full_path[DNS_SERVER_PATH_MAX + 32];
		struct registry_entry *entry;

		if (g_bindings[i].container_name[0] == '\0')
			continue;
		entry = registry_find(g_bindings[i].container_name);
		if (entry == NULL || !entry->running)
			continue;
		/* Host-side path, not the container's own id-mapped view (#269). */
		container_file_host_path(g_bindings[i].container_name, DNS_LEASES_FILE_PATH, full_path,
		                          sizeof(full_path));
		if (write_if_changed(full_path, buf, (size_t)n) <= 0)
			continue;
		container_reload(g_bindings[i].container_name); /* ADR-0384 */
	}
}
