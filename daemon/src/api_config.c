/*
 * Writing the running configuration back (ADR-0292).
 *
 * `GET /v1/config` (ADR-0206) renders one ordered document describing
 * everything this host is configured to do. These two endpoints are
 * the other direction: `POST /v1/config/diff` says what a supplied
 * document would change, and `POST /v1/config` changes it.
 *
 * ONE COMPUTATION, TWO ENDPOINTS. Both build the same plan through
 * build_plan(); the diff endpoint renders it and stops, the apply
 * endpoint renders it and runs it. Every applier takes a `dry_run`
 * flag and is called with it set while the plan is being built, so the
 * appliability an operator is shown comes from the same code that will
 * do the work, not from a second opinion about it.
 *
 * WHAT dry_run ACTUALLY PROVES, precisely, because overstating it
 * would be worse than not having it: it proves the document's SHAPE is
 * acceptable -- every field the section renders is present, no field
 * that is not, every type right, and no attempt to change a derived
 * value or a redacted secret. It does NOT prove the subsystem will
 * accept the VALUES: `siteconfig_set()` validates a domain suffix,
 * `resolv_set()` validates a dotted quad, `zswap_set()` writes kernel
 * parameters the kernel may refuse, and none of them offer a way to
 * ask without doing. So an apply can still fail after its plan
 * validated, and the response says per section exactly where it
 * stopped rather than claiming the whole thing was atomic.
 *
 * ONLY `replace` SECTIONS APPLY. The ConfigDocument schema declares,
 * per section, whether one setter replaces it outright (`replace`) or
 * whether applying it means creating, updating and deleting individual
 * live resources (`reconcile`). Reconcile is not implemented: a
 * supplied section in that mode with real changes refuses the WHOLE
 * request. Applying the appliable half of a document and reporting the
 * rest as skipped would leave a host in a state matching neither the
 * document nor what it had before.
 *
 * SECRETS ARE NOT SETTABLE HERE. The document renders a token or
 * password as a set/not-set boolean, never a value, so there is no
 * spelling of "set this secret" for it to carry. Every applier that
 * touches a setter with a secret parameter passes NULL, which those
 * setters define as "leave it alone" -- so changing a repo URL through
 * this document cannot silently clear the token that reaches it.
 */
#include "api_config.h"

#include "apiresp.h"
#include "api_network.h"
#include "api_storage.h"
#include "backupconfig.h"
#include "dhcp.h"
#include "diskrole.h"
#include "hostauth.h"
#include "kmod.h"
#include "kmodconfig.h"
#include "network.h"
#include "pkgpolicy.h"
#include "registry.h"
#include "syslogfwd.h"
#include "sysctlconfig.h"
#include "config.h"
#include "dns.h"
#include "json.h"
#include "jsondiff.h"
#include "ldap.h"
#include "ntp.h"
#include "pkg.h"
#include "pkgrepo.h"
#include "pkgsource.h"
#include "resolv.h"
#include "siteconfig.h"
#include "swap.h"
#include "trustanchor.h"
#include "zswap.h"
#include "wireless.h"
#include "quotamode.h"

#include "generated/cix_api.h"
#include "generated/config_sections.h"

#include <arpa/inet.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CFG_ERR_MAX 320


/* ---- reading fields out of a supplied section ---- */

static int need_object(const struct json_value *v, const char *what, char *err, size_t errsz)
{
	if (v == NULL || v->type != JSON_OBJECT) {
		snprintf(err, errsz, "%s must be a JSON object", what);
		return -1;
	}
	return 0;
}

static int need_string(const struct json_value *o, const char *k, const char **out, char *err,
                       size_t errsz)
{
	const struct json_value *v = json_object_get(o, k);

	if (v == NULL || v->type != JSON_STRING) {
		snprintf(err, errsz, "\"%s\" must be a string", k);
		return -1;
	}
	*out = v->u.string;
	return 0;
}

/*
 * A field the document renders as null when it is unset. NULL comes
 * back for null, which each caller maps onto whatever its own setter
 * spells "unset" -- they do not agree on that, so this does not guess.
 */
static int need_string_or_null(const struct json_value *o, const char *k, const char **out,
                               char *err, size_t errsz)
{
	const struct json_value *v = json_object_get(o, k);

	if (v != NULL && v->type == JSON_NULL) {
		*out = NULL;
		return 0;
	}
	return need_string(o, k, out, err, errsz);
}

static int need_bool(const struct json_value *o, const char *k, int *out, char *err, size_t errsz)
{
	const struct json_value *v = json_object_get(o, k);

	if (v == NULL || v->type != JSON_BOOL) {
		snprintf(err, errsz, "\"%s\" must be true or false", k);
		return -1;
	}
	*out = v->u.boolean;
	return 0;
}

static int need_int(const struct json_value *o, const char *k, long long *out, char *err,
                    size_t errsz)
{
	const struct json_value *v = json_object_get(o, k);

	if (v == NULL || v->type != JSON_NUMBER || v->u.number != (double)(long long)v->u.number) {
		snprintf(err, errsz, "\"%s\" must be a whole number", k);
		return -1;
	}
	*out = (long long)v->u.number;
	return 0;
}

/*
 * Reads an array of strings, borrowing the pointers from the parsed
 * tree (which outlives every use of them here).
 */
static int need_string_list(const struct json_value *arr, const char **out, int max, int *count,
                            const char *what, char *err, size_t errsz)
{
	size_t i;

	if (arr == NULL || arr->type != JSON_ARRAY) {
		snprintf(err, errsz, "%s must be an array of strings", what);
		return -1;
	}
	if ((int)arr->u.array.count > max) {
		snprintf(err, errsz, "%s holds at most %d entries, %d supplied", what, max,
		         (int)arr->u.array.count);
		return -1;
	}
	for (i = 0; i < arr->u.array.count; i++) {
		if (arr->u.array.items[i]->type != JSON_STRING) {
			snprintf(err, errsz, "%s[%d] must be a string", what, (int)i);
			return -1;
		}
		out[i] = arr->u.array.items[i]->u.string;
	}
	*count = (int)arr->u.array.count;
	return 0;
}

/*
 * A `replace` section is replaced, so it is supplied whole: every
 * field the document renders must be there, and nothing else may be.
 * The alternative -- treating an absent field as "leave it alone" --
 * would mean the document you fetch and the document you apply are
 * different languages, and a typo in a field name would silently
 * become "no change" instead of an error.
 */
static int require_whole_section(const struct json_value *live, const struct json_value *sup,
                                 const char *state_fields, char *err, size_t errsz)
{
	size_t i;

	if (need_object(sup, "a replace section", err, errsz) != 0)
		return -1;
	for (i = 0; i < live->u.object.count; i++) {
		/* An observed member is not something the sender chose, so
		 * requiring it back would make a hand-written document
		 * impossible and a stale one wrong. */
		if (jsondiff_field_listed(state_fields, live->u.object.keys[i]))
			continue;
		if (json_object_get(sup, live->u.object.keys[i]) == NULL) {
			snprintf(err, errsz,
			         "\"%s\" is missing -- this section is replaced whole, so send it "
			         "back with every field it renders", live->u.object.keys[i]);
			return -1;
		}
	}
	for (i = 0; i < sup->u.object.count; i++) {
		if (json_object_get(live, sup->u.object.keys[i]) == NULL) {
			snprintf(err, errsz, "\"%s\" is not a field of this section",
			         sup->u.object.keys[i]);
			return -1;
		}
	}
	return 0;
}

static int changed(const struct json_value *live, const struct json_value *sup, const char *field)
{
	return !jsondiff_equal(json_object_get(live, field), json_object_get(sup, field));
}

/*
 * ADR-0419 stage 1: a change is sent as its section's own operation,
 * through config_apply_run_op(), never as a setter call. The body is the
 * named fields of src that are present, copied as they are, so an
 * applier states exactly what it sends and nothing rides along. A NULL
 * fields sends no body (a DELETE).
 */
static int cfg_send_fields(const char *method, const char *path, const struct json_value *src,
                           const char *fields, char *err, size_t errsz)
{
	struct json_writer w;
	char key[64], *body;
	const char *p = fields;
	int rc;

	if (fields == NULL)
		return config_apply_run_op(method, path, NULL, err, errsz);
	jw_init(&w);
	jw_obj_open(&w);
	while (*p != '\0') {
		const char *e = strchr(p, ',');
		size_t n = e != NULL ? (size_t)(e - p) : strlen(p);
		const struct json_value *v;

		if (n >= sizeof(key)) {
			jw_free(&w);
			snprintf(err, errsz, "a field name is too long");
			return -1;
		}
		memcpy(key, p, n);
		key[n] = '\0';
		v = json_object_get(src, key);
		if (v != NULL) {
			jw_key(&w, key);
			jw_value(&w, v);
		}
		p += n;
		if (*p == ',')
			p++;
	}
	jw_obj_close(&w);
	body = strndup(w.buf != NULL ? w.buf : "{}", w.buf != NULL ? w.len : 2);
	jw_free(&w);
	if (body == NULL) {
		snprintf(err, errsz, "out of memory");
		return -1;
	}
	rc = config_apply_run_op(method, path, body, err, errsz);
	free(body);
	return rc;
}

/*
 * A name the document carries that becomes one path segment: it can
 * never be empty, a dot segment, or hold a character that ends or
 * escapes a segment, so it can only ever reach its own resource.
 */
static int cfg_segment_ok(const char *what, const char *name, char *err, size_t errsz)
{
	const char *p;

	if (name[0] == '\0' || strcmp(name, ".") == 0 || strcmp(name, "..") == 0)
		goto bad;
	for (p = name; *p != '\0'; p++)
		if (*p == '/' || *p == '?' || *p == '#' || *p == '%' || *p == '\\' ||
		    (unsigned char)*p <= ' ' || (unsigned char)*p == 0x7f)
			goto bad;
	return 0;
bad:
	snprintf(err, errsz, "%s \"%s\" cannot name one resource in a path", what, name);
	return -1;
}

/*
 * An operation's path with its one parameter filled in. `fmt` is that
 * operation's CIX_API_<operationId> (generated, one %s), so a path the
 * contract moves moves here too. Refused when the name is not one path
 * segment.
 */
static int cfg_named_path(char *out, size_t out_size, const char *fmt, const char *what,
                          const char *name, char *err, size_t errsz)
{
	if (cfg_segment_ok(what, name, err, errsz) != 0)
		return -1;
	if ((size_t)snprintf(out, out_size, fmt, name) >= out_size) {
		snprintf(err, errsz, "%s \"%s\" is too long", what, name);
		return -1;
	}
	return 0;
}

/* ---- the appliers, one per `replace` section ----
 *
 * Declared from the generated list, so a section the schema calls
 * `replace` with no function here does not link, and a function here
 * for a section the schema no longer calls `replace` is an unused
 * static -- an error under -Werror. The schema and this file cannot
 * drift apart in either direction.
 */
#define X(name)                                                                                \
	static int cfg_apply_##name(const struct json_value *live, const struct json_value *sup,   \
	                            const char *state_fields, int dry_run, char *err,              \
	                            size_t errsz);
CIX_CONFIG_SECTIONS_REPLACE(X)
#undef X

static int cfg_apply_site(const struct json_value *live, const struct json_value *sup,
                          const char *state_fields, int dry_run, char *err,
                          size_t errsz)
{
	const char *instance, *site, *domain;

	if (require_whole_section(live, sup, state_fields, err, errsz) != 0)
		return -1;
	if (need_string(sup, "instance_name", &instance, err, errsz) != 0 ||
	    need_string(sup, "site_name", &site, err, errsz) != 0 ||
	    need_string(sup, "domain_suffix", &domain, err, errsz) != 0)
		return -1;
	(void)instance;
	(void)site;
	(void)domain;
	if (dry_run)
		return 0;
	return cfg_send_fields("PUT", CIX_API_putSystemSite, sup, "instance_name,site_name,domain_suffix",
	                       err, errsz);
}

/*
 * The one section whose apply can cut the connection carrying it: a new
 * port or a disabled listener takes effect at once, as PUT
 * /v1/system/daemon-config does, because the change IS that operation
 * (#789). Only the changed fields are sent, in one request, so the PUT
 * judges the pair of enables together (never both off) and an unchanged
 * port is no rebind at all.
 */
