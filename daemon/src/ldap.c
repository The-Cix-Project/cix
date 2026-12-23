#include "ldap.h"
#include "namecheck.h"
#include "containerpath.h"
#include "logstore.h"
#include "subid.h"
#include "hostauth.h"
#include "persist.h"
#include "pki.h"
#include "registry.h"
#include "serverhealth.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include <openssl/crypto.h>
#include <openssl/sha.h>

static struct ldap_server_binding g_bindings[LDAP_SERVER_MAX];
static char g_state_path[PATH_MAX];

static struct ldap_user g_users[LDAP_USER_MAX];
static char g_users_state_path[PATH_MAX];
static struct ldap_group g_groups[LDAP_GROUP_MAX];
static char g_groups_state_path[PATH_MAX];

/* The client-login fields (URI, base DN, bind DN, bind password) are
 * deliberately left zeroed: until an operator PUTs them there is no LDAP
 * server to point a container at, and an empty value is what the recipe
 * renderer treats as unset. Designated initialisers say that on purpose
 * rather than leaving it to the reader to count fields. */
static struct ldap_config g_config = {
	.start_uid = LDAP_CONFIG_DEFAULT_START_UID,
	.start_gid = LDAP_CONFIG_DEFAULT_START_GID,
	/* #414: plaintext until an operator turns TLS on -- the honest
	 * default, since that is what every existing box is doing and a
	 * flag that silently changed the port clients dial would break
	 * them on upgrade. The port is glauth's own sample default. */
	.client_tls = 0,
	/* #419: unmanaged until an operator PUTs a server_* field -- the
	 * ports still carry real defaults, because ldap_client_port()
	 * reads them whether or not the render is allowed to write. */
	.listeners_managed = 0,
	.server_plaintext = 1,
	.server_plaintext_port = HOSTAUTH_LDAP_DEFAULT_PORT,
	.server_tls = 0,
	.server_tls_port = LDAP_CONFIG_DEFAULT_TLS_PORT,
};
static char g_config_state_path[PATH_MAX];

static int config_path_is_valid(const char *path)
{
	return path != NULL && path[0] == '/' && strstr(path, "..") == NULL;
}

static int save_state(void)
{
	struct json_writer w;
	int rc;

	jw_init(&w);
	ldap_server_write_json_list(&w);
	rc = persist_atomic_write(g_state_path, w.buf, w.len);
	jw_free(&w);
	return rc;
}

static int load_state(void)
{
	char *buf;
	size_t len;
	struct json_value *root;
	size_t i;
	int count = 0;

	if (persist_read_file(g_state_path, &buf, &len) != 0)
		return -1;
	if (buf == NULL)
		return 0; /* no persisted state yet -- first-ever startup */

	root = json_parse(buf, len);
	free(buf);
	if (root == NULL || root->type != JSON_ARRAY) {
		json_free(root);
		fprintf(stderr, "%s: malformed persisted LDAP server binding state\n", g_state_path);
		return -1;
	}

	for (i = 0; i < root->u.array.count && count < LDAP_SERVER_MAX; i++) {
		const struct json_value *item = root->u.array.items[i];
		const char *container = json_as_string(json_object_get(item, "container"));
		const char *config_path = json_as_string(json_object_get(item, "config_path"));

		if (container == NULL || container[0] == '\0' || !config_path_is_valid(config_path))
			continue; /* skip a corrupt entry rather than fail the whole load */

		memset(&g_bindings[count], 0, sizeof(g_bindings[count]));
		strncpy(g_bindings[count].container_name, container,
		        sizeof(g_bindings[count].container_name) - 1);
		strncpy(g_bindings[count].config_path, config_path,
		        sizeof(g_bindings[count].config_path) - 1);
		count++;
	}
	json_free(root);
	return 0;
}

void ldap_repoint(const char *new_state_path)
{
	snprintf(g_state_path, sizeof(g_state_path), "%s", new_state_path);
}

int ldap_init(const char *state_path)
{
	if (snprintf(g_state_path, sizeof(g_state_path), "%s", state_path) >= (int)sizeof(g_state_path))
		return -1;

	memset(g_bindings, 0, sizeof(g_bindings));
	return load_state();
}

static struct ldap_server_binding *binding_find(const char *container_name)
{
	int i;

	for (i = 0; i < LDAP_SERVER_MAX; i++) {
		if (g_bindings[i].container_name[0] != '\0' &&
		    strcmp(g_bindings[i].container_name, container_name) == 0)
			return &g_bindings[i];
	}
	return NULL;
}

int ldap_server_list_containers(char out[][LDAP_SERVER_NAME_MAX], int max)
{
	int i, n = 0;

	for (i = 0; i < LDAP_SERVER_MAX && n < max; i++) {
		if (g_bindings[i].container_name[0] != '\0') {
			snprintf(out[n], LDAP_SERVER_NAME_MAX, "%s", g_bindings[i].container_name);
			n++;
		}
	}
	return n;
}

const struct ldap_server_binding *ldap_server_find(const char *container_name)
{
	return binding_find(container_name);
}

enum ldap_server_error ldap_server_register(const char *container_name, const char *config_path)
{
	int i, slot = -1;

	if (!config_path_is_valid(config_path))
		return LDAP_SERVER_ERR_INVALID_PATH;
	if (binding_find(container_name) != NULL)
		return LDAP_SERVER_ERR_DUPLICATE;

	for (i = 0; i < LDAP_SERVER_MAX; i++) {
		if (g_bindings[i].container_name[0] == '\0') {
			slot = i;
			break;
		}
	}
	if (slot < 0)
		return LDAP_SERVER_ERR_FULL;

	memset(&g_bindings[slot], 0, sizeof(g_bindings[slot]));
	strncpy(g_bindings[slot].container_name, container_name,
	        sizeof(g_bindings[slot].container_name) - 1);
	strncpy(g_bindings[slot].config_path, config_path, sizeof(g_bindings[slot].config_path) - 1);

	if (save_state() != 0) {
		memset(&g_bindings[slot], 0, sizeof(g_bindings[slot]));
		return LDAP_SERVER_ERR_PERSIST_FAILED;
	}

	/*
	 * #418: render the record set into the newly-registered server
	 * before returning, the way dns_server_register() has always
	 * written its own hosts file. A registered glauth whose config
	 * carries no [[users]] stanzas refuses every bind with an ordinary
	 * invalidCredentials, while reporting "running" with a valid
	 * certificate -- so the failure is authentication rejections, not
	 * a container that visibly fails to start.
	 *
	 * This lived in handle_ldap_server_create() instead, so only the
	 * POST /ldap/servers path got it. A container whose own DEFINITION
	 * declares the role (ADR-0151's register_declared_server_roles(),
	 * which is how a deployment applies one) registered and rendered
	 * nothing. Measured on 192.168.15.95, 2026-09-12: after recreating
	 * ldap-2 from its recipe, its config had 0 [[users]] stanzas
	 * against untouched ldap-1's 3, and an ldapsearch bind with the
	 * correct password returned 49 there and 0 here. Both containers
	 * carry follow_rolling, so an ordinary image update silently
	 * emptied the directory it rebuilt.
	 *
	 * It is here rather than at the two call sites because
	 * ldap_record_sync_all()'s own comment ALREADY claimed
	 * "ldap_server_register() calls this too, so a fresh/replacement
	 * instance always starts current". That sentence was false for as
	 * long as it existed, and it is why nobody checked -- it read as
	 * documentation of a guarantee. Putting the call where the comment
	 * says it is makes the claim true instead of deleting it.
	 *
	 * Best-effort, unlike DNS's own DNS_SERVER_ERR_WRITE_FAILED: this
	 * renders EVERY binding, so failing the registration on another
	 * server's write would refuse a correct request for an unrelated
	 * reason. A per-binding failure already warns to both stderr and
	 * the log store (see ldap_record_sync_all()).
	 */
	ldap_record_sync_all();
	return LDAP_SERVER_OK;
}

enum ldap_server_error ldap_server_unregister(const char *container_name)
{
	struct ldap_server_binding *b = binding_find(container_name);

	if (b == NULL)
		return LDAP_SERVER_ERR_NOT_FOUND;
	memset(b, 0, sizeof(*b));
	save_state();
	return LDAP_SERVER_OK;
}

void ldap_server_forget(const char *container_name)
{
	struct ldap_server_binding *b = binding_find(container_name);

	if (b != NULL) {
		memset(b, 0, sizeof(*b));
		save_state();
	}
}

void ldap_server_write_json_one(const struct ldap_server_binding *binding, struct json_writer *w)
{
	jw_obj_open(w);
	jw_key(w, "container");
	jw_str(w, binding->container_name);
	jw_key(w, "config_path");
	jw_str(w, binding->config_path);
	jw_obj_close(w);
}

void ldap_server_write_json_list(struct json_writer *w)
{
	int i;

	jw_arr_open(w);
	for (i = 0; i < LDAP_SERVER_MAX; i++) {
		if (g_bindings[i].container_name[0] != '\0')
			ldap_server_write_json_one(&g_bindings[i], w);
	}
	jw_arr_close(w);
}

/* ---- LDAP user/group record store (task #726) ---- */

/* Issue #83: counts used to detect managed-but-undeliverable state (users
 * and groups exist, but no LDAP server is registered to serve them). */
int ldap_user_count(void)
{
	int i, n = 0;

	for (i = 0; i < LDAP_USER_MAX; i++) {
		if (g_users[i].name[0] != '\0')
			n++;
	}
	return n;
}

int ldap_group_count(void)
{
	int i, n = 0;

	for (i = 0; i < LDAP_GROUP_MAX; i++) {
		if (g_groups[i].name[0] != '\0')
			n++;
	}
	return n;
}

int ldap_username_is_valid(const char *name)
{
	size_t i, len;

	if (name == NULL || name[0] == '\0')
		return 0;
	len = strlen(name);
	if (len >= LDAP_USER_NAME_MAX)
		return 0;
	if (!((name[0] >= 'a' && name[0] <= 'z') || name[0] == '_'))
		return 0;
	for (i = 1; i < len; i++) {
		char c = name[i];

		if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-'))
			return 0;
	}
	return 1;
}

int ldap_groupname_is_valid(const char *name)
{
	/* Same charset rules as a username -- glauth's own config "groups"
	 * stanza has no separate convention of its own. */
	return ldap_username_is_valid(name);
}

/*
 * Persisted-state serialization for users -- deliberately distinct
 * from ldap_user_write_json_one() (the public REST-response writer,
 * which omits passsha256 entirely and reports only "password_set").
 * The persisted copy is never sent over the API and needs the real
 * hash so a restart doesn't silently forget every credential.
 */
static void write_user_persist_one(const struct ldap_user *u, struct json_writer *w)
{
	jw_obj_open(w);
	jw_key(w, "name");
	jw_str(w, u->name);
	jw_key(w, "uidnumber");
	jw_int(w, u->uidnumber);
	jw_key(w, "primarygroup");
	jw_int(w, u->primarygroup);
	jw_key(w, "secondary_groups");
	jw_arr_open(w);
	{
		int i;

		for (i = 0; i < u->secondary_group_count; i++)
			jw_int(w, u->secondary_groups[i]);
	}
	jw_arr_close(w);
	jw_key(w, "givenname");
	jw_str(w, u->givenname);
	jw_key(w, "sn");
	jw_str(w, u->sn);
	jw_key(w, "mail");
	jw_str(w, u->mail);
	jw_key(w, "loginshell");
	jw_str(w, u->loginshell);
	jw_key(w, "homedirectory");
	jw_str(w, u->homedirectory);
	jw_key(w, "passbcrypt");
	jw_str(w, u->passbcrypt);
	jw_key(w, "disabled");
	jw_bool(w, u->disabled != 0);
	jw_key(w, "owner");
	if (u->owner_container[0] != '\0')
		jw_str(w, u->owner_container);
	else
		jw_null(w);
	jw_key(w, "can_search");
	jw_bool(w, u->can_search != 0);
	jw_key(w, "ssh_public_key");
	jw_str(w, u->ssh_public_key);
	/* #543: hashes only, and only here -- ldap_user_write_json_one()
	 * never carries them. */
	jw_key(w, "app_passwords");
	jw_arr_open(w);
	{
		int i;

		for (i = 0; i < u->app_password_count; i++) {
			jw_obj_open(w);
			jw_key(w, "name");
			jw_str(w, u->app_passwords[i].name);
			jw_key(w, "passbcrypt");
			jw_str(w, u->app_passwords[i].passbcrypt);
			jw_key(w, "created");
			jw_int(w, u->app_passwords[i].created);
			jw_obj_close(w);
		}
	}
	jw_arr_close(w);
	jw_obj_close(w);
}

static int save_users_state(void)
{
	struct json_writer w;
	int rc, i;

	jw_init(&w);
	jw_arr_open(&w);
	for (i = 0; i < LDAP_USER_MAX; i++) {
		if (g_users[i].name[0] != '\0')
			write_user_persist_one(&g_users[i], &w);
	}
	jw_arr_close(&w);
	rc = persist_atomic_write(g_users_state_path, w.buf, w.len);
	jw_free(&w);
	return rc;
}

static int save_groups_state(void)
{
	struct json_writer w;
	int rc;

	jw_init(&w);
	ldap_group_write_json_list(&w);
	rc = persist_atomic_write(g_groups_state_path, w.buf, w.len);
	jw_free(&w);
	return rc;
}

/* #543: an app password's name; defined with the app-password code. */
static int app_name_is_valid(const char *s);

static int load_users_state(void)
{
	char *buf;
	size_t len;
	struct json_value *root;
	size_t i;
	int count = 0;

	if (persist_read_file(g_users_state_path, &buf, &len) != 0)
		return -1;
	if (buf == NULL)
		return 0;

	root = json_parse(buf, len);
	free(buf);
	if (root == NULL || root->type != JSON_ARRAY) {
		json_free(root);
		fprintf(stderr, "%s: malformed persisted LDAP user state\n", g_users_state_path);
		return -1;
	}

	for (i = 0; i < root->u.array.count && count < LDAP_USER_MAX; i++) {
		const struct json_value *item = root->u.array.items[i];
		const char *name = json_as_string(json_object_get(item, "name"));
		const char *givenname = json_as_string(json_object_get(item, "givenname"));
		const char *sn = json_as_string(json_object_get(item, "sn"));
		const char *mail = json_as_string(json_object_get(item, "mail"));
		const char *loginshell = json_as_string(json_object_get(item, "loginshell"));
		const char *homedirectory = json_as_string(json_object_get(item, "homedirectory"));
		const char *passbcrypt = json_as_string(json_object_get(item, "passbcrypt"));
		const char *owner = json_as_string(json_object_get(item, "owner"));
		const struct json_value *jsecondary = json_object_get(item, "secondary_groups");
		const char *ssh_public_key = json_as_string(json_object_get(item, "ssh_public_key"));
		struct ldap_user *u;

		if (!ldap_username_is_valid(name))
			continue; /* skip a corrupt entry rather than fail the whole load */

		u = &g_users[count];
		memset(u, 0, sizeof(*u));
		strncpy(u->name, name, sizeof(u->name) - 1);
		u->uidnumber = (int)json_as_number(json_object_get(item, "uidnumber"));
		u->primarygroup = (int)json_as_number(json_object_get(item, "primarygroup"));
		if (jsecondary != NULL && jsecondary->type == JSON_ARRAY) {
			size_t j;

			for (j = 0; j < jsecondary->u.array.count && (int)j < LDAP_USER_MAX_SECONDARY_GROUPS;
			     j++)
				u->secondary_groups[j] = (int)json_as_number(jsecondary->u.array.items[j]);
			u->secondary_group_count = (int)j;
		}
		if (givenname != NULL)
			strncpy(u->givenname, givenname, sizeof(u->givenname) - 1);
		if (sn != NULL)
			strncpy(u->sn, sn, sizeof(u->sn) - 1);
		if (mail != NULL)
			strncpy(u->mail, mail, sizeof(u->mail) - 1);
		if (loginshell != NULL)
			strncpy(u->loginshell, loginshell, sizeof(u->loginshell) - 1);
		if (homedirectory != NULL)
			strncpy(u->homedirectory, homedirectory, sizeof(u->homedirectory) - 1);
		if (passbcrypt != NULL)
			strncpy(u->passbcrypt, passbcrypt, sizeof(u->passbcrypt) - 1);
		if (owner != NULL)
			strncpy(u->owner_container, owner, sizeof(u->owner_container) - 1);
		u->disabled = json_as_number(json_object_get(item, "disabled")) != 0;
		u->can_search = json_as_number(json_object_get(item, "can_search")) != 0;
		if (ssh_public_key != NULL)
			strncpy(u->ssh_public_key, ssh_public_key, sizeof(u->ssh_public_key) - 1);
		/* #543: absent in every file written before it. An entry that
		 * is not well-formed is skipped rather than failing the load. */
		{
			const struct json_value *japps = json_object_get(item, "app_passwords");
			size_t j;

			for (j = 0; japps != NULL && japps->type == JSON_ARRAY && j < japps->u.array.count &&
			            u->app_password_count < LDAP_APP_PASSWORDS_MAX;
			     j++) {
				const struct json_value *ja = japps->u.array.items[j];
				const char *an = json_as_string(json_object_get(ja, "name"));
				const char *ah = json_as_string(json_object_get(ja, "passbcrypt"));
				struct ldap_app_password *ap = &u->app_passwords[u->app_password_count];

				if (!app_name_is_valid(an) || ah == NULL || strlen(ah) != PWHASH_BCRYPT_LEN)
					continue;
				snprintf(ap->name, sizeof(ap->name), "%s", an);
				snprintf(ap->passbcrypt, sizeof(ap->passbcrypt), "%s", ah);
				ap->created = (long long)json_as_number(json_object_get(ja, "created"));
				u->app_password_count++;
			}
		}
		count++;
	}
	json_free(root);
	return 0;
}

