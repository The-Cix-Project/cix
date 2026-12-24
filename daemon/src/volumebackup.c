#include "volumebackup.h"

#include "disk.h"
#include "diskrole.h"
#include "persist.h"
#include "treecopy.h"
#include "volume.h"

#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

/*
 * Where snapshots live on the backup disk. One directory per volume,
 * one directory per snapshot inside it, named by a sortable timestamp:
 *
 *   <mount>/volume-backups/<volume>/<YYYYmmddTHHMMSSZ>/...
 *
 * The name being lexicographically sortable is what makes retention a
 * plain sort-and-trim rather than a date parse, and makes "newest" a
 * string comparison rather than a stat() of every directory.
 */
#define VOLUMEBACKUP_SUBDIR "volume-backups"

static char g_state_path[PATH_MAX];
static char g_disk[64];
/* #745: the filesystem UUID of g_disk, so a disk that comes back under
 * another kernel name is followed, as its role is. In the state file
 * only; the API reports the name. */
static char g_disk_uuid[DISK_FS_UUID_MAX];
static int g_enabled;
static int g_legacy_interval_hours; /* ADR-0257 migration only */

/* Outcome of the most recent attempt per volume, in memory only. A
 * replayed "it worked yesterday" is not evidence about now, the same
 * reasoning ADR-0182 applies to probed server health. */
struct attempt {
	char volume[VOLUME_NAME_MAX];
	int success;
	char error[160];
	time_t at;
	int in_use;
};
static struct attempt g_attempts[VOLUME_MAX];

static struct attempt *attempt_slot(const char *volume)
{
	int i, free_slot = -1;

	for (i = 0; i < VOLUME_MAX; i++) {
		if (g_attempts[i].in_use && strcmp(g_attempts[i].volume, volume) == 0)
			return &g_attempts[i];
		if (!g_attempts[i].in_use && free_slot < 0)
			free_slot = i;
	}
	if (free_slot < 0)
		return NULL;
	memset(&g_attempts[free_slot], 0, sizeof(g_attempts[free_slot]));
	snprintf(g_attempts[free_slot].volume, sizeof(g_attempts[free_slot].volume), "%s", volume);
	g_attempts[free_slot].in_use = 1;
	return &g_attempts[free_slot];
}

static void record_attempt(const char *volume, int success, const char *error)
{
	struct attempt *a = attempt_slot(volume);

	if (a == NULL)
		return;
	a->success = success;
	a->at = time(NULL);
	snprintf(a->error, sizeof(a->error), "%s", error != NULL ? error : "");
}

/* #745: the configured disk follows its filesystem (diskrole_follow_
 * reference()). */
static void follow_disk(void)
{
	(void)diskrole_follow_reference(g_disk, sizeof(g_disk), g_disk_uuid, sizeof(g_disk_uuid));
}

static int save_state(void)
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
	rc = persist_atomic_write(g_state_path, w.buf, w.len);
	jw_free(&w);
	return rc;
}

int volumebackup_init(const char *state_path)
{
	char *buf;
	size_t len;
	struct json_value *root;

	snprintf(g_state_path, sizeof(g_state_path), "%s", state_path);
	memset(g_attempts, 0, sizeof(g_attempts));
	if (persist_read_file(state_path, &buf, &len) != 0 || buf == NULL)
		return 0; /* nothing configured yet is a valid state, not an error */
	root = json_parse(buf, len);
	free(buf);
	if (root == NULL || root->type != JSON_OBJECT) {
		json_free(root);
		return 0;
	}
	{
		const char *disk = json_as_string(json_object_get(root, "disk"));
		const char *disk_uuid = json_as_string(json_object_get(root, "disk_uuid"));
		const struct json_value *en = json_object_get(root, "enabled");
		const struct json_value *iv = json_object_get(root, "interval_hours");

		if (disk != NULL)
			snprintf(g_disk, sizeof(g_disk), "%s", disk);
		if (disk_uuid != NULL)
			snprintf(g_disk_uuid, sizeof(g_disk_uuid), "%s", disk_uuid);
		g_enabled = (en != NULL && en->type == JSON_BOOL && en->u.boolean);
		if (iv != NULL && iv->type == JSON_NUMBER && json_as_number(iv) > 0)
			g_legacy_interval_hours = (int)json_as_number(iv);
	}
	json_free(root);
	return 0;
}

