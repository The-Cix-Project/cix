#include "api_ldap.h"
#include "pki.h"

#include "apiresp.h"
#include "apiroute.h"
#include "credcheck.h"
#include "daemonpaths.h"
#include "http.h"
#include "json.h"
#include "ldap.h"
#include "hostauth.h"
#include "registry.h"
#include "namecheck.h"
#include "subid.h"

#include <stdio.h>
#include <string.h>

static void respond_ldap_server_error(int fd, enum ldap_server_error err)
{
	switch (err) {
	case LDAP_SERVER_ERR_INVALID_PATH:
		respond_error(fd, 400, "Bad Request", "invalid config_path");
		break;
	case LDAP_SERVER_ERR_DUPLICATE:
		respond_error(fd, 409, "Conflict", "this container is already registered");
		break;
	case LDAP_SERVER_ERR_FULL:
		respond_error(fd, 500, "Internal Server Error", "LDAP server binding table full");
		break;
	case LDAP_SERVER_ERR_PERSIST_FAILED:
		respond_error(fd, 500, "Internal Server Error", "failed to persist LDAP server binding");
		break;
	case LDAP_SERVER_ERR_NOT_FOUND:
	default:
		respond_error(fd, 404, "Not Found", "no such LDAP server binding");
		break;
	}
}

/*
 * Mirrors handle_dns_server_create()/handle_dns_server_list()/
 * handle_dns_server_delete() exactly (task #725) -- same REST shape,
 * same "container must already exist and be running" validation.
 * Unlike DNS, registration itself never writes to the container's
 * filesystem (see ldap.h's own header comment for why) -- task #726's
 * CRUD layer resolves /proc/<pid>/root/<config_path> fresh at write
 * time instead.
 */
void handle_ldap_server_create(int fd, const char *body, size_t body_len)
{
	struct json_value *root;
	const char *container_name, *config_path;
	struct registry_entry *entry;
	enum ldap_server_error serr;
	struct json_writer w;

	root = json_parse(body, body_len);
	if (root == NULL) {
		respond_error(fd, 400, "Bad Request", "invalid JSON body");
		return;
	}

	container_name = json_as_string(json_object_get(root, "container"));
	config_path = json_as_string(json_object_get(root, "config_path"));

	if (container_name == NULL || config_path == NULL) {
		json_free(root);
		respond_error(fd, 400, "Bad Request", "container/config_path missing");
		return;
	}

	entry = registry_find(container_name);
	if (entry == NULL || !entry->running) {
		json_free(root);
		respond_error(fd, 404, "Not Found", "no such running container");
		return;
	}

	serr = ldap_server_register(container_name, config_path);

	if (serr != LDAP_SERVER_OK) {
		json_free(root);
		respond_ldap_server_error(fd, serr);
		return;
	}

	/* Task #726's sync (populate the freshly-registered server's config
	 * from Cix's own record store) is inside ldap_server_register()
	 * now, not here -- #418: living here meant it ran for this endpoint
	 * and not for a container declaring the role in its own definition,
	 * which is how a deployment applies one. */

	/* container_name/config_path still point into root -- build the
	 * response before freeing it (see handle_dns_server_create()'s own
	 * identical comment). */
	jw_init(&w);
	jw_obj_open(&w);
	jw_key(&w, "container");
	jw_str(&w, container_name);
	jw_key(&w, "config_path");
	jw_str(&w, config_path);
	jw_obj_close(&w);
	json_free(root);
	respond_json(fd, 201, "Created", &w);
	jw_free(&w);
}

void handle_ldap_server_list(int fd)
{
	struct json_writer w;

	jw_init(&w);
	jw_obj_open(&w);
	jw_key(&w, "servers");
	ldap_server_write_json_list(&w);
	jw_obj_close(&w);
	respond_json(fd, 200, "OK", &w);
	jw_free(&w);
}

void handle_ldap_server_delete(int fd, const char *name)
{
	enum ldap_server_error serr = ldap_server_unregister(name);

	if (serr != LDAP_SERVER_OK) {
		respond_ldap_server_error(fd, serr);
		return;
	}
	http_set_blocking(fd);
	http_write_response(fd, 204, "No Content", "application/json", "", 0);
}

/* ---- LDAP uid/gid allocation config (task #748) ---- */

void handle_ldap_config_get(int fd)
{
	struct json_writer w;
	char effective[600];

	jw_init(&w);
	/*
	 * ldap_config_write_json() opens the object and writes the stored
	 * fields; effective_client_uri is appended into that same object
	 * before it closes, because it is not stored anywhere -- it is what
	 * ldap_client containers are actually handed right now, after
	 * derivation from registered servers and after health filtering
	 * (issues #66, #81, #84).
	 *
	 * Worth surfacing precisely because #84 was invisible for as long
	 * as it existed: with an explicit client_uri configured, health
	 * filtering was silently inert, and nothing anywhere reported what
	 * a client would really receive. Configuration and effect are two
	 * different questions and now have two different fields.
	 */
	ldap_config_write_json_open(&w);
	jw_key(&w, "effective_client_uri");
	if (ldap_effective_client_uri(effective, sizeof(effective)))
		jw_str(&w, effective);
	else
		jw_null(&w);
	jw_obj_close(&w);
	respond_json(fd, 200, "OK", &w);
	jw_free(&w);
}

/*
 * A client string field of the PUT: absent is NULL (leave it alone), a
 * string is itself, and JSON `null` is "" -- clear it (#592). GET reports
 * an unset field as null, so null meaning "unchanged" made the value
 * this endpoint reports one it could not be told to return to: a form
 * that emptied a field sent the null it had been given, and nothing
 * changed.
 */