static int load_groups_state(void)
{
	char *buf;
	size_t len;
	struct json_value *root;
	size_t i;
	int count = 0;

	if (persist_read_file(g_groups_state_path, &buf, &len) != 0)
		return -1;
	if (buf == NULL)
		return 0;

	root = json_parse(buf, len);
	free(buf);
	if (root == NULL || root->type != JSON_ARRAY) {
		json_free(root);
		fprintf(stderr, "%s: malformed persisted LDAP group state\n", g_groups_state_path);
		return -1;
	}

	for (i = 0; i < root->u.array.count && count < LDAP_GROUP_MAX; i++) {
		const struct json_value *item = root->u.array.items[i];
		const char *name = json_as_string(json_object_get(item, "name"));
		struct ldap_group *g;

		if (!ldap_groupname_is_valid(name))
			continue;

		g = &g_groups[count];
		memset(g, 0, sizeof(*g));
		strncpy(g->name, name, sizeof(g->name) - 1);
		g->gidnumber = (int)json_as_number(json_object_get(item, "gidnumber"));
		count++;
	}
	json_free(root);
	return 0;
}

void ldap_record_repoint(const char *new_users_state_path, const char *new_groups_state_path)
{
	snprintf(g_users_state_path, sizeof(g_users_state_path), "%s", new_users_state_path);
	snprintf(g_groups_state_path, sizeof(g_groups_state_path), "%s", new_groups_state_path);
}

int ldap_record_init(const char *users_state_path, const char *groups_state_path)
{
	if (snprintf(g_users_state_path, sizeof(g_users_state_path), "%s", users_state_path) >=
	    (int)sizeof(g_users_state_path))
		return -1;
	if (snprintf(g_groups_state_path, sizeof(g_groups_state_path), "%s", groups_state_path) >=
	    (int)sizeof(g_groups_state_path))
		return -1;

	memset(g_users, 0, sizeof(g_users));
	memset(g_groups, 0, sizeof(g_groups));
	if (load_groups_state() != 0)
		return -1;
	return load_users_state();
}

void ldap_config_repoint(const char *new_state_path)
{
	snprintf(g_config_state_path, sizeof(g_config_state_path), "%s", new_state_path);
}

int ldap_config_init(const char *state_path)
{
	char *buf;
	size_t len;
	struct json_value *root;
	const struct json_value *jstart_uid, *jstart_gid;

	if (snprintf(g_config_state_path, sizeof(g_config_state_path), "%s", state_path) >=
	    (int)sizeof(g_config_state_path))
		return -1;

	g_config.start_uid = LDAP_CONFIG_DEFAULT_START_UID;
	g_config.start_gid = LDAP_CONFIG_DEFAULT_START_GID;
	/* ADR-0414: a second init must not append to the lists. */
	g_config.login_allow_group_count = 0;
	g_config.login_deny_group_count = 0;
	/* ADR-0415: absent in state written before it, which is none. */
	g_config.login_shell[0] = '\0';
	g_config.login_home[0] = '\0';

	if (persist_read_file(g_config_state_path, &buf, &len) != 0)
		return -1;
	if (buf == NULL)
		return 0; /* no persisted config yet -- defaults stand */

	root = json_parse(buf, len);
	free(buf);
	if (root == NULL) {
		fprintf(stderr, "%s: malformed persisted LDAP config\n", g_config_state_path);
		return -1;
	}

	jstart_uid = json_object_get(root, "start_uid");
	jstart_gid = json_object_get(root, "start_gid");
	if (jstart_uid != NULL)
		g_config.start_uid = (int)json_as_number(jstart_uid);
	if (jstart_gid != NULL)
		g_config.start_gid = (int)json_as_number(jstart_gid);
	/* Issue #66: client-login fields (absent in older state files --
	 * empty/unset then, no migration needed). */
	{
		const char *v;

		if ((v = json_as_string(json_object_get(root, "client_uri"))) != NULL)
			snprintf(g_config.client_uri, sizeof(g_config.client_uri), "%s", v);
		if ((v = json_as_string(json_object_get(root, "base_dn"))) != NULL)
			snprintf(g_config.base_dn, sizeof(g_config.base_dn), "%s", v);
		if ((v = json_as_string(json_object_get(root, "bind_dn"))) != NULL)
			snprintf(g_config.bind_dn, sizeof(g_config.bind_dn), "%s", v);
		if ((v = json_as_string(json_object_get(root, "bind_password"))) != NULL)
			snprintf(g_config.bind_password, sizeof(g_config.bind_password), "%s", v);
	}
	/* #414: absent in older state files -- plaintext then, which is
	 * what those boxes were actually doing, so no migration. */
	{
		const struct json_value *jv = json_object_get(root, "client_tls");

		if (jv != NULL && jv->type == JSON_BOOL)
			g_config.client_tls = jv->u.boolean;
		/*
		 * #419: absent in state written before this existed, which is
		 * the state every already-installed host is in -- so
		 * listeners_managed stays 0 and the render leaves both
		 * sections exactly as that host's own configs already have
		 * them. A client_tls_port key may also be present from before;
		 * it is deliberately not read, because the port clients get is
		 * the server's own now. The one value that could be lost is a
		 * non-default client_tls_port, and it is reported in the
		 * changelog rather than silently migrated -- there is nothing
		 * honest to migrate it INTO until the server's real port is
		 * known, which is the whole point of this change.
		 */
		jv = json_object_get(root, "listeners_managed");
		if (jv != NULL && jv->type == JSON_BOOL)
			g_config.listeners_managed = jv->u.boolean;
		jv = json_object_get(root, "server_plaintext");
		if (jv != NULL && jv->type == JSON_BOOL)
			g_config.server_plaintext = jv->u.boolean;
		jv = json_object_get(root, "server_plaintext_port");
		if (jv != NULL && jv->type == JSON_NUMBER)
			g_config.server_plaintext_port = (int)jv->u.number;
		jv = json_object_get(root, "server_tls");
		if (jv != NULL && jv->type == JSON_BOOL)
			g_config.server_tls = jv->u.boolean;
		jv = json_object_get(root, "server_tls_port");
		if (jv != NULL && jv->type == JSON_NUMBER)
			g_config.server_tls_port = (int)jv->u.number;
	}
	/* ADR-0414: absent in state written before it, which is no default. */
	{
		const struct json_value *ja = json_object_get(root, "login_allow_groups");
		const struct json_value *jd = json_object_get(root, "login_deny_groups");
		size_t i;

		for (i = 0; ja != NULL && ja->type == JSON_ARRAY && i < ja->u.array.count &&
		            g_config.login_allow_group_count < LDAP_LOGIN_GROUPS_MAX;
		     i++) {
			const char *g = json_as_string(ja->u.array.items[i]);

			if (g != NULL && g[0] != '\0')
				snprintf(g_config.login_allow_groups[g_config.login_allow_group_count++],
				         LDAP_GROUP_NAME_MAX, "%s", g);
		}
		for (i = 0; jd != NULL && jd->type == JSON_ARRAY && i < jd->u.array.count &&
		            g_config.login_deny_group_count < LDAP_LOGIN_GROUPS_MAX;
		     i++) {
			const char *g = json_as_string(jd->u.array.items[i]);

			if (g != NULL && g[0] != '\0')
				snprintf(g_config.login_deny_groups[g_config.login_deny_group_count++],
				         LDAP_GROUP_NAME_MAX, "%s", g);
		}
	}
	/* ADR-0415: a stored value the validators would refuse is dropped,
	 * never rendered into a container's nslcd.conf. */
	{
		const char *s = json_as_string(json_object_get(root, "login_shell"));
		const char *h = json_as_string(json_object_get(root, "login_home"));

		if (s != NULL && ldap_login_shell_valid(s))
			snprintf(g_config.login_shell, sizeof(g_config.login_shell), "%s", s);
		if (h != NULL && ldap_login_home_valid(h))
			snprintf(g_config.login_home, sizeof(g_config.login_home), "%s", h);
	}
	json_free(root);
	return 0;
}

const struct ldap_config *ldap_config_get(void)
{
	/*
	 * base_dn is NOT independently authoritative (issue #80). The one
	 * canonical base DN is hostauth-config's ldap_base_dn
	 * (hostauth_ldap_base_dn(), ADR-0148) -- the same value glauth's own
	 * backend baseDN is kept in sync with on every write. Overlay it here
	 * so every reader (the nslcd/nsswitch ldap_login auto-staging, the
	 * {{LDAP:BASE_DN}} recipe token, GET /v1/ldap/config) sees that one
	 * true value and can never drift from what the registered servers
	 * actually serve -- exactly the drift that broke jump login. Empty
	 * (never configured) leaves whatever was stored untouched, matching
	 * ADR-0148's own "don't blank out a working value" posture.
	 */
	const char *canonical = hostauth_ldap_base_dn();

	if (canonical[0] != '\0')
		snprintf(g_config.base_dn, sizeof(g_config.base_dn), "%s", canonical);
	return &g_config;
}

/* ADR-0414: the two default login lists, as written to the state file
 * and to GET /ldap/config alike. */
static void login_defaults_write_json(struct json_writer *w)
{
	int i;

	jw_key(w, "login_allow_groups");
	jw_arr_open(w);
	for (i = 0; i < g_config.login_allow_group_count; i++)
		jw_str(w, g_config.login_allow_groups[i]);
	jw_arr_close(w);
	jw_key(w, "login_deny_groups");
	jw_arr_open(w);
	for (i = 0; i < g_config.login_deny_group_count; i++)
		jw_str(w, g_config.login_deny_groups[i]);
	jw_arr_close(w);
	/* ADR-0415: "" means none. */
	jw_key(w, "login_shell");
	jw_str(w, g_config.login_shell);
	jw_key(w, "login_home");
	jw_str(w, g_config.login_home);
}

/* Serializes the WHOLE config (allocation floors + issue #66's client
 * fields, bind_password included -- this file is the module's own
 * root-only state, the one place the credential legitimately lives)
 * and writes it atomically. Both setters below funnel through here so
 * neither can ever clobber the other's fields. */
static enum ldap_record_error ldap_config_persist(void)
{
	struct json_writer w;
	int rc;

	jw_init(&w);
	jw_obj_open(&w);
	jw_key(&w, "start_uid");
	jw_int(&w, g_config.start_uid);
	jw_key(&w, "start_gid");
	jw_int(&w, g_config.start_gid);
	jw_key(&w, "client_uri");
	jw_str(&w, g_config.client_uri);
	jw_key(&w, "base_dn");
	jw_str(&w, g_config.base_dn);
	jw_key(&w, "bind_dn");
	jw_str(&w, g_config.bind_dn);
	jw_key(&w, "bind_password");
	jw_str(&w, g_config.bind_password);
	jw_key(&w, "client_tls");
	jw_bool(&w, g_config.client_tls);
	jw_key(&w, "listeners_managed");
	jw_bool(&w, g_config.listeners_managed);
	jw_key(&w, "server_plaintext");
	jw_bool(&w, g_config.server_plaintext);
	jw_key(&w, "server_plaintext_port");
	jw_int(&w, g_config.server_plaintext_port);
	jw_key(&w, "server_tls");
	jw_bool(&w, g_config.server_tls);
	jw_key(&w, "server_tls_port");
	jw_int(&w, g_config.server_tls_port);
	login_defaults_write_json(&w);
	jw_obj_close(&w);
	rc = persist_atomic_write(g_config_state_path, w.buf, w.len);
	jw_free(&w);
	return rc == 0 ? LDAP_RECORD_OK : LDAP_RECORD_ERR_PERSIST_FAILED;
}

enum ldap_record_error ldap_config_set(int start_uid, int start_gid)
{
	int old_uid = g_config.start_uid, old_gid = g_config.start_gid;
	enum ldap_record_error rc;

	if (start_uid <= 0 || start_gid <= 0)
		return LDAP_RECORD_ERR_INVALID_FIELD;

	g_config.start_uid = start_uid;
	g_config.start_gid = start_gid;
	rc = ldap_config_persist();
	if (rc != LDAP_RECORD_OK) {
		g_config.start_uid = old_uid;
		g_config.start_gid = old_gid;
	}
	return rc;
}

/*
 * Every registered, running server must already hold a delivered leaf
 * before server_tls can be turned on. glauth told to serve TLS with no
 * certificate exits on its next config reload, so accepting the PUT
 * would take down a working server -- strictly worse than refusing a
 * setting. Checked once here rather than again at render time: one
 * gate, and the operator gets a named container instead of a fleet-wide
 * "something is missing".
 *
 * Returns 0 when every server is ready, or -1 with out_container filled.
 */
static int servers_have_tls_certs(char *out_container, size_t out_container_size)
{
	int i;

	for (i = 0; i < LDAP_SERVER_MAX; i++) {
		struct registry_entry *entry;
		char cert_path[PATH_MAX];
		struct stat st;

		if (g_bindings[i].container_name[0] == '\0')
			continue;
		entry = registry_find(g_bindings[i].container_name);
		if (entry == NULL || !entry->running)
			continue; /* already warned about loudly by the render */
		container_file_host_path(g_bindings[i].container_name,
		                          PKI_CONTAINER_CERT_DIR "/tls.crt", cert_path,
		                          sizeof(cert_path));
		if (stat(cert_path, &st) != 0 || st.st_size == 0) {
			if (out_container != NULL)
				snprintf(out_container, out_container_size, "%s",
				          g_bindings[i].container_name);
			return -1;
		}
	}
	return 0;
}

