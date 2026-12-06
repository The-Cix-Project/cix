#include "logstore.h"
#include "api_hostauth.h"

#include "apiresp.h"
#include "connthrottle.h"
#include "credcheck.h"
#include "daemonpaths.h"
#include "http.h"
#include "json.h"
#include "hostauth.h"
#include "ldap.h"
#include "namecheck.h"

#include <stdio.h>
#include <string.h>

/*
 * ADR-0144: POST /v1/login -- the one endpoint that always works
 * regardless of write-gating (its x-cix-permission is public).
 *
 * ADR-0340: the password is checked off the event loop. The first pass
 * through here asks credcheck_ask(), which parks the request and starts
 * the check; nothing is written and the handler returns. When the check
 * finishes the request is served again from the start, and this time the
 * same call returns the verdict -- so everything below it, the audit
 * lines, the throttle and the session, runs exactly once, on that second
 * pass, in the order it always has.
 */
void handle_login(int fd, const char *peer_ip, const char *body, size_t body_len)
{
	struct json_value *root;
	const char *username, *password;
	char token[HOSTAUTH_TOKEN_LEN + 1];
	char who[HOSTAUTH_USERNAME_MAX];
	int expires_in_seconds;
	enum credcheck_answer verdict;
	enum hostauth_login_result lerr;

	/*
	 * #547: asked BEFORE the password is checked, because checking it is
	 * the expensive part -- a bcrypt comparison, ~350 ms on
	 * 192.168.15.95 (pwhash.h). A source over the failure threshold is
	 * answered at once with 429, whatever it sends, even the right
	 * password: the block is per address, so a legitimate user behind
	 * the same address waits it out too. Asked again on the resumed
	 * pass, with no effect of its own: the failure this login may yet be
	 * counted as is recorded below, after this.
	 */
	{
		int wait = connthrottle_auth_blocked(peer_ip);

		if (wait > 0) {
			char msg[160];

			snprintf(msg, sizeof(msg),
			         "too many failed logins from %s -- try again in %d seconds", peer_ip,
			         wait);
			respond_error(fd, 429, "Too Many Requests", msg);
			return;
		}
	}

	root = json_parse(body, body_len);
	if (root == NULL) {
		respond_error(fd, 400, "Bad Request", "invalid JSON body");
		return;
	}
	username = json_as_string(json_object_get(root, "username"));
	password = json_as_string(json_object_get(root, "password"));
	if (username == NULL || password == NULL) {
		json_free(root);
		respond_error(fd, 400, "Bad Request", "username and password are both required");
		return;
	}

	/*
	 * The audit lines below outlive the parse tree, and json_as_string()
	 * hands back a pointer INTO it -- so the name is copied out before
	 * json_free() rather than read from freed memory afterwards. That
	 * really happened: the refusal line survived it (the test matches on
	 * "REFUSED", not on the name) while the success line printed garbage
	 * and test_hostauth failed on "a successful login is not audited by
	 * name" with no hint that the cause was a use-after-free.
	 */
	snprintf(who, sizeof(who), "%s", username);

	verdict = credcheck_ask(CREDCHECK_LOGIN, username, password);
	json_free(root);
	if (verdict == CREDCHECK_PARKED)
		return; /* served again when the check finishes */
	if (verdict == CREDCHECK_BUSY) {
		credcheck_respond_busy(fd, 0);
		return;
	}
	if (verdict == CREDCHECK_REFUSED) {
		/*
		 * Audited by NAME, which the generic audit line at dispatch
		 * cannot do: a login is the one request that has no token yet,
		 * so it records itself as "-" there. A failed login attempt
		 * naming the account it was made against is among the more
		 * useful lines this trail can carry -- never the password, and
		 * never a hint about which half was wrong.
		 */
		logstore_write("audit", "warn", "%s login REFUSED (invalid username or password) from %s",
		                who, peer_ip[0] != '\0' ? peer_ip : "-");
		hostauth_note_auth_failure(peer_ip);
		respond_error(fd, 401, "Unauthorized", "invalid username or password");
		return;
	}

	lerr = hostauth_issue_session(who, token, &expires_in_seconds, peer_ip);
	if (lerr == HOSTAUTH_LOGIN_TABLE_FULL) {
		respond_error(fd, 500, "Internal Server Error",
		              "could not create a session token -- try again");
		return;
	}

	/* #547: a successful authentication is what clears the count. */
	connthrottle_record_auth_success(peer_ip);
	logstore_write("audit", "info", "%s logged in from %s", who,
	               peer_ip[0] != '\0' ? peer_ip : "-");

	{
		struct json_writer w;

		jw_init(&w);
		jw_obj_open(&w);
		jw_key(&w, "token");
		jw_str(&w, token);
		jw_key(&w, "expires_in_seconds");
		if (expires_in_seconds > 0)
			jw_int(&w, expires_in_seconds);
		else
			jw_null(&w);
		jw_obj_close(&w);
		respond_json(fd, 200, "OK", &w);
		jw_free(&w);
	}
}

