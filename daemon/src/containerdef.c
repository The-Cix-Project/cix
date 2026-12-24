#include "containerdef.h"
#include "diskrole.h"
#include "events.h"
#include "ldap.h"
#include "json.h"
#include "persist.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static struct container_def g_defs[CONTAINERDEF_MAX];
static char g_state_path[PATH_MAX];

struct container_def *containerdef_find(const char *name)
{
	int i;

	for (i = 0; i < CONTAINERDEF_MAX; i++) {
		if (g_defs[i].in_use && strcmp(g_defs[i].name, name) == 0)
			return &g_defs[i];
	}
	return NULL;
}

int containerdef_list_names(char out[][REGISTRY_NAME_MAX], int max)
{
	int i, n = 0;

	for (i = 0; i < CONTAINERDEF_MAX && n < max; i++) {
		if (g_defs[i].in_use)
			snprintf(out[n++], REGISTRY_NAME_MAX, "%s", g_defs[i].name);
	}
	return n;
}

int containerdef_uses_image(const char *image, char *out_name, size_t out_size)
{
	int i, used;

	for (i = 0; i < CONTAINERDEF_MAX; i++) {
		struct json_value *root;
		const char *of;

		if (!g_defs[i].in_use)
			continue;
		root = json_parse(g_defs[i].body, g_defs[i].body_len);
		of = root != NULL ? json_as_string(json_object_get(root, "image")) : NULL;
		used = of != NULL && strcmp(of, image) == 0;
		json_free(root);
		if (used) {
			snprintf(out_name, out_size, "%s", g_defs[i].name);
			return 1;
		}
	}
	return 0;
}

static int save_state(void)
{
	struct json_writer w;
	int rc, i, j;

	jw_init(&w);
	jw_arr_open(&w);
	for (i = 0; i < CONTAINERDEF_MAX; i++) {
		struct container_def *d = &g_defs[i];

		if (!d->in_use)
			continue;
		jw_obj_open(&w);
		jw_key(&w, "name");
		jw_str(&w, d->name);
		jw_key(&w, "depends_on");
		jw_arr_open(&w);
		for (j = 0; j < d->depends_on_count; j++)
			jw_str(&w, d->depends_on[j]);
		jw_arr_close(&w);
		jw_key(&w, "restart_policy");
		jw_str(&w, d->restart_policy);
		jw_key(&w, "restart_delay_seconds");
		jw_int(&w, d->restart_delay_seconds);
		jw_key(&w, "stopped");
		jw_bool(&w, d->stopped);
		jw_key(&w, "follow_rolling");
		jw_bool(&w, d->follow_rolling);
		jw_key(&w, "follow_rolling_jitter_seconds");
		if (d->has_follow_rolling_jitter)
			jw_int(&w, d->follow_rolling_jitter_seconds);
		else
			jw_null(&w);
		/* ADR-0270. Written unconditionally, empty when not waiting --
		 * an absent key reads back as "not waiting" either way, so a
		 * state file from an older daemon needs no migration. */
		jw_key(&w, "awaiting_image");
		jw_str(&w, d->awaiting_image);
		/* ADR-0323 answer 4: the roll on probation, if any. */
		jw_key(&w, "roll_from");
		jw_str(&w, d->roll_from);
		jw_key(&w, "roll_to");
		jw_str(&w, d->roll_to);
		jw_key(&w, "roll_deadline");
		jw_int(&w, d->roll_deadline);
		jw_key(&w, "body");
		jw_str(&w, d->body);
		jw_obj_close(&w);
	}
	jw_arr_close(&w);
	rc = persist_atomic_write(g_state_path, w.buf, w.len);
	jw_free(&w);
	return rc;
}

/*
 * The fields a create parses out of a definition's body once, kept beside
 * it. Every path that takes new values for them sets them here: a create,
 * a waiting deployment that was created, a re-apply.
 */
static void set_index(struct container_def *d, const char *restart_policy,
                      int restart_delay_seconds, const char depends_on[][REGISTRY_NAME_MAX],
                      int depends_on_count, int follow_rolling, int has_follow_rolling_jitter,
                      int follow_rolling_jitter_seconds)
{
	int i;

	d->depends_on_count = depends_on_count;
	for (i = 0; i < depends_on_count; i++) {
		memset(d->depends_on[i], 0, sizeof(d->depends_on[i]));
		strncpy(d->depends_on[i], depends_on[i], sizeof(d->depends_on[i]) - 1);
	}
	snprintf(d->restart_policy, sizeof(d->restart_policy), "%s", restart_policy);
	d->restart_delay_seconds = restart_delay_seconds;
	d->follow_rolling = follow_rolling;
	d->has_follow_rolling_jitter = has_follow_rolling_jitter;
	d->follow_rolling_jitter_seconds = follow_rolling_jitter_seconds;
}