void volumebackup_repoint(const char *new_state_path)
{
	snprintf(g_state_path, sizeof(g_state_path), "%s", new_state_path);
}

int volumebackup_enabled(void)
{
	return g_enabled;
}

int volumebackup_legacy_interval_hours(void)
{
	return g_legacy_interval_hours;
}

void volumebackup_clear_legacy_interval(void)
{
	g_legacy_interval_hours = 0;
}

void volumebackup_follow_and_save(void)
{
	if (diskrole_follow_reference(g_disk, sizeof(g_disk), g_disk_uuid, sizeof(g_disk_uuid)) &&
	    save_state() != 0)
		fprintf(stderr, "%s: could not save the followed backup disk (#745)\n", g_state_path);
}

const char *volumebackup_disk(void)
{
	follow_disk();
	return g_disk;
}

enum volumebackup_error volumebackup_set(const char *disk_name, int enabled)
{
	const char *u;

	if (0)
		return VOLUMEBACKUP_ERR_INVALID;
	snprintf(g_disk, sizeof(g_disk), "%s", disk_name != NULL ? disk_name : "");
	u = g_disk[0] != '\0' ? diskrole_lookup_uuid(g_disk) : NULL;
	snprintf(g_disk_uuid, sizeof(g_disk_uuid), "%s", u != NULL ? u : "");
	g_enabled = enabled ? 1 : 0;
	if (save_state() != 0)
		return VOLUMEBACKUP_ERR_PERSIST_FAILED;
	return VOLUMEBACKUP_OK;
}

void volumebackup_write_config_json(struct json_writer *w)
{
	follow_disk();
	jw_obj_open(w);
	jw_key(w, "disk");
	if (g_disk[0] != '\0')
		jw_str(w, g_disk);
	else
		jw_null(w);
	jw_key(w, "enabled");
	jw_bool(w, g_enabled);
	jw_obj_close(w);
}

/*
 * The snapshot store's own root on whichever disk currently carries the
 * configured name. Resolved fresh every time rather than cached: a disk
 * can be unmounted between one sweep and the next, and a stale path
 * would write the "backup" into the mountpoint directory on the OS disk
 * instead -- silently, and looking exactly like it worked.
 */
static int store_root(char *out, size_t out_size)
{
	struct discovered_disk disks[DISK_ENUM_MAX];
	int count, i;

	follow_disk();
	if (g_disk[0] == '\0')
		return -1;
	count = disk_enumerate(disks, DISK_ENUM_MAX, "");
	for (i = 0; i < count; i++) {
		if (strcmp(disks[i].name, g_disk) != 0)
			continue;
		if (!disks[i].mounted)
			return -2; /* present but not mounted -- a different problem */
		snprintf(out, out_size, "%s/%s", disks[i].mount_path, VOLUMEBACKUP_SUBDIR);
		return 0;
	}
	return -1;
}

static void stamp_now(char *out, size_t out_size, time_t when)
{
	struct tm tmv;

	gmtime_r(&when, &tmv);
	strftime(out, out_size, "%Y%m%dT%H%M%SZ", &tmv);
}

/* Newest first, which is the order both retention and the API want. */
static int compare_stamp_desc(const void *a, const void *b)
{
	const struct volumebackup_snapshot *sa = a;
	const struct volumebackup_snapshot *sb = b;

	return strcmp(sb->stamp, sa->stamp);
}

/* One volume's snapshots in dir, newest first. A name with a leading dot
 * is a copy being made or a tree being removed, and is not one. */
static int list_dir(const char *dir, struct volumebackup_snapshot *out, int cap)
{
	DIR *d = opendir(dir);
	struct dirent *ent;
	int count = 0;

	if (d == NULL)
		return 0;
	while ((ent = readdir(d)) != NULL && count < cap) {
		if (ent->d_name[0] == '.')
			continue;
		snprintf(out[count].stamp, sizeof(out[count].stamp), "%s", ent->d_name);
		out[count].bytes = 0;
		count++;
	}
	closedir(d);
	qsort(out, (size_t)count, sizeof(out[0]), compare_stamp_desc);
	return count;
}