static const char *string_or_clear(const struct json_value *root, const char *key)
{
	const struct json_value *v = json_object_get(root, key);

	if (v == NULL)
		return NULL;
	if (v->type == JSON_NULL)
		return "";
	return json_as_string(v);
}

void handle_ldap_config_put(int fd, const char *body, size_t body_len)
{
	struct json_value *root;
	int start_uid, start_gid;
	enum ldap_record_error rerr;
	struct json_writer w;

	root = json_parse(body, body_len);
	if (root == NULL) {
		respond_error(fd, 400, "Bad Request", "invalid JSON body");
		return;
	}

	/* Issue #66: two independent groups of fields, each optional as a
	 * group -- the allocation floors (both-or-neither, unchanged
	 * semantics) and the client-login fields (each individually
	 * optional; absent = unchanged, "" = clear). A body touching only
	 * one group leaves the other exactly as it was. */
	{
		const struct json_value *juid = json_object_get(root, "start_uid");
		const struct json_value *jgid = json_object_get(root, "start_gid");
		const char *client_uri = string_or_clear(root, "client_uri");
		const char *base_dn = string_or_clear(root, "base_dn");
		const char *bind_dn = string_or_clear(root, "bind_dn");
		const char *bind_password = string_or_clear(root, "bind_password");
		const struct json_value *jtls = json_object_get(root, "client_tls");
		const struct json_value *jsplain = json_object_get(root, "server_plaintext");
		const struct json_value *jsplainport = json_object_get(root, "server_plaintext_port");
		const struct json_value *jstls = json_object_get(root, "server_tls");
		const struct json_value *jstlsport = json_object_get(root, "server_tls_port");
		const struct json_value *jla = json_object_get(root, "login_allow_groups");
		const struct json_value *jld = json_object_get(root, "login_deny_groups");

		/*
		 * ADR-0414: the host's default login groups, a fourth
		 * independent group with the same absent-means-unchanged rule.
		 * Checked whole by the setter before anything is written.
		 */
		if (jla != NULL || jld != NULL) {
			const char *allow[LDAP_LOGIN_GROUPS_MAX], *deny[LDAP_LOGIN_GROUPS_MAX];
			int an = -1, dn = -1;
			size_t i;

			if ((jla != NULL && (jla->type != JSON_ARRAY ||
			                     jla->u.array.count > LDAP_LOGIN_GROUPS_MAX)) ||
			    (jld != NULL && (jld->type != JSON_ARRAY ||
			                     jld->u.array.count > LDAP_LOGIN_GROUPS_MAX))) {
				json_free(root);
				respond_error(fd, 400, "Bad Request",
				              "login_allow_groups and login_deny_groups must be arrays of at "
				              "most 16 group names");
				return;
			}
			if (jla != NULL) {
				for (i = 0; i < jla->u.array.count; i++)
					allow[i] = json_as_string(jla->u.array.items[i]);
				an = (int)jla->u.array.count;
			}
			if (jld != NULL) {
				for (i = 0; i < jld->u.array.count; i++)
					deny[i] = json_as_string(jld->u.array.items[i]);
				dn = (int)jld->u.array.count;
			}
			rerr = ldap_config_set_login_groups(allow, an, deny, dn);
			if (rerr != LDAP_RECORD_OK) {
				json_free(root);
				if (rerr == LDAP_RECORD_ERR_GROUP_NOT_FOUND)
					respond_error(fd, 400, "Bad Request",
					              "a login_allow_groups or login_deny_groups entry names a "
					              "group that does not exist -- create it first");
				else if (rerr == LDAP_RECORD_ERR_INVALID_FIELD)
					respond_error(fd, 400, "Bad Request",
					              "login group entries must be plain group names, and the "
					              "filter they make must fit 1024 bytes");
				else
					respond_error(fd, 500, "Internal Server Error",
					              "failed to persist LDAP config");
				return;
			}
		}

		/* ADR-0415: the directory's default login shell and home template,
		 * a fifth independent group: absent is unchanged, "" or null
		 * clears a value. */
		{
			const struct json_value *jsh = json_object_get(root, "login_shell");
			const struct json_value *jho = json_object_get(root, "login_home");

			if (jsh != NULL || jho != NULL) {
				const char *sh = jsh == NULL ? NULL : jsh->type == JSON_NULL ? "" :
				                 json_as_string(jsh);
				const char *ho = jho == NULL ? NULL : jho->type == JSON_NULL ? "" :
				                 json_as_string(jho);

				if ((jsh != NULL && sh == NULL) || (jho != NULL && ho == NULL) ||
				    ldap_config_set_login_profile(sh, ho) != LDAP_RECORD_OK) {
					json_free(root);
					respond_error(fd, 400, "Bad Request",
					              "login_shell must be an absolute path of letters, digits "
					              "and . _ / -, login_home the same and may hold $uid, each "
					              "\"\" or null for none");
					return;
				}
			}
		}

		if (juid != NULL || jgid != NULL) {
			/* One floor without the other keeps the other (#592): the
			 * pair used to be both-or-neither, so a form sending only
			 * what the operator changed -- or a script raising just the
			 * uid floor -- was refused for a value nobody meant to
			 * touch. A floor present and not > 0 is still refused. */
			start_uid = juid != NULL ? (int)json_as_number(juid) : ldap_config_get()->start_uid;
			start_gid = jgid != NULL ? (int)json_as_number(jgid) : ldap_config_get()->start_gid;
			rerr = ldap_config_set(start_uid, start_gid);
			if (rerr != LDAP_RECORD_OK) {
				json_free(root);
				respond_error(fd, 400, "Bad Request",
				              "start_uid/start_gid must both be > 0");
				return;
			}
		}
		if (client_uri != NULL || base_dn != NULL || bind_dn != NULL ||
		    bind_password != NULL) {
			rerr = ldap_config_set_client(client_uri, base_dn, bind_dn, bind_password);
			if (rerr != LDAP_RECORD_OK) {
				json_free(root);
				respond_error(fd, 500, "Internal Server Error",
				              "failed to persist LDAP config");
				return;
			}
		}
		/*
		 * #414/#419: a third independent group, same absent-means-
		 * unchanged rule as the two above. -1 is the "leave it"
		 * sentinel, which is why an absent field is not simply read as
		 * 0 -- that would turn TLS off on every body that did not
		 * mention it.
		 *
		 * The five fields go to ONE setter because they are one
		 * decision: the combinations that must be refused (clients
		 * pointed at a disabled listener, a server serving nothing)
		 * span the client flag and both server flags, so validating
		 * them separately would accept an invalid pair applied in two
		 * calls.
		 */
		if (jtls != NULL || jsplain != NULL || jsplainport != NULL || jstls != NULL ||
		    jstlsport != NULL) {
			char offender[64] = "";
			int tls = jtls != NULL && jtls->type == JSON_BOOL ? (jtls->u.boolean ? 1 : 0) :
			                                                     -1;
			int splain = jsplain != NULL && jsplain->type == JSON_BOOL ?
			                 (jsplain->u.boolean ? 1 : 0) :
			                 -1;
			int stls = jstls != NULL && jstls->type == JSON_BOOL ?
			               (jstls->u.boolean ? 1 : 0) :
			               -1;
			int splainport = jsplainport != NULL && jsplainport->type == JSON_NUMBER ?
			                     (int)jsplainport->u.number :
			                     -1;
			int stlsport = jstlsport != NULL && jstlsport->type == JSON_NUMBER ?
			                   (int)jstlsport->u.number :
			                   -1;

			rerr = ldap_config_set_listeners(tls, splain, splainport, stls, stlsport,
			                                  offender, sizeof(offender));
			if (rerr == LDAP_RECORD_ERR_NO_SERVER_CERT) {
				char msg[256];

				snprintf(msg, sizeof(msg),
				          "server_tls needs a delivered certificate on every registered "
				          "server, and container \"%s\" has none at %s/tls.crt -- glauth "
				          "exits on reload if told to serve TLS without one. Give that "
				          "container pki_issue or --pki-cert first.",
				          offender, PKI_CONTAINER_CERT_DIR);
				json_free(root);
				respond_error(fd, 409, "Conflict", msg);
				return;
			}
			if (rerr != LDAP_RECORD_OK) {
				json_free(root);
				/* Names which combination is wrong: "invalid field" on
				 * a five-field group is the kind of 400 that costs a
				 * round trip to interpret. */
				respond_error(
				    fd, 400, "Bad Request",
				    "ports must be 1-65535 and different from each other; at least one "
				    "listener must stay enabled; and client_tls must name a listener that "
				    "is enabled (client_tls true needs server_tls true, client_tls false "
				    "needs server_plaintext true)");
				return;
			}
		}
	}
	json_free(root);

	jw_init(&w);
	ldap_config_write_json(&w);
	respond_json(fd, 200, "OK", &w);
	jw_free(&w);
}