enum ldap_record_error ldap_config_set_listeners(int client_tls, int server_plaintext,
                                                  int server_plaintext_port, int server_tls,
                                                  int server_tls_port, char *out_container,
                                                  size_t out_container_size)
{
	struct ldap_config saved = g_config;
	enum ldap_record_error rc;
	int touched_server = 0;

	if (client_tls >= 0)
		g_config.client_tls = client_tls != 0;
	if (server_plaintext >= 0) {
		g_config.server_plaintext = server_plaintext != 0;
		touched_server = 1;
	}
	if (server_tls >= 0) {
		g_config.server_tls = server_tls != 0;
		touched_server = 1;
	}
	if (server_plaintext_port >= 0) {
		g_config.server_plaintext_port = server_plaintext_port;
		touched_server = 1;
	}
	if (server_tls_port >= 0) {
		g_config.server_tls_port = server_tls_port;
		touched_server = 1;
	}

	if (g_config.server_plaintext_port < 1 || g_config.server_plaintext_port > 65535 ||
	    g_config.server_tls_port < 1 || g_config.server_tls_port > 65535 ||
	    g_config.server_plaintext_port == g_config.server_tls_port) {
		g_config = saved;
		return LDAP_RECORD_ERR_INVALID_FIELD;
	}
	/* "Serving nothing" and "clients pointed at a disabled listener"
	 * are the same rule hostauth_set_config() applies to ldap_enabled:
	 * a saved state that cannot work is never accepted, because it
	 * reads as correct afterwards. */
	if (!g_config.server_plaintext && !g_config.server_tls) {
		g_config = saved;
		return LDAP_RECORD_ERR_INVALID_FIELD;
	}
	if ((g_config.client_tls && !g_config.server_tls) ||
	    (!g_config.client_tls && !g_config.server_plaintext)) {
		g_config = saved;
		return LDAP_RECORD_ERR_INVALID_FIELD;
	}
	/* Only when TURNING it on: a fleet that is already serving TLS has
	 * certificates by construction, and re-checking would refuse an
	 * unrelated PUT because some other container is momentarily
	 * mid-restart. */
	if (g_config.server_tls && !saved.server_tls &&
	    servers_have_tls_certs(out_container, out_container_size) != 0) {
		g_config = saved;
		return LDAP_RECORD_ERR_NO_SERVER_CERT;
	}

	if (touched_server)
		g_config.listeners_managed = 1;

	rc = ldap_config_persist();
	if (rc != LDAP_RECORD_OK) {
		g_config = saved;
		return rc;
	}
	/* Push the new listener state into every registered server now,
	 * rather than waiting for the next user/group write to carry it --
	 * the whole deliverable of #419 is that flipping a listener is one
	 * PUT, not a recipe edit and a recreate. glauth's own config
	 * watcher reloads on the write; no signal is sent (its
	 * watchconfig = true is confirmed against upstream's own
	 * startConfigWatcher()). */
	if (touched_server)
		ldap_record_sync_all();
	return LDAP_RECORD_OK;
}

enum ldap_record_error ldap_config_set_client(const char *client_uri, const char *base_dn,
                                               const char *bind_dn, const char *bind_password)
{
	struct ldap_config saved = g_config;
	enum ldap_record_error rc;

	if (client_uri != NULL)
		snprintf(g_config.client_uri, sizeof(g_config.client_uri), "%s", client_uri);
	if (base_dn != NULL)
		snprintf(g_config.base_dn, sizeof(g_config.base_dn), "%s", base_dn);
	if (bind_dn != NULL)
		snprintf(g_config.bind_dn, sizeof(g_config.bind_dn), "%s", bind_dn);
	if (bind_password != NULL)
		snprintf(g_config.bind_password, sizeof(g_config.bind_password), "%s", bind_password);
	rc = ldap_config_persist();
	if (rc != LDAP_RECORD_OK)
		g_config = saved;
	return rc;
}

static enum ldap_record_error login_list_check(const char *const *names, int count)
{
	int i;

	if (count > LDAP_LOGIN_GROUPS_MAX)
		return LDAP_RECORD_ERR_INVALID_FIELD;
	for (i = 0; i < count; i++) {
		if (names[i] == NULL || !simple_name_is_valid(names[i], LDAP_GROUP_NAME_MAX))
			return LDAP_RECORD_ERR_INVALID_FIELD;
		if (ldap_group_find(names[i]) == NULL)
			return LDAP_RECORD_ERR_GROUP_NOT_FOUND;
	}
	return LDAP_RECORD_OK;
}

enum ldap_record_error ldap_config_set_login_groups(const char *const *allow, int allow_count,
                                                     const char *const *deny, int deny_count)
{
	struct ldap_config saved = g_config;
	enum ldap_record_error rc;
	int i;

	if ((allow_count >= 0 && (rc = login_list_check(allow, allow_count)) != LDAP_RECORD_OK) ||
	    (deny_count >= 0 && (rc = login_list_check(deny, deny_count)) != LDAP_RECORD_OK))
		return rc;
	if (allow_count >= 0) {
		memset(g_config.login_allow_groups, 0, sizeof(g_config.login_allow_groups));
		for (i = 0; i < allow_count; i++)
			snprintf(g_config.login_allow_groups[i], LDAP_GROUP_NAME_MAX, "%s", allow[i]);
		g_config.login_allow_group_count = allow_count;
	}
	if (deny_count >= 0) {
		memset(g_config.login_deny_groups, 0, sizeof(g_config.login_deny_groups));
		for (i = 0; i < deny_count; i++)
			snprintf(g_config.login_deny_groups[i], LDAP_GROUP_NAME_MAX, "%s", deny[i]);
		g_config.login_deny_group_count = deny_count;
	}
	{
		/* Refused, not cut short, when the defaults' filter does not
		 * fit (LDAP_LOGIN_AUTHZ_MAX). */
		char line[LDAP_LOGIN_AUTHZ_MAX], err[128];

		if (ldap_login_authz_line(NULL, NULL, 1, line, sizeof(line), err, sizeof(err)) != 0) {
			g_config = saved;
			return LDAP_RECORD_ERR_INVALID_FIELD;
		}
	}
	rc = ldap_config_persist();
	if (rc != LDAP_RECORD_OK) {
		g_config = saved;
		return rc;
	}
	logstore_write("audit", "info",
	               "ldap: login defaults now allow %d group(s), deny %d group(s) (ADR-0414)",
	               g_config.login_allow_group_count, g_config.login_deny_group_count);
	return LDAP_RECORD_OK;
}

/* ADR-0415: an absolute path of [A-Za-z0-9._/-], with $uid allowed in a
 * home template only. Nothing nslcd's expressions read ($, \, ", }) can
 * appear otherwise, so the value cannot change the expression's meaning. */
static int login_path_valid(const char *s, int allow_uid)
{
	size_t i;

	if (s == NULL)
		return 0;
	if (s[0] == '\0')
		return 1;
	if (s[0] != '/' || strlen(s) >= LDAP_LOGIN_PATH_MAX)
		return 0;
	for (i = 0; s[i] != '\0'; i++) {
		char c = s[i];

		if (allow_uid && c == '$' && strncmp(s + i, "$uid", 4) == 0 &&
		    !((s[i + 4] >= 'A' && s[i + 4] <= 'Z') || (s[i + 4] >= 'a' && s[i + 4] <= 'z') ||
		      (s[i + 4] >= '0' && s[i + 4] <= '9') || s[i + 4] == '_')) {
			i += 3;
			continue;
		}
		if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
		      c == '.' || c == '_' || c == '/' || c == '-'))
			return 0;
	}
	return 1;
}

int ldap_login_shell_valid(const char *s)
{
	return login_path_valid(s, 0);
}

int ldap_login_home_valid(const char *s)
{
	return login_path_valid(s, 1);
}

enum ldap_record_error ldap_config_set_login_profile(const char *shell, const char *home)
{
	struct ldap_config saved = g_config;
	enum ldap_record_error rc;

	if ((shell != NULL && !ldap_login_shell_valid(shell)) ||
	    (home != NULL && !ldap_login_home_valid(home)))
		return LDAP_RECORD_ERR_INVALID_FIELD;
	if (shell != NULL)
		snprintf(g_config.login_shell, sizeof(g_config.login_shell), "%s", shell);
	if (home != NULL)
		snprintf(g_config.login_home, sizeof(g_config.login_home), "%s", home);
	rc = ldap_config_persist();
	if (rc != LDAP_RECORD_OK) {
		g_config = saved;
		return rc;
	}
	logstore_write("audit", "info",
	               "ldap: the directory's default shell is now \"%s\", home \"%s\" (ADR-0415)",
	               g_config.login_shell, g_config.login_home);
	/* The servers' config carries the default for users with none. */
	ldap_record_sync_all();
	return LDAP_RECORD_OK;
}

void ldap_login_home_for(const char *user, char *out, size_t out_size)
{
	const char *t = g_config.login_home;
	size_t o = 0;

	out[0] = '\0';
	while (*t != '\0' && o + 1 < out_size) {
		if (strncmp(t, "$uid", 4) == 0) {
			o += (size_t)snprintf(out + o, out_size - o, "%s", user);
			if (o >= out_size)
				o = out_size - 1;
			t += 4;
		} else {
			out[o++] = *t++;
		}
	}
	out[o] = '\0';
}

int ldap_login_profile_check(const struct json_value *body, char *err, size_t err_size)
{
	static const char *const keys[2] = {"ldap_login_shell", "ldap_login_home"};
	char line[LDAP_LOGIN_AUTHZ_MAX];
	int k;

	for (k = 0; k < 2 && body != NULL; k++) {
		const struct json_value *jv = json_object_get(body, keys[k]);

		if (jv != NULL &&
		    (jv->type != JSON_STRING || !login_path_valid(jv->u.string, k == 1))) {
			snprintf(err, err_size,
			         "%s must be an absolute path of letters, digits and . _ / -%s, or "
			         "\"\" for none",
			         keys[k], k == 1 ? " (and $uid for the user's name)" : "");
			return -1;
		}
	}
	/* The group lists as create renders them, with the host defaults it
	 * may take, so a bad name or an oversize filter is refused here. */
	return ldap_login_authz_line(body != NULL ? json_object_get(body, "ldap_allow_groups") : NULL,
	                             body != NULL ? json_object_get(body, "ldap_deny_groups") : NULL,
	                             1, line, sizeof(line), err, err_size);
}

/* ADR-0415: a container's own value as a constant map line, replacing
 * the user's on that container; nothing when it declares none. */
static size_t login_profile_line(char *out, size_t off, size_t out_size,
                                 const struct json_value *body, const char *key, const char *attr)
{
	const struct json_value *jv = body != NULL ? json_object_get(body, key) : NULL;

	if (jv == NULL || jv->type != JSON_STRING || jv->u.string[0] == '\0')
		return off;
	return off + (size_t)snprintf(out + off, out_size > off ? out_size - off : 0,
	                              "map passwd %s \"%s\"\n", attr, jv->u.string);
}

int ldap_login_lines(const struct json_value *body, int use_defaults, char *out,
                     size_t out_size, char *err, size_t err_size)
{
	size_t off;

	if (ldap_login_authz_line(body != NULL ? json_object_get(body, "ldap_allow_groups") : NULL,
	                          body != NULL ? json_object_get(body, "ldap_deny_groups") : NULL,
	                          use_defaults, out, out_size, err, err_size) != 0)
		return -1;
	if (ldap_login_profile_check(body, err, err_size) != 0)
		return -1;
	off = strlen(out);
	off = login_profile_line(out, off, out_size, body, "ldap_login_shell", "loginShell");
	off = login_profile_line(out, off, out_size, body, "ldap_login_home", "homeDirectory");
	if (off >= out_size) {
		snprintf(err, err_size, "this container's login lines do not fit");
		return -1;
	}
	return 0;
}

/* ADR-0414: appends "(memberOf=ou=<g>,ou=groups,<base>)" for each name,
 * either from a container's JSON array (checked) or a host default list
 * (as stored). Returns the new offset, or (size_t)-1 with err written. */
static size_t login_members_append(char *out, size_t off, size_t out_size,
                                   const struct json_value *jlist,
                                   char defaults[][LDAP_GROUP_NAME_MAX], int default_count,
                                   const char *field, const char *base_dn, char *err,
                                   size_t err_size)
{
	int n = jlist != NULL ? (int)jlist->u.array.count : default_count, i;

	for (i = 0; i < n; i++) {
		const char *g = jlist != NULL ? json_as_string(jlist->u.array.items[i]) : defaults[i];

		if (jlist != NULL) {
			if (g == NULL || !simple_name_is_valid(g, LDAP_GROUP_NAME_MAX)) {
				snprintf(err, err_size, "%s entries must be plain group names", field);
				return (size_t)-1;
			}
			if (ldap_group_find(g) == NULL) {
				snprintf(err, err_size,
				         "%s names group \"%s\", which does not exist -- create it first, so "
				         "a typo cannot silently lock everyone out",
				         field, g);
				return (size_t)-1;
			}
		}
		off += (size_t)snprintf(out + off, out_size > off ? out_size - off : 0,
		                         "(memberOf=ou=%s,ou=groups,%s)", g, base_dn);
		if (off >= out_size) {
			snprintf(err, err_size, "too many login groups for one nslcd filter");
			return (size_t)-1;
		}
	}
	return off;
}

/* One effective list: the container's own when it declares one, else
 * the host default, and which it was -- "owner_only" when the container
 * declares none and is owner-only, so no default applies (ADR-0412). */
static void login_list_write_json(struct json_writer *w, const char *key, const char *from_key,
                                  const struct json_value *jlist,
                                  char defaults[][LDAP_GROUP_NAME_MAX], int default_count,
                                  int use_defaults)
{
	int own = jlist != NULL && jlist->type == JSON_ARRAY;
	int n = own ? (int)jlist->u.array.count : use_defaults ? default_count : 0, i;

	jw_key(w, key);
	jw_arr_open(w);
	for (i = 0; i < n; i++) {
		const char *g = own ? json_as_string(jlist->u.array.items[i]) : defaults[i];

		if (g != NULL)
			jw_str(w, g);
	}
	jw_arr_close(w);
	jw_key(w, from_key);
	jw_str(w, own ? "container" : use_defaults ? "host" : "owner_only");
}

void ldap_login_effective_write_json(const struct json_value *jallow,
                                     const struct json_value *jdeny, int use_defaults,
                                     struct json_writer *w)
{
	login_list_write_json(w, "allow", "allow_from", jallow, g_config.login_allow_groups,
	                      g_config.login_allow_group_count, use_defaults);
	login_list_write_json(w, "deny", "deny_from", jdeny, g_config.login_deny_groups,
	                      g_config.login_deny_group_count, use_defaults);
}

/* ADR-0415: a container read's shell or home: the container's own value,
 * which replaces the user's there, or null (the user's own, or the
 * directory's default). */
static void login_profile_write_json(struct json_writer *w, const struct json_value *body,
                                     const char *key, const char *out_key)
{
	const struct json_value *jv = json_object_get(body, key);

	jw_key(w, out_key);
	if (jv != NULL && jv->type == JSON_STRING && jv->u.string[0] != '\0')
		jw_str(w, jv->u.string);
	else
		jw_null(w);
}

/* The line of `text` that starts with `prefix`, "" when none; for the
 * applied comparison. */
static void login_line_of(const char *text, const char *prefix, char *out, size_t out_size)
{
	const char *p = text;
	size_t pl = strlen(prefix);

	out[0] = '\0';
	while (p != NULL && *p != '\0') {
		const char *end = strchr(p, '\n');
		size_t len = end != NULL ? (size_t)(end - p) : strlen(p);

		if (len >= pl && strncmp(p, prefix, pl) == 0) {
			snprintf(out, out_size, "%.*s", (int)len, p);
			return;
		}
		p = end != NULL ? end + 1 : NULL;
	}
}

void ldap_login_container_write_json(const struct json_value *body_root, const char *name,
                                     int running, struct json_writer *w)
{
	static const char *const prefixes[3] = {"pam_authz_search ", "map passwd loginShell ",
	                                        "map passwd homeDirectory "};
	const struct json_value *jl =
	    body_root != NULL ? json_object_get(body_root, "ldap_client") : NULL;
	int use_defaults;

	jw_key(w, "ldap_login");
	if (jl == NULL || jl->type != JSON_BOOL || !jl->u.boolean) {
		jw_null(w);
		return;
	}
	use_defaults = !hostauth_list_contains(HOSTAUTH_LIST_OWNER_ONLY, name);
	jw_obj_open(w);
	ldap_login_effective_write_json(json_object_get(body_root, "ldap_allow_groups"),
	                                json_object_get(body_root, "ldap_deny_groups"), use_defaults,
	                                w);
	login_profile_write_json(w, body_root, "ldap_login_shell", "shell");
	login_profile_write_json(w, body_root, "ldap_login_home", "home");
	/*
	 * applied: whether each login line those settings render is the one
	 * in the running container's nslcd.conf (written only at a start),
	 * and it has no other. null when not running.
	 */
	jw_key(w, "applied");
	if (!running) {
		jw_null(w);
	} else {
		static char want[LDAP_LOGIN_AUTHZ_MAX + 2 * (LDAP_LOGIN_PATH_MAX + 64)];
		char err[128], path[PATH_MAX], a[LDAP_LOGIN_AUTHZ_MAX], b[LDAP_LOGIN_AUTHZ_MAX];
		char *have = NULL;
		size_t have_len = 0;
		int applied = 0, k;

		container_file_host_path(name, "/etc/nslcd.conf", path, sizeof(path));
		if (ldap_login_lines(body_root, use_defaults, want, sizeof(want), err, sizeof(err)) ==
		        0 &&
		    persist_read_file(path, &have, &have_len) == 0 && have != NULL) {
			applied = 1;
			for (k = 0; k < 3 && applied; k++) {
				login_line_of(want, prefixes[k], a, sizeof(a));
				login_line_of(have, prefixes[k], b, sizeof(b));
				applied = strcmp(a, b) == 0;
			}
		}
		free(have);
		jw_bool(w, applied);
	}
	jw_obj_close(w);
}