int volumebackup_list(const char *volume_name, struct volumebackup_snapshot *out, int cap)
{
	char root[PATH_MAX];
	char dir[PATH_MAX];

	if (store_root(root, sizeof(root)) != 0)
		return 0;
	snprintf(dir, sizeof(dir), "%s/%s", root, volume_name);
	return list_dir(dir, out, cap);
}

void volumebackup_write_list_json(struct json_writer *w, const char *volume_name)
{
	struct volumebackup_snapshot snaps[VOLUMEBACKUP_MAX_SNAPSHOTS];
	int n = volumebackup_list(volume_name, snaps, VOLUMEBACKUP_MAX_SNAPSHOTS);
	int i;

	jw_arr_open(w);
	for (i = 0; i < n; i++) {
		jw_obj_open(w);
		jw_key(w, "stamp");
		jw_str(w, snaps[i].stamp);
		jw_obj_close(w);
	}
	jw_arr_close(w);
}

/* The job running now. One at a time: two copies would only share the
 * disk, and one job is one volume held. */
static char g_busy_volume[VOLUME_NAME_MAX];
static int g_busy_holds;

const char *volumebackup_busy_volume(void)
{
	return g_busy_volume[0] != '\0' ? g_busy_volume : NULL;
}

int volumebackup_holds(const char *volume_name)
{
	return g_busy_holds && volume_name != NULL && strcmp(g_busy_volume, volume_name) == 0;
}

/* Why the last job that failed did, for the request that asked for it. */
static char g_job_error[512];

const char *volumebackup_last_error(void)
{
	return g_job_error;
}

/* The volume and the store, as every job needs them. */
static enum volumebackup_error begin_common(struct volumebackup_job *job, const char *volume_name,
                                            struct volume **out_v)
{
	struct volume *v = volume_find(volume_name);
	char root[PATH_MAX];
	int rc;

	memset(job, 0, sizeof(*job));
	if (v == NULL)
		return VOLUMEBACKUP_ERR_NOT_FOUND;
	/* ADR-0390: an adopted volume is an existing filesystem Cix did not
	 * create; a restore would empty it first. Never snapshot or restore. */
	if (v->adopted)
		return VOLUMEBACKUP_ERR_ADOPTED;
	if (g_busy_volume[0] != '\0')
		return VOLUMEBACKUP_ERR_BUSY;
	rc = store_root(root, sizeof(root));
	if (rc == -2)
		return VOLUMEBACKUP_ERR_DISK_NOT_READY;
	if (rc != 0)
		return VOLUMEBACKUP_ERR_NO_DISK;
	if (snprintf(job->dir, sizeof(job->dir), "%s/%s", root, volume_name) >=
	    (int)sizeof(job->dir))
		return VOLUMEBACKUP_ERR_INVALID;
	if (volume_host_path(v, job->data, sizeof(job->data)) != 0)
		return VOLUMEBACKUP_ERR_COPY_FAILED;
	snprintf(job->volume, sizeof(job->volume), "%s", volume_name);
	*out_v = v;
	return VOLUMEBACKUP_OK;
}

static void hold(const struct volumebackup_job *job, int holds)
{
	snprintf(g_busy_volume, sizeof(g_busy_volume), "%s", job->volume);
	g_busy_holds = holds;
}

static void release(void)
{
	g_busy_volume[0] = '\0';
	g_busy_holds = 0;
}

/* Why a take did not begin, for the volume's status. A name that is no
 * volume has none, and a busy store is not this volume's failure. */
static void record_not_begun(const char *volume_name, enum volumebackup_error e)
{
	switch (e) {
	case VOLUMEBACKUP_ERR_DISK_NOT_READY:
		record_attempt(volume_name, 0, "the configured backup disk is not mounted");
		break;
	case VOLUMEBACKUP_ERR_NO_DISK:
		record_attempt(volume_name, 0, "no backup disk configured");
		break;
	case VOLUMEBACKUP_ERR_COPY_FAILED:
		record_attempt(volume_name, 0, "could not resolve the volume's own path");
		break;
	default:
		break;
	}
}