int containerdef_add(const char *name, const char *body, size_t body_len,
                      const char depends_on[][REGISTRY_NAME_MAX], int depends_on_count,
                      const char *restart_policy, int restart_delay_seconds, int follow_rolling,
                      int has_follow_rolling_jitter, int follow_rolling_jitter_seconds)
{
	struct container_def *d = containerdef_find(name);
	int i;

	if (d == NULL) {
		int slot = -1;

		for (i = 0; i < CONTAINERDEF_MAX; i++) {
			if (!g_defs[i].in_use) {
				slot = i;
				break;
			}
		}
		if (slot < 0)
			return -1;
		d = &g_defs[slot];
	} else {
		free(d->body);
	}

	memset(d->name, 0, sizeof(d->name));
	strncpy(d->name, name, sizeof(d->name) - 1);

	d->body = malloc(body_len + 1);
	if (d->body == NULL)
		return -1;
	memcpy(d->body, body, body_len);
	d->body[body_len] = '\0';
	d->body_len = body_len;

	set_index(d, restart_policy, restart_delay_seconds, depends_on, depends_on_count, follow_rolling,
	          has_follow_rolling_jitter, follow_rolling_jitter_seconds);
	d->stopped = 0;              /* a fresh create/redefine is definitionally not stopped */
	d->consecutive_failures = 0; /* ...and not backed off either */
	/* ADR-0270: ...and not waiting for an image either. This function is
	 * called on a container that has just been CREATED, so whatever it
	 * was waiting for has arrived. The apply path marks a definition as
	 * waiting through containerdef_set_awaiting_image() after this, on
	 * the branch where no create happened at all. */
	d->awaiting_image[0] = '\0';
	d->restart_refused[0] = '\0';

	d->in_use = 1;

	return save_state();
}

/*
 * ADR-0270. image == NULL or "" clears the wait; any other value marks
 * this definition as waiting for that image to be realized.
 *
 * Persisted (an intent must survive a restart), so it saves state --
 * unlike containerdef_set_restart_refused() below, which deliberately does
 * not.
 */
int containerdef_set_awaiting_image(const char *name, const char *image)
{
	struct container_def *d = containerdef_find(name);

	if (d == NULL)
		return -1;
	if (image != NULL && strlen(image) >= sizeof(d->awaiting_image))
		return -1;
	snprintf(d->awaiting_image, sizeof(d->awaiting_image), "%s", image != NULL ? image : "");
	if (d->awaiting_image[0] == '\0')
		d->restart_refused[0] = '\0';
	return save_state();
}

int containerdef_set_roll(const char *name, const char *from, const char *to)
{
	struct container_def *d = containerdef_find(name);

	if (d == NULL || from == NULL || to == NULL || strlen(from) >= sizeof(d->roll_from) ||
	    strlen(to) >= sizeof(d->roll_to))
		return -1;
	snprintf(d->roll_from, sizeof(d->roll_from), "%s", from);
	snprintf(d->roll_to, sizeof(d->roll_to), "%s", to);
	d->roll_deadline = 0;
	d->roll_failures = 0;
	return save_state();
}

int containerdef_set_roll_deadline(const char *name, long long deadline)
{
	struct container_def *d = containerdef_find(name);

	if (d == NULL || d->roll_to[0] == '\0')
		return -1;
	d->roll_deadline = deadline;
	d->roll_failures = 0;
	return save_state();
}

int containerdef_clear_roll(const char *name)
{
	struct container_def *d = containerdef_find(name);

	if (d == NULL)
		return -1;
	if (d->roll_to[0] == '\0' && d->roll_deadline == 0)
		return 0;
	d->roll_from[0] = '\0';
	d->roll_to[0] = '\0';
	d->roll_deadline = 0;
	d->roll_failures = 0;
	return save_state();
}

/*
 * ADR-0270, ADR-0346. Why the last automatic create of this definition
 * was refused. In memory only, never saved: the same reasoning
 * consecutive_failures already carries -- a failure recorded before a
 * restart describes a world that no longer exists.
 *
 * Announces only on a change (ADR-0339): a retry refused for the same
 * reason every 30 seconds must not make every dashboard refetch.
 */
int containerdef_set_restart_refused(const char *name, const char *why)
{
	struct container_def *d = containerdef_find(name);
	char next[sizeof(d->restart_refused)];

	if (d == NULL)
		return 0;
	snprintf(next, sizeof(next), "%s", why != NULL ? why : "");
	if (strcmp(next, d->restart_refused) == 0)
		return 0;
	snprintf(d->restart_refused, sizeof(d->restart_refused), "%s", next);
	events_announce(EV_listContainers);
	events_announce(EV_getContainer);
	return 1;
}

/*
 * ADR-0401. Why a daemon-chosen restart of this container is held. In
 * memory only: the gate asks again every few seconds while the restart
 * is due, so the next process re-establishes it. Announces only on a
 * change (ADR-0339), so a hold re-asked every five seconds is one
 * announcement, not one per check.
 */
int containerdef_set_roll_held(const char *name, const char *why)
{
	struct container_def *d = containerdef_find(name);
	char next[sizeof(d->roll_held)];

	if (d == NULL)
		return 0;
	snprintf(next, sizeof(next), "%s", why != NULL ? why : "");
	if (strcmp(next, d->roll_held) == 0)
		return 0;
	snprintf(d->roll_held, sizeof(d->roll_held), "%s", next);
	events_announce(EV_listContainers);
	events_announce(EV_getContainer);
	return 1;
}

/*
 * ADR-0270: a waiting definition has just been created for real.
 *
 * Clears the wait and writes the policy fields deployment_mark_pending()
 * could only store at their defaults, from the values
 * create_container_from_body() actually parsed out of this definition's
 * own body -- so there is still exactly one thing deciding what
 * `restart` means, and this only carries its answer across.
 *
 * Deliberately NOT containerdef_add(): that one frees d->body before
 * copying the new one, and every caller here is replaying a definition
 * whose body is the thing it would be handed -- a use-after-free.
 * Nothing about the body changes on promotion anyway; only the fields
 * around it do.
 */