/*
 * POST /v1/logout -- always 204, even for an unknown/already-expired
 * token (hostauth_logout()'s own idempotent contract) -- a client
 * logging out never needs to know or care whether its session had
 * already lapsed server-side.
 */
void handle_logout(int fd, const char *req_headers, size_t req_headers_len)
{
	/* Must fit "Bearer " (7) + the real token (HOSTAUTH_TOKEN_LEN) + NUL
	 * -- a too-small buffer here previously made http_find_header()
	 * silently report "doesn't fit" (a real, live bug: logout always
	 * responded 204 per its own idempotent contract, but never actually
	 * called hostauth_logout() at all, leaving the session valid). */
	char token[HOSTAUTH_TOKEN_LEN + 16];

	if (http_find_header(req_headers, req_headers_len, "Authorization", token, sizeof(token)) >= 0) {
		const char *bearer = strncmp(token, "Bearer ", 7) == 0 ? token + 7 : token;

		hostauth_logout(bearer);
	}
	http_set_blocking(fd);
	http_write_response(fd, 204, "No Content", "application/json", "", 0);
}

/*
 * GET /v1/whoami -- introspection only, never mutates a session
 * (hostauth_peek_token(), not hostauth_check_token() -- see that
 * function's own doc comment for why the distinction matters under a
 * single-use/idle_timeout_seconds==0 config). Exists specifically so a
 * client can answer "is my current bearer token actually still valid"
 * without write-gating's own GETs-are-always-open rule making that
 * otherwise undeterminable (every ordinary GET succeeds whether or not
 * a token is supplied, by design) -- cixctl's own interactive shell
 * prompt (ADR-0164) is the first real caller. No Authorization header
 * at all, or one naming an unknown/expired/absent-session token, both
 * report the same authenticated:false -- this endpoint doesn't
 * distinguish "never logged in" from "session lapsed," the same way
 * GET /v1/health doesn't distinguish flavors of "not ok."
 */
void handle_whoami(int fd, const char *req_headers, size_t req_headers_len)
{
	char token_hdr[HOSTAUTH_TOKEN_LEN + 16];
	char username[HOSTAUTH_USERNAME_MAX];
	struct json_writer w;
	int authenticated = 0;

	if (http_find_header(req_headers, req_headers_len, "Authorization", token_hdr,
	                      sizeof(token_hdr)) >= 0) {
		const char *bearer = strncmp(token_hdr, "Bearer ", 7) == 0 ? token_hdr + 7 : token_hdr;

		authenticated = hostauth_peek_token(bearer, username, sizeof(username));
	}

	jw_init(&w);
	jw_obj_open(&w);
	jw_key(&w, "authenticated");
	jw_bool(&w, authenticated);
	jw_key(&w, "username");
	if (authenticated)
		jw_str(&w, username);
	else
		jw_null(&w);
	/* ADR-0317 (#540): what this session may do -- the union over the
	 * user's groups -- so a client can show only the actions it will
	 * be allowed (#544). Empty when not authenticated. */
	jw_key(&w, "permissions");
	hostauth_write_user_permissions_json(&w, authenticated ? username : NULL);
	jw_obj_close(&w);
	respond_json(fd, 200, "OK", &w);
	jw_free(&w);
}

void handle_hostauth_config_get(int fd)
{
	struct json_writer w;

	jw_init(&w);
	hostauth_write_config_json(&w);
	respond_json(fd, 200, "OK", &w);
	jw_free(&w);
}

/*
 * PUT /v1/system/hostauth/config -- full replacement (admin_groups is
 * a list, not a single field with an obvious "partial update" meaning
 * the way backup-config's own disk/enabled/interval_hours are each
 * independent) -- the request always supplies both fields, mirroring
 * daemon-config's own full-object PUT shape for a config resource
 * whose fields are this tightly coupled (a lone idle_timeout_seconds
 * change makes little sense to send without knowing what admin_groups
 * currently is, unlike backup-config's own genuinely-independent
 * fields).
 */
