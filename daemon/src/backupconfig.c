#include "backupconfig.h"
#include "disk.h"
#include "diskrole.h"
#include "persist.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define BACKUPCONFIG_ERROR_MAX 256

static char g_state_path[512];
static char g_disk[64]; /* empty: no disk configured */
/* #745: g_disk's filesystem UUID, so a disk that comes back under another
 * kernel name is followed, as its role is. In the state file only. */
static char g_disk_uuid[DISK_FS_UUID_MAX];
static int g_enabled;

static void follow_disk(void)
{
	(void)diskrole_follow_reference(g_disk, sizeof(g_disk), g_disk_uuid, sizeof(g_disk_uuid));
}
static int g_legacy_interval_hours; /* ADR-0257 migration only */

static enum backup_snapshot_state g_last_state = BACKUP_SNAPSHOT_NEVER;
static time_t g_last_attempt_unixtime;
static time_t g_last_success_unixtime; /* 0: none since this daemon started */
static char g_last_error[BACKUPCONFIG_ERROR_MAX];

static int load_state(void)
{
	char *buf;
	size_t len;
	struct json_value *root;
	const struct json_value *jdisk, *jenabled, *jinterval;

	if (persist_read_file(g_state_path, &buf, &len) != 0)
		return -1;
	if (buf == NULL)
		return 0; /* no persisted state yet -- first-ever startup */

	root = json_parse(buf, len);
	free(buf);
	if (root == NULL) {
		fprintf(stderr, "%s: malformed persisted backup config\n", g_state_path);
		return -1;
	}

	jdisk = json_object_get(root, "disk");
	if (jdisk != NULL && jdisk->type == JSON_STRING) {
		const char *disk = json_as_string(jdisk);

		if (disk != NULL)
			snprintf(g_disk, sizeof(g_disk), "%s", disk);
	}
	{
		const char *u = json_as_string(json_object_get(root, "disk_uuid"));

		if (u != NULL)
			snprintf(g_disk_uuid, sizeof(g_disk_uuid), "%s", u);
	}
	jenabled = json_object_get(root, "enabled");
	if (jenabled != NULL && jenabled->type == JSON_BOOL)
		g_enabled = jenabled->u.boolean;
	/* An older file still carries this; it is migrated into a schedule
	 * once and then never written again (ADR-0257). */
	jinterval = json_object_get(root, "interval_hours");
	if (jinterval != NULL)
		g_legacy_interval_hours = (int)json_as_number(jinterval);

	json_free(root);
	return 0;
}

static enum backupconfig_error save_state(void)
{
	struct json_writer w;
	int rc;

	jw_init(&w);
	jw_obj_open(&w);
	jw_key(&w, "disk");
	if (g_disk[0] != '\0')
		jw_str(&w, g_disk);
	else
		jw_null(&w);
	jw_key(&w, "disk_uuid");
	if (g_disk_uuid[0] != '\0')
		jw_str(&w, g_disk_uuid);
	else
		jw_null(&w);
	jw_key(&w, "enabled");
	jw_bool(&w, g_enabled);
	jw_obj_close(&w);
	w.buf[w.len] = '\0';

	rc = persist_atomic_write(g_state_path, w.buf, w.len);
	jw_free(&w);
	return rc == 0 ? BACKUPCONFIG_OK : BACKUPCONFIG_ERR_PERSIST_FAILED;
}

int backupconfig_init(const char *state_path)
{
	snprintf(g_state_path, sizeof(g_state_path), "%s", state_path);
	g_disk[0] = '\0';
	g_disk_uuid[0] = '\0';
	g_enabled = 0;
	g_legacy_interval_hours = 0;
	return load_state();
}

void backupconfig_repoint(const char *new_state_path)
{
	snprintf(g_state_path, sizeof(g_state_path), "%s", new_state_path);
}