int containerdef_promote_pending(const char *name, const char *restart_policy,
                                  int restart_delay_seconds,
                                  const char depends_on[][REGISTRY_NAME_MAX], int depends_on_count,
                                  int follow_rolling, int has_follow_rolling_jitter,
                                  int follow_rolling_jitter_seconds)
{
	struct container_def *d = containerdef_find(name);

	if (d == NULL)
		return -1;
	if (depends_on_count < 0 || depends_on_count > CONTAINERDEF_MAX_DEPENDS)
		return -1;

	set_index(d, restart_policy, restart_delay_seconds, depends_on, depends_on_count, follow_rolling,
	          has_follow_rolling_jitter, follow_rolling_jitter_seconds);
	d->awaiting_image[0] = '\0';
	d->restart_refused[0] = '\0';
	d->stopped = 0;
	d->consecutive_failures = 0;
	return save_state();
}

int containerdef_set_body(const char *name, const char *body, size_t body_len)
{
	struct container_def *d = containerdef_find(name);
	char *copy;

	if (d == NULL)
		return -1;

	copy = malloc(body_len + 1);
	if (copy == NULL)
		return -1;
	memcpy(copy, body, body_len);
	copy[body_len] = '\0';

	free(d->body);
	d->body = copy;
	d->body_len = body_len;

	return save_state();
}

int containerdef_redefine(const char *name, const char *body, size_t body_len,
                          const struct containerdef_index *ix)
{
	struct container_def *d = containerdef_find(name);

	if (d == NULL || ix->depends_on_count < 0 || ix->depends_on_count > CONTAINERDEF_MAX_DEPENDS)
		return -1;
	set_index(d, ix->restart_policy, ix->restart_delay_seconds, ix->depends_on,
	          ix->depends_on_count, ix->follow_rolling, ix->has_follow_rolling_jitter,
	          ix->follow_rolling_jitter_seconds);
	return containerdef_set_body(name, body, body_len);
}

int containerdef_remove(const char *name)
{
	struct container_def *d = containerdef_find(name);

	if (d == NULL)
		return 0;
	free(d->body);
	memset(d, 0, sizeof(*d));
	return save_state();
}

int containerdef_set_stopped(const char *name, int stopped)
{
	struct container_def *d = containerdef_find(name);

	if (d == NULL)
		return 0;
	d->stopped = stopped;
	/* ADR-0346: a stop ends the retries, so the reason that read "retried
	 * at most every 30 s" is no longer true; cleared through the setter
	 * that announces it. */
	if (stopped)
		containerdef_set_restart_refused(name, "");
	return save_state();
}

/*
 * Recursive DFS, post-order: name's own depends_on (each recursed
 * into first) land in out_order before name itself -- the same shape
 * pkg.c's own resolve_chain() already established for pkg_depends,
 * applied here to depends_on instead. done[] dedupes a name already
 * resolved via another branch (a legitimate diamond, not a cycle);
 * visiting[] (the current DFS path) catches a genuine cycle. Returns
 * 0 if name was resolved (already done, or newly added to out_order),
 * -1 if it couldn't be (unknown definition, or a cycle) -- logged
 * here, not returned as a message, since this runs at boot/
 * reconciliation time with no single HTTP response to attach it to.
 */
static int visit(const char *name, char out_order[][REGISTRY_NAME_MAX], int *count,
                  char visiting[][REGISTRY_NAME_MAX], int *visiting_count,
                  char done[][REGISTRY_NAME_MAX], int *done_count)
{
	struct container_def *def;
	int i;

	for (i = 0; i < *done_count; i++) {
		if (strcmp(done[i], name) == 0)
			return 0;
	}
	for (i = 0; i < *visiting_count; i++) {
		if (strcmp(visiting[i], name) == 0) {
			fprintf(stderr,
			        "containerdef: circular depends_on involving '%s' -- skipped\n", name);
			return -1;
		}
	}

	def = containerdef_find(name);
	if (def == NULL) {
		fprintf(stderr, "containerdef: '%s' depends_on an unknown definition -- skipped\n",
		        name);
		return -1;
	}

	strncpy(visiting[*visiting_count], name, REGISTRY_NAME_MAX - 1);
	visiting[*visiting_count][REGISTRY_NAME_MAX - 1] = '\0';
	(*visiting_count)++;

	for (i = 0; i < def->depends_on_count; i++) {
		if (visit(def->depends_on[i], out_order, count, visiting, visiting_count, done,
		          done_count) != 0) {
			(*visiting_count)--;
			return -1;
		}
	}

	(*visiting_count)--;

	strncpy(done[*done_count], name, REGISTRY_NAME_MAX - 1);
	done[*done_count][REGISTRY_NAME_MAX - 1] = '\0';
	(*done_count)++;

	strncpy(out_order[*count], name, REGISTRY_NAME_MAX - 1);
	out_order[*count][REGISTRY_NAME_MAX - 1] = '\0';
	(*count)++;
	return 0;
}