enum volumebackup_error volumebackup_begin_take(const char *volume_name,
                                                const struct volumebackup_hooks *hooks,
                                                struct volumebackup_job *job)
{
	struct volume *v = NULL;
	enum volumebackup_error e = begin_common(job, volume_name, &v);

	if (e != VOLUMEBACKUP_OK) {
		record_not_begun(volume_name, e);
		return e;
	}
	job->kind = VOLUMEBACKUP_JOB_TAKE;
	job->retain = v->backup_retain > 0 ? v->backup_retain : VOLUMEBACKUP_DEFAULT_RETAIN;
	stamp_now(job->stamp, sizeof(job->stamp), time(NULL));
	/*
	 * A live writer means the copy captures whatever was on disk at
	 * that moment, so a file being written mid-copy is caught
	 * half-written. Refused by default for that reason -- but only by
	 * default: a service container is normally `restart: always` and
	 * never stops, so an unconditional refusal would mean "never back
	 * this up", quietly, for exactly the volumes that most need it.
	 * VOLUME_RUNNING_ALLOW is the operator saying their data tolerates
	 * a crash-consistent copy, which for a home or config tree it
	 * generally does.
	 */
	job->quiet = v->backup_while_running != VOLUME_RUNNING_ALLOW;
	if (hooks != NULL && hooks->is_running != NULL && hooks->is_running(volume_name)) {
		if (v->backup_while_running == VOLUME_RUNNING_REFUSE) {
			record_attempt(volume_name, 0, "a container mounting this volume is running");
			return VOLUMEBACKUP_ERR_IN_USE_RUNNING;
		}
		if (v->backup_while_running == VOLUME_RUNNING_PAUSE) {
			if (hooks->set_paused == NULL || hooks->set_paused(volume_name, 1) < 0) {
				record_attempt(volume_name, 0,
				               "could not pause the containers using this volume");
				return VOLUMEBACKUP_ERR_IN_USE_RUNNING;
			}
			job->paused = 1;
		}
	}
	hold(job, job->quiet);
	return VOLUMEBACKUP_OK;
}

/* A snapshot's name from a request. A leading dot would name a copy
 * still being made or removed, and "..". */
static int stamp_is_valid(const char *stamp)
{
	return stamp != NULL && stamp[0] != '\0' && stamp[0] != '.' && strchr(stamp, '/') == NULL &&
	       strlen(stamp) < VOLUMEBACKUP_STAMP_MAX;
}