/* ---- LDAP user/group CRUD (task #726) ---- */

static void respond_ldap_record_error(int fd, enum ldap_record_error err)
{
	switch (err) {
	case LDAP_RECORD_ERR_INVALID_NAME:
		respond_error(fd, 400, "Bad Request", "invalid name");
		break;
	case LDAP_RECORD_ERR_INVALID_FIELD:
		respond_error(fd, 400, "Bad Request", "invalid uidnumber/gidnumber");
		break;
	case LDAP_RECORD_ERR_DUPLICATE:
		respond_error(fd, 409, "Conflict",
		              "a record with this name, or with this uidnumber/gidnumber, already exists");
		break;
	case LDAP_RECORD_ERR_FULL:
		respond_error(fd, 500, "Internal Server Error", "LDAP record table full");
		break;
	case LDAP_RECORD_ERR_GROUP_NOT_FOUND:
		respond_error(fd, 400, "Bad Request",
		              "primarygroup or a secondary_groups entry does not name an existing group");
		break;
	case LDAP_RECORD_ERR_PERSIST_FAILED:
		respond_error(fd, 500, "Internal Server Error", "failed to persist LDAP record");
		break;
	case LDAP_RECORD_ERR_NOT_FOUND:
	default:
		respond_error(fd, 404, "Not Found", "no such LDAP user/group");
		break;
	}
}

void handle_ldap_group_create(int fd, const char *body, size_t body_len)
{
	struct json_value *root;
	const char *name;
	const struct json_value *jgidnumber;
	int gidnumber;
	struct ldap_group *g;
	enum ldap_record_error rerr;
	struct json_writer w;

	root = json_parse(body, body_len);
	if (root == NULL) {
		respond_error(fd, 400, "Bad Request", "invalid JSON body");
		return;
	}

	name = json_as_string(json_object_get(root, "name"));
	jgidnumber = json_object_get(root, "gidnumber");
	/* Omitted (task #748): auto-allocate from the configurable
	 * start_gid pool (GET/PUT /v1/ldap/config), same shape the
	 * container-creation LDAP hook already uses for uidnumber. */
	gidnumber = jgidnumber != NULL ? (int)json_as_number(jgidnumber) : ldap_gid_alloc();

	if (name == NULL) {
		json_free(root);
		respond_error(fd, 400, "Bad Request", "name missing");
		return;
	}

	rerr = ldap_group_create(name, gidnumber, &g);
	json_free(root); /* g points into ldap.c's own record store, not root -- safe past here */
	if (rerr != LDAP_RECORD_OK) {
		respond_ldap_record_error(fd, rerr);
		return;
	}

	jw_init(&w);
	ldap_group_write_json_one(g, &w);
	respond_json(fd, 201, "Created", &w);
	jw_free(&w);
}