int ldap_login_authz_line(const struct json_value *jallow, const struct json_value *jdeny,
                          int use_defaults,
                          char *out, size_t out_size, char *err, size_t err_size)
{
	const struct ldap_config *lc = ldap_config_get();
	int allow_n, deny_n, dallow, ddeny;
	size_t off = 0;

	out[0] = '\0';
	if ((jallow != NULL && jallow->type != JSON_ARRAY) ||
	    (jdeny != NULL && jdeny->type != JSON_ARRAY)) {
		snprintf(err, err_size, "ldap_allow_groups and ldap_deny_groups must be arrays of "
		                        "group names");
		return -1;
	}
	dallow = use_defaults ? lc->login_allow_group_count : 0;
	ddeny = use_defaults ? lc->login_deny_group_count : 0;
	allow_n = jallow != NULL ? (int)jallow->u.array.count : dallow;
	deny_n = jdeny != NULL ? (int)jdeny->u.array.count : ddeny;
	if (allow_n == 0 && deny_n == 0)
		return 0;
	off += (size_t)snprintf(out, out_size,
	                         "pam_authz_search (&(objectClass=posixAccount)(uid=$username)");
	if (allow_n > 0) {
		off += (size_t)snprintf(out + off, out_size > off ? out_size - off : 0, "(|");
		off = login_members_append(out, off, out_size, jallow, g_config.login_allow_groups,
		                           dallow, "ldap_allow_groups",
		                           lc->base_dn, err, err_size);
		if (off == (size_t)-1)
			return -1;
		off += (size_t)snprintf(out + off, out_size > off ? out_size - off : 0, ")");
	}
	if (deny_n > 0) {
		off += (size_t)snprintf(out + off, out_size > off ? out_size - off : 0, "(!(|");
		off = login_members_append(out, off, out_size, jdeny, g_config.login_deny_groups,
		                           ddeny, "ldap_deny_groups",
		                           lc->base_dn, err, err_size);
		if (off == (size_t)-1)
			return -1;
		off += (size_t)snprintf(out + off, out_size > off ? out_size - off : 0, "))");
	}
	off += (size_t)snprintf(out + off, out_size > off ? out_size - off : 0, ")\n");
	if (off >= out_size) {
		snprintf(err, err_size, "too many login groups for one nslcd filter");
		return -1;
	}
	return 0;
}

/*
 * The open half: object opened, every stored field written, NOT closed
 * -- so a caller can append a field of its own before closing. The one
 * caller that does is GET /ldap/config, which appends
 * effective_client_uri (issue #84): what clients are actually handed
 * right now is a different question from what is configured, and
 * deriving it needs the registry and health state, neither of which
 * this module can see.
 */
void ldap_config_write_json_open(struct json_writer *w)
{
	/*
	 * Sync g_config.base_dn to the canonical hostauth value before
	 * reading it below (issue #80) -- so the reported base_dn matches
	 * what the nslcd auto-staging and {{LDAP:BASE_DN}} token actually
	 * use, never a stale stored copy. ldap_config_get() does the overlay.
	 */
	ldap_config_get();

	jw_obj_open(w);
	jw_key(w, "start_uid");
	jw_int(w, g_config.start_uid);
	jw_key(w, "start_gid");
	jw_int(w, g_config.start_gid);
	/* Issue #66: client-login fields. The bind credential is NEVER
	 * echoed -- only whether one is set (the PKI-private-key posture). */
	jw_key(w, "client_uri");
	if (g_config.client_uri[0] != '\0')
		jw_str(w, g_config.client_uri);
	else
		jw_null(w);
	jw_key(w, "base_dn");
	if (g_config.base_dn[0] != '\0')
		jw_str(w, g_config.base_dn);
	else
		jw_null(w);
	jw_key(w, "bind_dn");
	if (g_config.bind_dn[0] != '\0')
		jw_str(w, g_config.bind_dn);
	else
		jw_null(w);
	jw_key(w, "client_tls");
	jw_bool(w, g_config.client_tls);
	jw_key(w, "listeners_managed");
	jw_bool(w, g_config.listeners_managed);
	jw_key(w, "server_plaintext");
	jw_bool(w, g_config.server_plaintext);
	jw_key(w, "server_plaintext_port");
	jw_int(w, g_config.server_plaintext_port);
	jw_key(w, "server_tls");
	jw_bool(w, g_config.server_tls);
	jw_key(w, "server_tls_port");
	jw_int(w, g_config.server_tls_port);
	jw_key(w, "bind_password_set");
	jw_bool(w, g_config.bind_password[0] != '\0');
	login_defaults_write_json(w);
}

void ldap_config_write_json(struct json_writer *w)
{
	ldap_config_write_json_open(w);
	jw_obj_close(w);
}

int ldap_user_uidnumber_in_range(long long lo, long long hi)
{
	int i;

	for (i = 0; i < LDAP_USER_MAX; i++) {
		if (g_users[i].name[0] != '\0' && (long long)g_users[i].uidnumber >= lo &&
		    (long long)g_users[i].uidnumber <= hi)
			return 1;
	}
	return 0;
}

struct ldap_group *ldap_group_find(const char *name)
{
	int i;

	for (i = 0; i < LDAP_GROUP_MAX; i++) {
		if (g_groups[i].name[0] != '\0' && strcmp(g_groups[i].name, name) == 0)
			return &g_groups[i];
	}
	return NULL;
}

struct ldap_group *ldap_group_find_by_gid(int gidnumber)
{
	int i;

	for (i = 0; i < LDAP_GROUP_MAX; i++) {
		if (g_groups[i].name[0] != '\0' && g_groups[i].gidnumber == gidnumber)
			return &g_groups[i];
	}
	return NULL;
}

struct ldap_user *ldap_user_find(const char *name)
{
	int i;

	for (i = 0; i < LDAP_USER_MAX; i++) {
		if (g_users[i].name[0] != '\0' && strcmp(g_users[i].name, name) == 0)
			return &g_users[i];
	}
	return NULL;
}

/*
 * Appends a TOML basic (double-quoted) string literal for s onto
 * buf[*off..bufsize), escaping backslash/quote/control characters --
 * these fields (givenname/sn/mail/loginshell/homedirectory) are
 * REST-supplied free text, so this is real injection prevention, not
 * defensive-for-its-own-sake: an unescaped '"' in, say, a submitted
 * "sn" value could otherwise break out of the string and let the
 * request forge additional TOML keys/stanzas in glauth's own config.
 * *off is left at bufsize (a sentinel) once truncated, so every
 * subsequent append becomes a cheap no-op instead of corrupting
 * already-written content -- checked once at the end by the caller.
 */
static void toml_append_string(char *buf, size_t bufsize, size_t *off, const char *s)
{
	size_t i;

	if (*off >= bufsize)
		return;
	buf[(*off)++] = '"';
	for (i = 0; s[i] != '\0' && *off < bufsize; i++) {
		unsigned char c = (unsigned char)s[i];

		if (c == '\\' || c == '"') {
			if (*off + 2 > bufsize) {
				*off = bufsize;
				return;
			}
			buf[(*off)++] = '\\';
			buf[(*off)++] = (char)c;
		} else if (c == '\n' || c == '\r' || c == '\t' || c < 0x20) {
			char esc[7];
			int n;

			if (c == '\n')
				n = snprintf(esc, sizeof(esc), "\\n");
			else if (c == '\r')
				n = snprintf(esc, sizeof(esc), "\\r");
			else if (c == '\t')
				n = snprintf(esc, sizeof(esc), "\\t");
			else
				n = snprintf(esc, sizeof(esc), "\\u%04x", c);
			if (n < 0 || *off + (size_t)n > bufsize) {
				*off = bufsize;
				return;
			}
			memcpy(buf + *off, esc, (size_t)n);
			*off += (size_t)n;
		} else {
			buf[(*off)++] = (char)c;
		}
	}
	if (*off >= bufsize) {
		*off = bufsize;
		return;
	}
	buf[(*off)++] = '"';
}

static void toml_append_raw(char *buf, size_t bufsize, size_t *off, const char *s)
{
	size_t len;

	if (*off >= bufsize)
		return;
	len = strlen(s);
	if (*off + len >= bufsize) {
		*off = bufsize;
		return;
	}
	memcpy(buf + *off, s, len);
	*off += len;
}

/*
 * A bcrypt string as glauth reads it: hex of its bytes, as a TOML
 * string. glauth hex-decodes passbcrypt and every passappbcrypt entry
 * before the bcrypt compare (see render_users_groups_toml()), so the
 * literal "$2b$12$..." would parse and then fail every bind. One
 * encoder for both fields.
 */
static void toml_append_bcrypt_hex(char *buf, size_t bufsize, size_t *off, const char *hash)
{
	char hex[PWHASH_BCRYPT_LEN * 2 + 1];
	size_t k;

	for (k = 0; hash[k] != '\0' && k < PWHASH_BCRYPT_LEN; k++)
		snprintf(hex + k * 2, 3, "%02x", (unsigned char)hash[k]);
	hex[k * 2] = '\0';
	toml_append_string(buf, bufsize, off, hex);
}

static void toml_append_int(char *buf, size_t bufsize, size_t *off, int v)
{
	char num[16];

	snprintf(num, sizeof(num), "%d", v);
	toml_append_raw(buf, bufsize, off, num);
}

/*
 * Renders every currently-defined user/group as glauth "config"
 * datastore TOML array-of-tables stanzas (field names/casing verified
 * directly against glauth's own v2/pkg/config/config.go User/Group
 * structs -- e.g. "homedir", not "homedirectory", a real difference
 * from the SQLite backend's own column name this project briefly
 * considered) into buf. Returns the number of bytes written, or (size_t)-1
 * if the content didn't fit (matching dns_write_hosts_file()'s own
 * "truncate gracefully, never overrun" discipline).
 */
static size_t render_users_groups_toml(char *buf, size_t bufsize)
{
	size_t off = 0;
	int i;

	for (i = 0; i < LDAP_GROUP_MAX; i++) {
		const struct ldap_group *g = &g_groups[i];

		if (g->name[0] == '\0')
			continue;
		toml_append_raw(buf, bufsize, &off, "\n[[groups]]\nname = ");
		toml_append_string(buf, bufsize, &off, g->name);
		toml_append_raw(buf, bufsize, &off, "\ngidnumber = ");
		toml_append_int(buf, bufsize, &off, g->gidnumber);
		toml_append_raw(buf, bufsize, &off, "\n");
	}
	for (i = 0; i < LDAP_USER_MAX; i++) {
		const struct ldap_user *u = &g_users[i];

		if (u->name[0] == '\0')
			continue;
		toml_append_raw(buf, bufsize, &off, "\n[[users]]\nname = ");
		toml_append_string(buf, bufsize, &off, u->name);
		toml_append_raw(buf, bufsize, &off, "\nuidnumber = ");
		toml_append_int(buf, bufsize, &off, u->uidnumber);
		toml_append_raw(buf, bufsize, &off, "\nprimarygroup = ");
		toml_append_int(buf, bufsize, &off, u->primarygroup);
		if (u->secondary_group_count > 0) {
			int j;

			/* ADR-0144: glauth's own User.OtherGroups []int, field name
			 * lowercased with no toml tag -- same "verified directly
			 * against glauth's real struct, no tag means lowercase the
			 * exact Go field name" convention every other field in this
			 * render function already follows (see this function's own
			 * top comment). */
			toml_append_raw(buf, bufsize, &off, "\nothergroups = [");
			for (j = 0; j < u->secondary_group_count; j++) {
				if (j > 0)
					toml_append_raw(buf, bufsize, &off, ", ");
				toml_append_int(buf, bufsize, &off, u->secondary_groups[j]);
			}
			toml_append_raw(buf, bufsize, &off, "]");
		}
		toml_append_raw(buf, bufsize, &off, "\ngivenname = ");
		toml_append_string(buf, bufsize, &off, u->givenname);
		toml_append_raw(buf, bufsize, &off, "\nsn = ");
		toml_append_string(buf, bufsize, &off, u->sn);
		toml_append_raw(buf, bufsize, &off, "\nmail = ");
		toml_append_string(buf, bufsize, &off, u->mail);
		/*
		 * ADR-0415: a user with no shell or home of their own gets the
		 * directory's default, the lowest layer, where glauth would
		 * otherwise answer /bin/bash and /home/<name>
		 * (v2/pkg/handler/config.go:214-223 at v2.4.0, read by
		 * probe-glauthshell@3-1). No default leaves "" as before.
		 */
		{
			char home[LDAP_USER_FIELD_MAX];

			if (u->homedirectory[0] != '\0')
				snprintf(home, sizeof(home), "%s", u->homedirectory);
			else
				ldap_login_home_for(u->name, home, sizeof(home));
			toml_append_raw(buf, bufsize, &off, "\nloginshell = ");
			toml_append_string(buf, bufsize, &off,
			                   u->loginshell[0] != '\0' ? u->loginshell : g_config.login_shell);
			toml_append_raw(buf, bufsize, &off, "\nhomedir = ");
			toml_append_string(buf, bufsize, &off, home);
		}
		toml_append_raw(buf, bufsize, &off, "\ndisabled = ");
		toml_append_raw(buf, bufsize, &off, u->disabled ? "true" : "false");
		if (u->passbcrypt[0] != '\0') {
			/*
			 * ADR-0144: glauth's own config-backend bind path (pkg/handler/
			 * ldapopshelper.go) calls hex.DecodeString(user.PassBcrypt)
			 * BEFORE treating the result as the actual bcrypt hash bytes
			 * to compare against -- confirmed directly against glauth's
			 * own real source, and against live behavior: writing the
			 * literal bcrypt string here (an earlier version of this
			 * function did exactly that) parses fine as TOML, but every
			 * single bind then failed with glauth's own "invalid
			 * credentials, incorrect stored hash", since hex-decoding an
			 * already-ASCII "$2b$12$..." string does not recover that
			 * same string. The bcrypt hash is ASCII-only (base64 alphabet
			 * plus "$"), so this is a plain byte-for-byte hex encoding of
			 * the string's own bytes, not a real transcoding -- glauth
			 * hex-decodes it right back before ever touching bcrypt.
			 */
			toml_append_raw(buf, bufsize, &off, "\npassbcrypt = ");
			toml_append_bcrypt_hex(buf, bufsize, &off, u->passbcrypt);
		} else {
			/*
			 * #784: a user with no main password bound with ANY
			 * password. Measured on the site's directory, 2026-12-06,
			 * before 0.2.57-763: a wrong password bound for every
			 * app-password-only account and was refused (49) for an
			 * account with a main password; an unknown DN got 49.
			 * glauth logs "Bind success using app pw" for an app
			 * password, so it compares app passwords first; that it
			 * then answers success when no main password is set is
			 * the measured behaviour, not read from its source.
			 * After 0.2.57-763 a wrong password got 49 on both
			 * servers and real app passwords bound. A user with no main password
			 * gets a stored hash no password can match: "00" hex-
			 * decodes to one zero byte, which bcrypt rejects as a
			 * malformed hash, and glauth refuses the bind ("incorrect
			 * stored hash", the failure this function's hex note above
			 * records). App passwords are compared before it and keep
			 * working. ldap_user_can_log_in() still reads the real
			 * (empty) field, so this account still counts as having no
			 * password for host auth (#720).
			 */
			toml_append_raw(buf, bufsize, &off, "\npassbcrypt = \"00\"");
		}
		if (u->app_password_count > 0) {
			/*
			 * ADR-0317 section 8 (#543): glauth's User.PassAppBcrypt
			 * []string, TOML key passappbcrypt, each entry hex-decoded
			 * before the bcrypt compare exactly as passbcrypt is -- read
			 * from the pinned glauth 2.4.0 source by
			 * probe-glauth-apppass@1 on 192.168.15.95, 2026-09-29
			 * (pkg/config/config.go:94; pkg/handler/ldapopshelper.go:
			 * 133-146, which checks app passwords before the main one).
			 */
			int a;

			toml_append_raw(buf, bufsize, &off, "\npassappbcrypt = [");
			for (a = 0; a < u->app_password_count; a++) {
				if (a > 0)
					toml_append_raw(buf, bufsize, &off, ", ");
				toml_append_bcrypt_hex(buf, bufsize, &off, u->app_passwords[a].passbcrypt);
			}
			toml_append_raw(buf, bufsize, &off, "]");
		}
		if (u->ssh_public_key[0] != '\0') {
			/*
			 * ADR-0144 task #838: glauth's own User.SSHKeys []string
			 * (pkg/config/config.go), TOML tag "sshkeys" -- the real LDAP
			 * Public Key (LPK) convention, exposed as the `sshPublicKey`
			 * attribute by default (glauth's own backend-level SSHKeyAttr,
			 * left at its default here since this project stages no
			 * override). This project's own data model holds exactly one
			 * key per user (ldap_user's own single ssh_public_key field,
			 * not a list), so this always renders a single-element array
			 * -- glauth's own field is a real []string regardless of how
			 * many entries are populated, confirmed directly against its
			 * source (same "verified against glauth's real struct"
			 * convention every other field in this function follows).
			 * This is what a live AuthorizedKeysCommand ldapsearch (task
			 * #838's own next part) queries for -- replacing the
			 * file-rendered authorized_keys mechanism this whole ADR set
			 * out to retire.
			 */
			toml_append_raw(buf, bufsize, &off, "\nsshkeys = [");
			toml_append_string(buf, bufsize, &off, u->ssh_public_key);
			toml_append_raw(buf, bufsize, &off, "]");
		}
		toml_append_raw(buf, bufsize, &off, "\n");
		if (u->can_search) {
			/* Task #727: a minimal, self-only capability grant for an
			 * auto-provisioned service account -- syntax verified
			 * directly against glauth's own real sample config
			 * (v2/sample-simple.cfg's own "[[users.capabilities]]"
			 * nested array-of-tables under a [[users]] entry). */
			toml_append_raw(buf, bufsize, &off,
			                 "  [[users.capabilities]]\n  action = \"search\"\n  object = \"*\"\n");
		}
	}
	return off >= bufsize ? (size_t)-1 : off;
}