void backupconfig_follow_and_save(void)
{
	if (diskrole_follow_reference(g_disk, sizeof(g_disk), g_disk_uuid, sizeof(g_disk_uuid)) &&
	    save_state() != BACKUPCONFIG_OK)
		fprintf(stderr, "%s: could not save the followed backup disk (#745)\n", g_state_path);
}

const char *backupconfig_disk(void)
{
	follow_disk();
	return g_disk[0] != '\0' ? g_disk : NULL;
}

int backupconfig_enabled(void)
{
	return g_enabled;
}

int backupconfig_legacy_interval_hours(void)
{
	return g_legacy_interval_hours;
}

void backupconfig_clear_legacy_interval(void)
{
	g_legacy_interval_hours = 0;
}

enum backupconfig_error backupconfig_set(const char *disk_name, int enabled)
{
	char prev_disk[sizeof(g_disk)];
	char prev_uuid[sizeof(g_disk_uuid)];
	int prev_enabled = g_enabled;
	enum backupconfig_error err;
	const char *u;

	snprintf(prev_disk, sizeof(prev_disk), "%s", g_disk);
	snprintf(prev_uuid, sizeof(prev_uuid), "%s", g_disk_uuid);
	if (disk_name != NULL)
		snprintf(g_disk, sizeof(g_disk), "%s", disk_name);
	else
		g_disk[0] = '\0';
	u = g_disk[0] != '\0' ? diskrole_lookup_uuid(g_disk) : NULL;
	snprintf(g_disk_uuid, sizeof(g_disk_uuid), "%s", u != NULL ? u : "");
	g_enabled = enabled;

	err = save_state();
	if (err != BACKUPCONFIG_OK) {
		snprintf(g_disk, sizeof(g_disk), "%s", prev_disk);
		snprintf(g_disk_uuid, sizeof(g_disk_uuid), "%s", prev_uuid);
		g_enabled = prev_enabled;
	}
	return err;
}

void backupconfig_write_json(struct json_writer *w)
{
	follow_disk();
	jw_key(w, "disk");
	if (g_disk[0] != '\0')
		jw_str(w, g_disk);
	else
		jw_null(w);
	jw_key(w, "enabled");
	jw_bool(w, g_enabled);
}

void backupconfig_record_attempt(int success, const char *error_msg)
{
	g_last_attempt_unixtime = time(NULL);
	if (success) {
		g_last_success_unixtime = g_last_attempt_unixtime;
		g_last_state = BACKUP_SNAPSHOT_OK;
		g_last_error[0] = '\0';
	} else {
		g_last_state = BACKUP_SNAPSHOT_FAILED;
		snprintf(g_last_error, sizeof(g_last_error), "%s", error_msg != NULL ? error_msg : "unknown error");
	}
}

static const char *state_str(enum backup_snapshot_state s)
{
	switch (s) {
	case BACKUP_SNAPSHOT_OK:
		return "ok";
	case BACKUP_SNAPSHOT_FAILED:
		return "failed";
	case BACKUP_SNAPSHOT_NEVER:
	default:
		return "never";
	}
}

void backupconfig_write_status_json(struct json_writer *w, int scheduled, long next_due)
{
	jw_obj_open(w);
	jw_key(w, "state");
	jw_str(w, state_str(g_last_state));
	if (g_last_state != BACKUP_SNAPSHOT_NEVER) {
		jw_key(w, "last_attempt_unixtime");
		jw_int(w, (long long)g_last_attempt_unixtime);
	}
	if (g_last_success_unixtime != 0) {
		jw_key(w, "last_success_unixtime");
		jw_int(w, (long long)g_last_success_unixtime);
	}
	if (g_last_state == BACKUP_SNAPSHOT_FAILED) {
		jw_key(w, "error");
		jw_str(w, g_last_error);
	}
	jw_key(w, "enabled");
	jw_bool(w, g_enabled);
	jw_key(w, "scheduled");
	jw_bool(w, scheduled);
	jw_key(w, "next_due_unixtime");
	if (scheduled && next_due > 0)
		jw_int(w, (long long)next_due);
	else
		jw_null(w);
	jw_obj_close(w);
}