static int snapshot_exists(const struct volumebackup_job *job)
{
	char path[PATH_MAX];
	struct stat st;

	return snprintf(path, sizeof(path), "%s/%s", job->dir, job->stamp) < (int)sizeof(path) &&
	       lstat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

enum volumebackup_error volumebackup_begin_restore(const char *volume_name, const char *stamp,
                                                   const struct volumebackup_hooks *hooks,
                                                   struct volumebackup_job *job)
{
	struct volume *v = NULL;
	enum volumebackup_error e = begin_common(job, volume_name, &v);

	if (e != VOLUMEBACKUP_OK)
		return e;
	if (!stamp_is_valid(stamp))
		return VOLUMEBACKUP_ERR_INVALID;
	/* Always refused while running, whatever the volume's snapshot
	 * policy says: this replaces data rather than reading it, and no
	 * amount of pausing makes swapping a filesystem out from under a
	 * live process safe. */
	if (hooks != NULL && hooks->is_running != NULL && hooks->is_running(volume_name))
		return VOLUMEBACKUP_ERR_IN_USE_RUNNING;
	job->kind = VOLUMEBACKUP_JOB_RESTORE;
	snprintf(job->stamp, sizeof(job->stamp), "%s", stamp);
	if (!snapshot_exists(job))
		return VOLUMEBACKUP_ERR_NO_SUCH_SNAPSHOT;
	hold(job, 1);
	return VOLUMEBACKUP_OK;
}

enum volumebackup_error volumebackup_begin_delete(const char *volume_name, const char *stamp,
                                                  struct volumebackup_job *job)
{
	struct volume *v = NULL;
	enum volumebackup_error e = begin_common(job, volume_name, &v);

	if (e != VOLUMEBACKUP_OK)
		return e;
	if (!stamp_is_valid(stamp))
		return VOLUMEBACKUP_ERR_INVALID;
	job->kind = VOLUMEBACKUP_JOB_DELETE;
	snprintf(job->stamp, sizeof(job->stamp), "%s", stamp);
	if (!snapshot_exists(job))
		return VOLUMEBACKUP_ERR_NO_SUCH_SNAPSHOT;
	hold(job, 0);
	return VOLUMEBACKUP_OK;
}

enum volumebackup_error volumebackup_begin_work(const char *volume_name,
                                                enum volumebackup_job_kind kind, int holds,
                                                struct volumebackup_job *job)
{
	memset(job, 0, sizeof(*job));
	if (g_busy_volume[0] != '\0')
		return VOLUMEBACKUP_ERR_BUSY;
	job->kind = kind;
	snprintf(job->volume, sizeof(job->volume), "%s", volume_name);
	hold(job, holds);
	return VOLUMEBACKUP_OK;
}

/*
 * The child's half: everything below, to volumebackup_job_finish(), runs
 * in a helper (#836). It reads only the job and the disk.
 */

/* A name no listing shows, for a copy being made or a tree being
 * removed: volumebackup_list() skips a leading dot. */
static int hidden_path(const struct volumebackup_job *job, const char *stamp, char *out,
                       size_t out_size)
{
	return snprintf(out, out_size, "%s/.%s", job->dir, stamp) < (int)out_size ? 0 : -1;
}

/* Removes one snapshot. It leaves the listing first, at once, so a
 * removal that does not finish never leaves half a snapshot that looks
 * whole; what is left is cleared by the next take. */
static int remove_snapshot(const struct volumebackup_job *job, const char *stamp)
{
	char path[PATH_MAX], aside[PATH_MAX];

	if (snprintf(path, sizeof(path), "%s/%s", job->dir, stamp) >= (int)sizeof(path) ||
	    hidden_path(job, stamp, aside, sizeof(aside)) != 0 || rename(path, aside) != 0)
		return -1;
	return persist_remove_tree(aside);
}

/* What an interrupted take or removal left behind. */
static void clear_leftovers(const struct volumebackup_job *job)
{
	DIR *d = opendir(job->dir);
	struct dirent *ent;

	if (d == NULL)
		return;
	while ((ent = readdir(d)) != NULL) {
		char path[PATH_MAX];

		if (ent->d_name[0] != '.' || strcmp(ent->d_name, ".") == 0 ||
		    strcmp(ent->d_name, "..") == 0)
			continue;
		if (snprintf(path, sizeof(path), "%s/%s", job->dir, ent->d_name) < (int)sizeof(path))
			persist_remove_tree(path);
	}
	closedir(d);
}

/* Trims to the newest `retain` snapshots. Runs after a successful
 * snapshot, never before -- deleting the oldest to make room for one
 * that then fails would lose history for nothing. */
static void trim_to_retention(const struct volumebackup_job *job)
{
	struct volumebackup_snapshot snaps[VOLUMEBACKUP_MAX_SNAPSHOTS];
	int n = list_dir(job->dir, snaps, VOLUMEBACKUP_MAX_SNAPSHOTS);
	int i;

	for (i = job->retain; i < n; i++)
		remove_snapshot(job, snaps[i].stamp);
}

static int run_take(const struct volumebackup_job *job)
{
	char partial[PATH_MAX];

	clear_leftovers(job);
	if (hidden_path(job, job->stamp, partial, sizeof(partial)) != 0)
		return -1;
	if (persist_mkdir_p(partial) != 0 || treecopy_recursive(job->data, partial) != 0) {
		persist_remove_tree(partial);
		return -1;
	}
	return 0;
}

/*
 * Replace, not merge. Copying over the existing tree would leave files
 * that the snapshot does not contain, so the result would be neither the
 * old state nor the backed-up one -- and a restore that produces a third
 * thing nobody has ever seen is worse than a refusal. The volume's own
 * directory stays: its size limit and its no-copy-on-write flag are on it.
 */
static int run_restore(const struct volumebackup_job *job)
{
	char from[PATH_MAX];
	DIR *d;
	struct dirent *ent;
	int rc = 0;

	if (snprintf(from, sizeof(from), "%s/%s", job->dir, job->stamp) >= (int)sizeof(from))
		return -1;
	d = opendir(job->data);
	if (d == NULL)
		return -1;
	while (rc == 0 && (ent = readdir(d)) != NULL) {
		char path[PATH_MAX];
		struct stat st;

		if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0)
			continue;
		if (snprintf(path, sizeof(path), "%s/%s", job->data, ent->d_name) >=
		        (int)sizeof(path) ||
		    lstat(path, &st) != 0)
			rc = -1;
		else
			rc = S_ISDIR(st.st_mode) ? persist_remove_tree(path) : unlink(path);
	}
	closedir(d);
	return rc == 0 ? treecopy_recursive(from, job->data) : -1;
}