static int cfg_apply_daemon(const struct json_value *live, const struct json_value *sup,
                            const char *state_fields, int dry_run, char *err,
                            size_t errsz)
{
	static const char *const fields[] = { "port", "https_port", "http_enabled",
		                              "https_enabled", "userns_default" };
	char send[96];
	long long port, https_port;
	int b;
	size_t i;

	if (require_whole_section(live, sup, state_fields, err, errsz) != 0)
		return -1;
	if (need_int(sup, "port", &port, err, errsz) != 0 ||
	    need_int(sup, "https_port", &https_port, err, errsz) != 0 ||
	    need_bool(sup, "http_enabled", &b, err, errsz) != 0 ||
	    need_bool(sup, "https_enabled", &b, err, errsz) != 0 ||
	    need_bool(sup, "userns_default", &b, err, errsz) != 0)
		return -1;
	if (port < 1 || port > 65535 || https_port < 1 || https_port > 65535) {
		snprintf(err, errsz, "a port must be between 1 and 65535");
		return -1;
	}
	if (dry_run)
		return 0;
	send[0] = '\0';
	for (i = 0; i < sizeof(fields) / sizeof(fields[0]); i++) {
		if (!changed(live, sup, fields[i]))
			continue;
		if (send[0] != '\0')
			strcat(send, ",");
		strcat(send, fields[i]);
	}
	if (send[0] == '\0')
		return 0;
	return cfg_send_fields("PUT", CIX_API_putDaemonConfig, sup, send, err, errsz);
}

static int cfg_apply_resolver(const struct json_value *live, const struct json_value *sup,
                              const char *state_fields, int dry_run, char *err,
                              size_t errsz)
{
	const char *ns[RESOLV_MAX_NAMESERVERS];
	int count = 0;

	if (require_whole_section(live, sup, state_fields, err, errsz) != 0)
		return -1;
	if (need_string_list(json_object_get(sup, "nameservers"), ns, RESOLV_MAX_NAMESERVERS, &count,
	                     "\"nameservers\"", err, errsz) != 0)
		return -1;
	if (dry_run)
		return 0;
	return cfg_send_fields("PUT", CIX_API_putSystemResolv, sup, "nameservers", err, errsz);
}

static int cfg_apply_time(const struct json_value *live, const struct json_value *sup,
                          const char *state_fields, int dry_run, char *err,
                          size_t errsz)
{
	const char *addrs[NTP_MAX_UPSTREAM];
	int count = 0;

	if (require_whole_section(live, sup, state_fields, err, errsz) != 0)
		return -1;
	if (need_string_list(json_object_get(sup, "upstream"), addrs, NTP_MAX_UPSTREAM, &count,
	                     "\"upstream\"", err, errsz) != 0)
		return -1;
	if (dry_run)
		return 0;
	return cfg_send_fields("PUT", CIX_API_putSystemNtp, sup, "upstream", err, errsz);
}

static int cfg_apply_zswap(const struct json_value *live, const struct json_value *sup,
                           const char *state_fields, int dry_run, char *err,
                           size_t errsz)
{
	const char *compressor;
	long long pct;
	int enabled;

	if (require_whole_section(live, sup, state_fields, err, errsz) != 0)
		return -1;
	/*
	 * `supported`, `kernel` and `available_compressors` are observed,
	 * declared as such in the schema, and therefore ignored rather
	 * than refused: this section used to reject a document fetched
	 * before its own last change, because the `kernel` mirror in it
	 * had gone stale (#471).
	 */
	if (need_bool(sup, "enabled", &enabled, err, errsz) != 0 ||
	    need_int(sup, "max_pool_percent", &pct, err, errsz) != 0 ||
	    need_string(sup, "compressor", &compressor, err, errsz) != 0)
		return -1;
	if (strlen(compressor) >= ZSWAP_COMPRESSOR_MAX) {
		snprintf(err, errsz, "\"compressor\" is too long");
		return -1;
	}
	(void)enabled;
	(void)pct;
	if (dry_run)
		return 0;
	return cfg_send_fields("PUT", CIX_API_setZswap, sup, "enabled,max_pool_percent,compressor",
	                       err, errsz);
}

static int cfg_apply_wireless(const struct json_value *live, const struct json_value *sup,
                              const char *state_fields, int dry_run, char *err,
                              size_t errsz)
{
	const char *country, *current;

	if (require_whole_section(live, sup, state_fields, err, errsz) != 0)
		return -1;
	/* `apply_error`, `kernel` and `radios` are observed (ADR-0354). */
	if (need_string_or_null(sup, "country", &country, err, errsz) != 0)
		return -1;
	if (country != NULL && !wireless_country_valid(country)) {
		snprintf(err, errsz, "\"country\" must be two upper-case letters, e.g. GB, or null");
		return -1;
	}
	/*
	 * An unchanged country sends nothing. The domain is global to the
	 * host, and a document replayed unchanged -- which every test of
	 * this endpoint does -- must not send one: from a daemon in the
	 * initial user namespace that would set the real host's.
	 */
	current = wireless_country();
	if ((country == NULL && current == NULL) ||
	    (country != NULL && current != NULL && strcmp(country, current) == 0))
		return 0;
	if (dry_run)
		return 0;
	return cfg_send_fields("PUT", CIX_API_setWireless, sup, "country", err, errsz);
}

/*
 * ADR-0359: the mode a btrfs cixd formats gets. Applying it changes no
 * existing filesystem; `filesystems` is observed, and a filesystem keeps
 * its mode for life.
 */
static int cfg_apply_storage_quota(const struct json_value *live, const struct json_value *sup,
                                   const char *state_fields, int dry_run, char *err,
                                   size_t errsz)
{
	const char *mode_s;
	enum quotamode mode;

	if (require_whole_section(live, sup, state_fields, err, errsz) != 0)
		return -1;
	if (need_string(sup, "mode", &mode_s, err, errsz) != 0)
		return -1;
	if (quotamode_parse(mode_s, &mode) != 0) {
		snprintf(err, errsz, "\"mode\" must be \"simple\" or \"full\"");
		return -1;
	}
	if (mode == quotamode_get() || dry_run)
		return 0;
	return cfg_send_fields("PUT", CIX_API_setStorageQuota, sup, "mode", err, errsz);
}

static int cfg_apply_swap(const struct json_value *live, const struct json_value *sup,
                          const char *state_fields, int dry_run, char *err,
                          size_t errsz)
{
	long long size_mb;
	int enabled;

	if (require_whole_section(live, sup, state_fields, err, errsz) != 0)
		return -1;
	/* `path` and `disk` are observed (the file's location, and the
	 * disk carrying it, which POST /v1/storage/roles decides). */
	if (need_bool(sup, "enabled", &enabled, err, errsz) != 0 ||
	    need_int(sup, "size_mb", &size_mb, err, errsz) != 0)
		return -1;
	/*
	 * There are only two operations behind this section, swap_enable()
	 * and swap_disable(), and neither resizes. So a size change with
	 * `enabled` staying put is refused HERE, by shape, where it can be
	 * described accurately -- rather than reaching swap_enable() on
	 * already-enabled swap and coming back ALREADY_ENABLED, which this
	 * function would then have reported as "no longer in the state
	 * this plan was computed from": a false diagnosis of a document
	 * that was perfectly current.
	 */
	/*
	 * Both branches measured on 192.168.15.95, 2026-09-15. The
	 * enabled branch was unreachable at first -- host swap could not
	 * be enabled on that host at all, because btrfs refuses a
	 * copy-on-write swapfile (#472) -- and was verified once that was
	 * fixed: a `size_mb` change against enabled swap is refused here
	 * with the message above, and the disable-then-enable it points at
	 * works through this same endpoint.
	 */
	if (!changed(live, sup, "enabled") && changed(live, sup, "size_mb")) {
		if (enabled)
			snprintf(err, errsz,
			         "\"size_mb\" cannot be changed while swap stays enabled -- "
			         "disable it and enable it again at the new size");
		else
			snprintf(err, errsz, "\"size_mb\" means nothing while swap is disabled");
		return -1;
	}
	(void)size_mb;
	if (dry_run)
		return 0;
	/* postSystemSwap enables at a size, deleteSystemSwap disables. A
	 * 409 from either means something else moved swap between the plan
	 * and the apply, and its own message says so. */
	if (enabled)
		return cfg_send_fields("POST", CIX_API_postSystemSwap, sup, "size_mb", err, errsz);
	return cfg_send_fields("DELETE", CIX_API_deleteSystemSwap, sup, NULL, err, errsz);
}

static int cfg_apply_backup(const struct json_value *live, const struct json_value *sup,
                            const char *state_fields, int dry_run, char *err,
                            size_t errsz)
{
	const char *disk;
	int enabled;

	if (require_whole_section(live, sup, state_fields, err, errsz) != 0)
		return -1;
	if (need_string_or_null(sup, "disk", &disk, err, errsz) != 0 ||
	    need_bool(sup, "enabled", &enabled, err, errsz) != 0)
		return -1;
	(void)disk;
	(void)enabled;
	if (dry_run)
		return 0;
	return cfg_send_fields("PUT", CIX_API_putBackupConfig, sup, "disk,enabled", err, errsz);
}

/*
 * Three groups of fields behind one section, each sent only when its
 * own fields moved. That matters beyond tidiness: a listener change
 * reloads a running directory server, so sending one for a document
 * that did not change a listener would restart a service for no reason.
 */
static int cfg_apply_ldap(const struct json_value *live, const struct json_value *sup,
                          const char *state_fields, int dry_run, char *err,
                          size_t errsz)
{
	const char *client_uri, *base_dn, *bind_dn;
	long long start_uid, start_gid, plain_port, tls_port;
	int client_tls, server_plaintext, server_tls;

	if (require_whole_section(live, sup, state_fields, err, errsz) != 0)
		return -1;
	if (need_int(sup, "start_uid", &start_uid, err, errsz) != 0 ||
	    need_int(sup, "start_gid", &start_gid, err, errsz) != 0 ||
	    need_string_or_null(sup, "client_uri", &client_uri, err, errsz) != 0 ||
	    need_string_or_null(sup, "base_dn", &base_dn, err, errsz) != 0 ||
	    need_string_or_null(sup, "bind_dn", &bind_dn, err, errsz) != 0 ||
	    need_bool(sup, "client_tls", &client_tls, err, errsz) != 0 ||
	    need_bool(sup, "server_plaintext", &server_plaintext, err, errsz) != 0 ||
	    need_int(sup, "server_plaintext_port", &plain_port, err, errsz) != 0 ||
	    need_bool(sup, "server_tls", &server_tls, err, errsz) != 0 ||
	    need_int(sup, "server_tls_port", &tls_port, err, errsz) != 0)
		return -1;
	if (start_uid <= 0 || start_gid <= 0) {
		snprintf(err, errsz, "\"start_uid\" and \"start_gid\" must be above zero");
		return -1;
	}
	if (dry_run)
		return 0;
	/*
	 * #783: the directory settings change through their own operation
	 * (PUT /v1/ldap/config, updateLdapConfig), as the caller, carrying
	 * only the groups of fields that changed, as the setters were
	 * called before. A field absent from that body is left unchanged,
	 * and "" clears one: the document spells an unset field as null,
	 * so a null here is a request to clear. The bind password is never
	 * in this document, so it is never in the body either.
	 */
	{
		struct json_writer w;
		int any = 0, rc;
		char *body;

		jw_init(&w);
		jw_obj_open(&w);
		if (changed(live, sup, "start_uid") || changed(live, sup, "start_gid")) {
			jw_key(&w, "start_uid");
			jw_int(&w, start_uid);
			jw_key(&w, "start_gid");
			jw_int(&w, start_gid);
			any = 1;
		}
		if (changed(live, sup, "client_uri") || changed(live, sup, "base_dn") ||
		    changed(live, sup, "bind_dn")) {
			jw_key(&w, "client_uri");
			jw_str(&w, client_uri == NULL ? "" : client_uri);
			jw_key(&w, "base_dn");
			jw_str(&w, base_dn == NULL ? "" : base_dn);
			jw_key(&w, "bind_dn");
			jw_str(&w, bind_dn == NULL ? "" : bind_dn);
			any = 1;
		}
		if (changed(live, sup, "client_tls") || changed(live, sup, "server_plaintext") ||
		    changed(live, sup, "server_plaintext_port") || changed(live, sup, "server_tls") ||
		    changed(live, sup, "server_tls_port")) {
			jw_key(&w, "client_tls");
			jw_bool(&w, client_tls);
			jw_key(&w, "server_plaintext");
			jw_bool(&w, server_plaintext);
			jw_key(&w, "server_plaintext_port");
			jw_int(&w, plain_port);
			jw_key(&w, "server_tls");
			jw_bool(&w, server_tls);
			jw_key(&w, "server_tls_port");
			jw_int(&w, tls_port);
			any = 1;
		}
		jw_obj_close(&w);
		if (!any) {
			jw_free(&w);
			return 0;
		}
		body = w.buf != NULL ? strndup(w.buf, w.len) : NULL;
		jw_free(&w);
		if (body == NULL) {
			snprintf(err, errsz, "out of memory");
			return -1;
		}
		rc = config_apply_run_op("PUT", CIX_API_updateLdapConfig, body, err, errsz);
		free(body);
		return rc;
	}
}