void handle_ldap_group_list(int fd)
{
	struct json_writer w;

	jw_init(&w);
	jw_obj_open(&w);
	jw_key(&w, "groups");
	ldap_group_write_json_list(&w);
	jw_obj_close(&w);
	respond_json(fd, 200, "OK", &w);
	jw_free(&w);
}

void handle_ldap_group_get_one(int fd, const char *name)
{
	struct ldap_group *g = ldap_group_find(name);
	struct json_writer w;

	if (g == NULL) {
		respond_error(fd, 404, "Not Found", "no such LDAP group");
		return;
	}
	jw_init(&w);
	ldap_group_write_json_one(g, &w);
	respond_json(fd, 200, "OK", &w);
	jw_free(&w);
}

void handle_ldap_group_update(int fd, const char *name, const char *body, size_t body_len)
{
	struct json_value *root;
	const struct json_value *jgidnumber, *jname;
	int gidnumber;
	const char *new_name;
	struct ldap_group *g;
	enum ldap_record_error rerr;
	struct json_writer w;

	root = json_parse(body, body_len);
	if (root == NULL) {
		respond_error(fd, 400, "Bad Request", "invalid JSON body");
		return;
	}

	jgidnumber = json_object_get(root, "gidnumber");
	gidnumber = jgidnumber != NULL ? (int)json_as_number(jgidnumber) : 0;
	/* ADR-0147: an explicit body "name" differing from the URL path's
	 * own {name} renames the group; omitted or identical means no
	 * rename, matching every other PUT field's own "give it to change
	 * it" convention here. */
	jname = json_object_get(root, "name");
	new_name = jname != NULL ? json_as_string(jname) : NULL;

	/*
	 * #370, restated for ADR-0317 by #541: changing a group's
	 * GIDNUMBER orphans every one of its members -- users carry gids,
	 * and nothing rewrites theirs when the group's own gid moves -- so
	 * whatever the group grants, its members stop holding. Refused only
	 * when that would leave nobody holding identity:write, which is
	 * what turns authentication off for the whole API; orphaning the
	 * members of an ordinary group is the operator's call.
	 *
	 * RENAMING IS NOT GUARDED, because it is already solved: ADR-0147's
	 * hostauth_rename_admin_group() moves the group's permission-mapping
	 * entry before ldap_group_update() commits, so a renamed group
	 * keeps its grants. Guarding it here refused a working, tested
	 * feature once -- caught by test_hostauth's own "admin_groups did
	 * not follow the rename" case, which is what a regression test is
	 * for.
	 */
	{
		struct ldap_group *cur = ldap_group_find(name);

		if (gidnumber != 0 && cur != NULL && gidnumber != cur->gidnumber &&
		    !hostauth_group_change_keeps_grantor(name)) {
			json_free(root);
			respond_error(fd, 409, "Conflict",
			              "changing this group's gidnumber would orphan every member, and "
			              "they are the only users holding identity:write -- authentication "
			              "would turn off for the whole API; grant identity:write to another "
			              "group first");
			return;
		}
	}

	rerr = ldap_group_update(name, new_name, gidnumber, &g);
	json_free(root);
	if (rerr != LDAP_RECORD_OK) {
		respond_ldap_record_error(fd, rerr);
		return;
	}

	jw_init(&w);
	ldap_group_write_json_one(g, &w);
	respond_json(fd, 200, "OK", &w);
	jw_free(&w);
}

void handle_ldap_group_delete(int fd, const char *name)
{
	enum ldap_record_error rerr;

	/*
	 * #370, restated for ADR-0317 by #541: deleting a group takes its
	 * grants with it (hostauth_forget_group()), so refused only when
	 * its members are the only users holding identity:write -- which
	 * would turn authentication off for the whole API. Deleting any
	 * other group, a full one included while another group also grants
	 * identity:write, is an ordinary operation: the mapping forgets it,
	 * so nothing is left naming a group that does not exist.
	 */
	if (!hostauth_group_change_keeps_grantor(name)) {
		respond_error(fd, 409, "Conflict",
		              "this group's members are the only users holding identity:write -- "
		              "deleting it would turn off authentication for the whole API; grant "
		              "identity:write to another group first");
		return;
	}
	rerr = ldap_group_delete(name);

	if (rerr != LDAP_RECORD_OK) {
		respond_ldap_record_error(fd, rerr);
		return;
	}
	http_set_blocking(fd);
	http_write_response(fd, 204, "No Content", "application/json", "", 0);
}

/*
 * Shared by create (task #726's POST) and update (PUT): parses every
 * user field out of root, leaving *password NULL when the "password"
 * key is absent from the body at all -- ldap_user_create()/update()
 * both treat NULL as "no credential change," matching PUT's own
 * documented "omit password to keep the existing one" semantics.
 */