int containerdef_resolve_order(char out_order[][REGISTRY_NAME_MAX])
{
	char visiting[CONTAINERDEF_MAX][REGISTRY_NAME_MAX];
	char done[CONTAINERDEF_MAX][REGISTRY_NAME_MAX];
	int visiting_count = 0, done_count = 0, count = 0;
	int i;

	for (i = 0; i < CONTAINERDEF_MAX; i++) {
		if (!g_defs[i].in_use)
			continue;
		/* Return value ignored -- a failure was already logged by
		 * visit() itself, and simply means this definition (and
		 * whichever of its own dependents already recursed into it
		 * this pass) isn't in out_order; the loop just moves on. */
		visit(g_defs[i].name, out_order, &count, visiting, &visiting_count, done, &done_count);
	}
	return count;
}

/*
 * Issue #88: echo a definition's own declared volumes back out.
 *
 * Sourced from the persisted request body rather than mirrored onto
 * either struct, for the same reason "image" already is: the body IS
 * the definition, and a second copy of a field is a second thing that
 * can disagree with it. Shared by both readers -- registry.c for a live
 * container and write_stopped_def_json_one() below for a stopped one --
 * so the two can never drift into rendering the same field differently.
 *
 * `root` is the caller's already-parsed body (NULL is fine, and simply
 * writes an empty array) so neither caller pays for a second parse of a
 * body it has already parsed.
 */
void containerdef_write_json_labels(const struct json_value *root, struct json_writer *w)
{
	static const char *const keys[] = { "roll_group", "category" };
	size_t i;

	for (i = 0; i < sizeof(keys) / sizeof(keys[0]); i++) {
		const char *v = root != NULL ? json_as_string(json_object_get(root, keys[i])) : NULL;

		jw_key(w, keys[i]);
		if (v != NULL && v[0] != '\0')
			jw_str(w, v);
		else
			jw_null(w);
	}
	/* ADR-0401: an integer the create validated, read here as stored. */
	{
		const struct json_value *jo = root != NULL ? json_object_get(root, "roll_order") : NULL;

		jw_key(w, "roll_order");
		if (jo != NULL && jo->type == JSON_NUMBER)
			jw_int(w, (int)json_as_number(jo));
		else
			jw_null(w);
	}
	jw_key(w, "rootfs");
	jw_str(w, containerdef_rootfs_mode(root));
}

const char *containerdef_rootfs_mode(const struct json_value *root)
{
	const char *v = root != NULL ? json_as_string(json_object_get(root, "rootfs")) : NULL;

	if (v != NULL && strcmp(v, "ephemeral") == 0)
		return "ephemeral";
	if (v != NULL && strcmp(v, "persistent") == 0)
		return "persistent";
	return CONTAINERDEF_ROOTFS_DEFAULT;
}

int containerdef_rootfs_ok(const struct json_value *v)
{
	const char *s;

	if (v == NULL)
		return 1;
	s = json_as_string(v);
	return s != NULL && (strcmp(s, "ephemeral") == 0 || strcmp(s, "persistent") == 0);
}

void containerdef_write_json_volumes(const struct json_value *root, struct json_writer *w)
{
	const struct json_value *jvols;
	size_t i;

	jw_key(w, "volumes");
	jw_arr_open(w);
	jvols = root != NULL ? json_object_get(root, "volumes") : NULL;
	if (jvols != NULL && jvols->type == JSON_ARRAY) {
		for (i = 0; i < jvols->u.array.count; i++) {
			const struct json_value *item = jvols->u.array.items[i];
			const char *name = json_as_string(json_object_get(item, "name"));
			const char *path = json_as_string(json_object_get(item, "path"));
			const struct json_value *jro = json_object_get(item, "read_only");

			if (name == NULL || path == NULL)
				continue;
			jw_obj_open(w);
			jw_key(w, "name");
			jw_str(w, name);
			jw_key(w, "path");
			jw_str(w, path);
			jw_key(w, "read_only");
			jw_bool(w, jro != NULL && jro->type == JSON_BOOL && jro->u.boolean);
			jw_obj_close(w);
		}
	}
	jw_arr_close(w);
}