int volumebackup_job_run(struct volumebackup_job *job)
{
	switch (job->kind) {
	case VOLUMEBACKUP_JOB_TAKE:
		return run_take(job);
	case VOLUMEBACKUP_JOB_TRIM:
		trim_to_retention(job);
		return 0;
	case VOLUMEBACKUP_JOB_RESTORE:
		return run_restore(job);
	case VOLUMEBACKUP_JOB_DELETE:
		return remove_snapshot(job, job->stamp);
	case VOLUMEBACKUP_JOB_MOVE:
		if (treecopy_recursive(job->move.from, job->move.copy) == 0)
			return 0;
		snprintf(job->error, sizeof(job->error), "%s", treecopy_last_error());
		return -1;
	case VOLUMEBACKUP_JOB_OWNER:
		if (treecopy_chown(job->data, (uid_t)job->uid, (gid_t)job->gid) == 0)
			return 0;
		snprintf(job->error, sizeof(job->error), "%s", strerror(errno));
		return -1;
	}
	return -1;
}

/* The daemon's half again. */

static void thaw(struct volumebackup_job *job, const struct volumebackup_hooks *hooks)
{
	if (job->paused && hooks != NULL && hooks->set_paused != NULL)
		hooks->set_paused(job->volume, 0);
	job->paused = 0;
}

void volumebackup_job_abort(struct volumebackup_job *job, const struct volumebackup_hooks *hooks)
{
	thaw(job, hooks);
	/* What a move made at the new place goes again. */
	if (job->kind == VOLUMEBACKUP_JOB_MOVE && hooks != NULL && hooks->moved != NULL)
		(void)hooks->moved(job, 0, g_job_error, sizeof(g_job_error));
	release();
	if (job->kind == VOLUMEBACKUP_JOB_TAKE)
		record_attempt(job->volume, 0, "the backup could not be started");
}