static void parse_ldap_user_body(const struct json_value *root, const char **name, int *uidnumber,
                                  int *has_uidnumber, int *primarygroup,
                                  int secondary_groups[LDAP_USER_MAX_SECONDARY_GROUPS],
                                  int *secondary_group_count, const char **givenname,
                                  const char **sn, const char **mail, const char **loginshell,
                                  const char **homedirectory, const char **password, int *disabled,
                                  const char **ssh_public_key, int *can_search)
{
	const struct json_value *jdisabled = json_object_get(root, "disabled");
	const struct json_value *juidnumber = json_object_get(root, "uidnumber");
	const struct json_value *jsecondary = json_object_get(root, "secondary_groups");
	const struct json_value *jcan_search = json_object_get(root, "can_search");

	*name = json_as_string(json_object_get(root, "name"));
	*uidnumber = juidnumber != NULL ? (int)json_as_number(juidnumber) : 0;
	*has_uidnumber = juidnumber != NULL;
	*primarygroup = (int)json_as_number(json_object_get(root, "primarygroup"));
	*secondary_group_count = 0;
	if (jsecondary != NULL && jsecondary->type == JSON_ARRAY) {
		size_t i;

		for (i = 0; i < jsecondary->u.array.count && (int)i < LDAP_USER_MAX_SECONDARY_GROUPS; i++)
			secondary_groups[i] = (int)json_as_number(jsecondary->u.array.items[i]);
		*secondary_group_count = (int)i;
	}
	*givenname = json_as_string(json_object_get(root, "givenname"));
	*sn = json_as_string(json_object_get(root, "sn"));
	*mail = json_as_string(json_object_get(root, "mail"));
	*loginshell = json_as_string(json_object_get(root, "loginshell"));
	*homedirectory = json_as_string(json_object_get(root, "homedirectory"));
	*password = json_as_string(json_object_get(root, "password"));
	*disabled = (jdisabled != NULL && jdisabled->type == JSON_BOOL && jdisabled->u.boolean);
	*ssh_public_key = json_as_string(json_object_get(root, "ssh_public_key"));
	*can_search = (jcan_search != NULL && jcan_search->type == JSON_BOOL && jcan_search->u.boolean);
}

/*
 * ADR-0340 phase 2 (#610): the hash for a password a request sets, made
 * off the event loop -- one costs ~350 ms (pwhash.h). The first pass
 * through a handler parks here; the request is served again from the
 * start when the hash is made, and this then hands it back. So the
 * handler must reach this call before anything with an effect, and do
 * everything with one after it.
 *
 * PW_NONE: the request sets no password. PW_HASHED: out holds the hash.
 * PW_RETURN: the handler returns now -- either a response is written, or
 * the request is parked and must write nothing.
 */
enum pw_hash_step {
	PW_NONE,
	PW_HASHED,
	PW_RETURN,
};

static enum pw_hash_step hash_request_password(int fd, const char *password,
                                               char out[PWHASH_BCRYPT_LEN + 1])
{
	if (password == NULL || password[0] == '\0')
		return PW_NONE;
	if (strlen(password) >= CREDCHECK_SECRET_MAX) {
		respond_error(fd, 400, "Bad Request", "password must be at most 511 bytes");
		return PW_RETURN;
	}
	switch (credcheck_hash(password, out)) {
	case CREDCHECK_VERIFIED:
		return PW_HASHED;
	case CREDCHECK_PARKED:
		return PW_RETURN;
	case CREDCHECK_BUSY:
		credcheck_respond_busy(fd, 0);
		return PW_RETURN;
	case CREDCHECK_REFUSED:
	default:
		respond_error(fd, 500, "Internal Server Error", "the password could not be hashed");
		return PW_RETURN;
	}
}

void handle_ldap_user_create(int fd, const char *body, size_t body_len)
{
	struct json_value *root;
	const char *name, *givenname, *sn, *mail, *loginshell, *homedirectory, *password;
	const char *ssh_public_key;
	int uidnumber, has_uidnumber, primarygroup, disabled, can_search;
	int secondary_groups[LDAP_USER_MAX_SECONDARY_GROUPS], secondary_group_count;
	struct ldap_user *u;
	char hash[PWHASH_BCRYPT_LEN + 1];
	enum pw_hash_step step;
	enum ldap_record_error rerr;
	struct json_writer w;

	root = json_parse(body, body_len);
	if (root == NULL) {
		respond_error(fd, 400, "Bad Request", "invalid JSON body");
		return;
	}

	parse_ldap_user_body(root, &name, &uidnumber, &has_uidnumber, &primarygroup, secondary_groups,
	                      &secondary_group_count, &givenname, &sn, &mail, &loginshell,
	                      &homedirectory, &password, &disabled, &ssh_public_key, &can_search);
	if (name == NULL) {
		json_free(root);
		respond_error(fd, 400, "Bad Request", "name missing");
		return;
	}
	/* Omitted (task #748): auto-allocate from the configurable
	 * start_uid pool, same allocator the container-creation LDAP hook
	 * already uses. */
	if (!has_uidnumber)
		uidnumber = ldap_uid_alloc();

	/*
	 * ADR-0144 task #838: can_search now settable at create time via
	 * the real public API, not just the internal container-provisioning
	 * path (main.c's own auto-created-account call site) -- a real,
	 * durable bind/service account (nslcd's own binddn, or a live
	 * AuthorizedKeysCommand's own search bind) needs exactly this
	 * capability and has no other legitimate way to get it. owner_
	 * container stays NULL here: that field marks accounts this
	 * daemon itself auto-provisions and tears down with a specific
	 * container, not an operator-created one.
	 */
	step = hash_request_password(fd, password, hash);
	if (step == PW_RETURN) {
		json_free(root);
		return;
	}
	rerr = ldap_user_create(name, uidnumber, primarygroup, secondary_groups, secondary_group_count,
	                         givenname, sn, mail, loginshell, homedirectory,
	                         step == PW_HASHED ? hash : NULL, disabled, NULL, can_search,
	                         ssh_public_key, &u);
	explicit_bzero(hash, sizeof(hash));
	json_free(root); /* u points into ldap.c's own record store, not root -- safe past here */
	if (rerr != LDAP_RECORD_OK) {
		respond_ldap_record_error(fd, rerr);
		return;
	}

	jw_init(&w);
	ldap_user_write_json_one(u, &w);
	respond_json(fd, 201, "Created", &w);
	jw_free(&w);
}