/*
 * The one `replace` section that is an array rather than an object: an
 * ordered list of addresses with a single setter behind it, which is
 * what `replace` means -- the object/array distinction is about shape,
 * not about how a section is written.
 */
static int cfg_apply_dns_forwarders(const struct json_value *live, const struct json_value *sup,
                                    const char *state_fields, int dry_run, char *err,
                                    size_t errsz)
{
	const char *ptrs[DNS_FORWARDERS_MAX];
	struct json_writer w;
	char *body;
	int count = 0;
	int i, rc;

	(void)live;
	(void)state_fields; /* a list of addresses has no observed members */
	if (need_string_list(sup, ptrs, DNS_FORWARDERS_MAX, &count, "dns_forwarders", err, errsz) !=
	    0)
		return -1;
	for (i = 0; i < count; i++) {
		if (strlen(ptrs[i]) >= DNS_FORWARDER_LEN) {
			snprintf(err, errsz, "dns_forwarders[%d] is too long", i);
			return -1;
		}
	}
	if (dry_run)
		return 0;
	/* The section is the bare list; its operation takes {"forwarders": [...]}. */
	jw_init(&w);
	jw_obj_open(&w);
	jw_key(&w, "forwarders");
	jw_value(&w, sup);
	jw_obj_close(&w);
	body = strndup(w.buf, w.len);
	jw_free(&w);
	if (body == NULL) {
		snprintf(err, errsz, "out of memory");
		return -1;
	}
	rc = config_apply_run_op("PUT", CIX_API_setDnsForwarders, body, err, errsz);
	free(body);
	return rc;
}


/* ---- reconcile: sections applied element by element ----
 *
 * ONE walk, and per section only the three things that differ: what
 * creating, updating and deleting ONE element means. Writing the walk
 * eleven times would be eleven chances to order it differently.
 *
 * WHAT THE DOCUMENT NAMES IS CREATED OR UPDATED; WHAT IT DOES NOT NAME
 * IS REMOVED. That is what `replace` already means for the sections a
 * single setter owns -- sending a shorter `resolver.nameservers` list
 * removes one -- and having element-wise sections mean something
 * different would make one endpoint speak two languages. The safety is
 * that `POST /v1/config/diff` shows every removal before anything runs,
 * not that removals are quietly skipped.
 *
 * Elements are paired by the identity key the schema declares, through
 * jsondiff_element_name(), and compared with jsondiff_equal_ignoring()
 * -- both the differ's own functions, so the pairing an operator saw in
 * the plan is the pairing that happens here.
 *
 * Creates and updates run BEFORE removals. A document that renames an
 * element is a removal and an addition; doing the addition first means
 * the service it describes is never absent in between.
 *
 * `dry_run` runs the same code with every mutating call skipped, the
 * same discipline the replace appliers use -- so what the plan reports
 * as appliable is what this function will attempt.
 */

typedef int (*cfg_elem_fn)(const struct json_value *el, int dry_run, char *err, size_t errsz);
typedef int (*cfg_elem_upd)(const struct json_value *live_el, const struct json_value *sup_el,
                            int dry_run, char *err, size_t errsz);

struct cfg_elem_ops {
	cfg_elem_fn create;
	/* NULL when the subsystem has no in-place update: a changed
	 * element is then removed and recreated, which is visible in the
	 * plan as exactly that. */
	cfg_elem_upd update;
	cfg_elem_fn remove;
};

static const struct json_value *find_named(const struct json_value *arr, const char *key,
                                           const char *name)
{
	char other[JSONDIFF_PATH_MAX];
	size_t i;

	for (i = 0; i < arr->u.array.count; i++) {
		if (jsondiff_element_name(arr->u.array.items[i], key, other, sizeof(other)) != 0)
			continue;
		if (strcmp(other, name) == 0)
			return arr->u.array.items[i];
	}
	return NULL;
}

static int reconcile_list(const struct json_value *live, const struct json_value *sup,
                          const char *key, const char *state_fields,
                          const struct cfg_elem_ops *ops, int dry_run, char *err, size_t errsz)
{
	char name[JSONDIFF_PATH_MAX];
	char other[JSONDIFF_PATH_MAX];
	size_t i, j;

	if (sup->type != JSON_ARRAY) {
		snprintf(err, errsz, "this section is a list");
		return -1;
	}
	/*
	 * Every element must be nameable, and no two may share a name --
	 * checked before anything runs, because a document that names the
	 * same element twice says two things about it and there is no
	 * defensible order in which to do both.
	 */
	for (i = 0; i < sup->u.array.count; i++) {
		if (jsondiff_element_name(sup->u.array.items[i], key, name, sizeof(name)) != 0) {
			snprintf(err, errsz, "element %d has no usable \"%s\"", (int)i, key);
			return -1;
		}
		for (j = 0; j < i; j++) {
			if (jsondiff_element_name(sup->u.array.items[j], key, other,
			                          sizeof(other)) == 0 &&
			    strcmp(name, other) == 0) {
				snprintf(err, errsz, "\"%s\" appears twice", name);
				return -1;
			}
		}
	}

	for (i = 0; i < sup->u.array.count; i++) {
		const struct json_value *el = sup->u.array.items[i];
		const struct json_value *cur;
		int same;

		(void)jsondiff_element_name(el, key, name, sizeof(name));
		cur = find_named(live, key, name);
		if (cur == NULL) {
			if (ops->create(el, dry_run, err, errsz) != 0)
				return -1;
			continue;
		}
		same = jsondiff_equal_ignoring(cur, el, state_fields);
		if (same < 0) {
			snprintf(err, errsz, "out of memory comparing \"%s\"", name);
			return -1;
		}
		if (same)
			continue;
		if (ops->update != NULL) {
			if (ops->update(cur, el, dry_run, err, errsz) != 0)
				return -1;
			continue;
		}
		if (ops->remove(cur, dry_run, err, errsz) != 0)
			return -1;
		if (ops->create(el, dry_run, err, errsz) != 0)
			return -1;
	}

	for (i = 0; i < live->u.array.count; i++) {
		const struct json_value *el = live->u.array.items[i];

		if (jsondiff_element_name(el, key, name, sizeof(name)) != 0)
			continue; /* nothing live that cannot be named can be matched */
		if (find_named(sup, key, name) != NULL)
			continue;
		if (ops->remove(el, dry_run, err, errsz) != 0)
			return -1;
	}
	return 0;
}

/* --- the per-section element operations --- */

/*
 * The five "this container provides this service" registrations. An
 * element is the container's name and nothing else the operator
 * chooses, so there is no update: a difference can only be in an
 * observed member, which is never compared.
 */
/*
 * ADR-0419 stage 1: registering is a POST of the element's container to
 * `create_op`'s path, and unregistering a DELETE of `delete_op`'s path,
 * each the section's own operation.
 */