void handle_hostauth_config_put(int fd, const char *body, size_t body_len)
{
	struct json_value *root;
	const struct json_value *jgroups, *jidle, *jldapen, *jldapservers, *jldapport, *jldaptls,
	    *jldapbasedn;
	const char *admin_groups[HOSTAUTH_ADMIN_GROUPS_MAX];
	const char *ldap_servers[HOSTAUTH_LDAP_MAX_SERVERS];
	const char *list_names[HOSTAUTH_LIST_COUNT][HOSTAUTH_NAME_LIST_MAX];
	int list_counts[HOSTAUTH_LIST_COUNT] = {0}, list_given[HOSTAUTH_LIST_COUNT] = {0};
	int l;
	int admin_group_count = 0;
	int idle_timeout_seconds;
	int ldap_enabled = 0;
	int ldap_server_count = 0;
	int ldap_port = HOSTAUTH_LDAP_DEFAULT_PORT;
	int ldap_tls = 0;
	const char *ldap_base_dn = "";
	enum hostauth_config_error err;
	size_t i;

	root = json_parse(body, body_len);
	if (root == NULL) {
		respond_error(fd, 400, "Bad Request", "invalid JSON body");
		return;
	}
	jgroups = json_object_get(root, "admin_groups");
	jidle = json_object_get(root, "idle_timeout_seconds");
	if (jgroups == NULL || jgroups->type != JSON_ARRAY || jidle == NULL ||
	    jidle->type != JSON_NUMBER) {
		json_free(root);
		respond_error(fd, 400, "Bad Request", "admin_groups (array) and idle_timeout_seconds "
		                                       "(number) are both required");
		return;
	}
	if (jgroups->u.array.count > HOSTAUTH_ADMIN_GROUPS_MAX) {
		json_free(root);
		respond_error(fd, 400, "Bad Request", "admin_groups must have at most 8 entries");
		return;
	}
	for (i = 0; i < jgroups->u.array.count; i++) {
		admin_groups[i] = json_as_string(jgroups->u.array.items[i]);
		if (admin_groups[i] == NULL) {
			json_free(root);
			respond_error(fd, 400, "Bad Request", "admin_groups entries must be strings");
			return;
		}
	}
	admin_group_count = (int)jgroups->u.array.count;
	idle_timeout_seconds = (int)json_as_number(jidle);

	/*
	 * ADR-0144's own live-LDAP backend fields: all optional, defaulting
	 * to disabled/empty -- an older-shaped PUT body (just admin_groups/
	 * idle_timeout_seconds, this endpoint's original contract) still
	 * works exactly as before rather than being rejected outright.
	 */
	jldapen = json_object_get(root, "ldap_enabled");
	if (jldapen != NULL && jldapen->type == JSON_BOOL)
		ldap_enabled = jldapen->u.boolean ? 1 : 0;
	jldapservers = json_object_get(root, "ldap_servers");
	if (jldapservers != NULL) {
		if (jldapservers->type != JSON_ARRAY || jldapservers->u.array.count > HOSTAUTH_LDAP_MAX_SERVERS) {
			json_free(root);
			respond_error(fd, 400, "Bad Request", "ldap_servers must be an array of at most 3 entries");
			return;
		}
		for (i = 0; i < jldapservers->u.array.count; i++) {
			ldap_servers[i] = json_as_string(jldapservers->u.array.items[i]);
			if (ldap_servers[i] == NULL) {
				json_free(root);
				respond_error(fd, 400, "Bad Request", "ldap_servers entries must be strings");
				return;
			}
		}
		ldap_server_count = (int)jldapservers->u.array.count;
	}
	jldapport = json_object_get(root, "ldap_port");
	if (jldapport != NULL) {
		if (jldapport->type != JSON_NUMBER) {
			json_free(root);
			respond_error(fd, 400, "Bad Request", "ldap_port must be a number");
			return;
		}
		ldap_port = (int)json_as_number(jldapport);
	}
	/* #416: the daemon's OWN bind, not ldap.c's client_tls (which is
	 * the container clients'). Optional and defaulting to 0, like every
	 * other ldap_* field here. */
	jldaptls = json_object_get(root, "ldap_tls");
	if (jldaptls != NULL) {
		if (jldaptls->type != JSON_BOOL) {
			json_free(root);
			respond_error(fd, 400, "Bad Request", "ldap_tls must be a boolean");
			return;
		}
		ldap_tls = jldaptls->u.boolean ? 1 : 0;
	}
	jldapbasedn = json_object_get(root, "ldap_base_dn");
	if (jldapbasedn != NULL) {
		ldap_base_dn = json_as_string(jldapbasedn);
		if (ldap_base_dn == NULL) {
			json_free(root);
			respond_error(fd, 400, "Bad Request", "ldap_base_dn must be a string");
			return;
		}
	}

	/* The name lists (ADR-0410, ADR-0412): each optional, and unchanged
	 * when absent, so a client that predates one never clears it. All are
	 * checked before anything is saved, so a bad value changes nothing.
	 * Who may change the owner lists is decided before this handler runs
	 * (owner_only_refuses() in main.c), not here. */
	for (l = 0; l < HOSTAUTH_LIST_COUNT; l++) {
		const char *key = hostauth_list_key((enum hostauth_list)l);
		const struct json_value *jw = json_object_get(root, key);
		char msg[160];

		list_given[l] = jw != NULL;
		if (!list_given[l])
			continue;
		if (jw->type != JSON_ARRAY || jw->u.array.count > HOSTAUTH_NAME_LIST_MAX) {
			json_free(root);
			snprintf(msg, sizeof(msg), "%s must be an array of at most %d names", key,
			         HOSTAUTH_NAME_LIST_MAX);
			respond_error(fd, 400, "Bad Request", msg);
			return;
		}
		for (i = 0; i < jw->u.array.count; i++) {
			const char *n = json_as_string(jw->u.array.items[i]);

			if (n == NULL ||
			    !simple_name_is_valid(n, hostauth_list_name_max((enum hostauth_list)l))) {
				json_free(root);
				snprintf(msg, sizeof(msg), "%s entries must be names", key);
				respond_error(fd, 400, "Bad Request", msg);
				return;
			}
			list_names[l][list_counts[l]++] = n;
		}
	}
	err = hostauth_set_config(admin_groups, admin_group_count, idle_timeout_seconds, ldap_enabled,
	                           ldap_servers, ldap_server_count, ldap_port, ldap_tls, ldap_base_dn);
	for (l = 0; l < HOSTAUTH_LIST_COUNT && err == HOSTAUTH_CONFIG_OK; l++)
		if (list_given[l])
			err = hostauth_set_list((enum hostauth_list)l, list_names[l], list_counts[l]);
	json_free(root);
	if (err != HOSTAUTH_CONFIG_OK) {
		if (err == HOSTAUTH_CONFIG_ERR_INVALID_FIELD)
			respond_error(fd, 400, "Bad Request",
			              "idle_timeout_seconds must be >= 0, admin_groups at most 8 entries, "
			              "ldap_servers at most 3 entries, ldap_port in 1..65535, and "
			              "ldap_enabled requires at least one ldap_servers entry plus a "
			              "non-empty ldap_base_dn; app_password_identity_writers, owner_users and "
			              "owner_only are each at most 8 names");
		else if (err == HOSTAUTH_CONFIG_ERR_LOCKOUT)
			respond_error(fd, 409, "Conflict",
			              "this would leave no enabled user holding identity:write, which turns "
			              "off authentication for the whole API -- grant identity:write to "
			              "another group first (PUT /v1/system/hostauth/permissions/{group})");
		else if (err == HOSTAUTH_CONFIG_ERR_NO_CA)
			respond_error(fd, 409, "Conflict",
			              "ldap_tls with ldap_enabled needs a root CA to verify the directory "
			              "against, and this host has not bootstrapped one -- POST /v1/pki/ca "
			              "first, or set ldap_tls false if this directory really is plaintext");
		else
			respond_error(fd, 500, "Internal Server Error", "could not persist host-auth config");
		return;
	}

	{
		struct json_writer w;

		jw_init(&w);
		hostauth_write_config_json(&w);
		respond_json(fd, 200, "OK", &w);
		jw_free(&w);
	}
}