void handle_ldap_user_update(int fd, const char *name, const char *body, size_t body_len)
{
	struct json_value *root;
	const char *body_name, *givenname, *sn, *mail, *loginshell, *homedirectory, *password;
	const char *ssh_public_key;
	int uidnumber, has_uidnumber, primarygroup, disabled, can_search;
	int secondary_groups[LDAP_USER_MAX_SECONDARY_GROUPS], secondary_group_count;
	struct ldap_user *u;
	char hash[PWHASH_BCRYPT_LEN + 1];
	enum pw_hash_step step;
	enum ldap_record_error rerr;
	struct json_writer w;

	root = json_parse(body, body_len);
	if (root == NULL) {
		respond_error(fd, 400, "Bad Request", "invalid JSON body");
		return;
	}

	parse_ldap_user_body(root, &body_name, &uidnumber, &has_uidnumber, &primarygroup,
	                      secondary_groups, &secondary_group_count, &givenname, &sn, &mail,
	                      &loginshell, &homedirectory, &password, &disabled, &ssh_public_key,
	                      &can_search);
	/* ADR-0147: body_name differing from the URL path's own {name} now
	 * renames the user -- previously discarded entirely (comment used
	 * to read "the URL path's name is authoritative for PUT, not the
	 * body's own", true for every OTHER field but left renaming with
	 * no path at all). */
	(void)has_uidnumber; /* PUT is full-field-replacement -- an omitted uidnumber here is 0,
	                       * same pre-existing semantics as every other omittable PUT field
	                       * (e.g. givenname/sn) resetting to empty; auto-allocation is only
	                       * for create, where "I don't have an opinion" is a real, common case. */

	/*
	 * #370, restated for ADR-0317 by #541: a PUT is a full-record
	 * replacement, so it can disable this user or drop every gid that
	 * gives them identity:write. Doing that to the LAST holder turns
	 * authentication off for the whole API. Judged against the record
	 * the request PROPOSES -- the stored one cannot answer this, since
	 * the question is exactly what the change does. Only the last
	 * holder is protected: while another user holds identity:write,
	 * this is an ordinary administrative act.
	 */
	if (!hostauth_user_change_keeps_grantor(name, primarygroup, secondary_groups,
	                                        secondary_group_count, disabled, 0)) {
		json_free(root);
		respond_error(fd, 409, "Conflict",
		              "this is the only user holding identity:write -- disabling it or "
		              "removing it from the groups that grant it would turn off "
		              "authentication for the whole API; grant it to another user first");
		return;
	}

	step = hash_request_password(fd, password, hash);
	if (step == PW_RETURN) {
		json_free(root);
		return;
	}
	rerr = ldap_user_update(name, body_name, uidnumber, primarygroup, secondary_groups,
	                         secondary_group_count, givenname, sn, mail, loginshell, homedirectory,
	                         step == PW_HASHED ? hash : NULL, disabled, ssh_public_key, can_search,
	                         &u);
	explicit_bzero(hash, sizeof(hash));
	json_free(root);
	if (rerr != LDAP_RECORD_OK) {
		respond_ldap_record_error(fd, rerr);
		return;
	}

	jw_init(&w);
	ldap_user_write_json_one(u, &w);
	respond_json(fd, 200, "OK", &w);
	jw_free(&w);
}

void handle_ldap_user_list(int fd)
{
	struct json_writer w;

	jw_init(&w);
	jw_obj_open(&w);
	jw_key(&w, "users");
	ldap_user_write_json_list(&w);
	jw_obj_close(&w);
	respond_json(fd, 200, "OK", &w);
	jw_free(&w);
}

void handle_ldap_user_get_one(int fd, const char *name)
{
	struct ldap_user *u = ldap_user_find(name);
	struct json_writer w;

	if (u == NULL) {
		respond_error(fd, 404, "Not Found", "no such LDAP user");
		return;
	}
	jw_init(&w);
	ldap_user_write_json_one(u, &w);
	respond_json(fd, 200, "OK", &w);
	jw_free(&w);
}

void handle_ldap_user_delete(int fd, const char *name)
{
	enum ldap_record_error rerr;

	/*
	 * #370, restated for ADR-0317 by #541: deleting the last user
	 * holding identity:write turns authentication off for the whole
	 * API. Guarded the same way the PUT above is, and for the same
	 * reason -- while another user holds it this is an ordinary
	 * operation and stays allowed.
	 */
	if (!hostauth_user_change_keeps_grantor(name, 0, NULL, 0, 0, 1)) {
		respond_error(fd, 409, "Conflict",
		              "this is the only user holding identity:write -- deleting it would turn "
		              "off authentication for the whole API; grant it to another user first");
		return;
	}
	rerr = ldap_user_delete(name);

	if (rerr != LDAP_RECORD_OK) {
		respond_ldap_record_error(fd, rerr);
		return;
	}
	http_set_blocking(fd);
	http_write_response(fd, 204, "No Content", "application/json", "", 0);
}

/*
 * ---- ADR-0317 section 8 (#543): app passwords ----
 *
 * Reached as /ldap/users/{name}/app-passwords (identity:read/write) and
 * as /whoami/app-passwords (authenticated), which passes the session's
 * own user. Authorization is the route table's, never checked here.
 */