static void write_stopped_def_json_one(struct container_def *d, struct json_writer *w)
{
	struct json_value *root;
	const char *image;
	int j;

	root = json_parse(d->body, d->body_len);
	image = root != NULL ? json_as_string(json_object_get(root, "image")) : NULL;

	jw_obj_open(w);
	jw_key(w, "name");
	jw_str(w, d->name);
	jw_key(w, "image");
	jw_str(w, image != NULL ? image : "");
	jw_key(w, "status");
	jw_str(w, "stopped");
	/*
	 * ADR-0270: WHY it is not running, when the reason is that its image
	 * has never been built.
	 *
	 * The status stays "stopped" because that is what ADR-0181 defines it
	 * as -- a defined container that is not running -- and a new enum
	 * value would change a contract every client already switches on. But
	 * "stopped" alone reads as "somebody stopped it", which for a
	 * deployment that has never started once is exactly the kind of state
	 * that is true and tells nobody anything. Empty for every ordinary
	 * definition.
	 */
	jw_key(w, "awaiting_image");
	jw_str(w, d->awaiting_image);
	/* ADR-0346: why its last automatic create was refused, "" if none. */
	jw_key(w, "restart_refused");
	jw_str(w, d->restart_refused);
	jw_key(w, "roll_held"); /* ADR-0401 */
	jw_str(w, d->roll_held);
	jw_key(w, "paused");
	jw_bool(w, 0);
	jw_key(w, "pid");
	jw_null(w);
	jw_key(w, "exit_status");
	jw_null(w);
	jw_key(w, "term_signal"); /* schema parity with a live entry (issue #78) */
	jw_null(w);
	jw_key(w, "networks");
	jw_arr_open(w);
	jw_arr_close(w);
	jw_key(w, "ip_forward");
	jw_bool(w, 0);
	jw_key(w, "devices");
	jw_arr_open(w);
	jw_arr_close(w);
	jw_key(w, "interfaces");
	jw_arr_open(w);
	jw_arr_close(w);
	jw_key(w, "reserve_devices");
	{
		const struct json_value *jreserve =
		    root != NULL ? json_object_get(root, "reserve_devices") : NULL;

		jw_bool(w, jreserve != NULL && jreserve->type == JSON_BOOL && jreserve->u.boolean);
	}
	jw_key(w, "files");
	jw_arr_open(w);
	jw_arr_close(w);
	jw_key(w, "sysctls");
	jw_obj_open(w);
	jw_obj_close(w);
	jw_key(w, "cmd");
	jw_arr_open(w);
	if (root != NULL) {
		const struct json_value *jcmd = json_object_get(root, "cmd");

		if (jcmd != NULL && jcmd->type == JSON_ARRAY) {
			size_t k;

			for (k = 0; k < jcmd->u.array.count; k++) {
				const char *s = json_as_string(jcmd->u.array.items[k]);

				if (s != NULL)
					jw_str(w, s);
			}
		}
	}
	jw_arr_close(w);
	containerdef_write_json_volumes(root, w);
	containerdef_write_json_labels(root, w);
	/* ADR-0414: a stopped container has no running nslcd, so applied is null. */
	ldap_login_container_write_json(root, d->name, 0, w);
	jw_key(w, "restart");
	jw_str(w, d->restart_policy);
	jw_key(w, "restart_delay_seconds");
	jw_int(w, d->restart_delay_seconds);
	jw_key(w, "follow_rolling");
	jw_bool(w, d->follow_rolling);
	jw_key(w, "follow_rolling_jitter_seconds");
	if (d->has_follow_rolling_jitter)
		jw_int(w, d->follow_rolling_jitter_seconds);
	else
		jw_null(w);
	/*
	 * The definition's OWN flag, not a constant (#268).
	 *
	 * This wrote 1 unconditionally, on the reading that an entry
	 * appearing here is by definition not running. But "stopped" does
	 * not mean "not running" -- it means an operator stopped it. It is
	 * set only by POST .../stop and cleared by containerdef_add(), and
	 * nothing in the crash path touches it.
	 *
	 * So a container that FAILED to start reported the same value as
	 * one deliberately stopped, and the one field that tells those
	 * apart was the one field being overwritten. That is precisely the
	 * distinction needed to answer "is this box in the state it should
	 * be in" without calling an operator's own deliberate stop a fault
	 * -- and with a constant here, no client could ask it at all.
	 *
	 * The "status" key above already says "stopped" for every entry in
	 * this function, so the constant was not even carrying information
	 * a caller lacked. Verified live on 192.168.15.95: a container
	 * whose execve fails reports status "stopped" with nothing having
	 * called stop.
	 */
	jw_key(w, "stopped");
	jw_bool(w, d->stopped);
	jw_key(w, "depends_on");
	jw_arr_open(w);
	for (j = 0; j < d->depends_on_count; j++)
		jw_str(w, d->depends_on[j]);
	jw_arr_close(w);
	jw_obj_close(w);

	json_free(root);
}

void containerdef_write_json_inactive_list(struct json_writer *w,
                                           int (*is_live)(const char *name))
{
	int i;

	for (i = 0; i < CONTAINERDEF_MAX; i++) {
		if (g_defs[i].in_use && !is_live(g_defs[i].name))
			write_stopped_def_json_one(&g_defs[i], w);
	}
}

int containerdef_write_json_inactive_one(const char *name, struct json_writer *w)
{
	struct container_def *d = containerdef_find(name);

	if (d == NULL)
		return 0;
	write_stopped_def_json_one(d, w);
	return 1;
}