/*
 * Writes the current user/group set into full_path -- the container's
 * own glauth config file, reached via /proc/<pid>/root/<config_path>
 * exactly like dns_write_hosts_file() reaches a DNS server's own
 * hosts file. Unlike that file, this one also carries the operator's
 * own bootstrap settings (backend/listen/TLS, staged once at container
 * creation via the same --file= convention lldap.recipe already
 * established), which must survive untouched: this function reads the
 * CURRENT file content first, finds the first "\n[[users]]" or
 * "\n[[groups]]" byte offset (an unambiguous TOML array-of-tables
 * boundary -- these headers can only start a line at column 0) and
 * truncates there before appending the freshly-rendered tail. No
 * marker found yet (a fresh base config with no managed section):
 * the fresh content is simply appended at the existing EOF. No SIGHUP
 * or other signal is sent -- glauth's own fsnotify config watcher
 * (v2/glauth.go's startConfigWatcher(), active whenever the operator's
 * base config sets `watchconfig = true`) notices the write and
 * reloads on its own, confirmed directly against glauth's real source.
 */
/*
 * ADR-0148: finds a "baseDN = "..."" line anywhere within [prefix,
 * prefix+prefix_len) -- the operator-authored portion of a registered
 * glauth server's own config, never the managed [[users]]/[[groups]]
 * tail this file's own render already owns -- and rewrites just its
 * quoted value to new_basedn, leaving every other byte (the line's
 * own indentation, everything else in [backend]/[ldap]/[behaviors])
 * untouched. Matches glauth's own real, confirmed convention
 * (double-quoted TOML basic strings, e.g. `baseDN = "dc=glauth,dc=com"`
 * -- see sample-simple.cfg) -- a config spelling it with single quotes,
 * or omitting it entirely, is a legitimate no-op (*out_buf untouched,
 * returns 0): this function only ever edits a value already present in
 * the exact form it recognizes, it never invents structure the
 * operator's own file doesn't already have. On a real match, *out_buf
 * is a fresh malloc'd copy of the full rewritten prefix (caller frees)
 * and *out_len its length; returns 1. Returns -1 only on malloc
 * failure. */
static int rewrite_basedn(const char *prefix, size_t prefix_len, const char *new_basedn,
                           char **out_buf, size_t *out_len)
{
	const char *end = prefix + prefix_len;
	const char *line_start = prefix;
	const char *key = NULL;
	const char *eq, *quote_open, *quote_close;
	size_t head_len, new_len, tail_len;
	char *buf;

	for (;;) {
		const char *t = line_start;
		const char *nl;

		while (t < end && (*t == ' ' || *t == '\t'))
			t++;
		if ((size_t)(end - t) >= 6 && strncmp(t, "baseDN", 6) == 0) {
			key = t;
			break;
		}
		nl = memchr(line_start, '\n', (size_t)(end - line_start));
		if (nl == NULL)
			return 0; /* no baseDN line at all -- legitimate no-op */
		line_start = nl + 1;
	}

	eq = key + 6;
	while (eq < end && (*eq == ' ' || *eq == '\t'))
		eq++;
	if (eq >= end || *eq != '=')
		return 0;
	eq++;
	while (eq < end && (*eq == ' ' || *eq == '\t'))
		eq++;
	if (eq >= end || *eq != '"')
		return 0; /* not a double-quoted value -- see this function's own comment */
	quote_open = eq;
	quote_close = memchr(quote_open + 1, '"', (size_t)(end - (quote_open + 1)));
	if (quote_close == NULL)
		return 0;

	head_len = (size_t)(quote_open + 1 - prefix);
	new_len = strlen(new_basedn);
	tail_len = (size_t)(end - quote_close);

	buf = malloc(head_len + new_len + tail_len);
	if (buf == NULL)
		return -1;
	memcpy(buf, prefix, head_len);
	memcpy(buf + head_len, new_basedn, new_len);
	memcpy(buf + head_len + new_len, quote_close, tail_len);
	*out_buf = buf;
	*out_len = head_len + new_len + tail_len;
	return 1;
}

/*
 * #419: rewrites one TOML section's own key/value lines inside the
 * operator-authored prefix, so glauth's [ldap]/[ldaps] listeners are
 * configuration rather than literal recipe text. Same ownership terms
 * ADR-0148 set for baseDN, one step further: the operator's file
 * supplies the initial value and the API owns it from then on.
 *
 * Deliberately less conservative than rewrite_basedn(), which is a
 * no-op when the line is absent because inventing a baseDN would be
 * inventing policy. Here an absent section IS the normal state of a
 * hand-written config, and leaving it alone would mean the switch
 * silently does nothing -- the #418 failure shape. So: a key present
 * in the section is rewritten in place, a key absent is inserted at the
 * section's end, and an absent section is appended whole.
 *
 * THE SECTION HEADER MUST MATCH EXACTLY, not by prefix. "[ldap]" is a
 * prefix of "[ldaps]", so a strncmp here would rewrite the wrong
 * section's `enabled` and produce the exact inverse of what was asked
 * -- on every registered server at once, on one PUT. The header is
 * therefore matched at column 0 with its closing bracket and only
 * horizontal whitespace to end of line.
 *
 * Returns 0 with *out_buf/*out_len set to a fresh malloc'd prefix
 * (caller frees), or -1 on allocation failure.
 */
static const char *section_bound(const char *p, const char *end, const char *name)
{
	size_t nlen = strlen(name);
	const char *line = p;

	while (line < end) {
		const char *nl = memchr(line, '\n', (size_t)(end - line));
		const char *eol = nl != NULL ? nl : end;

		if ((size_t)(eol - line) >= nlen + 2 && line[0] == '[' &&
		    strncmp(line + 1, name, nlen) == 0 && line[1 + nlen] == ']') {
			const char *t = line + 2 + nlen;

			while (t < eol && (*t == ' ' || *t == '\t' || *t == '\r'))
				t++;
			if (t == eol)
				return line;
		}
		if (nl == NULL)
			break;
		line = nl + 1;
	}
	return NULL;
}

/* End of the section starting at `hdr`: the next line that begins a new
 * table at column 0 ('[' in the first column), or `end`. */
static const char *section_end(const char *hdr, const char *end)
{
	const char *nl = memchr(hdr, '\n', (size_t)(end - hdr));
	const char *line = nl != NULL ? nl + 1 : end;

	while (line < end) {
		if (*line == '[')
			return line;
		nl = memchr(line, '\n', (size_t)(end - line));
		if (nl == NULL)
			break;
		line = nl + 1;
	}
	return end;
}

/* The "  key = ..." line for `key` within [sec_start, sec_end), or NULL.
 * Leading whitespace is skipped, so glauth's own two-space indentation
 * and an unindented spelling both match. */
static const char *section_key_line(const char *sec_start, const char *sec_end, const char *key,
                                     const char **out_line_end)
{
	size_t klen = strlen(key);
	const char *nl = memchr(sec_start, '\n', (size_t)(sec_end - sec_start));
	const char *line = nl != NULL ? nl + 1 : sec_end;

	while (line < sec_end) {
		const char *le = memchr(line, '\n', (size_t)(sec_end - line));
		const char *eol = le != NULL ? le : sec_end;
		const char *t = line;

		while (t < eol && (*t == ' ' || *t == '\t'))
			t++;
		if ((size_t)(eol - t) > klen && strncmp(t, key, klen) == 0) {
			const char *a = t + klen;

			while (a < eol && (*a == ' ' || *a == '\t'))
				a++;
			if (a < eol && *a == '=') {
				*out_line_end = le != NULL ? le + 1 : eol;
				return line;
			}
		}
		if (le == NULL)
			break;
		line = le + 1;
	}
	return NULL;
}

struct kv {
	const char *key;
	char value[128];
};

static int rewrite_section(const char *prefix, size_t prefix_len, const char *section,
                            const struct kv *kvs, int kv_count, char **out_buf, size_t *out_len)
{
	const char *end = prefix + prefix_len;
	const char *hdr = section_bound(prefix, end, section);
	char *buf;
	size_t cap = prefix_len + 512 + (size_t)kv_count * 160;
	size_t n = 0;
	int i;

	buf = malloc(cap);
	if (buf == NULL)
		return -1;

	if (hdr == NULL) {
		/* No such section: append it whole, with a blank line before
		 * it so the result stays readable TOML rather than merely
		 * valid. A trailing newline is added first if the file lacks
		 * one, so the header cannot land mid-line. */
		memcpy(buf, prefix, prefix_len);
		n = prefix_len;
		if (n > 0 && buf[n - 1] != '\n')
			buf[n++] = '\n';
		n += (size_t)snprintf(buf + n, cap - n, "\n[%s]\n", section);
		for (i = 0; i < kv_count; i++)
			n += (size_t)snprintf(buf + n, cap - n, "  %s = %s\n", kvs[i].key,
			                       kvs[i].value);
		*out_buf = buf;
		*out_len = n;
		return 0;
	}

	{
		const char *sec_end = section_end(hdr, end);
		const char *hdr_nl = memchr(hdr, '\n', (size_t)(end - hdr));
		const char *body = hdr_nl != NULL ? hdr_nl + 1 : sec_end;

		/* everything up to and including the header line */
		memcpy(buf, prefix, (size_t)(body - prefix));
		n = (size_t)(body - prefix);

		/* the section body, with matched keys replaced in place */
		{
			const char *line = body;

			while (line < sec_end) {
				const char *le = memchr(line, '\n', (size_t)(sec_end - line));
				const char *next = le != NULL ? le + 1 : sec_end;
				const char *t = line;
				int replaced = 0;

				while (t < (le != NULL ? le : sec_end) && (*t == ' ' || *t == '\t'))
					t++;
				for (i = 0; i < kv_count; i++) {
					size_t klen = strlen(kvs[i].key);
					const char *a = t + klen;
					const char *eol = le != NULL ? le : sec_end;

					if ((size_t)(eol - t) <= klen || strncmp(t, kvs[i].key, klen) != 0)
						continue;
					while (a < eol && (*a == ' ' || *a == '\t'))
						a++;
					if (a >= eol || *a != '=')
						continue;
					n += (size_t)snprintf(buf + n, cap - n, "  %s = %s\n", kvs[i].key,
					                       kvs[i].value);
					replaced = 1;
					break;
				}
				if (!replaced) {
					memcpy(buf + n, line, (size_t)(next - line));
					n += (size_t)(next - line);
				}
				line = next;
			}
		}

		/* keys the section did not already carry */
		for (i = 0; i < kv_count; i++) {
			const char *le = NULL;

			if (section_key_line(hdr, sec_end, kvs[i].key, &le) == NULL)
				n += (size_t)snprintf(buf + n, cap - n, "  %s = %s\n", kvs[i].key,
				                       kvs[i].value);
		}

		/* everything from the next table onward, untouched */
		memcpy(buf + n, sec_end, (size_t)(end - sec_end));
		n += (size_t)(end - sec_end);
	}
	*out_buf = buf;
	*out_len = n;
	return 0;
}

/*
 * Renders both listener sections into the prefix. A no-op -- byte for
 * byte -- while listeners_managed is false, which is the state of every
 * install that predates #419: a default derived from nothing would
 * otherwise rewrite two live, working listeners on the first boot after
 * upgrade, and glauth's config watcher would apply it within seconds.
 * Same skip ldap_write_config_file() already performs for baseDN when
 * ldap_base_dn has never been set.
 *
 * cert/key are written only when [ldaps] is being created: an existing
 * section's own paths are whatever that container was built with, and
 * this has no per-container knowledge of them (pki_cert_dir is a create
 * parameter the registry does not record). The default is the one
 * PKI_CONTAINER_CERT_DIR names, which is where pki_issue delivers.
 *
 * The listen value is rewritten whole to "0.0.0.0:<port>". Preserving a
 * custom bind address was considered and rejected: parsing it back out
 * to keep the host half would make this function the authority on a
 * value the API cannot express, and a half-owned field is how baseDN
 * drifted in the first place (ADR-0148).
 */
static int rewrite_listeners(const char *prefix, size_t prefix_len, char **out_buf,
                             size_t *out_len)
{
	struct kv plain[2], tls[4];
	char *stage = NULL;
	size_t stage_len = 0;

	if (!g_config.listeners_managed || prefix_len == 0)
		return 0;

	plain[0].key = "enabled";
	snprintf(plain[0].value, sizeof(plain[0].value), "%s",
	          g_config.server_plaintext ? "true" : "false");
	plain[1].key = "listen";
	snprintf(plain[1].value, sizeof(plain[1].value), "\"0.0.0.0:%d\"",
	          g_config.server_plaintext_port);

	tls[0].key = "enabled";
	snprintf(tls[0].value, sizeof(tls[0].value), "%s", g_config.server_tls ? "true" : "false");
	tls[1].key = "listen";
	snprintf(tls[1].value, sizeof(tls[1].value), "\"0.0.0.0:%d\"", g_config.server_tls_port);
	tls[2].key = "cert";
	snprintf(tls[2].value, sizeof(tls[2].value), "\"%s/tls.crt\"", PKI_CONTAINER_CERT_DIR);
	tls[3].key = "key";
	snprintf(tls[3].value, sizeof(tls[3].value), "\"%s/tls.key\"", PKI_CONTAINER_CERT_DIR);

	if (rewrite_section(prefix, prefix_len, "ldap", plain, 2, &stage, &stage_len) != 0)
		return -1;
	{
		char *final = NULL;
		size_t final_len = 0;
		/* cert/key only when creating the section -- see above. */
		int tls_kvs = section_bound(stage, stage + stage_len, "ldaps") != NULL ? 2 : 4;

		if (rewrite_section(stage, stage_len, "ldaps", tls, tls_kvs, &final, &final_len) != 0) {
			free(stage);
			return -1;
		}
		free(stage);
		*out_buf = final;
		*out_len = final_len;
	}
	return 1;
}