#define CFG_REGISTRATION_OPS(section, field, create_op, delete_op, what)                                \
	static int cfg_##section##_create(const struct json_value *el, int dry_run, char *err,      \
	                                  size_t errsz)                                             \
	{                                                                                           \
		const char *name;                                                                      \
                                                                                                \
		if (need_string(el, field, &name, err, errsz) != 0 ||                                  \
		    cfg_segment_ok(what, name, err, errsz) != 0)                                       \
			return -1;                                                                         \
		if (dry_run)                                                                           \
			return 0;                                                                          \
		return cfg_send_fields("POST", CIX_API_##create_op, el, field, err, errsz);                     \
	}                                                                                           \
	static int cfg_##section##_remove(const struct json_value *el, int dry_run, char *err,      \
	                                  size_t errsz)                                             \
	{                                                                                           \
		const char *name;                                                                      \
		char path[320];                                                                        \
                                                                                                \
		if (need_string(el, field, &name, err, errsz) != 0 ||                                  \
		    cfg_named_path(path, sizeof(path), CIX_API_##delete_op, what, name, err, errsz) != 0)\
			return -1;                                                                         \
		if (dry_run)                                                                           \
			return 0;                                                                          \
		return cfg_send_fields("DELETE", path, el, NULL, err, errsz);                          \
	}

CFG_REGISTRATION_OPS(ntp_servers, "container", createNtpServer, deleteNtpServer,
                     "an NTP server")
CFG_REGISTRATION_OPS(syslog_targets, "container", createSyslogTarget, deleteSyslogTarget,
                     "a syslog target")
CFG_REGISTRATION_OPS(dhcp_servers, "container", registerDhcpServer, unregisterDhcpServer,
                     "a DHCP server")

static const struct cfg_elem_ops cfg_ops_ntp_servers = { cfg_ntp_servers_create, NULL,
                                                         cfg_ntp_servers_remove };
static const struct cfg_elem_ops cfg_ops_syslog_targets = { cfg_syslog_targets_create, NULL,
                                                            cfg_syslog_targets_remove };
static const struct cfg_elem_ops cfg_ops_dhcp_servers = { cfg_dhcp_servers_create, NULL,
                                                          cfg_dhcp_servers_remove };

/* ADR-0383: a DHCP relay carries the service that runs it, a settable
 * member, so a changed one is re-registered (no in-place update). */
static int cfg_dhcp_relays_create(const struct json_value *el, int dry_run, char *err,
                                  size_t errsz)
{
	const char *name;

	if (need_string(el, "container", &name, err, errsz) != 0 ||
	    cfg_segment_ok("a DHCP relay", name, err, errsz) != 0)
		return -1;
	if (dry_run)
		return 0;
	return cfg_send_fields("POST", CIX_API_registerDhcpRelay, el, "container,service", err, errsz);
}

static int cfg_dhcp_relays_remove(const struct json_value *el, int dry_run, char *err,
                                  size_t errsz)
{
	const char *name;
	char path[320];

	if (need_string(el, "container", &name, err, errsz) != 0 ||
	    cfg_named_path(path, sizeof(path), CIX_API_unregisterDhcpRelay, "a DHCP relay", name, err,
	                   errsz) != 0)
		return -1;
	if (dry_run)
		return 0;
	return cfg_send_fields("DELETE", path, el, NULL, err, errsz);
}

static const struct cfg_elem_ops cfg_ops_dhcp_relays = { cfg_dhcp_relays_create, NULL,
                                                         cfg_dhcp_relays_remove };

/* An LDAP server carries the path to the config it serves, so it has a
 * settable member and a difference is real. No in-place update exists,
 * so a changed one is re-registered. */
static int cfg_ldap_servers_create(const struct json_value *el, int dry_run, char *err,
                                   size_t errsz)
{
	const char *name, *config_path;

	if (need_string(el, "container", &name, err, errsz) != 0 ||
	    need_string(el, "config_path", &config_path, err, errsz) != 0 ||
	    cfg_segment_ok("an LDAP server", name, err, errsz) != 0)
		return -1;
	if (dry_run)
		return 0;
	return cfg_send_fields("POST", CIX_API_createLdapServer, el, "container,config_path", err, errsz);
}

static int cfg_ldap_servers_remove(const struct json_value *el, int dry_run, char *err,
                                   size_t errsz)
{
	const char *name;
	char path[320];

	if (need_string(el, "container", &name, err, errsz) != 0 ||
	    cfg_named_path(path, sizeof(path), CIX_API_deleteLdapServer, "an LDAP server", name, err,
	                   errsz) != 0)
		return -1;
	if (dry_run)
		return 0;
	return cfg_send_fields("DELETE", path, el, NULL, err, errsz);
}

static const struct cfg_elem_ops cfg_ops_ldap_servers = { cfg_ldap_servers_create, NULL,
                                                          cfg_ldap_servers_remove };

/*
 * A DNS server registration binds to the container's RUNNING process
 * (the daemon writes the hosts file through /proc/<pid>/root and
 * signals it), so this resolves the same pid/pidfd the REST handler
 * does and refuses a container that is not running -- the same refusal,
 * for the same reason.
 */
static int cfg_dns_servers_create(const struct json_value *el, int dry_run, char *err,
                                  size_t errsz)
{
	struct registry_entry *entry;
	const char *name, *hosts_path;

	if (need_string(el, "container", &name, err, errsz) != 0 ||
	    need_string(el, "hosts_path", &hosts_path, err, errsz) != 0)
		return -1;
	entry = registry_find(name);
	if (entry == NULL || !entry->running) {
		snprintf(err, errsz, "%s is not a running container", name);
		return -1;
	}
	if (cfg_segment_ok("a DNS server", name, err, errsz) != 0)
		return -1;
	if (dry_run)
		return 0;
	return cfg_send_fields("POST", CIX_API_createDnsServer, el, "container,hosts_path", err, errsz);
}

static int cfg_dns_servers_remove(const struct json_value *el, int dry_run, char *err,
                                  size_t errsz)
{
	const char *name;
	char path[320];

	if (need_string(el, "container", &name, err, errsz) != 0 ||
	    cfg_named_path(path, sizeof(path), CIX_API_deleteDnsServer, "a DNS server", name, err,
	                   errsz) != 0)
		return -1;
	if (dry_run)
		return 0;
	return cfg_send_fields("DELETE", path, el, NULL, err, errsz);
}

static const struct cfg_elem_ops cfg_ops_dns_servers = { cfg_dns_servers_create, NULL,
                                                         cfg_dns_servers_remove };

/* A persisted kernel parameter: setting is the same call for a new one
 * and a changed one. */
/*
 * A sysctl value renders as a STRING when it is one token and as an
 * ARRAY when it is a tuple -- `sysctl_value_write_json()` splits on
 * whitespace, so a real tuple-shaped parameter like
 * net.ipv4.tcp_wmem comes back as three strings. Both shapes have to
 * be accepted here or a document fetched from this very host would be
 * refused for a sysctl nobody edited. Joined back with single spaces,
 * which is what the subsystem stores.
 */
static int sysctl_value_text(const struct json_value *el, char *out, size_t out_size, char *err,
                             size_t errsz)
{
	const struct json_value *v = json_object_get(el, "value");
	size_t used = 0;
	size_t i;

	if (v != NULL && v->type == JSON_STRING) {
		if (snprintf(out, out_size, "%s", v->u.string) >= (int)out_size) {
			snprintf(err, errsz, "\"value\" is too long");
			return -1;
		}
		return 0;
	}
	if (v == NULL || v->type != JSON_ARRAY) {
		snprintf(err, errsz, "\"value\" must be a string, or an array of them for a "
		                     "tuple-shaped parameter");
		return -1;
	}
	out[0] = '\0';
	for (i = 0; i < v->u.array.count; i++) {
		int written;

		if (v->u.array.items[i]->type != JSON_STRING) {
			snprintf(err, errsz, "\"value\" must hold strings");
			return -1;
		}
		written = snprintf(out + used, out_size - used, "%s%s", used > 0 ? " " : "",
		                   v->u.array.items[i]->u.string);
		if (written < 0 || (size_t)written >= out_size - used) {
			snprintf(err, errsz, "\"value\" is too long");
			return -1;
		}
		used += (size_t)written;
	}
	return 0;
}

static int cfg_sysctl_create(const struct json_value *el, int dry_run, char *err, size_t errsz)
{
	char value[SYSCTL_VALUE_MAX];
	const char *key;

	struct json_writer w;
	char path[320], *body;
	int rc;

	if (need_string(el, "key", &key, err, errsz) != 0 ||
	    sysctl_value_text(el, value, sizeof(value), err, errsz) != 0 ||
	    cfg_named_path(path, sizeof(path), CIX_API_putSystemSysctl, "a sysctl key", key, err,
	                   errsz) != 0)
		return -1;
	if (dry_run)
		return 0;
	/* putSystemSysctl sets the kernel's value now and persists it, so
	 * an applied document is in force, not only saved. */
	jw_init(&w);
	jw_obj_open(&w);
	jw_key(&w, "value");
	jw_str(&w, value);
	jw_key(&w, "persist");
	jw_bool(&w, 1);
	jw_obj_close(&w);
	body = strndup(w.buf, w.len);
	jw_free(&w);
	if (body == NULL) {
		snprintf(err, errsz, "out of memory");
		return -1;
	}
	rc = config_apply_run_op("PUT", path, body, err, errsz);
	free(body);
	return rc;
}

static int cfg_sysctl_update(const struct json_value *live_el, const struct json_value *sup_el,
                             int dry_run, char *err, size_t errsz)
{
	(void)live_el;
	return cfg_sysctl_create(sup_el, dry_run, err, errsz);
}

static int cfg_sysctl_remove(const struct json_value *el, int dry_run, char *err, size_t errsz)
{
	const char *key;
	char path[320];

	if (need_string(el, "key", &key, err, errsz) != 0 ||
	    cfg_named_path(path, sizeof(path), CIX_API_deleteSystemSysctl, "a sysctl key", key, err,
	                   errsz) != 0)
		return -1;
	if (dry_run)
		return 0;
	return cfg_send_fields("DELETE", path, el, NULL, err, errsz);
}

static const struct cfg_elem_ops cfg_ops_sysctl = { cfg_sysctl_create, cfg_sysctl_update,
                                                    cfg_sysctl_remove };

/*
 * `default_options` renders as an OBJECT of parameter=value pairs
 * (`kmod_options_write_json()` splits the stored string on whitespace
 * and again on '='), so it has to be folded back into the "k=v k=v"
 * form the subsystem stores. Reading the renderer rather than assuming
 * a string is what caught this: a document fetched from this host
 * would otherwise have been refused for a module nobody edited.
 */
static int kmod_options_text(const struct json_value *el, char *out, size_t out_size, char *err,
                             size_t errsz)
{
	const struct json_value *v = json_object_get(el, "default_options");
	size_t used = 0;
	size_t i;

	out[0] = '\0';
	if (v == NULL || v->type != JSON_OBJECT) {
		snprintf(err, errsz, "\"default_options\" must be an object of parameter/value "
		                     "pairs");
		return -1;
	}
	for (i = 0; i < v->u.object.count; i++) {
		const char *val = json_as_string(v->u.object.values[i]);
		int written;

		if (val == NULL) {
			snprintf(err, errsz, "\"default_options.%s\" must be a string",
			         v->u.object.keys[i]);
			return -1;
		}
		written = snprintf(out + used, out_size - used, "%s%s=%s", used > 0 ? " " : "",
		                   v->u.object.keys[i], val);
		if (written < 0 || (size_t)written >= out_size - used) {
			snprintf(err, errsz, "\"default_options\" is too long");
			return -1;
		}
		used += (size_t)written;
	}
	return 0;
}

static int cfg_kernel_modules_create(const struct json_value *el, int dry_run, char *err,
                                     size_t errsz)
{
	char options[KMOD_OPTIONS_MAX];
	const struct json_value *jauto;
	const char *name;
	char path[320];

	if (need_string(el, "name", &name, err, errsz) != 0 ||
	    kmod_options_text(el, options, sizeof(options), err, errsz) != 0 ||
	    cfg_named_path(path, sizeof(path), CIX_API_putKmodConfig, "a module", name, err,
	                   errsz) != 0)
		return -1;
	jauto = json_object_get(el, "autoload");
	if (jauto == NULL || jauto->type != JSON_BOOL) {
		snprintf(err, errsz, "\"autoload\" must be true or false");
		return -1;
	}
	if (dry_run)
		return 0;
	return cfg_send_fields("PUT", path, el, "default_options,autoload", err, errsz);
}

static int cfg_kernel_modules_update(const struct json_value *live_el,
                                     const struct json_value *sup_el, int dry_run, char *err,
                                     size_t errsz)
{
	(void)live_el;
	return cfg_kernel_modules_create(sup_el, dry_run, err, errsz);
}

static int cfg_kernel_modules_remove(const struct json_value *el, int dry_run, char *err,
                                     size_t errsz)
{
	const char *name;
	char path[320];

	if (need_string(el, "name", &name, err, errsz) != 0 ||
	    cfg_named_path(path, sizeof(path), CIX_API_deleteKmodConfig, "a module", name, err,
	                   errsz) != 0)
		return -1;
	if (dry_run)
		return 0;
	return cfg_send_fields("DELETE", path, el, NULL, err, errsz);
}

static const struct cfg_elem_ops cfg_ops_kernel_modules = { cfg_kernel_modules_create,
                                                            cfg_kernel_modules_update,
                                                            cfg_kernel_modules_remove };

static int cfg_package_policies_create(const struct json_value *el, int dry_run, char *err,
                                       size_t errsz)
{
	enum pkg_policy_kind kind;
	const char *name, *policy, *version;
	char path[320];

	if (need_string(el, "name", &name, err, errsz) != 0 ||
	    need_string(el, "policy", &policy, err, errsz) != 0 ||
	    need_string_or_null(el, "version", &version, err, errsz) != 0 ||
	    cfg_named_path(path, sizeof(path), CIX_API_setPkgPolicy, "package", name, err, errsz) != 0)
		return -1;
	if (pkgpolicy_kind_parse(policy, &kind) != 0) {
		snprintf(err, errsz, "\"%s\" is not a package policy", policy);
		return -1;
	}
	if (dry_run)
		return 0;
	return cfg_send_fields("PUT", path, el, "policy,version", err, errsz);
}

static int cfg_package_policies_update(const struct json_value *live_el,
                                       const struct json_value *sup_el, int dry_run, char *err,
                                       size_t errsz)
{
	(void)live_el;
	return cfg_package_policies_create(sup_el, dry_run, err, errsz);
}

static int cfg_package_policies_remove(const struct json_value *el, int dry_run, char *err,
                                       size_t errsz)
{
	const char *name;
	char path[320];

	if (need_string(el, "name", &name, err, errsz) != 0 ||
	    cfg_named_path(path, sizeof(path), CIX_API_clearPkgPolicy, "package", name, err, errsz) != 0)
		return -1;
	if (dry_run)
		return 0;
	return cfg_send_fields("DELETE", path, el, NULL, err, errsz);
}

static const struct cfg_elem_ops cfg_ops_package_policies = { cfg_package_policies_create,
                                                              cfg_package_policies_update,
                                                              cfg_package_policies_remove };

/*
 * ADR-0324: one recipe source. Its token is a secret field (ADR-0419):
 * never in the document, reported as the observed marker token_set, and
 * set with PUT /v1/pkg/sources/{name}. build_plan() refuses a document
 * that carries a token, so nothing here sends one, a source added from
 * the document has none, and an update leaves the stored one as it is.
 */
static int cfg_package_sources_fields(const struct json_value *el, struct pkg_source *s,
                                      char *err, size_t errsz)
{
	const char *name, *url, *kind, *ref, *catalogue_key;
	int write, trust;

	if (need_string(el, "name", &name, err, errsz) != 0 ||
	    need_string(el, "url", &url, err, errsz) != 0 ||
	    need_string(el, "kind", &kind, err, errsz) != 0 ||
	    need_string(el, "ref", &ref, err, errsz) != 0 ||
	    need_bool(el, "write", &write, err, errsz) != 0 ||
	    need_bool(el, "trust_keys", &trust, err, errsz) != 0 ||
	    need_string(el, "catalogue_key", &catalogue_key, err, errsz) != 0)
		return -1;
	memset(s, 0, sizeof(*s));
	snprintf(s->name, sizeof(s->name), "%s", name);
	snprintf(s->url, sizeof(s->url), "%s", url);
	snprintf(s->kind, sizeof(s->kind), "%s", kind);
	snprintf(s->ref, sizeof(s->ref), "%s", ref);
	s->write = write;
	s->trust_keys = trust;
	snprintf(s->catalogue_key, sizeof(s->catalogue_key), "%s", catalogue_key);
	return 0;
}

static int cfg_package_sources_create(const struct json_value *el, int dry_run, char *err,
                                      size_t errsz)
{
	struct pkg_source s;

	if (cfg_package_sources_fields(el, &s, err, errsz) != 0)
		return -1;
	if (dry_run)
		return 0;
	return cfg_send_fields("POST", CIX_API_addPkgSource, el,
	                       "name,url,kind,ref,write,trust_keys,catalogue_key", err, errsz);
}

static int cfg_package_sources_update(const struct json_value *live_el,
                                      const struct json_value *sup_el, int dry_run, char *err,
                                      size_t errsz)
{
	struct pkg_source s;
	char path[320];

	(void)live_el;
	if (cfg_package_sources_fields(sup_el, &s, err, errsz) != 0 ||
	    cfg_named_path(path, sizeof(path), CIX_API_updatePkgSource, "source", s.name, err, errsz) != 0)
		return -1;
	if (dry_run)
		return 0;
	/* No token: the document never carries one, and absent keeps it. */
	return cfg_send_fields("PUT", path, sup_el, "url,kind,ref,write,trust_keys,catalogue_key",
	                       err, errsz);
}

static int cfg_package_sources_remove(const struct json_value *el, int dry_run, char *err,
                                      size_t errsz)
{
	const char *name;
	char path[320];

	if (need_string(el, "name", &name, err, errsz) != 0 ||
	    cfg_named_path(path, sizeof(path), CIX_API_deletePkgSource, "source", name, err, errsz) != 0)
		return -1;
	if (dry_run)
		return 0;
	return cfg_send_fields("DELETE", path, el, NULL, err, errsz);
}

static const struct cfg_elem_ops cfg_ops_package_sources = { cfg_package_sources_create,
                                                             cfg_package_sources_update,
                                                             cfg_package_sources_remove };

/*
 * ADR-0324 step B: one package repository, the same reconcile shape as
 * a recipe source, and the same secret token (ADR-0419), given with
 * PUT /v1/pkg/repositories/{name}.
 */
static int cfg_package_repositories_fields(const struct json_value *el, struct pkg_repository *r,
                                           char *err, size_t errsz)
{
	const char *name, *url;
	int push;

	if (need_string(el, "name", &name, err, errsz) != 0 ||
	    need_string(el, "url", &url, err, errsz) != 0 ||
	    need_bool(el, "push", &push, err, errsz) != 0)
		return -1;
	memset(r, 0, sizeof(*r));
	snprintf(r->name, sizeof(r->name), "%s", name);
	snprintf(r->url, sizeof(r->url), "%s", url);
	r->push = push;
	return 0;
}

static int cfg_package_repositories_create(const struct json_value *el, int dry_run, char *err,
                                           size_t errsz)
{
	struct pkg_repository r;

	if (cfg_package_repositories_fields(el, &r, err, errsz) != 0)
		return -1;
	if (dry_run)
		return 0;
	return cfg_send_fields("POST", CIX_API_addPkgRepository, el, "name,url,push", err, errsz);
}

static int cfg_package_repositories_update(const struct json_value *live_el,
                                           const struct json_value *sup_el, int dry_run,
                                           char *err, size_t errsz)
{
	struct pkg_repository r;
	char path[320];

	(void)live_el;
	if (cfg_package_repositories_fields(sup_el, &r, err, errsz) != 0 ||
	    cfg_named_path(path, sizeof(path), CIX_API_updatePkgRepository, "repository", r.name, err,
	                   errsz) != 0)
		return -1;
	if (dry_run)
		return 0;
	/* No token: the document never carries one, and absent keeps it. */
	return cfg_send_fields("PUT", path, sup_el, "url,push", err, errsz);
}

static int cfg_package_repositories_remove(const struct json_value *el, int dry_run, char *err,
                                           size_t errsz)
{
	const char *name;
	char path[320];

	if (need_string(el, "name", &name, err, errsz) != 0 ||
	    cfg_named_path(path, sizeof(path), CIX_API_deletePkgRepository, "repository", name, err,
	                   errsz) != 0)
		return -1;
	if (dry_run)
		return 0;
	return cfg_send_fields("DELETE", path, el, NULL, err, errsz);
}

static const struct cfg_elem_ops cfg_ops_package_repositories = {
	cfg_package_repositories_create, cfg_package_repositories_update,
	cfg_package_repositories_remove
};

static int cfg_disk_roles_create(const struct json_value *el, int dry_run, char *err, size_t errsz)
{
	const char *disk, *role;

	if (need_string(el, "disk_name", &disk, err, errsz) != 0 ||
	    need_string(el, "role", &role, err, errsz) != 0)
		return -1;
	if (dry_run)
		return 0;
	return cfg_send_fields("POST", CIX_API_createStorageRole, el, "disk_name,role", err, errsz);
}

static int cfg_disk_roles_remove(const struct json_value *el, int dry_run, char *err, size_t errsz)
{
	const char *disk;
	char path[320];

	if (need_string(el, "disk_name", &disk, err, errsz) != 0 ||
	    cfg_named_path(path, sizeof(path), CIX_API_deleteStorageRole, "a disk", disk, err, errsz) != 0)
		return -1;
	if (dry_run)
		return 0;
	return cfg_send_fields("DELETE", path, el, NULL, err, errsz);
}

/*
 * ADR-0350: an anchor is its certificate, so a create needs the pem and
 * nothing else, and the fingerprint the element names must be that
 * PEM's -- a document naming one certificate and carrying another is
 * refused rather than registering whichever the PEM is. No update: the
 * key is a hash of the content, so a changed certificate is a
 * different key, which reconcile_list() turns into a remove and a
 * create.
 */
static int cfg_trust_anchors_create(const struct json_value *el, int dry_run, char *err,
                                    size_t errsz)
{
	struct pkicrypto_anchor info;
	const char *pem, *fp;

	if (need_string(el, "fingerprint", &fp, err, errsz) != 0 ||
	    need_string(el, "pem", &pem, err, errsz) != 0)
		return -1;
	if (pkicrypto_anchor_inspect(pem, strlen(pem), &info, err, errsz) != 0)
		return -1;
	if (strcmp(info.fingerprint, fp) != 0) {
		snprintf(err, errsz, "trust anchor %.16s...: the pem is a different certificate (%.16s...)",
		         fp, info.fingerprint);
		return -1;
	}
	if (info.expired) {
		snprintf(err, errsz, "trust anchor %.16s...: the certificate has expired", fp);
		return -1;
	}
	if (dry_run)
		return 0;
	return cfg_send_fields("POST", CIX_API_addTrustAnchor, el, "pem", err, errsz);
}

static int cfg_trust_anchors_remove(const struct json_value *el, int dry_run, char *err,
                                    size_t errsz)
{
	const char *fp;
	char path[320];

	if (need_string(el, "fingerprint", &fp, err, errsz) != 0 ||
	    cfg_named_path(path, sizeof(path), CIX_API_removeTrustAnchor, "a trust anchor", fp,
	                   err, errsz) != 0)
		return -1;
	if (dry_run)
		return 0;
	return cfg_send_fields("DELETE", path, el, NULL, err, errsz);
}

static const struct cfg_elem_ops cfg_ops_trust_anchors = { cfg_trust_anchors_create, NULL,
                                                           cfg_trust_anchors_remove };

static const struct cfg_elem_ops cfg_ops_disk_roles = { cfg_disk_roles_create, NULL,
                                                        cfg_disk_roles_remove };

static int record_ip(const struct json_value *el, uint32_t *out, char *err, size_t errsz)
{
	struct in_addr a;
	const char *ip;

	if (need_string(el, "ip", &ip, err, errsz) != 0)
		return -1;
	if (inet_pton(AF_INET, ip, &a) != 1) {
		snprintf(err, errsz, "\"%s\" is not a dotted-quad IPv4 address", ip);
		return -1;
	}
	*out = (uint32_t)a.s_addr;
	return 0;
}

/*
 * `owner` is observed -- it records which container's lifecycle a
 * record is tied to, which only the creating container can establish.
 * A record created from this document belongs to the operator, so the
 * owner is NULL rather than anything copied out of the document.
 */
static int cfg_dns_records_create(const struct json_value *el, int dry_run, char *err,
                                  size_t errsz)
{
	const char *name;
	uint32_t ip;

	if (need_string(el, "name", &name, err, errsz) != 0 ||
	    record_ip(el, &ip, err, errsz) != 0 || cfg_segment_ok("record", name, err, errsz) != 0)
		return -1;
	if (dry_run)
		return 0;
	return cfg_send_fields("POST", CIX_API_createDnsRecord, el, "name,ip,ptr", err, errsz);
}

static int cfg_dns_records_update(const struct json_value *live_el,
                                  const struct json_value *sup_el, int dry_run, char *err,
                                  size_t errsz)
{
	const char *name;
	char path[320];
	uint32_t ip;

	(void)live_el;
	if (need_string(sup_el, "name", &name, err, errsz) != 0 ||
	    record_ip(sup_el, &ip, err, errsz) != 0 ||
	    cfg_named_path(path, sizeof(path), CIX_API_updateDnsRecord, "record", name, err, errsz) != 0)
		return -1;
	if (dry_run)
		return 0;
	return cfg_send_fields("PUT", path, sup_el, "ip,ptr", err, errsz);
}

static int cfg_dns_records_remove(const struct json_value *el, int dry_run, char *err,
                                  size_t errsz)
{
	const char *name;
	char path[320];

	if (need_string(el, "name", &name, err, errsz) != 0 ||
	    cfg_named_path(path, sizeof(path), CIX_API_deleteDnsRecord, "record", name, err, errsz) != 0)
		return -1;
	if (dry_run)
		return 0;
	return cfg_send_fields("DELETE", path, el, NULL, err, errsz);
}

static const struct cfg_elem_ops cfg_ops_dns_records = { cfg_dns_records_create,
                                                         cfg_dns_records_update,
                                                         cfg_dns_records_remove };

/*
 * #783: a name that becomes a path segment is only the characters an
 * LDAP name may hold, so it can never reach a different operation.
 */
static int cfg_path_name_ok(const char *name, char *err, size_t errsz)
{
	const char *p;

	if (name[0] == '\0') {
		snprintf(err, errsz, "a name is empty");
		return -1;
	}
	for (p = name; *p != '\0'; p++) {
		if (!((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') ||
		      (*p >= '0' && *p <= '9') || *p == '.' || *p == '_' || *p == '-')) {
			snprintf(err, errsz, "the name \"%s\" holds a character no group name may", name);
			return -1;
		}
	}
	return 0;
}

/* The body POST /v1/ldap/groups and PUT /v1/ldap/groups/{name} take. */
static char *cfg_group_body(const char *name, long long gid)
{
	struct json_writer w;
	char *out;

	jw_init(&w);
	jw_obj_open(&w);
	jw_key(&w, "name");
	jw_str(&w, name);
	jw_key(&w, "gidnumber");
	jw_int(&w, gid);
	jw_obj_close(&w);
	out = w.buf != NULL ? strndup(w.buf, w.len) : NULL;
	jw_free(&w);
	return out;
}

/*
 * #783: a group changes through its own operation (createLdapGroup,
 * updateLdapGroup, deleteLdapGroup), as the caller, so every refusal
 * those endpoints make -- an app password writing identities
 * (ADR-0370, ADR-0411), a protected group (ADR-0413), the last group
 * granting identity:write -- holds for an apply too. It used to call
 * ldap_group_create()/_update()/_delete() directly and skip them all.
 */
static int cfg_ldap_groups_create(const struct json_value *el, int dry_run, char *err,
                                  size_t errsz)
{
	const char *name;
	long long gid;
	char *body;
	int rc;

	if (need_string(el, "name", &name, err, errsz) != 0 ||
	    need_int(el, "gidnumber", &gid, err, errsz) != 0 ||
	    cfg_path_name_ok(name, err, errsz) != 0)
		return -1;
	if (dry_run)
		return 0;
	body = cfg_group_body(name, gid);
	if (body == NULL) {
		snprintf(err, errsz, "out of memory");
		return -1;
	}
	rc = config_apply_run_op("POST", CIX_API_createLdapGroup, body, err, errsz);
	free(body);
	return rc;
}

static int cfg_ldap_groups_update(const struct json_value *live_el,
                                  const struct json_value *sup_el, int dry_run, char *err,
                                  size_t errsz)
{
	const char *name;
	long long gid;
	char path[256];
	char *body;
	int rc;

	(void)live_el;
	if (need_string(sup_el, "name", &name, err, errsz) != 0 ||
	    need_int(sup_el, "gidnumber", &gid, err, errsz) != 0 ||
	    cfg_path_name_ok(name, err, errsz) != 0)
		return -1;
	if (dry_run)
		return 0;
	/* The name is the identity this element was matched by, so it is
	 * never the thing being changed here -- a renamed group is an
	 * addition and a removal, which is what the plan shows. */
	snprintf(path, sizeof(path), CIX_API_updateLdapGroup, name);
	body = cfg_group_body(name, gid);
	if (body == NULL) {
		snprintf(err, errsz, "out of memory");
		return -1;
	}
	rc = config_apply_run_op("PUT", path, body, err, errsz);
	free(body);
	return rc;
}

static int cfg_ldap_groups_remove(const struct json_value *el, int dry_run, char *err,
                                  size_t errsz)
{
	const char *name;
	char path[256];

	if (need_string(el, "name", &name, err, errsz) != 0 ||
	    cfg_path_name_ok(name, err, errsz) != 0)
		return -1;
	if (dry_run)
		return 0;
	snprintf(path, sizeof(path), CIX_API_deleteLdapGroup, name);
	return config_apply_run_op("DELETE", path, NULL, err, errsz);
}

static const struct cfg_elem_ops cfg_ops_ldap_groups = { cfg_ldap_groups_create,
                                                         cfg_ldap_groups_update,
                                                         cfg_ldap_groups_remove };

/*
 * ADR-0419: directory users, declared (the owner, 2026-12-21), after
 * ldap_groups, which a user's groups name. Each change is the user's
 * own operation, as the caller, so every refusal those make holds here:
 * an app password writing identities (ADR-0370, ADR-0411), an owner's
 * account (ADR-0412), a protected group's member (ADR-0413), and the
 * last user holding identity:write (#370, #541).
 *
 * The password is a secret: the document reports password_set and never
 * carries a password, so a user an apply creates has none and cannot
 * bind until one is set through its own operation (#784). An update is
 * the full-record PUT with every field but the password, which that PUT
 * keeps when it is absent, so the password and every app password
 * survive it. A renamed user is a removal and an addition, which loses
 * both; the plan shows it as such.
 *
 * An account a container owns (ADR-0389's ldap_provision) is made and
 * removed with that container. The operations cannot make one, and
 * deleting it would take a running container's search account, so the
 * applier creates, changes or removes none of them: the plan refuses,
 * naming the container. One the document leaves as it is, is untouched.
 */
#define CFG_LDAP_USER_FIELDS                                                                \
	"name,uidnumber,primarygroup,secondary_groups,givenname,sn,mail,loginshell,"         \
	"homedirectory,ssh_public_key,can_search,disabled"

static int cfg_ldap_user_owned(const struct json_value *el, const char *name, char *err,
                               size_t errsz)
{
	const char *owner = json_as_string(json_object_get(el, "owner"));

	if (owner == NULL || owner[0] == '\0')
		return 0;
	snprintf(err, errsz,
	         "user \"%s\" is container \"%s\"'s own account (ADR-0389): it is made and "
	         "removed with that container, never by a configuration document",
	         name, owner);
	return -1;
}

/* The plan asks the operation's own last-holder check (#370), against
 * the record the element proposes; the operation asks it again when it
 * runs, since earlier changes in the same apply may have moved it. */
static int cfg_ldap_user_keeps_grantor(const char *name, const struct json_value *el,
                                       int deleting, char *err, size_t errsz)
{
	int secondary[LDAP_USER_MAX_SECONDARY_GROUPS], n = 0, disabled = 0;
	long long primary = 0;

	if (!deleting) {
		const struct json_value *sg = json_object_get(el, "secondary_groups");
		size_t k;

		if (need_int(el, "primarygroup", &primary, err, errsz) != 0 ||
		    need_bool(el, "disabled", &disabled, err, errsz) != 0)
			return -1;
		if (sg == NULL || sg->type != JSON_ARRAY ||
		    sg->u.array.count > LDAP_USER_MAX_SECONDARY_GROUPS) {
			snprintf(err, errsz, "user \"%s\": secondary_groups must be a list of at most %d "
			         "group numbers", name, LDAP_USER_MAX_SECONDARY_GROUPS);
			return -1;
		}
		for (k = 0; k < sg->u.array.count; k++)
			secondary[n++] = (int)json_as_number(sg->u.array.items[k]);
	}
	if (hostauth_user_change_keeps_grantor(name, (int)primary, secondary, n, disabled,
	                                       deleting))
		return 0;
	snprintf(err, errsz,
	         "user \"%s\" is the only user holding identity:write -- %s it would turn off "
	         "authentication for the whole API; grant it to another user first (#370)",
	         name, deleting ? "removing" : "disabling or regrouping");
	return -1;
}

static int cfg_ldap_users_create(const struct json_value *el, int dry_run, char *err,
                                 size_t errsz)
{
	const char *name;

	if (need_string(el, "name", &name, err, errsz) != 0 ||
	    cfg_path_name_ok(name, err, errsz) != 0 || cfg_ldap_user_owned(el, name, err, errsz) != 0)
		return -1;
	if (dry_run)
		return 0;
	return cfg_send_fields("POST", CIX_API_createLdapUser, el, CFG_LDAP_USER_FIELDS, err,
	                       errsz);
}

static int cfg_ldap_users_update(const struct json_value *live_el,
                                 const struct json_value *sup_el, int dry_run, char *err,
                                 size_t errsz)
{
	const char *name;
	char path[256];

	if (need_string(sup_el, "name", &name, err, errsz) != 0 ||
	    cfg_path_name_ok(name, err, errsz) != 0 ||
	    cfg_ldap_user_owned(live_el, name, err, errsz) != 0)
		return -1;
	if (dry_run)
		return cfg_ldap_user_keeps_grantor(name, sup_el, 0, err, errsz);
	snprintf(path, sizeof(path), CIX_API_updateLdapUser, name);
	return cfg_send_fields("PUT", path, sup_el, CFG_LDAP_USER_FIELDS, err, errsz);
}

static int cfg_ldap_users_remove(const struct json_value *el, int dry_run, char *err,
                                 size_t errsz)
{
	const char *name;
	char path[256];

	if (need_string(el, "name", &name, err, errsz) != 0 ||
	    cfg_path_name_ok(name, err, errsz) != 0 || cfg_ldap_user_owned(el, name, err, errsz) != 0)
		return -1;
	if (dry_run)
		return cfg_ldap_user_keeps_grantor(name, el, 1, err, errsz);
	snprintf(path, sizeof(path), CIX_API_deleteLdapUser, name);
	return config_apply_run_op("DELETE", path, NULL, err, errsz);
}

static const struct cfg_elem_ops cfg_ops_ldap_users = { cfg_ldap_users_create,
                                                        cfg_ldap_users_update,
                                                        cfg_ldap_users_remove };

/*
 * ADR-0419: the routes this host keeps (ADR-0387). A route is its
 * destination, prefix and gateway -- the section's key -- so there is
 * no update: a changed gateway is a new route and the old one's
 * removal, and reconcile_list() adds before it removes. The kernel
 * holds the new route beside the old one, so the old one's removal
 * leaves a route behind and the delete's guard does not refuse it.
 *
 * Both run POST and DELETE /v1/system/routes as the caller, so the
 * delete's guard (a removal that would cut off the caller is a 409)
 * meets an apply exactly as it meets the endpoint. `force` is the
 * apply's own ?force=true, the owner's choice of 2026-12-21.
 */
static int g_cfg_force; /* this apply's ?force=true; set only by handle_config_apply() */

static int cfg_route_fields(const struct json_value *el, char *err, size_t errsz)
{
	const char *dest, *gateway;
	long long prefix;
	struct in_addr a;

	if (need_string(el, "dest", &dest, err, errsz) != 0 ||
	    need_int(el, "prefix", &prefix, err, errsz) != 0 ||
	    need_string_or_null(el, "gateway", &gateway, err, errsz) != 0)
		return -1;
	if (prefix < 0 || prefix > 32) {
		snprintf(err, errsz, "\"prefix\" must be 0-32");
		return -1;
	}
	if (inet_pton(AF_INET, dest, &a) != 1 ||
	    (gateway != NULL && inet_pton(AF_INET, gateway, &a) != 1)) {
		snprintf(err, errsz, "a route's dest and gateway are dotted-quad IPv4 addresses");
		return -1;
	}
	return 0;
}

static int cfg_routes_create(const struct json_value *el, int dry_run, char *err, size_t errsz)
{
	if (cfg_route_fields(el, err, errsz) != 0)
		return -1;
	if (dry_run)
		return 0;
	return cfg_send_fields("POST", CIX_API_postSystemRoute, el, "dest,prefix,gateway", err,
	                       errsz);
}

static int cfg_routes_remove(const struct json_value *el, int dry_run, char *err, size_t errsz)
{
	struct json_writer w;
	char *body;
	int rc;

	if (cfg_route_fields(el, err, errsz) != 0)
		return -1;
	if (dry_run)
		return 0;
	jw_init(&w);
	jw_obj_open(&w);
	jw_key(&w, "dest");
	jw_value(&w, json_object_get(el, "dest"));
	jw_key(&w, "prefix");
	jw_value(&w, json_object_get(el, "prefix"));
	jw_key(&w, "gateway");
	jw_value(&w, json_object_get(el, "gateway"));
	if (g_cfg_force) {
		jw_key(&w, "force");
		jw_bool(&w, 1);
	}
	jw_obj_close(&w);
	body = w.buf != NULL ? strndup(w.buf, w.len) : NULL;
	jw_free(&w);
	if (body == NULL) {
		snprintf(err, errsz, "out of memory");
		return -1;
	}
	rc = config_apply_run_op("DELETE", CIX_API_deleteSystemRoute, body, err, errsz);
	free(body);
	return rc;
}

static const struct cfg_elem_ops cfg_ops_routes = { cfg_routes_create, NULL, cfg_routes_remove };

/*
 * ADR-0419: networks, declared (the owner, 2026-12-21). A network is
 * its name; its subnet, prefix and host address are what its bridge
 * and every attached container's address are built on, and no operation
 * changes them, so a document that changes one is refused at plan time
 * naming the field, never applied by removing and recreating the
 * network. What can change is the allocation window (updateNetwork)
 * and the attached interfaces (attach/detachNetworkInterface), and
 * create and update share one converge of both, so a create stopped
 * halfway is finished by the next apply.
 *
 * The document carries the window as host parts, as the network read
 * reports it; updateNetwork takes dotted addresses. cfg_network_host()
 * is the one conversion, from the element's own subnet.
 *
 * A removal is decided by network_delete_verdict(), the delete's own
 * check, so the management network or one a container uses is blocked
 * in the plan rather than refused after earlier sections have applied.
 * An interface moving between two networks is attached to the second
 * while the first still holds it, and that attach is refused: move one
 * in two applies.
 */
static int cfg_network_fields(const struct json_value *el, const char **name, char *err,
                              size_t errsz)
{
	const char *subnet, *address;
	const struct json_value *ifs;
	long long prefix;
	struct in_addr a;
	size_t i;

	if (need_string(el, "name", name, err, errsz) != 0 ||
	    need_string(el, "subnet", &subnet, err, errsz) != 0 ||
	    need_int(el, "prefix_len", &prefix, err, errsz) != 0 ||
	    need_string_or_null(el, "address", &address, err, errsz) != 0)
		return -1;
	if (inet_pton(AF_INET, subnet, &a) != 1 ||
	    (address != NULL && inet_pton(AF_INET, address, &a) != 1)) {
		snprintf(err, errsz, "network \"%s\": subnet and address are dotted-quad IPv4", *name);
		return -1;
	}
	ifs = json_object_get(el, "interfaces");
	if (ifs != NULL && ifs->type != JSON_ARRAY) {
		snprintf(err, errsz, "network \"%s\": \"interfaces\" must be a list", *name);
		return -1;
	}
	for (i = 0; ifs != NULL && i < ifs->u.array.count; i++) {
		const char *ifname;
		long long vlan;

		if (need_object(ifs->u.array.items[i], "an interface", err, errsz) != 0 ||
		    need_string(ifs->u.array.items[i], "ifname", &ifname, err, errsz) != 0 ||
		    need_int(ifs->u.array.items[i], "vlan_id", &vlan, err, errsz) != 0)
			return -1;
	}
	return 0;
}

/* A window bound, host part to dotted address within the element's own
 * subnet; null stays null. 0, or -1 with err set. */
static int cfg_network_host(const struct json_value *el, const char *field, char *out,
                            size_t out_size, int *is_null, char *err, size_t errsz)
{
	const struct json_value *v = json_object_get(el, field);
	struct in_addr a;
	long long host, prefix;

	*is_null = v == NULL || v->type == JSON_NULL;
	if (*is_null)
		return 0;
	if (need_int(el, field, &host, err, errsz) != 0 ||
	    need_int(el, "prefix_len", &prefix, err, errsz) != 0)
		return -1;
	if (prefix < 1 || prefix > 32 || host < 0 ||
	    (unsigned long long)host >= (1ull << (32 - prefix)) ||
	    inet_pton(AF_INET, json_as_string(json_object_get(el, "subnet")), &a) != 1) {
		snprintf(err, errsz, "\"%s\" is not a host part of this network's subnet", field);
		return -1;
	}
	a.s_addr = htonl(ntohl(a.s_addr) + (uint32_t)host);
	if (inet_ntop(AF_INET, &a, out, (socklen_t)out_size) == NULL) {
		snprintf(err, errsz, "\"%s\" could not be written as an address", field);
		return -1;
	}
	return 0;
}

static int cfg_network_has_interface(const struct json_value *el, const struct json_value *itf)
{
	const struct json_value *ifs = json_object_get(el, "interfaces");
	size_t i;

	for (i = 0; ifs != NULL && ifs->type == JSON_ARRAY && i < ifs->u.array.count; i++)
		if (jsondiff_equal(ifs->u.array.items[i], itf))
			return 1;
	return 0;
}

/* The window, then the interfaces: detaches before attaches, so an
 * interface re-attached with another VLAN is free when it is attached. */
static int cfg_network_converge(const struct json_value *cur, const struct json_value *el,
                                const char *name, int dry_run, char *err, size_t errsz)
{
	const struct json_value *ifs;
	char path[320], start[INET_ADDRSTRLEN], end[INET_ADDRSTRLEN];
	int start_null, end_null;
	size_t i;

	if (cfg_network_host(el, "alloc_start_host", start, sizeof(start), &start_null, err,
	                     errsz) != 0 ||
	    cfg_network_host(el, "alloc_end_host", end, sizeof(end), &end_null, err, errsz) != 0)
		return -1;
	if (dry_run)
		return 0;
	if (cur == NULL ? !(start_null && end_null)
	                : changed(cur, el, "alloc_start_host") || changed(cur, el, "alloc_end_host")) {
		struct json_writer w;
		char *body;
		int rc;

		if (cfg_named_path(path, sizeof(path), CIX_API_updateNetwork, "network", name, err,
		                   errsz) != 0)
			return -1;
		jw_init(&w);
		jw_obj_open(&w);
		jw_key(&w, "alloc_start");
		if (start_null)
			jw_null(&w);
		else
			jw_str(&w, start);
		jw_key(&w, "alloc_end");
		if (end_null)
			jw_null(&w);
		else
			jw_str(&w, end);
		jw_obj_close(&w);
		body = w.buf != NULL ? strndup(w.buf, w.len) : NULL;
		jw_free(&w);
		if (body == NULL) {
			snprintf(err, errsz, "out of memory");
			return -1;
		}
		rc = config_apply_run_op("PUT", path, body, err, errsz);
		free(body);
		if (rc != 0)
			return -1;
	}
	ifs = cur != NULL ? json_object_get(cur, "interfaces") : NULL;
	for (i = 0; ifs != NULL && ifs->type == JSON_ARRAY && i < ifs->u.array.count; i++) {
		const struct json_value *itf = ifs->u.array.items[i];
		const char *ifname = json_as_string(json_object_get(itf, "ifname"));

		if (cfg_network_has_interface(el, itf))
			continue;
		if (ifname == NULL || cfg_segment_ok("interface", ifname, err, errsz) != 0 ||
		    cfg_segment_ok("network", name, err, errsz) != 0)
			return -1;
		if ((size_t)snprintf(path, sizeof(path), CIX_API_detachNetworkInterface, name,
		                     ifname) >= sizeof(path)) {
			snprintf(err, errsz, "interface \"%s\" is too long", ifname);
			return -1;
		}
		if (config_apply_run_op("DELETE", path, NULL, err, errsz) != 0)
			return -1;
	}
	ifs = json_object_get(el, "interfaces");
	for (i = 0; ifs != NULL && ifs->type == JSON_ARRAY && i < ifs->u.array.count; i++) {
		const struct json_value *itf = ifs->u.array.items[i];

		if (cur != NULL && cfg_network_has_interface(cur, itf))
			continue;
		if (cfg_named_path(path, sizeof(path), CIX_API_attachNetworkInterface, "network", name,
		                   err, errsz) != 0 ||
		    cfg_send_fields("POST", path, itf, "ifname,vlan_id", err, errsz) != 0)
			return -1;
	}
	return 0;
}

static int cfg_networks_create(const struct json_value *el, int dry_run, char *err, size_t errsz)
{
	const char *name;

	if (cfg_network_fields(el, &name, err, errsz) != 0 ||
	    cfg_segment_ok("network", name, err, errsz) != 0)
		return -1;
	if (!dry_run) {
		/* An absent address is an L2 network; null is how the read
		 * says so, and the create takes it as absent. */
		const char *fields = json_object_get(el, "address") != NULL &&
		                             json_object_get(el, "address")->type == JSON_STRING
		                         ? "name,subnet,prefix_len,address"
		                         : "name,subnet,prefix_len";

		if (cfg_send_fields("POST", CIX_API_createNetwork, el, fields, err, errsz) != 0)
			return -1;
	}
	return cfg_network_converge(NULL, el, name, dry_run, err, errsz);
}

static int cfg_networks_update(const struct json_value *live_el, const struct json_value *sup_el,
                               int dry_run, char *err, size_t errsz)
{
	static const char *const fixed[] = { "subnet", "prefix_len", "address" };
	const char *name;
	size_t i;

	if (cfg_network_fields(sup_el, &name, err, errsz) != 0)
		return -1;
	for (i = 0; i < sizeof(fixed) / sizeof(fixed[0]); i++)
		if (changed(live_el, sup_el, fixed[i])) {
			snprintf(err, errsz,
			         "network \"%s\": its %s cannot change -- a network's subnet, prefix "
			         "and address are what its bridge and its containers' addresses are "
			         "built on, and no operation changes them",
			         name, fixed[i]);
			return -1;
		}
	return cfg_network_converge(live_el, sup_el, name, dry_run, err, errsz);
}

static int cfg_networks_remove(const struct json_value *el, int dry_run, char *err, size_t errsz)
{
	const char *name, *why;
	char path[320];
	enum network_error v;

	if (need_string(el, "name", &name, err, errsz) != 0 ||
	    cfg_named_path(path, sizeof(path), CIX_API_deleteNetwork, "network", name, err, errsz) != 0)
		return -1;
	v = network_delete_verdict(name);
	if (v != NETWORK_OK && v != NETWORK_ERR_NOT_FOUND) {
		(void)network_error_to_status(v, &why);
		snprintf(err, errsz, "network \"%s\" cannot be removed: %s", name, why);
		return -1;
	}
	if (dry_run)
		return 0;
	return config_apply_run_op("DELETE", path, NULL, err, errsz);
}

static const struct cfg_elem_ops cfg_ops_networks = { cfg_networks_create, cfg_networks_update,
                                                      cfg_networks_remove };

/*
 * ADR-0419: DHCP, declared (the owner, 2026-12-21), as two keyed lists
 * in place of one `dhcp` object, so the one reconcile walk applies it.
 *
 * A range is its network. setDhcpNetwork both creates and updates one,
 * so create and update send the same PUT with every field the document
 * holds; null clears a field there (the range's start and end and the
 * router), which is how a document says one is unset. A change restarts
 * the servers whose rendered configuration it changes, one member of a
 * pair at a time (ADR-0385), as the operation always has.
 *
 * A reservation is its MAC. There is no update operation, so a changed
 * address or hostname is removed and added again; a null hostname is
 * left out of the add, which is how the add says "none".
 */
#define CFG_DHCP_RANGE_FIELDS \
	"enabled,range_start,range_end,lease_seconds,servers,relays,router,dns_servers"

static int cfg_dhcp_range_put(const struct json_value *el, int dry_run, char *err, size_t errsz)
{
	const char *network;
	char path[320];

	if (need_string(el, "network", &network, err, errsz) != 0 ||
	    cfg_named_path(path, sizeof(path), CIX_API_setDhcpNetwork, "network", network, err,
	                   errsz) != 0)
		return -1;
	if (dry_run)
		return 0;
	return cfg_send_fields("PUT", path, el, CFG_DHCP_RANGE_FIELDS, err, errsz);
}

static int cfg_dhcp_ranges_create(const struct json_value *el, int dry_run, char *err,
                                  size_t errsz)
{
	return cfg_dhcp_range_put(el, dry_run, err, errsz);
}

static int cfg_dhcp_ranges_update(const struct json_value *live_el,
                                  const struct json_value *sup_el, int dry_run, char *err,
                                  size_t errsz)
{
	(void)live_el;
	return cfg_dhcp_range_put(sup_el, dry_run, err, errsz);
}

static int cfg_dhcp_ranges_remove(const struct json_value *el, int dry_run, char *err,
                                  size_t errsz)
{
	const char *network;
	char path[320];

	if (need_string(el, "network", &network, err, errsz) != 0 ||
	    cfg_named_path(path, sizeof(path), CIX_API_deleteDhcpNetwork, "network", network, err,
	                   errsz) != 0)
		return -1;
	/* Deleting a network drops its range (dhcp_forget_network()), and
	 * networks applies first, so a range the document removes along
	 * with its network is already gone: nothing is left to remove. */
	if (dry_run || dhcp_network_find(network) == NULL)
		return 0;
	return config_apply_run_op("DELETE", path, NULL, err, errsz);
}

static const struct cfg_elem_ops cfg_ops_dhcp_ranges = { cfg_dhcp_ranges_create,
                                                         cfg_dhcp_ranges_update,
                                                         cfg_dhcp_ranges_remove };

static int cfg_dhcp_reservations_create(const struct json_value *el, int dry_run, char *err,
                                        size_t errsz)
{
	const char *mac, *ip, *hostname;

	if (need_string(el, "mac", &mac, err, errsz) != 0 ||
	    need_string(el, "ip", &ip, err, errsz) != 0 ||
	    need_string_or_null(el, "hostname", &hostname, err, errsz) != 0)
		return -1;
	if (dry_run)
		return 0;
	return cfg_send_fields("POST", CIX_API_addDhcpReservation, el,
	                       hostname != NULL ? "mac,ip,hostname" : "mac,ip", err, errsz);
}

static int cfg_dhcp_reservations_remove(const struct json_value *el, int dry_run, char *err,
                                        size_t errsz)
{
	const char *mac;
	char path[320];

	if (need_string(el, "mac", &mac, err, errsz) != 0 ||
	    cfg_named_path(path, sizeof(path), CIX_API_deleteDhcpReservation, "reservation", mac,
	                   err, errsz) != 0)
		return -1;
	if (dry_run)
		return 0;
	return config_apply_run_op("DELETE", path, NULL, err, errsz);
}

static const struct cfg_elem_ops cfg_ops_dhcp_reservations = { cfg_dhcp_reservations_create, NULL,
                                                               cfg_dhcp_reservations_remove };

/*
 * The table, generated. Same guard the replace appliers have: a
 * section the schema calls `reconcile` with no operations here does
 * not compile, and operations for a section that is no longer
 * `reconcile` are an unused static, which -Werror rejects.
 */
struct config_reconciler {
	const char *name;
	const struct cfg_elem_ops *ops;
};

#define X(name) { #name, &cfg_ops_##name },
static const struct config_reconciler g_reconcilers[] = { CIX_CONFIG_SECTIONS_RECONCILE(X) };
#undef X

static const struct cfg_elem_ops *reconciler_for(const char *name)
{
	size_t i;

	for (i = 0; i < sizeof(g_reconcilers) / sizeof(g_reconcilers[0]); i++) {
		if (strcmp(g_reconcilers[i].name, name) == 0)
			return g_reconcilers[i].ops;
	}
	return NULL;
}

struct config_applier {
	const char *name;
	int (*fn)(const struct json_value *live, const struct json_value *sup,
	          const char *state_fields, int dry_run, char *err, size_t errsz);
};

#define X(name) { #name, cfg_apply_##name },
static const struct config_applier g_appliers[] = { CIX_CONFIG_SECTIONS_REPLACE(X) };
#undef X

static const struct config_applier *applier_for(const char *name)
{
	size_t i;

	for (i = 0; i < sizeof(g_appliers) / sizeof(g_appliers[0]); i++) {
		if (strcmp(g_appliers[i].name, name) == 0)
			return &g_appliers[i];
	}
	return NULL;
}

/* ---- the plan ---- */

struct section_plan {
	int index;                        /* into the generated section table */
	struct json_value *live;          /* owned */
	const struct json_value *sup;     /* borrowed from the request body */
	struct jsondiff diff;
	int appliable;
	char reason[CFG_ERR_MAX];
	int applied;
	char error[CFG_ERR_MAX];
};

static void plans_free(struct section_plan *plans, int n)
{
	int i;

	for (i = 0; i < n; i++) {
		json_free(plans[i].live);
		jsondiff_free(&plans[i].diff);
	}
	free(plans);
}

static struct json_value *render_live(int index, const char *containers_dir)
{
	struct json_writer w;
	struct json_value *v;

	jw_init(&w);
	config_render_section(index, containers_dir, &w);
	v = json_parse(w.buf, w.len);
	jw_free(&w);
	return v;
}

/*
 * ADR-0419: the first secret field (x-cix-config-secret) the supplied
 * section carries -- on the object, or on any element of an array -- or
 * NULL. The document never holds a secret, so one present here is a
 * mistake to name, never a value to send.
 */
static const char *section_carried_secret(int index, const struct json_value *sup)
{
	static char found[64];
	const char *p = config_section_secret_fields(index);

	while (*p != '\0') {
		const char *e = strchr(p, ',');
		size_t n = e != NULL ? (size_t)(e - p) : strlen(p);
		size_t j;

		if (n >= sizeof(found))
			n = sizeof(found) - 1;
		memcpy(found, p, n);
		found[n] = '\0';
		if (sup->type == JSON_OBJECT && json_object_get(sup, found) != NULL)
			return found;
		if (sup->type == JSON_ARRAY) {
			for (j = 0; j < sup->u.array.count; j++) {
				const struct json_value *el = sup->u.array.items[j];

				if (el->type == JSON_OBJECT && json_object_get(el, found) != NULL)
					return found;
			}
		}
		p += n;
		if (*p == ',')
			p++;
	}
	return NULL;
}

/*
 * Builds one plan entry per supplied section, in schema order rather
 * than body order -- a section never depends on one below it, so
 * applying them in the order the document defines is the only order
 * that is meaningful.
 */
static int build_plan(const struct json_value *doc, const char *containers_dir,
                      struct section_plan **out, int *out_n, char *err, size_t errsz)
{
	struct section_plan *plans;
	size_t i;
	int n = 0;
	int idx;

	if (doc->type != JSON_OBJECT) {
		snprintf(err, errsz, "the body must be a configuration document -- a JSON object "
		                     "whose keys are section names");
		return -1;
	}
	for (i = 0; i < doc->u.object.count; i++) {
		int sidx = config_section_index(doc->u.object.keys[i]);
		const char *secret;

		if (sidx < 0) {
			snprintf(err, errsz, "\"%s\" is not a configuration section",
			         doc->u.object.keys[i]);
			return -1;
		}
		secret = section_carried_secret(sidx, doc->u.object.values[i]);
		if (secret != NULL) {
			snprintf(err, errsz,
			         "\"%s\" carries \"%s\", a secret this document never holds -- "
			         "leave it out to keep the stored one, and set it through the "
			         "section's own operation (ADR-0419)",
			         doc->u.object.keys[i], secret);
			return -1;
		}
	}
	plans = calloc((size_t)config_section_count(), sizeof(*plans));
	if (plans == NULL) {
		snprintf(err, errsz, "out of memory");
		return -1;
	}
	for (idx = 0; idx < config_section_count(); idx++) {
		const struct json_value *sup = json_object_get(doc, config_section_name(idx));
		struct section_plan *p;
		const struct config_applier *ap;

		if (sup == NULL)
			continue;
		p = &plans[n];
		p->index = idx;
		p->sup = sup;
		p->live = render_live(idx, containers_dir);
		if (p->live == NULL) {
			snprintf(err, errsz, "section \"%s\" could not be rendered",
			         config_section_name(idx));
			plans_free(plans, n);
			return -1;
		}
		n++;
		if (jsondiff_compute(p->live, sup, config_section_key(idx),
		                     config_section_state_fields(idx), &p->diff) != 0) {
			snprintf(err, errsz, "out of memory computing the difference for \"%s\"",
			         config_section_name(idx));
			plans_free(plans, n);
			return -1;
		}
		if (p->diff.count == 0) {
			p->appliable = 1;
			continue;
		}
		if (config_section_apply_mode(idx) == CONFIG_APPLY_STATE) {
			/*
			 * ADR-0419: reported, never applied, and never a reason
			 * to refuse the rest of the document. The reason it is
			 * state differs per section, so it lives in the
			 * section's schema description, where it can be argued.
			 */
			snprintf(p->reason, sizeof(p->reason),
			         "\"%s\" is state: reported and never applied -- its schema "
			         "description says why (ADR-0419)",
			         config_section_name(idx));
			continue;
		}
		if (config_section_apply_mode(idx) == CONFIG_APPLY_RECONCILE) {
			const struct cfg_elem_ops *ops = reconciler_for(config_section_name(idx));

			/*
			 * Both come from the same schema pass, so this cannot
			 * disagree -- except it did: a generator edit silently
			 * failed to apply, every non-replace section was
			 * emitted as `reconcile`, and the eleven with no
			 * operations reached this call with a NULL to
			 * dereference. Caught before it ran on a real host, and
			 * the lesson is that "cannot happen by construction" is
			 * worth one branch when the alternative is a segfault
			 * in the control plane.
			 */
			if (ops == NULL) {
				snprintf(p->reason, sizeof(p->reason),
				         "\"%s\" has no element operations -- the generated section "
				         "table and the generated reconcile list disagree, which is a "
				         "build fault, not something this document did",
				         config_section_name(idx));
				continue;
			}
			if (reconcile_list(p->live, sup, config_section_key(idx),
			                   config_section_state_fields(idx), ops, 1, p->reason,
			                   sizeof(p->reason)) != 0)
				continue;
			p->appliable = 1;
			continue;
		}
		ap = applier_for(config_section_name(idx));
		if (ap->fn(p->live, sup, config_section_state_fields(idx), 1, p->reason,
		           sizeof(p->reason)) != 0)
			continue;
		p->appliable = 1;
	}
	*out = plans;
	*out_n = n;
	return 0;
}

static void write_change(struct json_writer *w, const struct jsondiff_change *c)
{
	jw_obj_open(w);
	jw_key(w, "path");
	jw_str(w, c->path[0] == '\0' ? "(section)" : c->path);
	jw_key(w, "op");
	jw_str(w, jsondiff_op_name(c->op));
	if (c->from != NULL) {
		jw_key(w, "from");
		jw_value(w, c->from);
	}
	if (c->to != NULL) {
		jw_key(w, "to");
		jw_value(w, c->to);
	}
	jw_obj_close(w);
}

static void write_plan(struct json_writer *w, const struct section_plan *plans, int n, int applying,
                       int applied_ok)
{
	int changed_count = 0, appliable_count = 0, blocked_count = 0, state_count = 0;
	int i, j;

	for (i = 0; i < n; i++) {
		if (plans[i].diff.count == 0)
			continue;
		if (config_section_apply_mode(plans[i].index) == CONFIG_APPLY_STATE) {
			state_count++;
			continue;
		}
		changed_count++;
		if (plans[i].appliable)
			appliable_count++;
		else
			blocked_count++;
	}

	jw_obj_open(w);
	jw_key(w, "sections");
	jw_arr_open(w);
	for (i = 0; i < n; i++) {
		const struct section_plan *p = &plans[i];

		jw_obj_open(w);
		jw_key(w, "name");
		jw_str(w, config_section_name(p->index));
		jw_key(w, "kind");
		jw_str(w, config_section_kind(p->index) == CONFIG_KIND_ARRAY ? "array" : "object");
		jw_key(w, "apply");
		jw_str(w, config_section_apply_mode(p->index) == CONFIG_APPLY_REPLACE ? "replace"
		       : config_section_apply_mode(p->index) == CONFIG_APPLY_RECONCILE ? "reconcile"
		                                                                       : "state");
		jw_key(w, "status");
		jw_str(w, p->diff.count == 0 ? "unchanged" : "changed");
		jw_key(w, "appliable");
		jw_bool(w, p->appliable);
		if (p->reason[0] != '\0') {
			jw_key(w, "reason");
			jw_str(w, p->reason);
		}
		if (config_section_state_fields(p->index)[0] != '\0') {
			/* Named so "no changes" is never mistaken for "nothing
			 * about this section moved" -- these members were not
			 * compared at all. */
			jw_key(w, "observed_fields");
			jw_str(w, config_section_state_fields(p->index));
		}
		if (p->diff.truncated) {
			jw_key(w, "truncated");
			jw_bool(w, 1);
		}
		if (p->diff.unkeyed_path[0] != '\0') {
			/* Said out loud because the diff below is then
			 * positional, and a positional diff of a list that was
			 * reordered reads as a change to everything. */
			jw_key(w, "compared_by_position");
			jw_str(w, p->diff.unkeyed_path);
		}
		if (applying) {
			jw_key(w, "applied");
			jw_bool(w, p->applied);
			if (p->error[0] != '\0') {
				jw_key(w, "error");
				jw_str(w, p->error);
			}
		}
		jw_key(w, "changes");
		jw_arr_open(w);
		for (j = 0; j < p->diff.count; j++)
			write_change(w, &p->diff.changes[j]);
		jw_arr_close(w);
		jw_obj_close(w);
	}
	jw_arr_close(w);
	jw_key(w, "summary");
	jw_obj_open(w);
	jw_key(w, "sections_supplied");
	jw_int(w, n);
	jw_key(w, "sections_changed");
	jw_int(w, changed_count);
	jw_key(w, "state_differs");
	jw_int(w, state_count);
	jw_key(w, "appliable");
	jw_int(w, appliable_count);
	jw_key(w, "blocked");
	jw_int(w, blocked_count);
	if (applying) {
		jw_key(w, "applied");
		jw_bool(w, applied_ok);
	}
	jw_obj_close(w);
	jw_obj_close(w);
}

static struct json_value *parse_body(int fd, const char *body, size_t body_len)
{
	struct json_value *doc;

	if (body == NULL || body_len == 0) {
		respond_error(fd, 400, "Bad Request",
		              "the body must be a configuration document, the same shape GET "
		              "/v1/config returns");
		return NULL;
	}
	doc = json_parse(body, body_len);
	if (doc == NULL) {
		respond_error(fd, 400, "Bad Request", "invalid JSON body");
		return NULL;
	}
	return doc;
}

void handle_config_diff(int fd, const char *containers_dir, const char *body, size_t body_len)
{
	struct section_plan *plans = NULL;
	struct json_writer w;
	struct json_value *doc;
	char err[CFG_ERR_MAX];
	int n = 0;

	doc = parse_body(fd, body, body_len);
	if (doc == NULL)
		return;
	if (build_plan(doc, containers_dir, &plans, &n, err, sizeof(err)) != 0) {
		respond_error(fd, 400, "Bad Request", err);
		json_free(doc);
		return;
	}
	jw_init(&w);
	write_plan(&w, plans, n, 0, 0);
	respond_json(fd, 200, "OK", &w);
	jw_free(&w);
	plans_free(plans, n);
	json_free(doc);
}

void handle_config_apply(int fd, const char *containers_dir, const char *body, size_t body_len,
                         int force)
{
	struct section_plan *plans = NULL;
	struct json_writer w;
	struct json_value *doc;
	char err[CFG_ERR_MAX];
	int n = 0;
	int i;
	int blocked = 0;
	int applied_ok = 1;

	doc = parse_body(fd, body, body_len);
	if (doc == NULL)
		return;
	if (build_plan(doc, containers_dir, &plans, &n, err, sizeof(err)) != 0) {
		respond_error(fd, 400, "Bad Request", err);
		json_free(doc);
		return;
	}
	for (i = 0; i < n; i++) {
		if (plans[i].diff.count != 0 && !plans[i].appliable &&
		    config_section_apply_mode(plans[i].index) != CONFIG_APPLY_STATE)
			blocked = 1;
	}
	if (blocked) {
		/*
		 * Nothing has been touched. The plan goes back with the
		 * refusal so the reason is in the same response as the
		 * evidence for it, rather than an operator having to ask the
		 * diff endpoint what the apply meant.
		 */
		jw_init(&w);
		write_plan(&w, plans, n, 1, 0);
		respond_json(fd, 400, "Bad Request", &w);
		jw_free(&w);
		plans_free(plans, n);
		json_free(doc);
		return;
	}
	g_cfg_force = force;
	for (i = 0; i < n; i++) {
		struct section_plan *p = &plans[i];
		const struct config_applier *ap;

		if (p->diff.count == 0 ||
		    config_section_apply_mode(p->index) == CONFIG_APPLY_STATE)
			continue;
		if (config_section_apply_mode(p->index) == CONFIG_APPLY_RECONCILE) {
			const struct cfg_elem_ops *ops = reconciler_for(config_section_name(p->index));

			/* Unreachable: build_plan() refuses such a section
			 * above, so an apply never gets here with one. */
			if (ops == NULL) {
				snprintf(p->error, sizeof(p->error),
				         "\"%s\" has no element operations",
				         config_section_name(p->index));
				applied_ok = 0;
				break;
			}
			if (reconcile_list(p->live, p->sup, config_section_key(p->index),
			                   config_section_state_fields(p->index), ops, 0,
			                   p->error, sizeof(p->error)) != 0) {
				applied_ok = 0;
				break;
			}
			p->applied = 1;
			continue;
		}
		ap = applier_for(config_section_name(p->index));
		if (ap->fn(p->live, p->sup, config_section_state_fields(p->index), 0, p->error,
		           sizeof(p->error)) != 0) {
			applied_ok = 0;
			break;
		}
		p->applied = 1;
	}
	g_cfg_force = 0;
	jw_init(&w);
	write_plan(&w, plans, n, 1, applied_ok);
	respond_json(fd, applied_ok ? 200 : 500, applied_ok ? "OK" : "Internal Server Error", &w);
	jw_free(&w);
	plans_free(plans, n);
	json_free(doc);
}