void handle_hostauth_sessions_get(int fd)
{
	struct json_writer w;

	jw_init(&w);
	jw_obj_open(&w);
	jw_key(&w, "sessions");
	hostauth_write_sessions_json(&w);
	jw_obj_close(&w);
	respond_json(fd, 200, "OK", &w);
	jw_free(&w);
}

/* DELETE /v1/system/hostauth/sessions/{username} -- revokes every
 * active session for that user ("log out everywhere"). Always 204,
 * even if the user had no active session (the same idempotent-logout
 * posture handle_logout() already has), since the end state (no
 * active session for this user) is identical either way. */
void handle_hostauth_sessions_revoke(int fd, const char *username)
{
	hostauth_revoke_sessions_for_user(username);
	http_set_blocking(fd);
	http_write_response(fd, 204, "No Content", "application/json", "", 0);
}

/*
 * ---- ADR-0317 (#540): the group -> permission mapping ----
 */

/* GET /v1/system/hostauth/permissions */
void handle_hostauth_permissions_get(int fd)
{
	struct json_writer w;

	jw_init(&w);
	hostauth_write_permissions_json(&w);
	respond_json(fd, 200, "OK", &w);
	jw_free(&w);
}

/* Answers a refused mapping change, naming what was wrong. */
static void respond_perm_error(int fd, enum hostauth_perm_error err, const char *detail)
{
	char msg[256];

	switch (err) {
	case HOSTAUTH_PERM_ERR_INVALID_GROUP:
		respond_error(fd, 400, "Bad Request", "invalid group name");
		return;
	case HOSTAUTH_PERM_ERR_UNKNOWN_PERMISSION:
		snprintf(msg, sizeof(msg),
		         "\"%s\" is not a permission -- GET /v1/system/hostauth/permissions lists "
		         "the vocabulary",
		         detail);
		respond_error(fd, 400, "Bad Request", msg);
		return;
	case HOSTAUTH_PERM_ERR_FULL:
		snprintf(msg, sizeof(msg), "the mapping already holds %d groups",
		         HOSTAUTH_PERM_GROUPS_MAX);
		respond_error(fd, 409, "Conflict", msg);
		return;
	case HOSTAUTH_PERM_ERR_TOO_MANY_ADMIN_GROUPS:
		snprintf(msg, sizeof(msg),
		         "at most %d groups may hold every permission -- admin_groups lists them, "
		         "and a group left off it would silently not be an admin",
		         HOSTAUTH_ADMIN_GROUPS_MAX);
		respond_error(fd, 409, "Conflict", msg);
		return;
	case HOSTAUTH_PERM_ERR_LOCKOUT:
		respond_error(fd, 409, "Conflict",
		              "this would leave no enabled user holding identity:write -- the permission "
		              "that grants permissions must keep a holder (ADR-0317)");
		return;
	case HOSTAUTH_PERM_ERR_PERSIST_FAILED:
	default:
		respond_error(fd, 500, "Internal Server Error", "failed to persist the permission mapping");
		return;
	}
}