/*
 * Public form of rewrite_listeners(), for staging (#419).
 *
 * The render below reaches a container that is already running, and
 * that is not enough on its own: glauth binds its listeners at startup
 * and its config watcher reloads only the record datastore, so a
 * listener written into a live config is not adopted. Worse, a restart
 * re-stages files[] from the persisted definition -- the recipe's own
 * value -- and resync_managed_services() runs after the container is
 * already up, so the re-render always lands after glauth has read its
 * config. Both measured on 192.168.15.95, v2.57.114: `[ldap] enabled`
 * read true in both live configs while 3893 stayed refused, and a real
 * stop/start of ldap-1 did not change that.
 *
 * So the values are rendered into the staged content too, before
 * clone3(), which is the same ordering fix pki_cert_deliver() needed in
 * #414. Returns 1 with *out_buf/*out_len set (caller frees), 0 when
 * there is nothing to do (listeners unmanaged, or empty content), -1 on
 * allocation failure.
 */
int ldap_render_listeners(const char *content, size_t content_len, char **out_buf,
                          size_t *out_len)
{
	return rewrite_listeners(content, content_len, out_buf, out_len);
}

static int ldap_write_config_file(const char *full_path)
{
	char *current = NULL;
	size_t current_len = 0;
	size_t prefix_len;
	const char *users_marker, *groups_marker;
	/*
	 * Sized comfortably above LDAP_USER_MAX * (worst-case escaped
	 * field lengths) + LDAP_GROUP_MAX * (worst case) -- see
	 * render_users_groups_toml()'s own field list; ~1.6KB/user plus up
	 * to ~1KB of passappbcrypt (#543: 8 x 124 hex bytes) *
	 * 256 + ~150B/group * 64 is under 700KB, so this is a defensive
	 * backstop that should never actually trigger, not a real,
	 * silent record-dropping path (same posture as dns_write_hosts_
	 * file()'s own sizing comment).
	 */
	static char rendered[1048576];
	size_t rendered_len;
	char *final_buf;
	size_t final_len;
	int rc;

	rendered_len = render_users_groups_toml(rendered, sizeof(rendered));
	if (rendered_len == (size_t)-1)
		return -1;

	/* A missing/unreadable current file is not fatal -- persist_read_
	 * file() itself distinguishes "doesn't exist" from a real error;
	 * either way, falling back to prefix_len == 0 just means the
	 * fresh managed section becomes the entire file, which is the
	 * correct behavior for the very first write. */
	if (persist_read_file(full_path, &current, &current_len) != 0) {
		current = NULL;
		current_len = 0;
	}

	prefix_len = (current != NULL) ? current_len : 0;
	if (current != NULL) {
		users_marker = memmem(current, current_len, "\n[[users]]", 10);
		groups_marker = memmem(current, current_len, "\n[[groups]]", 11);
		if (users_marker != NULL && (groups_marker == NULL || users_marker < groups_marker))
			prefix_len = (size_t)(users_marker - current);
		else if (groups_marker != NULL)
			prefix_len = (size_t)(groups_marker - current);
	}

	/* ADR-0148: the prefix's own baseDN, if it has one in the form
	 * recognized, is kept in sync with hostauth-config's real,
	 * canonical ldap_base_dn -- an empty ldap_base_dn (never yet
	 * configured) intentionally skips this rather than blanking out
	 * whatever the operator already has working. */
	{
		const char *canonical_basedn = hostauth_ldap_base_dn();
		char *rewritten_prefix = NULL;
		size_t rewritten_len = 0;

		if (prefix_len > 0 && canonical_basedn[0] != '\0') {
			int rrc = rewrite_basedn(current, prefix_len, canonical_basedn, &rewritten_prefix,
			                          &rewritten_len);

			if (rrc < 0) {
				free(current);
				return -1;
			}
			if (rrc == 1) {
				free(current);
				current = rewritten_prefix;
				prefix_len = rewritten_len; /* current is now exactly the (rewritten) prefix */
			}
		}
	}

	/* #419: and the listener sections, on the same terms -- after
	 * baseDN so both operate on the same prefix, and a no-op while
	 * listeners_managed is false. */
	{
		char *relisten = NULL;
		size_t relisten_len = 0;
		int lrc = rewrite_listeners(current, prefix_len, &relisten, &relisten_len);

		if (lrc < 0) {
			free(current);
			return -1;
		}
		if (lrc == 1) {
			free(current);
			current = relisten;
			prefix_len = relisten_len;
		}
	}

	final_len = prefix_len + rendered_len;
	final_buf = malloc(final_len > 0 ? final_len : 1);
	if (final_buf == NULL) {
		free(current);
		return -1;
	}
	if (prefix_len > 0)
		memcpy(final_buf, current, prefix_len);
	memcpy(final_buf + prefix_len, rendered, rendered_len);
	free(current);

	/* full_path's parent directories aren't guaranteed to exist -- a
	 * minimal container image may have no /etc at all. mkdir -p them
	 * first, matching dns_write_hosts_file()'s own identical need. */
	{
		char parent[LDAP_SERVER_PATH_MAX + 64];
		char *slash;

		if (snprintf(parent, sizeof(parent), "%s", full_path) < (int)sizeof(parent)) {
			slash = strrchr(parent, '/');
			if (slash != NULL && slash != parent) {
				*slash = '\0';
				persist_mkdir_p(parent);
			}
		}
	}

	/* In place, not a rename: this file lives inside a running
	 * container, and a rename into an overlay upper layer is invisible
	 * through the merged mount the container reads (#276). The records
	 * themselves are still written atomically -- see save_users_state()
	 * -- and this config is regenerated from them, so it is derived
	 * state and safe to write this way. */
	rc = persist_write_file_inplace(full_path, final_buf, final_len);
	free(final_buf);
	return rc;
}

/* Write-through: pushes the full current user/group set to every
 * currently-registered, currently-running LDAP server (mirrors dns_
 * server_sync_all()'s own "every binding, full re-render" behavior --
 * normally there's just one, but nothing here assumes that). Best-
 * effort per binding: a server that's unreachable right now is simply
 * skipped and stays stale until it next registers -- ldap_server_
 * register() calls this, so a fresh/replacement instance always starts
 * current.
 *
 * That last sentence was FALSE from when it was written until #418
 * (2026-09-12): the call lived in handle_ldap_server_create(), so it
 * held for POST /ldap/servers and not for a container declaring the
 * role in its own definition. It is true now because the call was moved
 * into ldap_server_register() rather than the comment being softened --
 * recorded here because a comment asserting a guarantee is what the
 * next reader believes instead of reading the code, and this one cost a
 * live directory. */
void ldap_record_sync_all(void)
{
	int i;

	for (i = 0; i < LDAP_SERVER_MAX; i++) {
		struct registry_entry *entry;
		char full_path[LDAP_SERVER_PATH_MAX + 32];

		if (g_bindings[i].container_name[0] == '\0')
			continue;
		entry = registry_find(g_bindings[i].container_name);
		if (entry == NULL || !entry->running) {
			/*
			 * A registered LDAP server that does not get its config
			 * re-rendered is serving whatever it last received, which
			 * is exactly the situation ADR-0146 was written after --
			 * so say so rather than continuing in silence.
			 *
			 * This used to be a bare `continue`, and that silence cost
			 * real time: five separate hypotheses about #276 had to be
			 * eliminated one build at a time precisely because the one
			 * path that does nothing said nothing when it did.
			 *
			 * Both stderr and the log store on purpose. stderr is not
			 * mirrored into the log store, and a test harness capturing
			 * a forked cixd sees only stderr, so a log-store-only line
			 * would be invisible exactly where this matters most.
			 */
			fprintf(stderr, "ldap: %s registered but %s -- config NOT re-rendered\n",
			        g_bindings[i].container_name,
			        entry == NULL ? "no such container" : "not running");
			logstore_write("cixd", "warn",
			                "ldap: %s is registered but %s -- its config was not re-rendered, so "
			                "it is serving whatever it last received",
			                g_bindings[i].container_name,
			                entry == NULL ? "no such container" : "not running");
			continue;
		}
		/*
		 * The container's tree on the HOST side, not through its own
		 * /proc/<pid>/root view (#269). A btrfs-backed userns
		 * container's rootfs is an id-mapped mount, and the daemon has
		 * no mapped identity there, so writing through it is refused.
		 * Measured: glauth on such a container served an empty user
		 * list and rejected every bind, while this loop reported
		 * nothing at all.
		 */
		container_file_host_path(g_bindings[i].container_name,
		                          g_bindings[i].config_path, full_path, sizeof(full_path));
		/* #276: which file, for which container, on every render. The
		 * bug being chased is that creates appear and updates do not,
		 * and the first thing that distinguishes those is whether the
		 * second write targets the same path as the first. */
		fprintf(stderr, "ldap: rendering %s -> %s\n", g_bindings[i].container_name, full_path);
		if (ldap_write_config_file(full_path) != 0)
			logstore_write("cixd", "error",
			                "ldap: could not write %s config to %s -- this server is now "
			                "serving stale or empty user data",
			                g_bindings[i].container_name, full_path);
	}
}

enum ldap_record_error ldap_group_create(const char *name, int gidnumber, struct ldap_group **out)
{
	int i, slot = -1;
	struct ldap_group *g;

	if (!ldap_groupname_is_valid(name))
		return LDAP_RECORD_ERR_INVALID_NAME;
	if (gidnumber <= 0)
		return LDAP_RECORD_ERR_INVALID_FIELD;
	if (ldap_group_find(name) != NULL)
		return LDAP_RECORD_ERR_DUPLICATE;
	/* #720: one gid, one group, as ldap_group_update() already holds.
	 * gibsson-1 accepted --gidnumber=10000 while cix-admins had it. */
	if (ldap_group_find_by_gid(gidnumber) != NULL)
		return LDAP_RECORD_ERR_DUPLICATE;

	for (i = 0; i < LDAP_GROUP_MAX; i++) {
		if (g_groups[i].name[0] == '\0') {
			slot = i;
			break;
		}
	}
	if (slot < 0)
		return LDAP_RECORD_ERR_FULL;

	g = &g_groups[slot];
	memset(g, 0, sizeof(*g));
	strncpy(g->name, name, sizeof(g->name) - 1);
	g->gidnumber = gidnumber;

	if (save_groups_state() != 0) {
		memset(g, 0, sizeof(*g));
		return LDAP_RECORD_ERR_PERSIST_FAILED;
	}

	ldap_record_sync_all();
	*out = g;
	return LDAP_RECORD_OK;
}

enum ldap_record_error ldap_group_delete(const char *name)
{
	struct ldap_group *g = ldap_group_find(name);

	if (g == NULL)
		return LDAP_RECORD_ERR_NOT_FOUND;

	{
		char gone[LDAP_GROUP_NAME_MAX];

		snprintf(gone, sizeof(gone), "%s", g->name);
		memset(g, 0, sizeof(*g));
		if (save_groups_state() != 0)
			return LDAP_RECORD_ERR_PERSIST_FAILED;
		/* ADR-0317 (#540): its grants go with it, or the next group
		 * created under this name would inherit them. */
		hostauth_forget_group(gone);
	}

	ldap_record_sync_all();
	return LDAP_RECORD_OK;
}

enum ldap_record_error ldap_group_update(const char *name, const char *new_name, int gidnumber,
                                          struct ldap_group **out)
{
	struct ldap_group *g = ldap_group_find(name);
	struct ldap_group *collision;
	int old_gidnumber;
	int renaming = new_name != NULL && new_name[0] != '\0' && strcmp(new_name, name) != 0;
	char old_name[LDAP_GROUP_NAME_MAX];

	if (g == NULL)
		return LDAP_RECORD_ERR_NOT_FOUND;
	if (gidnumber <= 0)
		return LDAP_RECORD_ERR_INVALID_FIELD;
	if (renaming) {
		if (!ldap_groupname_is_valid(new_name))
			return LDAP_RECORD_ERR_INVALID_NAME;
		if (ldap_group_find(new_name) != NULL)
			return LDAP_RECORD_ERR_DUPLICATE;
	}

	collision = ldap_group_find_by_gid(gidnumber);
	if (collision != NULL && collision != g)
		return LDAP_RECORD_ERR_DUPLICATE;

	old_gidnumber = g->gidnumber;
	g->gidnumber = gidnumber;
	if (renaming) {
		snprintf(old_name, sizeof(old_name), "%s", g->name);
		snprintf(g->name, sizeof(g->name), "%s", new_name);
	}

	if (save_groups_state() != 0) {
		g->gidnumber = old_gidnumber;
		if (renaming)
			snprintf(g->name, sizeof(g->name), "%s", old_name);
		return LDAP_RECORD_ERR_PERSIST_FAILED;
	}

	/* admin_groups propagation happens after groups_state is durably
	 * saved (so a persist failure there never leaves the group's own
	 * record renamed with no way to reconcile) but before this function
	 * returns success -- a caller seeing LDAP_RECORD_OK must never
	 * observe a state where the rename landed but admin_groups still
	 * names the old, now-nonexistent group. */
	if (renaming && !hostauth_rename_admin_group(old_name, new_name)) {
		snprintf(g->name, sizeof(g->name), "%s", old_name);
		g->gidnumber = old_gidnumber;
		save_groups_state(); /* best-effort revert of the on-disk group record too */
		return LDAP_RECORD_ERR_PERSIST_FAILED;
	}

	ldap_record_sync_all();
	*out = g;
	return LDAP_RECORD_OK;
}

static enum ldap_record_error validate_user_fields(int uidnumber, int primarygroup,
                                                     const int *secondary_groups,
                                                     int secondary_group_count)
{
	int i;

	if (uidnumber <= 0)
		return LDAP_RECORD_ERR_INVALID_FIELD;
	/* ADR-0179: symmetric half of the subid allocator's own collision
	 * check -- a managed user's uidnumber must never land inside an
	 * already-committed subordinate range (which would let a
	 * user-namespaced container's mapped identity collide with this
	 * real user's own host-side file ownership). Floor 100000 makes
	 * this practically unreachable for conventional uidnumbers; this
	 * is the belt-and-suspenders guarantee, not the sole defense. */
	if (subid_overlaps_uidnumber((long long)uidnumber))
		return LDAP_RECORD_ERR_INVALID_FIELD;
	if (ldap_group_find_by_gid(primarygroup) == NULL)
		return LDAP_RECORD_ERR_GROUP_NOT_FOUND;
	if (secondary_group_count < 0 || secondary_group_count > LDAP_USER_MAX_SECONDARY_GROUPS)
		return LDAP_RECORD_ERR_INVALID_FIELD;
	for (i = 0; i < secondary_group_count; i++) {
		if (ldap_group_find_by_gid(secondary_groups[i]) == NULL)
			return LDAP_RECORD_ERR_GROUP_NOT_FOUND;
	}
	return LDAP_RECORD_OK;
}

static void fill_user_fields(struct ldap_user *u, int uidnumber, int primarygroup,
                              const int *secondary_groups, int secondary_group_count,
                              const char *givenname, const char *sn, const char *mail,
                              const char *loginshell, const char *homedirectory,
                              const char *passbcrypt, int disabled, const char *ssh_public_key)
{
	/* A caller updating one field passes the account's others back, as
	 * pointers into *u itself. So the result is built in a copy: clearing a
	 * field of *u first would clear the value about to be copied into it
	 * (#834). */
	struct ldap_user n = *u;

	n.uidnumber = uidnumber;
	n.primarygroup = primarygroup;
	memset(n.secondary_groups, 0, sizeof(n.secondary_groups));
	if (secondary_group_count > 0)
		memcpy(n.secondary_groups, secondary_groups,
		       (size_t)secondary_group_count * sizeof(*secondary_groups));
	n.secondary_group_count = secondary_group_count;
	memset(n.givenname, 0, sizeof(n.givenname));
	if (givenname != NULL)
		strncpy(n.givenname, givenname, sizeof(n.givenname) - 1);
	memset(n.sn, 0, sizeof(n.sn));
	if (sn != NULL)
		strncpy(n.sn, sn, sizeof(n.sn) - 1);
	memset(n.mail, 0, sizeof(n.mail));
	if (mail != NULL)
		strncpy(n.mail, mail, sizeof(n.mail) - 1);
	memset(n.loginshell, 0, sizeof(n.loginshell));
	if (loginshell != NULL)
		strncpy(n.loginshell, loginshell, sizeof(n.loginshell) - 1);
	memset(n.homedirectory, 0, sizeof(n.homedirectory));
	if (homedirectory != NULL)
		strncpy(n.homedirectory, homedirectory, sizeof(n.homedirectory) - 1);
	if (passbcrypt != NULL && passbcrypt[0] != '\0')
		snprintf(n.passbcrypt, sizeof(n.passbcrypt), "%s", passbcrypt);
	n.disabled = disabled ? 1 : 0;
	memset(n.ssh_public_key, 0, sizeof(n.ssh_public_key));
	if (ssh_public_key != NULL)
		strncpy(n.ssh_public_key, ssh_public_key, sizeof(n.ssh_public_key) - 1);

	*u = n;
}