void handle_ldap_app_passwords_list(int fd, const char *user)
{
	struct json_writer w;

	jw_init(&w);
	jw_obj_open(&w);
	jw_key(&w, "app_passwords");
	if (ldap_app_passwords_write_json(user, &w) != 0) {
		jw_free(&w);
		respond_error(fd, 404, "Not Found", "no such LDAP user");
		return;
	}
	jw_obj_close(&w);
	respond_json(fd, 200, "OK", &w);
	jw_free(&w);
}

/* The answer to each refusal ldap_app_password_can_add() and _add() give. */
static void respond_app_password_refusal(int fd, enum ldap_record_error rerr)
{
	switch (rerr) {
	case LDAP_RECORD_ERR_NOT_FOUND:
		respond_error(fd, 404, "Not Found", "no such LDAP user");
		return;
	case LDAP_RECORD_ERR_INVALID_NAME:
		respond_error(fd, 400, "Bad Request",
		              "name must be an app password name: [A-Za-z0-9._-]{1,63}");
		return;
	case LDAP_RECORD_ERR_DUPLICATE:
		respond_error(fd, 409, "Conflict", "this user already has an app password of that name");
		return;
	case LDAP_RECORD_ERR_FULL:
		respond_error(fd, 409, "Conflict",
		              "this user already has 8 app passwords, the most one may hold -- revoke one "
		              "first");
		return;
	default:
		respond_error(fd, 500, "Internal Server Error", "failed to persist the app password");
		return;
	}
}

/*
 * ADR-0340 phase 2 (#610): the secret and its hash are made off the event
 * loop, by credcheck_new_secret(). Every refusal is decided before that
 * -- so a 404 or 409 never costs a hash -- and decided again by
 * ldap_app_password_add() on the pass that stores it, since the record
 * can change while the hash is made.
 */
void handle_ldap_app_password_create(int fd, const char *user, const char *body, size_t body_len)
{
	struct json_value *root = json_parse(body, body_len);
	char secret[LDAP_PROVISION_SECRET_LEN + 1];
	char hash[PWHASH_BCRYPT_LEN + 1];
	char app[LDAP_APP_PASSWORD_NAME_MAX];
	long long created = 0;
	enum ldap_record_error rerr;
	struct json_writer w;
	const char *name;

	if (root == NULL) {
		respond_error(fd, 400, "Bad Request", "invalid JSON body");
		return;
	}
	name = json_as_string(json_object_get(root, "name"));
	if (name == NULL || strlen(name) >= sizeof(app)) {
		json_free(root);
		respond_error(fd, 400, "Bad Request",
		              "name must be an app password name: [A-Za-z0-9._-]{1,63}");
		return;
	}
	snprintf(app, sizeof(app), "%s", name);
	json_free(root);

	rerr = ldap_app_password_can_add(user, app);
	if (rerr != LDAP_RECORD_OK) {
		respond_app_password_refusal(fd, rerr);
		return;
	}
	switch (credcheck_new_secret(user, app, secret, hash)) {
	case CREDCHECK_VERIFIED:
		break;
	case CREDCHECK_PARKED:
		return; /* served again when the secret is made */
	case CREDCHECK_BUSY:
		credcheck_respond_busy(fd, 0);
		return;
	case CREDCHECK_REFUSED:
	default:
		respond_error(fd, 500, "Internal Server Error",
		              "the app password's secret could not be made");
		return;
	}
	rerr = ldap_app_password_add(user, app, hash, &created);
	explicit_bzero(hash, sizeof(hash));
	if (rerr != LDAP_RECORD_OK) {
		explicit_bzero(secret, sizeof(secret));
		respond_app_password_refusal(fd, rerr);
		return;
	}

	jw_init(&w);
	jw_obj_open(&w);
	jw_key(&w, "name");
	jw_str(&w, app);
	jw_key(&w, "created");
	jw_int(&w, created);
	jw_key(&w, "password");
	jw_str(&w, secret);
	jw_obj_close(&w);
	respond_json(fd, 201, "Created", &w);
	explicit_bzero(secret, sizeof(secret));
	explicit_bzero(w.buf, w.len);
	jw_free(&w);
}

void handle_ldap_app_password_delete(int fd, const char *user, const char *app)
{
	enum ldap_record_error rerr = ldap_app_password_delete(user, app);

	if (rerr == LDAP_RECORD_ERR_NOT_FOUND) {
		respond_error(fd, 404, "Not Found", "no such LDAP user, or no app password of that name");
		return;
	}
	if (rerr != LDAP_RECORD_OK) {
		respond_error(fd, 500, "Internal Server Error", "failed to persist the revocation");
		return;
	}
	http_set_blocking(fd);
	http_write_response(fd, 204, "No Content", "application/json", "", 0);
}

/*
 * ADR-0420 (#782): a JSON merge patch (RFC 7396) laid over a stored
 * record, written out as the full body PUT takes. PATCH then runs the
 * PUT handler on that body, so validation, the identity guards and the
 * password hashing are PUT's own and there is one update path.
 *
 * An absent key keeps the stored value, a present key sets it, and null
 * clears it to empty, an empty list or false. Fields that cannot be
 * cleared (name, uidnumber, primarygroup, gidnumber) refuse null. 0 on
 * success; otherwise the HTTP status to answer, with err written.
 */