/* PUT /v1/system/hostauth/permissions/{group} */
void handle_hostauth_permissions_put(int fd, const char *group, const char *body, size_t body_len)
{
	struct json_value *root = json_parse(body, body_len);
	const struct json_value *list;
	const char *words[HOSTAUTH_PERMISSIONS_PER_REQUEST_MAX];
	char detail[HOSTAUTH_PERMISSION_MAX];
	enum hostauth_perm_error err;
	size_t i;

	if (root == NULL) {
		respond_error(fd, 400, "Bad Request", "invalid JSON body");
		return;
	}
	list = json_object_get(root, "permissions");
	if (list == NULL || list->type != JSON_ARRAY ||
	    list->u.array.count > HOSTAUTH_PERMISSIONS_PER_REQUEST_MAX) {
		json_free(root);
		respond_error(fd, 400, "Bad Request", "permissions must be a list of permission words");
		return;
	}
	for (i = 0; i < list->u.array.count; i++) {
		words[i] = json_as_string(list->u.array.items[i]);
		if (words[i] == NULL) {
			json_free(root);
			respond_error(fd, 400, "Bad Request", "every permission must be a string");
			return;
		}
	}
	err = hostauth_set_group_permissions(group, words, (int)list->u.array.count, detail,
	                                     sizeof(detail));
	json_free(root);
	if (err != HOSTAUTH_PERM_OK) {
		respond_perm_error(fd, err, detail);
		return;
	}
	handle_hostauth_permissions_get(fd);
}

/* DELETE /v1/system/hostauth/permissions/{group} */
void handle_hostauth_permissions_delete(int fd, const char *group)
{
	enum hostauth_perm_error err = hostauth_set_group_permissions(group, NULL, 0, NULL, 0);

	if (err != HOSTAUTH_PERM_OK) {
		respond_perm_error(fd, err, "");
		return;
	}
	http_set_blocking(fd);
	http_write_response(fd, 204, "No Content", "application/json", "", 0);
}