/* #720: one uid, one user, so a file's owner names one account. Every
 * other user than `self` (NULL for a create) is compared. */
static int uid_taken_by_other(int uidnumber, const struct ldap_user *self)
{
	int i;

	for (i = 0; i < LDAP_USER_MAX; i++)
		if (g_users[i].name[0] != '\0' && &g_users[i] != self &&
		    g_users[i].uidnumber == uidnumber)
			return 1;
	return 0;
}

enum ldap_record_error ldap_user_create(const char *name, int uidnumber, int primarygroup,
                                         const int *secondary_groups, int secondary_group_count,
                                         const char *givenname, const char *sn, const char *mail,
                                         const char *loginshell, const char *homedirectory,
                                         const char *passbcrypt, int disabled,
                                         const char *owner_container, int can_search,
                                         const char *ssh_public_key, struct ldap_user **out)
{
	int i, slot = -1;
	struct ldap_user *u;
	enum ldap_record_error verr;

	if (!ldap_username_is_valid(name))
		return LDAP_RECORD_ERR_INVALID_NAME;
	verr = validate_user_fields(uidnumber, primarygroup, secondary_groups, secondary_group_count);
	if (verr != LDAP_RECORD_OK)
		return verr;
	if (ldap_user_find(name) != NULL)
		return LDAP_RECORD_ERR_DUPLICATE;
	if (uid_taken_by_other(uidnumber, NULL))
		return LDAP_RECORD_ERR_DUPLICATE;

	for (i = 0; i < LDAP_USER_MAX; i++) {
		if (g_users[i].name[0] == '\0') {
			slot = i;
			break;
		}
	}
	if (slot < 0)
		return LDAP_RECORD_ERR_FULL;

	u = &g_users[slot];
	memset(u, 0, sizeof(*u));
	strncpy(u->name, name, sizeof(u->name) - 1);
	fill_user_fields(u, uidnumber, primarygroup, secondary_groups, secondary_group_count, givenname,
	                  sn, mail, loginshell, homedirectory, passbcrypt, disabled, ssh_public_key);
	if (owner_container != NULL)
		strncpy(u->owner_container, owner_container, sizeof(u->owner_container) - 1);
	u->can_search = can_search ? 1 : 0;

	if (save_users_state() != 0) {
		memset(u, 0, sizeof(*u));
		return LDAP_RECORD_ERR_PERSIST_FAILED;
	}

	ldap_record_sync_all();
	*out = u;
	return LDAP_RECORD_OK;
}

enum ldap_record_error ldap_user_update(const char *name, const char *new_name, int uidnumber,
                                         int primarygroup, const int *secondary_groups,
                                         int secondary_group_count, const char *givenname,
                                         const char *sn, const char *mail, const char *loginshell,
                                         const char *homedirectory, const char *passbcrypt, int disabled,
                                         const char *ssh_public_key, int can_search,
                                         struct ldap_user **out)
{
	struct ldap_user *u = ldap_user_find(name);
	enum ldap_record_error verr;
	int renaming = new_name != NULL && new_name[0] != '\0' && strcmp(new_name, name) != 0;
	char old_name[LDAP_USER_NAME_MAX];

	if (u == NULL)
		return LDAP_RECORD_ERR_NOT_FOUND;
	verr = validate_user_fields(uidnumber, primarygroup, secondary_groups, secondary_group_count);
	if (verr != LDAP_RECORD_OK)
		return verr;
	if (renaming) {
		if (!ldap_username_is_valid(new_name))
			return LDAP_RECORD_ERR_INVALID_NAME;
		if (ldap_user_find(new_name) != NULL)
			return LDAP_RECORD_ERR_DUPLICATE;
	}
	if (uid_taken_by_other(uidnumber, u))
		return LDAP_RECORD_ERR_DUPLICATE;

	/* passbcrypt == NULL means "keep the existing hash" -- fill_user_
	 * fields() only overwrites the stored hash when passbcrypt is non-NULL
	 * and non-empty, so u->passbcrypt is left untouched otherwise. */
	fill_user_fields(u, uidnumber, primarygroup, secondary_groups, secondary_group_count, givenname,
	                  sn, mail, loginshell, homedirectory, passbcrypt, disabled, ssh_public_key);
	/* ADR-0144 task #838: can_search, like every other PUT field, is
	 * full-field-replacement -- an operator managing a real bind/
	 * service account's search grant through this same endpoint
	 * expects PUT to set it exactly as given, not silently preserve
	 * whatever it was before. */
	u->can_search = can_search ? 1 : 0;
	if (renaming) {
		snprintf(old_name, sizeof(old_name), "%s", u->name);
		snprintf(u->name, sizeof(u->name), "%s", new_name);
	}

	if (save_users_state() != 0) {
		/* Unlike the other fields above (a pre-existing, unfixed gap
		 * this function has always had -- not this change's to fix),
		 * the name is a real lookup key: leaving it renamed in memory
		 * but not on disk would make this user briefly unfindable
		 * under either name after a restart, worth reverting on its
		 * own even though nothing else here rolls back. */
		if (renaming)
			snprintf(u->name, sizeof(u->name), "%s", old_name);
		return LDAP_RECORD_ERR_PERSIST_FAILED;
	}

	ldap_record_sync_all();
	*out = u;
	return LDAP_RECORD_OK;
}

enum ldap_record_error ldap_user_delete(const char *name)
{
	struct ldap_user *u = ldap_user_find(name);

	if (u == NULL)
		return LDAP_RECORD_ERR_NOT_FOUND;

	memset(u, 0, sizeof(*u));
	if (save_users_state() != 0)
		return LDAP_RECORD_ERR_PERSIST_FAILED;

	ldap_record_sync_all();
	return LDAP_RECORD_OK;
}

int ldap_user_is_in_group(const char *user_name, const char *group_name)
{
	struct ldap_user *u = ldap_user_find(user_name);
	struct ldap_group *g;
	int i;

	if (u == NULL || u->disabled)
		return 0;
	g = ldap_group_find(group_name);
	if (g == NULL)
		return 0;
	if (u->primarygroup == g->gidnumber)
		return 1;
	for (i = 0; i < u->secondary_group_count; i++) {
		if (u->secondary_groups[i] == g->gidnumber)
			return 1;
	}
	return 0;
}

int ldap_user_can_log_in(const char *user_name)
{
	const struct ldap_user *u = ldap_user_find(user_name);

	return u != NULL && !u->disabled && u->passbcrypt[0] != '\0';
}

/*
 * ---- ADR-0317 section 8 (#543): app passwords ----
 */

static int app_name_is_valid(const char *s)
{
	size_t i, len;

	if (s == NULL)
		return 0;
	len = strlen(s);
	if (len == 0 || len >= LDAP_APP_PASSWORD_NAME_MAX)
		return 0;
	for (i = 0; i < len; i++) {
		char c = s[i];

		if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
		      c == '.' || c == '_' || c == '-'))
			return 0;
	}
	return 1;
}

enum ldap_record_error ldap_app_password_can_add(const char *user_name, const char *app_name)
{
	const struct ldap_user *u = ldap_user_find(user_name);
	int i;

	if (u == NULL)
		return LDAP_RECORD_ERR_NOT_FOUND;
	if (!app_name_is_valid(app_name))
		return LDAP_RECORD_ERR_INVALID_NAME;
	for (i = 0; i < u->app_password_count; i++) {
		if (strcmp(u->app_passwords[i].name, app_name) == 0)
			return LDAP_RECORD_ERR_DUPLICATE;
	}
	if (u->app_password_count >= LDAP_APP_PASSWORDS_MAX)
		return LDAP_RECORD_ERR_FULL;
	return LDAP_RECORD_OK;
}

enum ldap_record_error ldap_app_password_add(const char *user_name, const char *app_name,
                                             const char *passbcrypt, long long *out_created)
{
	struct ldap_user *u = ldap_user_find(user_name);
	struct ldap_app_password *ap;
	enum ldap_record_error err = ldap_app_password_can_add(user_name, app_name);

	if (err != LDAP_RECORD_OK)
		return err;
	if (passbcrypt == NULL || strlen(passbcrypt) != PWHASH_BCRYPT_LEN)
		return LDAP_RECORD_ERR_INVALID_FIELD;

	ap = &u->app_passwords[u->app_password_count];
	memset(ap, 0, sizeof(*ap));
	snprintf(ap->passbcrypt, sizeof(ap->passbcrypt), "%s", passbcrypt);
	snprintf(ap->name, sizeof(ap->name), "%s", app_name);
	ap->created = (long long)time(NULL);
	u->app_password_count++;
	if (save_users_state() != 0) {
		u->app_password_count--;
		memset(ap, 0, sizeof(*ap));
		return LDAP_RECORD_ERR_PERSIST_FAILED;
	}
	ldap_record_sync_all();
	if (out_created != NULL)
		*out_created = ap->created;
	return LDAP_RECORD_OK;
}

enum ldap_record_error ldap_app_password_delete(const char *user_name, const char *app_name)
{
	struct ldap_user *u = ldap_user_find(user_name);
	struct ldap_app_password gone;
	int i, at = -1;

	if (u == NULL || app_name == NULL)
		return LDAP_RECORD_ERR_NOT_FOUND;
	for (i = 0; i < u->app_password_count; i++) {
		if (strcmp(u->app_passwords[i].name, app_name) == 0)
			at = i;
	}
	if (at < 0)
		return LDAP_RECORD_ERR_NOT_FOUND;
	gone = u->app_passwords[at];
	for (i = at; i + 1 < u->app_password_count; i++)
		u->app_passwords[i] = u->app_passwords[i + 1];
	u->app_password_count--;
	memset(&u->app_passwords[u->app_password_count], 0, sizeof(u->app_passwords[0]));
	if (save_users_state() != 0) {
		for (i = u->app_password_count; i > at; i--)
			u->app_passwords[i] = u->app_passwords[i - 1];
		u->app_passwords[at] = gone;
		u->app_password_count++;
		return LDAP_RECORD_ERR_PERSIST_FAILED;
	}
	ldap_record_sync_all();
	return LDAP_RECORD_OK;
}

int ldap_app_passwords_write_json(const char *user_name, struct json_writer *w)
{
	const struct ldap_user *u = ldap_user_find(user_name);
	int i;

	if (u == NULL)
		return -1;
	jw_arr_open(w);
	for (i = 0; i < u->app_password_count; i++) {
		jw_obj_open(w);
		jw_key(w, "name");
		jw_str(w, u->app_passwords[i].name);
		jw_key(w, "created");
		jw_int(w, u->app_passwords[i].created);
		jw_obj_close(w);
	}
	jw_arr_close(w);
	return 0;
}

/*
 * The memo ldap_app_password_lookup() consults instead of bcrypt: a
 * stored hash, and the SHA-256 of the one secret that verified against
 * it. Only a verified pair is ever written, so a hit answers both ways --
 * the same digest matches, any other digest cannot, since only one
 * secret was ever generated for that hash. Memory only, replaced in
 * rotation when full; reached only through a hash the user's record
 * still holds, so a deleted app password's entry is simply never looked
 * at again.
 *
 * ADR-0340: the comparison a memo miss needs is not made here. It costs
 * ~350 ms (pwhash.h), so it runs in credcheck_work(), in a helper child,
 * and the parent writes the verified pair with ldap_app_password_memoize().
 */
#define APP_MEMO_MAX 64

static struct {
	char hash[PWHASH_BCRYPT_LEN + 1];
	unsigned char digest[SHA256_DIGEST_LENGTH];
} g_app_memo[APP_MEMO_MAX];
static int g_app_memo_next;

static int app_memo_find(const char *hash)
{
	int i;

	for (i = 0; i < APP_MEMO_MAX; i++) {
		if (g_app_memo[i].hash[0] != '\0' && strcmp(g_app_memo[i].hash, hash) == 0)
			return i;
	}
	return -1;
}

int ldap_app_password_memoized(const char *hash)
{
	return hash != NULL && app_memo_find(hash) >= 0;
}

void ldap_app_password_memoize(const char *hash, const char *secret)
{
	int m;

	if (hash == NULL || hash[0] == '\0' || secret == NULL || app_memo_find(hash) >= 0)
		return;
	m = g_app_memo_next;
	g_app_memo_next = (g_app_memo_next + 1) % APP_MEMO_MAX;
	snprintf(g_app_memo[m].hash, sizeof(g_app_memo[m].hash), "%s", hash);
	SHA256((const unsigned char *)secret, strlen(secret), g_app_memo[m].digest);
}

enum ldap_app_answer ldap_app_password_lookup(const char *user_name, const char *secret,
                                              char *out_app, size_t out_app_size)
{
	const struct ldap_user *u = ldap_user_find(user_name);
	unsigned char digest[SHA256_DIGEST_LENGTH];
	int i, unknown = 0;

	if (u == NULL || u->disabled || secret == NULL || secret[0] == '\0')
		return LDAP_APP_REFUSED;
	SHA256((const unsigned char *)secret, strlen(secret), digest);
	for (i = 0; i < u->app_password_count; i++) {
		const struct ldap_app_password *ap = &u->app_passwords[i];
		int m = app_memo_find(ap->passbcrypt);

		if (m < 0) {
			unknown = 1;
			continue;
		}
		if (CRYPTO_memcmp(g_app_memo[m].digest, digest, sizeof(digest)) != 0)
			continue;
		if (out_app != NULL && out_app_size > 0)
			snprintf(out_app, out_app_size, "%s", ap->name);
		return LDAP_APP_VERIFIED;
	}
	return unknown ? LDAP_APP_UNKNOWN : LDAP_APP_REFUSED;
}

int ldap_user_for_each(int (*fn)(const char *name, void *ctx), void *ctx)
{
	int i;

	for (i = 0; i < LDAP_USER_MAX; i++) {
		if (g_users[i].name[0] == '\0')
			continue;
		if (fn(g_users[i].name, ctx))
			return 1;
	}
	return 0;
}

void ldap_group_write_json_one(const struct ldap_group *g, struct json_writer *w)
{
	jw_obj_open(w);
	jw_key(w, "name");
	jw_str(w, g->name);
	jw_key(w, "gidnumber");
	jw_int(w, g->gidnumber);
	jw_obj_close(w);
}

void ldap_group_write_json_list(struct json_writer *w)
{
	int i;

	jw_arr_open(w);
	for (i = 0; i < LDAP_GROUP_MAX; i++) {
		if (g_groups[i].name[0] != '\0')
			ldap_group_write_json_one(&g_groups[i], w);
	}
	jw_arr_close(w);
}

void ldap_user_write_json_one(const struct ldap_user *u, struct json_writer *w)
{
	jw_obj_open(w);
	jw_key(w, "name");
	jw_str(w, u->name);
	jw_key(w, "uidnumber");
	jw_int(w, u->uidnumber);
	jw_key(w, "primarygroup");
	jw_int(w, u->primarygroup);
	jw_key(w, "secondary_groups");
	jw_arr_open(w);
	{
		int i;

		for (i = 0; i < u->secondary_group_count; i++)
			jw_int(w, u->secondary_groups[i]);
	}
	jw_arr_close(w);
	jw_key(w, "givenname");
	jw_str(w, u->givenname);
	jw_key(w, "sn");
	jw_str(w, u->sn);
	jw_key(w, "mail");
	jw_str(w, u->mail);
	jw_key(w, "loginshell");
	jw_str(w, u->loginshell);
	jw_key(w, "homedirectory");
	jw_str(w, u->homedirectory);
	jw_key(w, "password_set");
	jw_bool(w, u->passbcrypt[0] != '\0');
	jw_key(w, "disabled");
	jw_bool(w, u->disabled != 0);
	jw_key(w, "owner");
	if (u->owner_container[0] != '\0')
		jw_str(w, u->owner_container);
	else
		jw_null(w);
	jw_key(w, "can_search");
	jw_bool(w, u->can_search != 0);
	jw_key(w, "ssh_public_key");
	jw_str(w, u->ssh_public_key);
	jw_obj_close(w);
}