static int patch_str(struct json_writer *w, const struct json_value *p, const char *key,
                     const char *stored, char *err, size_t errsz)
{
	const struct json_value *v = json_object_get(p, key);

	if (v != NULL && v->type != JSON_STRING && v->type != JSON_NULL) {
		snprintf(err, errsz, "%s must be a string or null", key);
		return 400;
	}
	jw_key(w, key);
	jw_str(w, v == NULL ? stored : v->type == JSON_NULL ? "" : v->u.string);
	return 0;
}

static int patch_bool(struct json_writer *w, const struct json_value *p, const char *key,
                      int stored, char *err, size_t errsz)
{
	const struct json_value *v = json_object_get(p, key);

	if (v != NULL && v->type != JSON_BOOL && v->type != JSON_NULL) {
		snprintf(err, errsz, "%s must be true, false or null", key);
		return 400;
	}
	jw_key(w, key);
	jw_bool(w, v == NULL ? stored : v->type == JSON_BOOL && v->u.boolean);
	return 0;
}

static int patch_int(struct json_writer *w, const struct json_value *p, const char *key,
                     int stored, char *err, size_t errsz)
{
	const struct json_value *v = json_object_get(p, key);

	if (v != NULL && v->type != JSON_NUMBER) {
		snprintf(err, errsz, "%s must be a number, and cannot be cleared", key);
		return 400;
	}
	jw_key(w, key);
	jw_int(w, v == NULL ? stored : (long long)v->u.number);
	return 0;
}

int ldap_user_patch_body(const char *name, const char *patch, size_t patch_len,
                         struct json_writer *w, char *err, size_t errsz)
{
	const struct ldap_user *u = ldap_user_find(name);
	struct json_value *p;
	const struct json_value *v;
	int st = 0, i;

	if (u == NULL) {
		snprintf(err, errsz, "no such user");
		return 404;
	}
	p = json_parse(patch, patch_len);
	if (p == NULL || p->type != JSON_OBJECT) {
		json_free(p);
		snprintf(err, errsz, "the body must be a JSON object (a merge patch, ADR-0420)");
		return 400;
	}
	jw_obj_open(w);
	v = json_object_get(p, "name");
	if (v != NULL && v->type != JSON_STRING) {
		snprintf(err, errsz, "name must be a string, and cannot be cleared");
		st = 400;
	}
	if (st == 0) {
		jw_key(w, "name");
		jw_str(w, v != NULL ? v->u.string : u->name);
		st = patch_int(w, p, "uidnumber", u->uidnumber, err, errsz);
	}
	if (st == 0)
		st = patch_int(w, p, "primarygroup", u->primarygroup, err, errsz);
	if (st == 0) {
		v = json_object_get(p, "secondary_groups");
		if (v != NULL && v->type != JSON_ARRAY && v->type != JSON_NULL) {
			snprintf(err, errsz, "secondary_groups must be a list or null");
			st = 400;
		} else {
			jw_key(w, "secondary_groups");
			jw_arr_open(w);
			if (v == NULL) {
				for (i = 0; i < u->secondary_group_count; i++)
					jw_int(w, u->secondary_groups[i]);
			} else if (v->type == JSON_ARRAY) {
				size_t k;

				for (k = 0; k < v->u.array.count; k++)
					jw_int(w, (long long)json_as_number(v->u.array.items[k]));
			}
			jw_arr_close(w);
		}
	}
	if (st == 0)
		st = patch_str(w, p, "givenname", u->givenname, err, errsz);
	if (st == 0)
		st = patch_str(w, p, "sn", u->sn, err, errsz);
	if (st == 0)
		st = patch_str(w, p, "mail", u->mail, err, errsz);
	if (st == 0)
		st = patch_str(w, p, "loginshell", u->loginshell, err, errsz);
	if (st == 0)
		st = patch_str(w, p, "homedirectory", u->homedirectory, err, errsz);
	if (st == 0)
		st = patch_str(w, p, "ssh_public_key", u->ssh_public_key, err, errsz);
	if (st == 0)
		st = patch_bool(w, p, "disabled", u->disabled, err, errsz);
	if (st == 0)
		st = patch_bool(w, p, "can_search", u->can_search, err, errsz);
	if (st == 0) {
		/* Never cleared: set, or absent from the PUT body, which keeps it. */
		v = json_object_get(p, "password");
		if (v != NULL && v->type != JSON_STRING && v->type != JSON_NULL) {
			snprintf(err, errsz, "password must be a string or null");
			st = 400;
		} else if (v != NULL && v->type == JSON_STRING) {
			jw_key(w, "password");
			jw_str(w, v->u.string);
		}
	}
	jw_obj_close(w);
	json_free(p);
	return st;
}

int ldap_group_patch_body(const char *name, const char *patch, size_t patch_len,
                          struct json_writer *w, char *err, size_t errsz)
{
	const struct ldap_group *g = ldap_group_find(name);
	struct json_value *p;
	const struct json_value *v;
	int st = 0;

	if (g == NULL) {
		snprintf(err, errsz, "no such group");
		return 404;
	}
	p = json_parse(patch, patch_len);
	if (p == NULL || p->type != JSON_OBJECT) {
		json_free(p);
		snprintf(err, errsz, "the body must be a JSON object (a merge patch, ADR-0420)");
		return 400;
	}
	jw_obj_open(w);
	v = json_object_get(p, "name");
	if (v != NULL && v->type != JSON_STRING) {
		snprintf(err, errsz, "name must be a string, and cannot be cleared");
		st = 400;
	}
	if (st == 0) {
		jw_key(w, "name");
		jw_str(w, v != NULL ? v->u.string : g->name);
		st = patch_int(w, p, "gidnumber", g->gidnumber, err, errsz);
	}
	jw_obj_close(w);
	json_free(p);
	return st;
}