static int parse_persisted_entry(const struct json_value *item, struct container_def *slot)
{
	const char *name = json_as_string(json_object_get(item, "name"));
	const char *body = json_as_string(json_object_get(item, "body"));
	const struct json_value *jdeps = json_object_get(item, "depends_on");
	const struct json_value *jrestart_policy = json_object_get(item, "restart_policy");
	const struct json_value *jrestart_delay = json_object_get(item, "restart_delay_seconds");
	const struct json_value *jstopped = json_object_get(item, "stopped");
	const struct json_value *jfollow_rolling = json_object_get(item, "follow_rolling");
	const struct json_value *jfollow_rolling_jitter =
	    json_object_get(item, "follow_rolling_jitter_seconds");
	const char *awaiting = json_as_string(json_object_get(item, "awaiting_image"));
	const char *roll_from = json_as_string(json_object_get(item, "roll_from"));
	const char *roll_to = json_as_string(json_object_get(item, "roll_to"));
	const struct json_value *jroll_deadline = json_object_get(item, "roll_deadline");
	size_t i;

	if (name == NULL || name[0] == '\0' || strlen(name) >= REGISTRY_NAME_MAX || body == NULL)
		return -1;

	memset(slot, 0, sizeof(*slot));
	strncpy(slot->name, name, sizeof(slot->name) - 1);
	/* ADR-0323 answer 4: absent (an older daemon's file) is no roll. */
	if (roll_from != NULL && roll_to != NULL && strlen(roll_from) < sizeof(slot->roll_from) &&
	    strlen(roll_to) < sizeof(slot->roll_to)) {
		snprintf(slot->roll_from, sizeof(slot->roll_from), "%s", roll_from);
		snprintf(slot->roll_to, sizeof(slot->roll_to), "%s", roll_to);
		slot->roll_deadline = (long long)json_as_number(jroll_deadline);
	}
	/* ADR-0270. Absent (an older daemon's state file) or empty both
	 * mean "not waiting", which is what the memset above already left
	 * behind -- so only a real name needs copying, and an oversized one
	 * is corruption in a field we ourselves wrote. */
	if (awaiting != NULL && awaiting[0] != '\0') {
		if (strlen(awaiting) >= sizeof(slot->awaiting_image))
			return -1;
		strncpy(slot->awaiting_image, awaiting, sizeof(slot->awaiting_image) - 1);
	}

	slot->body_len = strlen(body);
	slot->body = malloc(slot->body_len + 1);
	if (slot->body == NULL)
		return -1;
	memcpy(slot->body, body, slot->body_len + 1); /* includes the NUL */

	if (jdeps != NULL) {
		if (jdeps->type != JSON_ARRAY) {
			free(slot->body);
			return -1;
		}
		for (i = 0; i < jdeps->u.array.count && slot->depends_on_count < CONTAINERDEF_MAX_DEPENDS;
		     i++) {
			const char *dep = json_as_string(jdeps->u.array.items[i]);

			if (dep == NULL) {
				free(slot->body);
				return -1;
			}
			strncpy(slot->depends_on[slot->depends_on_count], dep,
			        sizeof(slot->depends_on[slot->depends_on_count]) - 1);
			slot->depends_on_count++;
		}
	}

	if (jrestart_policy != NULL) {
		const char *rp = json_as_string(jrestart_policy);

		if (rp == NULL || (strcmp(rp, "no") != 0 && strcmp(rp, "always") != 0 &&
		                    strcmp(rp, "on-failure") != 0 && strcmp(rp, "unless-stopped") != 0)) {
			/* A value we ourselves wrote must be one of these four --
			 * a present-but-invalid value is real corruption, same
			 * posture as every other field here. "no" became a real,
			 * persisted policy with ADR-0181 (issue #73: every container
			 * is persisted; restart governs auto-restart only). Before
			 * that it could never appear here, because a "no" container
			 * had no definition at all -- so this reader rejected it as
			 * corruption. Missing this one spot when the writer changed
			 * meant a daemon that had created any default container
			 * refused to load its own state file on the next boot
			 * ("invalid entry at index 0") and never came back up. */
			free(slot->body);
			return -1;
		}
		snprintf(slot->restart_policy, sizeof(slot->restart_policy), "%s", rp);
	} else {
		/* Backward compat: a file from Phase 13 parts 1-2 predates this
		 * field and only ever encoded restart:"always" implicitly, by
		 * the definition existing at all. */
		snprintf(slot->restart_policy, sizeof(slot->restart_policy), "always");
	}
	slot->restart_delay_seconds = jrestart_delay != NULL
	                                   ? (int)json_as_number(jrestart_delay)
	                                   : CONTAINERDEF_DEFAULT_RESTART_DELAY_SECONDS;
	slot->stopped = (jstopped != NULL && jstopped->type == JSON_BOOL && jstopped->u.boolean);
	/* Absent means a file predating Part 5 -- naturally defaults to 0
	 * (never followed rolling updates before this feature existed). */
	slot->follow_rolling =
	    (jfollow_rolling != NULL && jfollow_rolling->type == JSON_BOOL && jfollow_rolling->u.boolean);
	/* Absent or JSON null both mean "no per-container override" -- the
	 * former predates this field, the latter is what save_state()
	 * itself always writes for an unset override, same "null means
	 * absent" shape has_readiness above uses for a nested object. */
	slot->has_follow_rolling_jitter =
	    (jfollow_rolling_jitter != NULL && jfollow_rolling_jitter->type == JSON_NUMBER);
	slot->follow_rolling_jitter_seconds =
	    slot->has_follow_rolling_jitter ? (int)json_as_number(jfollow_rolling_jitter) : 0;

	slot->in_use = 1;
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
		return 0;

	root = json_parse(buf, len);
	free(buf);
	if (root == NULL || root->type != JSON_ARRAY) {
		json_free(root);
		fprintf(stderr, "%s: malformed persisted container definitions\n", g_state_path);
		return -1;
	}
	if (root->u.array.count > CONTAINERDEF_MAX) {
		json_free(root);
		fprintf(stderr, "%s: more definitions persisted than CONTAINERDEF_MAX\n", g_state_path);
		return -1;
	}

	for (i = 0; i < root->u.array.count; i++) {
		if (parse_persisted_entry(root->u.array.items[i], &g_defs[count]) != 0) {
			fprintf(stderr, "%s: invalid entry at index %zu\n", g_state_path, i);
			rc = -1;
			break;
		}
		count++;
	}
	json_free(root);
	return rc;
}

void containerdef_repoint(const char *new_state_path)
{
	snprintf(g_state_path, sizeof(g_state_path), "%s", new_state_path);
}