void ldap_user_write_json_list(struct json_writer *w)
{
	int i;

	jw_arr_open(w);
	for (i = 0; i < LDAP_USER_MAX; i++) {
		if (g_users[i].name[0] != '\0')
			ldap_user_write_json_one(&g_users[i], w);
	}
	jw_arr_close(w);
}

void ldap_user_forget_owner(const char *container_name)
{
	int i;

	for (i = 0; i < LDAP_USER_MAX; i++) {
		if (g_users[i].name[0] != '\0' &&
		    strcmp(g_users[i].owner_container, container_name) == 0) {
			memset(&g_users[i], 0, sizeof(g_users[i]));
			save_users_state();
			ldap_record_sync_all();
			return;
		}
	}
}

int ldap_uid_alloc(void)
{
	int uid = g_config.start_uid;
	int i;

	for (;;) {
		int in_use = 0;

		for (i = 0; i < LDAP_USER_MAX; i++) {
			if (g_users[i].name[0] != '\0' && g_users[i].uidnumber == uid) {
				in_use = 1;
				break;
			}
		}
		if (!in_use)
			return uid;
		uid++;
	}
}

/*
 * A gid is free only if no group has it AND no user carries it.
 *
 * The second half is #542's. Membership is by gid, and a user keeps
 * their gids when the group behind one is deleted or renumbered (the
 * reason #370 guards those operations for admin groups), so an
 * orphaned gid can sit on a user indefinitely. A new group handed that
 * gid would silently take that user in -- and since ADR-0317 a group
 * carries permissions, so that is a grant nobody made.
 */
static int gid_in_use(int gid)
{
	int i, j;

	for (i = 0; i < LDAP_GROUP_MAX; i++) {
		if (g_groups[i].name[0] != '\0' && g_groups[i].gidnumber == gid)
			return 1;
	}
	for (i = 0; i < LDAP_USER_MAX; i++) {
		if (g_users[i].name[0] == '\0')
			continue;
		if (g_users[i].primarygroup == gid)
			return 1;
		for (j = 0; j < g_users[i].secondary_group_count; j++) {
			if (g_users[i].secondary_groups[j] == gid)
				return 1;
		}
	}
	return 0;
}

int ldap_gid_alloc(void)
{
	int gid = g_config.start_gid;

	while (gid_in_use(gid))
		gid++;
	return gid;
}

int ldap_generate_secret(char out[LDAP_PROVISION_SECRET_LEN + 1])
{
	unsigned char raw[LDAP_PROVISION_SECRET_LEN / 2];
	int fd;
	ssize_t n;
	size_t total = 0;
	size_t i;

	fd = open("/dev/urandom", O_RDONLY);
	if (fd < 0)
		return -1;
	while (total < sizeof(raw)) {
		n = read(fd, raw + total, sizeof(raw) - total);
		if (n <= 0) {
			close(fd);
			return -1;
		}
		total += (size_t)n;
	}
	close(fd);

	for (i = 0; i < sizeof(raw); i++)
		snprintf(out + i * 2, 3, "%02x", raw[i]);
	return 0;
}

#define LDAP_SERVICE_BIND_USER  "svc-nslcd"
#define LDAP_SERVICE_BIND_GROUP "svc-accounts"

void ldap_ensure_service_bind_account(void)
{
	const char *base = hostauth_ldap_base_dn();
	struct ldap_user *u;
	struct ldap_group *g;
	char secret[LDAP_PROVISION_SECRET_LEN + 1];
	char hash[PWHASH_BCRYPT_LEN + 1];
	char dn[sizeof(g_config.bind_dn)];

	/* LDAP not configured yet (no canonical base DN) -- nothing to bind
	 * against, so nothing to provision. Self-heals on the next call once
	 * hostauth-config's ldap_base_dn is set. */
	if (base[0] == '\0')
		return;

	/*
	 * Respect a deliberately operator-chosen bind account: only ever
	 * manage the well-known svc-nslcd identity. If bind_dn is set and
	 * names something else, the operator wired a custom bind -- leave it
	 * completely alone.
	 */
	if (g_config.bind_dn[0] != '\0' &&
	    strncmp(g_config.bind_dn, "cn=" LDAP_SERVICE_BIND_USER ",",
	            strlen("cn=" LDAP_SERVICE_BIND_USER ",")) != 0)
		return;

	u = ldap_user_find(LDAP_SERVICE_BIND_USER);
	if (u != NULL && g_config.bind_password[0] != '\0') {
		/*
		 * Already provisioned and we hold a working password -- just keep
		 * bind_dn aligned with the account's real group + the canonical
		 * base (which could have moved), without disturbing the password.
		 */
		g = ldap_group_find_by_gid(u->primarygroup);
		if (g != NULL) {
			snprintf(dn, sizeof(dn), "cn=%s,ou=%s,%s", LDAP_SERVICE_BIND_USER, g->name, base);
			if (strcmp(dn, g_config.bind_dn) != 0) {
				snprintf(g_config.bind_dn, sizeof(g_config.bind_dn), "%s", dn);
				ldap_config_persist();
			}
		}
		return;
	}

	/*
	 * (Re)provision: either the account doesn't exist, or it does but we
	 * hold no usable password for it (empty bind_password -- e.g. a fresh
	 * state file, or an account created by hand). Ensure a group, then
	 * create-or-reset the account with a fresh random secret + can_search,
	 * and record its real DN + that secret as the client bind identity.
	 * ldap_user_create()/ldap_group_create() push to every running glauth
	 * server themselves (ldap_record_sync_all()); a server not up yet
	 * self-heals on its next register.
	 */
	g = ldap_group_find(LDAP_SERVICE_BIND_GROUP);
	if (g == NULL && ldap_group_create(LDAP_SERVICE_BIND_GROUP, ldap_gid_alloc(), &g) != LDAP_RECORD_OK)
		return;
	/*
	 * Hashed here, on the event loop -- ~350 ms (pwhash.h) -- because
	 * nothing waits on this that could be parked (ADR-0340 covers the
	 * request paths). #611 records it, and what would remove it.
	 */
	if (g == NULL || ldap_generate_secret(secret) != 0 ||
	    pwhash_bcrypt_new(secret, hash, sizeof(hash)) != 0)
		return;

	if (u == NULL) {
		if (ldap_user_create(LDAP_SERVICE_BIND_USER, ldap_uid_alloc(), g->gidnumber, NULL, 0,
		                     "Service", "nslcd", NULL, "/usr/bin/nologin", "/nonexistent",
		                     hash, 0, NULL, 1, NULL, &u) != LDAP_RECORD_OK || u == NULL)
			return;
	} else {
		if (ldap_user_update(LDAP_SERVICE_BIND_USER, NULL, u->uidnumber, u->primarygroup,
		                     u->secondary_groups, u->secondary_group_count, u->givenname, u->sn,
		                     u->mail, u->loginshell, u->homedirectory, hash, u->disabled,
		                     u->ssh_public_key, 1, &u) != LDAP_RECORD_OK || u == NULL)
			return;
		g = ldap_group_find_by_gid(u->primarygroup);
		if (g == NULL)
			return;
	}

	snprintf(g_config.bind_dn, sizeof(g_config.bind_dn), "cn=%s,ou=%s,%s",
	         LDAP_SERVICE_BIND_USER, g->name, base);
	snprintf(g_config.bind_password, sizeof(g_config.bind_password), "%s", secret);
	ldap_config_persist();
}

/*
 * Issue #84: the same health filtering the derived list gets, applied to
 * an explicitly-configured client_uri. Everything #81 built was inert on
 * any box with client_uri set -- which included the real one -- because
 * the explicit list short-circuited before any filtering ran.
 *
 * Three rules, and the two conservative ones matter more than the
 * filtering itself: a URI that maps to no registered server is kept
 * untouched (it may be a directory Cix does not manage), and if
 * filtering would leave nothing, the original list stands. Handing a
 * client a server that might be down beats handing it none -- the
 * client retries; an empty list turns a partial outage into a total one.
 */
/*
 * Issue #84: which registered LDAP server, if any, a single URI from an
 * explicitly-configured client_uri list refers to.
 *
 * Health is keyed by container name; client_uri is free-form URIs, so
 * the two only meet by resolving each registered server's live IP and
 * comparing. Returns the matching registered container name, or NULL
 * for a URI that maps to nothing Cix manages -- which is a real,
 * legitimate case (an operator may point at a directory this platform
 * knows nothing about) and must be left strictly alone rather than
 * filtered on evidence that does not exist.
 *
 * A port is only allowed to match when it is the port health actually
 * probes. Same IP on a different port is a different service, and
 * dropping it on the strength of a probe that never touched it would be
 * a guess dressed up as a health decision.
 */
static const char *ldap_uri_registered_server(const char *uri, char names[][LDAP_SERVER_NAME_MAX],
                                               int count)
{
	const char *authority, *p;
	char host[128];
	size_t hlen;
	int port = HOSTAUTH_LDAP_DEFAULT_PORT;
	int i;

	authority = strstr(uri, "://");
	authority = authority != NULL ? authority + 3 : uri;
	if (*authority == '[') /* IPv6 literal -- nothing here is IPv6, so never ours */
		return NULL;
	for (p = authority; *p != '\0' && *p != '/'; p++)
		;
	hlen = (size_t)(p - authority);
	if (hlen == 0 || hlen >= sizeof(host))
		return NULL;
	memcpy(host, authority, hlen);
	host[hlen] = '\0';
	{
		char *colon = strrchr(host, ':');

		if (colon != NULL) {
			*colon = '\0';
			port = atoi(colon + 1);
		}
	}
	/* #414: with TLS on, an explicitly-configured list names the TLS
	 * port, and rejecting it here would silently drop every entry --
	 * health filtering would then pass nothing through and the list
	 * would look empty rather than wrong. #419: both accepted ports
	 * come from the server config now, so a URI naming the port the
	 * server really listens on is recognised whichever listener it is
	 * -- previously the plaintext arm was the hardcoded 3893. */
	if (port != g_config.server_plaintext_port && port != g_config.server_tls_port)
		return NULL;

	for (i = 0; i < count; i++) {
		struct registry_entry *se = registry_find(names[i]);
		struct in_addr a;
		char ipbuf[INET_ADDRSTRLEN];

		if (se == NULL || se->net_count == 0 || se->nets[0].ip_be == 0)
			continue;
		a.s_addr = se->nets[0].ip_be;
		if (inet_ntop(AF_INET, &a, ipbuf, sizeof(ipbuf)) == NULL)
			continue;
		if (strcmp(ipbuf, host) == 0)
			return names[i];
	}
	return NULL;
}

void ldap_filter_configured_client_uri(const char *configured, char *out, size_t out_size)
{
	char names[LDAP_SERVER_MAX][LDAP_SERVER_NAME_MAX];
	char work[sizeof(((struct ldap_config *)0)->client_uri)];
	char *tok, *save;
	size_t off = 0;
	int count;

	snprintf(out, out_size, "%s", configured);
	count = ldap_server_list_containers(names, LDAP_SERVER_MAX);
	if (count == 0)
		return;

	snprintf(work, sizeof(work), "%s", configured);
	for (tok = strtok_r(work, " \t", &save); tok != NULL; tok = strtok_r(NULL, " \t", &save)) {
		const char *server = ldap_uri_registered_server(tok, names, count);
		int written;

		if (server != NULL && !serverhealth_in_service("ldap", server))
			continue;
		written = snprintf(out + off, out_size - off, "%s%s", off > 0 ? " " : "", tok);
		if (written > 0 && (size_t)written < out_size - off)
			off += (size_t)written;
	}
	if (off == 0)
		snprintf(out, out_size, "%s", configured);
}

/*
 * The LDAP URI list handed to client containers. Built from the live IPs
 * of registered LDAP servers when no explicit client_uri is configured.
 *
 * Issue #81: servers that are drained or confirmed unhealthy are dropped
 * -- the direct fix for #80's shape, where a registered-but-not-serving
 * pair silently broke every login. Two deliberate safety rules keep that
 * filtering from ever becoming its own outage:
 *   - a never-yet-probed server counts as in service, so turning health
 *     tracking on can't black-hole a working deployment during the very
 *     first sweep;
 *   - if filtering would leave NOTHING, the unfiltered list is used
 *     instead. Handing a client a server that might be down is strictly
 *     better than handing it nothing at all -- the client retries, and
 *     an empty URI list would turn a partial outage into a total one.
 */
/*
 * The one port the LDAP service is reachable on right now. Extracted
 * (#416) because two places need the same answer and a second copy of
 * the conditional is a second source of truth: the client URI below,
 * and cixd's own server-health probe, which opens a TCP connection to
 * decide whether a server is in service.
 *
 * That probe used to be hardcoded to HOSTAUTH_LDAP_DEFAULT_PORT, which
 * was correct only while the plaintext listener was always up. When
 * ldap-1/ldap-2 1.6.0 turned it off, both servers immediately reported
 * unhealthy with "connect: Connection refused" against a port nothing
 * was serving any more -- measured on 192.168.15.95, 2026-09-12. The
 * unfiltered-list fallback below meant clients kept working, so the
 * only visible symptom was a health view that was simply wrong, which
 * is the kind of thing an operator acts on.
 *
 * #419 then made the answer honest rather than merely shared: it read
 * client_tls_port and HOSTAUTH_LDAP_DEFAULT_PORT, neither of which was
 * the port the server was actually listening on -- nothing checked, and
 * nothing could, while the listener config was literal TOML inside a
 * recipe. It reads the server configuration now, which the daemon owns.
 */
int ldap_client_port(void)
{
	const struct ldap_config *lc = ldap_config_get();

	return lc->client_tls ? lc->server_tls_port : lc->server_plaintext_port;
}

int ldap_effective_client_uri(char *out, size_t out_size)
{
	const struct ldap_config *lc = ldap_config_get();
	char names[LDAP_SERVER_MAX][LDAP_SERVER_NAME_MAX];
	int count, i, pass;
	size_t off = 0;

	if (lc->client_uri[0] != '\0') {
		/* Issue #84: filtered, not passed through -- an explicit list
		 * used to skip every health rule below it. */
		ldap_filter_configured_client_uri(lc->client_uri, out, out_size);
		return 1;
	}
	count = ldap_server_list_containers(names, LDAP_SERVER_MAX);

	/* pass 0: in-service servers only. pass 1 (only if that produced an
	 * empty list): every reachable server, health ignored. */
	for (pass = 0; pass < 2 && off == 0; pass++) {
		out[0] = '\0';
		for (i = 0; i < count; i++) {
			struct registry_entry *se = registry_find(names[i]);
			struct in_addr a;
			char ipbuf[INET_ADDRSTRLEN];
			int written;

			if (se == NULL || se->net_count == 0 || se->nets[0].ip_be == 0)
				continue;
			if (pass == 0 && !serverhealth_in_service("ldap", names[i]))
				continue;
			a.s_addr = se->nets[0].ip_be;
			if (inet_ntop(AF_INET, &a, ipbuf, sizeof(ipbuf)) == NULL)
				continue;
			/*
			 * Scheme and port together (#414) -- they are one
			 * decision, and splitting them produces a URI that
			 * names TLS on a plaintext port or the reverse. The
			 * port comes from ldap_client_port() so cixd's own
			 * health probe cannot disagree with what clients are
			 * told (#416).
			 *
			 * This is the client population configured FROM here:
			 * nslcd.conf and {{LDAP:URI}}. The daemon's OWN bind
			 * does not come through this function -- hostauth
			 * dials ldapclient.c, which has its own ldap_tls
			 * switch on PUT /system/hostauth/config (#416), for a
			 * client that may be pointed at a different port
			 * entirely. Both being on LDAPS is what allowed
			 * ldap-1/ldap-2 1.6.0 to turn the plaintext listener
			 * off at all.
			 */
			written = snprintf(out + off, out_size - off, "%s%s://%s:%d/",
			                    off > 0 ? " " : "",
			                    g_config.client_tls ? "ldaps" : "ldap", ipbuf,
			                    ldap_client_port());
			if (written > 0 && (size_t)written < out_size - off)
				off += (size_t)written;
		}
	}
	return off > 0;
}