enum volumebackup_error volumebackup_job_finish(struct volumebackup_job *job, int child_ok,
                                                const struct volumebackup_hooks *hooks, int *again)
{
	char partial[PATH_MAX], final[PATH_MAX];
	int written_to;

	*again = 0;
	if (job->kind == VOLUMEBACKUP_JOB_MOVE) {
		int rc = hooks != NULL && hooks->moved != NULL
		             ? hooks->moved(job, child_ok, g_job_error, sizeof(g_job_error))
		             : -1;

		release();
		return rc == 0 ? VOLUMEBACKUP_OK : VOLUMEBACKUP_ERR_COPY_FAILED;
	}
	if (job->kind == VOLUMEBACKUP_JOB_OWNER) {
		release();
		if (child_ok)
			return VOLUMEBACKUP_OK;
		snprintf(g_job_error, sizeof(g_job_error),
		         "not everything in the volume could be given to its new owner (%s); the rest "
		         "was",
		         job->error);
		return VOLUMEBACKUP_ERR_COPY_FAILED;
	}
	if (job->kind != VOLUMEBACKUP_JOB_TAKE) {
		release();
		/* The snapshot a trim follows is already recorded. */
		if (child_ok || job->kind == VOLUMEBACKUP_JOB_TRIM)
			return VOLUMEBACKUP_OK;
		snprintf(g_job_error, sizeof(g_job_error), "%s",
		         job->kind == VOLUMEBACKUP_JOB_RESTORE
		             ? "the restore did not finish, so this volume's contents are incomplete -- "
		               "restore it again before starting anything that uses it"
		             : "the snapshot could not be removed whole; the rest is cleared by the "
		               "next backup");
		return VOLUMEBACKUP_ERR_COPY_FAILED;
	}
	/* Asked before the thaw, which is what lets the paused ones write. */
	written_to = job->quiet && hooks != NULL && hooks->is_writable != NULL &&
	             hooks->is_writable(job->volume);
	thaw(job, hooks);
	if (!child_ok || written_to ||
	    hidden_path(job, job->stamp, partial, sizeof(partial)) != 0 ||
	    snprintf(final, sizeof(final), "%s/%s", job->dir, job->stamp) >= (int)sizeof(final) ||
	    rename(partial, final) != 0) {
		/* Never listed, so never restored as if whole. */
		release();
		snprintf(g_job_error, sizeof(g_job_error), "%s",
		         child_ok && written_to
		             ? "a container using this volume ran while it was being copied"
		             : "copying the volume's data failed");
		record_attempt(job->volume, 0, g_job_error);
		return VOLUMEBACKUP_ERR_COPY_FAILED;
	}
	volume_note_backup_taken(job->volume, time(NULL));
	record_attempt(job->volume, 1, "");
	/* The oldest go in a second child: until here nothing was sure to be
	 * kept. It holds nothing, since it never reads the volume. */
	job->kind = VOLUMEBACKUP_JOB_TRIM;
	hold(job, 0);
	*again = 1;
	return VOLUMEBACKUP_OK;
}

int volumebackup_sweep_names(char names[][VOLUME_NAME_MAX], int cap,
                             const struct volumebackup_hooks *hooks)
{
	struct volume list[VOLUME_MAX];
	int n, i, count = 0;

	if (!g_enabled || g_disk[0] == '\0')
		return 0;
	n = volume_list(list, VOLUME_MAX);
	for (i = 0; i < n && count < cap; i++) {
		/* ADR-0390: an adopted volume is never snapshotted. */
		if (!list[i].backup_enabled || list[i].adopted)
			continue;
		/*
		 * No per-volume due check any more (ADR-0257). Being called IS
		 * the due signal: the schedule owns cadence, and a second
		 * interval here would be the same two-places-to-look problem
		 * that ADR replaced -- a sweep that fired and then declined to
		 * do anything, for a reason held somewhere else.
		 */
		/*
		 * A volume whose container is running and has not opted into
		 * crash-consistent copies is skipped here, so no failed attempt
		 * is recorded. It is a normal, expected state for a workload
		 * that stays up; recording a failure every interval would fill
		 * the status with something the operator already knows and drown
		 * the real failures in it. The state is visible either way --
		 * the volume's own policy says whether it can be backed up
		 * while running.
		 */
		if (list[i].backup_while_running == VOLUME_RUNNING_REFUSE && hooks != NULL &&
		    hooks->is_running != NULL && hooks->is_running(list[i].name))
			continue;
		snprintf(names[count++], VOLUME_NAME_MAX, "%s", list[i].name);
	}
	return count;
}

void volumebackup_write_status_json(struct json_writer *w, const char *volume_name)
{
	int i;

	jw_obj_open(w);
	for (i = 0; i < VOLUME_MAX; i++) {
		if (!g_attempts[i].in_use || strcmp(g_attempts[i].volume, volume_name) != 0)
			continue;
		jw_key(w, "last_attempt_at");
		jw_int(w, (long long)g_attempts[i].at);
		jw_key(w, "last_attempt_ok");
		jw_bool(w, g_attempts[i].success);
		jw_key(w, "last_error");
		if (g_attempts[i].error[0] != '\0')
			jw_str(w, g_attempts[i].error);
		else
			jw_null(w);
		jw_obj_close(w);
		return;
	}
	/* Never attempted in this daemon's lifetime -- said plainly rather
	 * than implied by absent fields. */
	jw_key(w, "last_attempt_at");
	jw_null(w);
	jw_key(w, "last_attempt_ok");
	jw_null(w);
	jw_key(w, "last_error");
	jw_null(w);
	jw_obj_close(w);
}