/*
 * Issue #76: a one-shot rewrite of the legacy `ldap_login` key to
 * `ldap_client` in every persisted definition.
 *
 * This is a migration, not a compatibility shim, and the difference
 * matters: the API does not accept `ldap_login` any more -- an unknown
 * field is a 400 (issue #68) -- so a definition written before the
 * rename would fail on its next start, which is a container silently
 * not coming back after a daemon restart. Converting the stored state
 * once, at load, is what a clean cut-over looks like when there is
 * already state on disk.
 *
 * Parsed and rebuilt rather than string-replaced: `ldap_login` could
 * legitimately appear inside a VALUE (a container's own cmd, an env
 * var, a staged file's content), and rewriting those would corrupt a
 * definition to save a few lines.
 */
static int migrate_ldap_login_key(void)
{
	int i, migrated = 0;

	for (i = 0; i < CONTAINERDEF_MAX; i++) {
		struct container_def *d = &g_defs[i];
		struct json_value *root;
		struct json_writer w;
		size_t k;
		int found = 0;

		if (!d->in_use || d->body == NULL)
			continue;
		root = json_parse(d->body, d->body_len);
		if (root == NULL || root->type != JSON_OBJECT) {
			json_free(root);
			continue;
		}
		for (k = 0; k < root->u.object.count; k++)
			if (strcmp(root->u.object.keys[k], "ldap_login") == 0)
				found = 1;
		if (!found) {
			json_free(root);
			continue;
		}

		jw_init(&w);
		jw_obj_open(&w);
		for (k = 0; k < root->u.object.count; k++) {
			jw_key(&w, strcmp(root->u.object.keys[k], "ldap_login") == 0 ? "ldap_client"
			                                                             : root->u.object.keys[k]);
			jw_value(&w, root->u.object.values[k]);
		}
		jw_obj_close(&w);
		json_free(root);

		if (w.buf != NULL) {
			free(d->body);
			d->body = malloc(w.len + 1);
			if (d->body != NULL) {
				memcpy(d->body, w.buf, w.len);
				d->body[w.len] = '\0';
				d->body_len = w.len;
				migrated++;
			} else {
				d->body_len = 0;
			}
		}
		jw_free(&w);
	}
	if (migrated > 0) {
		fprintf(stderr, "containerdef: migrated %d definition(s) from ldap_login to ldap_client\n",
		        migrated);
		return save_state();
	}
	return 0;
}

/*
 * ADR-0207 phase 3/4: pin "userns": false into every persisted
 * definition that lacks the key.
 *
 * Since phase 3 the create path resolves an omitted "userns" against
 * the platform default and splices the RESOLVED value into the body
 * it persists (create_container_persisted()), so a definition written
 * by that code always carries the key. A definition without it
 * therefore predates the default flip -- and the mode it actually ran
 * with was non-userns, because before phase 3 an omitted "userns"
 * meant false unconditionally. Pinning that history in, once at load,
 * is what keeps flipping the platform default from silently swapping
 * a pre-existing container's isolation mode (and with it its whole
 * storage layout) on its first revival after an upgrade -- the exact
 * flap the creation-time pin already prevents for post-flip
 * containers.
 *
 * Parsed and rebuilt rather than string-spliced, same reasoning as
 * migrate_ldap_login_key() above: "userns" could legitimately appear
 * inside a value (a cmd, an env var, a staged file's content).
 */
static int migrate_pin_userns_absent(void)
{
	int i, migrated = 0;

	for (i = 0; i < CONTAINERDEF_MAX; i++) {
		struct container_def *d = &g_defs[i];
		struct json_value *root;
		struct json_writer w;
		size_t k;
		int found = 0;

		if (!d->in_use || d->body == NULL)
			continue;
		root = json_parse(d->body, d->body_len);
		if (root == NULL || root->type != JSON_OBJECT) {
			json_free(root);
			continue;
		}
		for (k = 0; k < root->u.object.count; k++)
			if (strcmp(root->u.object.keys[k], "userns") == 0)
				found = 1;
		if (found) {
			json_free(root);
			continue;
		}

		jw_init(&w);
		jw_obj_open(&w);
		for (k = 0; k < root->u.object.count; k++) {
			jw_key(&w, root->u.object.keys[k]);
			jw_value(&w, root->u.object.values[k]);
		}
		jw_key(&w, "userns");
		jw_bool(&w, 0);
		jw_obj_close(&w);
		json_free(root);

		if (w.buf != NULL) {
			free(d->body);
			d->body = malloc(w.len + 1);
			if (d->body != NULL) {
				memcpy(d->body, w.buf, w.len);
				d->body[w.len] = '\0';
				d->body_len = w.len;
				migrated++;
			} else {
				d->body_len = 0;
			}
		}
		jw_free(&w);
	}
	if (migrated > 0) {
		fprintf(stderr,
		        "containerdef: pinned userns:false into %d pre-existing definition(s)\n",
		        migrated);
		return save_state();
	}
	return 0;
}

int containerdef_init(const char *state_path)
{
	if (snprintf(g_state_path, sizeof(g_state_path), "%s", state_path) >=
	    (int)sizeof(g_state_path))
		return -1;
	memset(g_defs, 0, sizeof(g_defs));
	if (load_state() != 0)
		return -1;
	/* Issue #76: convert any pre-rename state once, before anything
	 * replays a definition through the create path that would now
	 * reject the old key. */
	if (migrate_ldap_login_key() != 0)
		return -1;
	/* ADR-0207: pin pre-flip definitions to the mode they actually
	 * ran with, before autostart replays any of them against the new
	 * default. */
	return migrate_pin_userns_absent();
}

/*
 * Part 5 (ADR-0124): raw string find/replace of the "image_version"
 * value already spliced into d->body at creation time (handle_create(),
 * daemon/src/main.c) -- same "the body is already known-valid JSON,
 * only surgery is needed" posture that splice itself uses, not a full
 * JSON re-serialize (this module has no generic "write an arbitrary
 * parsed tree back out" helper, and doesn't need one just for this).
 */
int containerdef_patch_image_version(const char *name, const char *new_version)
{
	static const char key[] = "\"image_version\":\"";
	struct container_def *d = containerdef_find(name);
	char *key_pos, *val_start, *val_end, *new_body;
	size_t prefix_len, suffix_len, new_version_len, new_body_len;

	if (d == NULL)
		return -1;

	key_pos = strstr(d->body, key);
	if (key_pos == NULL)
		return -1;
	val_start = key_pos + (sizeof(key) - 1);
	val_end = strchr(val_start, '"');
	if (val_end == NULL)
		return -1;

	prefix_len = (size_t)(val_start - d->body);
	suffix_len = d->body_len - (size_t)(val_end - d->body);
	new_version_len = strlen(new_version);
	new_body_len = prefix_len + new_version_len + suffix_len;

	new_body = malloc(new_body_len + 1);
	if (new_body == NULL)
		return -1;
	memcpy(new_body, d->body, prefix_len);
	memcpy(new_body + prefix_len, new_version, new_version_len);
	memcpy(new_body + prefix_len + new_version_len, val_end, suffix_len);
	new_body[new_body_len] = '\0';

	free(d->body);
	d->body = new_body;
	d->body_len = new_body_len;

	return save_state();
}

/* ---- Part 5 (ADR-0124): rolling-restart jitter window config ---- */

static char g_rolling_config_path[PATH_MAX];
static int g_jitter_window_seconds = CONTAINERDEF_JITTER_DEFAULT_SECONDS;
static int g_rollback_window_seconds = CONTAINERDEF_ROLLBACK_WINDOW_DEFAULT_SECONDS;

static int save_rolling_config(void)
{
	struct json_writer w;
	int rc;

	jw_init(&w);
	jw_obj_open(&w);
	jw_key(&w, "jitter_window_seconds");
	jw_int(&w, g_jitter_window_seconds);
	jw_key(&w, "rollback_window_seconds");
	jw_int(&w, g_rollback_window_seconds);
	jw_obj_close(&w);
	rc = persist_atomic_write(g_rolling_config_path, w.buf, w.len);
	jw_free(&w);
	return rc;
}

void containerdef_rolling_config_repoint(const char *new_config_path)
{
	snprintf(g_rolling_config_path, sizeof(g_rolling_config_path), "%s", new_config_path);
}

int containerdef_rolling_config_init(const char *config_path)
{
	char *buf;
	size_t len;
	struct json_value *root;
	const struct json_value *jwindow;

	if (snprintf(g_rolling_config_path, sizeof(g_rolling_config_path), "%s", config_path) >=
	    (int)sizeof(g_rolling_config_path))
		return -1;
	g_jitter_window_seconds = CONTAINERDEF_JITTER_DEFAULT_SECONDS;
	g_rollback_window_seconds = CONTAINERDEF_ROLLBACK_WINDOW_DEFAULT_SECONDS;

	if (persist_read_file(config_path, &buf, &len) != 0 || buf == NULL)
		return 0; /* no persisted config yet -- the default stands */

	root = json_parse(buf, len);
	free(buf);
	if (root == NULL)
		return 0;

	{
		const struct json_value *jrb = json_object_get(root, "rollback_window_seconds");
		double v = jrb != NULL ? json_as_number(jrb) : -1;

		if (v >= CONTAINERDEF_ROLLBACK_WINDOW_MIN_SECONDS &&
		    v <= CONTAINERDEF_ROLLBACK_WINDOW_MAX_SECONDS)
			g_rollback_window_seconds = (int)v;
	}
	jwindow = json_object_get(root, "jitter_window_seconds");
	if (jwindow != NULL) {
		double v = json_as_number(jwindow);

		if (v >= 0 && v <= CONTAINERDEF_JITTER_MAX_SECONDS)
			g_jitter_window_seconds = (int)v;
	}
	json_free(root);
	return 0;
}

int containerdef_jitter_window_get(void)
{
	return g_jitter_window_seconds;
}

int containerdef_jitter_window_set(int seconds)
{
	if (seconds < 0 || seconds > CONTAINERDEF_JITTER_MAX_SECONDS)
		return -1;
	g_jitter_window_seconds = seconds;
	return save_rolling_config();
}

int containerdef_rollback_window_get(void)
{
	return g_rollback_window_seconds;
}

int containerdef_rollback_window_set(int seconds)
{
	if (seconds < CONTAINERDEF_ROLLBACK_WINDOW_MIN_SECONDS ||
	    seconds > CONTAINERDEF_ROLLBACK_WINDOW_MAX_SECONDS)
		return -1;
	g_rollback_window_seconds = seconds;
	return save_rolling_config();
}
