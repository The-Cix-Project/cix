#include "scrub.h"

#include "linux_compat.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

/*
 * ADR-0424. The sizes and numbers of the kernel structs used here are
 * asserted in disk.c, beside the counters' (#797).
 */

static struct scrub_entry g_scrub[SCRUB_MAX];

static const char *const g_state_names[] = {
	[SCRUB_STATE_NONE] = "none",
	[SCRUB_STATE_RUNNING] = "running",
	[SCRUB_STATE_PAUSING] = "pausing",
	[SCRUB_STATE_PAUSED] = "paused",
	[SCRUB_STATE_CANCELLING] = "cancelling",
	[SCRUB_STATE_FINISHED] = "finished",
	[SCRUB_STATE_CANCELLED] = "cancelled",
	[SCRUB_STATE_INTERRUPTED] = "interrupted",
	[SCRUB_STATE_FAILED] = "failed",
};

#define STATE_COUNT ((int)(sizeof(g_state_names) / sizeof(g_state_names[0])))

const char *scrub_state_name(enum scrub_state s)
{
	if ((int)s < 0 || (int)s >= STATE_COUNT || g_state_names[s] == NULL)
		return "none";
	return g_state_names[s];
}

int scrub_state_parse(const char *name, enum scrub_state *out)
{
	int i;

	if (name == NULL)
		return -1;
	for (i = 0; i < STATE_COUNT; i++) {
		if (g_state_names[i] != NULL && strcmp(g_state_names[i], name) == 0) {
			*out = (enum scrub_state)i;
			return 0;
		}
	}
	return -1;
}

int scrub_state_in_call(enum scrub_state s)
{
	return s == SCRUB_STATE_RUNNING || s == SCRUB_STATE_PAUSING || s == SCRUB_STATE_CANCELLING;
}

enum scrub_mode scrub_mode_verdict(int readonly_given, int readonly, int holds_adopted)
{
	if (holds_adopted)
		return readonly_given && !readonly ? SCRUB_MODE_REFUSE : SCRUB_MODE_READONLY;
	return readonly_given && readonly ? SCRUB_MODE_READONLY : SCRUB_MODE_REPAIR;
}

enum scrub_state scrub_end_state(enum scrub_state intent, int rc, int err, int device_present)
{
	if (rc == 0)
		return SCRUB_STATE_FINISHED;
	if (err == ECANCELED) {
		/* A pause cixd asked for. Anything else that cancelled it -- an
		 * operator's cancel of this filesystem, or a cancel from outside
		 * Cix -- is a cancel, and it does not resume by itself. */
		return intent == SCRUB_STATE_PAUSING ? SCRUB_STATE_PAUSED : SCRUB_STATE_CANCELLED;
	}
	return device_present ? SCRUB_STATE_FAILED : SCRUB_STATE_INTERRUPTED;
}

void scrub_counts_add(struct disk_scrub_counts *acc, const struct disk_scrub_counts *c)
{
	acc->data_bytes += c->data_bytes;
	acc->tree_bytes += c->tree_bytes;
	acc->read_errors += c->read_errors;
	acc->csum_errors += c->csum_errors;
	acc->verify_errors += c->verify_errors;
	acc->super_errors += c->super_errors;
	acc->uncorrectable_errors += c->uncorrectable_errors;
	acc->corrected_errors += c->corrected_errors;
	acc->unverified_errors += c->unverified_errors;
}

/* ---- the table ---- */

void scrub_reset(void)
{
	memset(g_scrub, 0, sizeof(g_scrub));
}

struct scrub_entry *scrub_find(const char *fs_uuid, unsigned long long devid)
{
	int i;

	if (fs_uuid == NULL || fs_uuid[0] == '\0' || devid == 0)
		return NULL;
	for (i = 0; i < SCRUB_MAX; i++) {
		if (g_scrub[i].used && g_scrub[i].devid == devid &&
		    strcmp(g_scrub[i].fs_uuid, fs_uuid) == 0)
			return &g_scrub[i];
	}
	return NULL;
}

struct scrub_entry *scrub_claim(const char *fs_uuid, unsigned long long devid)
{
	struct scrub_entry *e = scrub_find(fs_uuid, devid);
	int i, oldest = -1;

	if (e != NULL)
		return e;
	if (fs_uuid == NULL || fs_uuid[0] == '\0' || devid == 0 ||
	    strlen(fs_uuid) >= sizeof(e->fs_uuid))
		return NULL;
	for (i = 0; i < SCRUB_MAX; i++) {
		if (!g_scrub[i].used)
			break;
	}
	/* Full: the ended entry that ended longest ago gives its slot up. A
	 * paused or running one never does. */
	if (i == SCRUB_MAX) {
		for (i = 0; i < SCRUB_MAX; i++) {
			enum scrub_state s = g_scrub[i].state;

			if (scrub_state_in_call(s) || s == SCRUB_STATE_PAUSED || g_scrub[i].worker_live)
				continue;
			if (oldest < 0 || g_scrub[i].finished_at < g_scrub[oldest].finished_at)
				oldest = i;
		}
		if (oldest < 0)
			return NULL;
		i = oldest;
	}
	e = &g_scrub[i];
	memset(e, 0, sizeof(*e));
	e->used = 1;
	snprintf(e->fs_uuid, sizeof(e->fs_uuid), "%s", fs_uuid);
	e->devid = devid;
	return e;
}

struct scrub_entry *scrub_at(int i)
{
	if (i < 0 || i >= SCRUB_MAX || !g_scrub[i].used)
		return NULL;
	return &g_scrub[i];
}

int scrub_index_of(const struct scrub_entry *e)
{
	return (int)(e - g_scrub);
}

int scrub_workers_live(void)
{
	int i, n = 0;

	for (i = 0; i < SCRUB_MAX; i++)
		n += g_scrub[i].used && g_scrub[i].worker_live;
	return n;
}

void scrub_fold_live(struct scrub_entry *e)
{
	scrub_counts_add(&e->done, &e->live);
	if (e->live_position > e->start_position)
		e->start_position = e->live_position;
	e->live_position = e->start_position;
	memset(&e->live, 0, sizeof(e->live));
}

int scrub_snapshot_is_current(const struct scrub_entry *e, const struct discovered_disk *d)
{
	return d->scrub_live && d->probed_at > e->call_started_at &&
	       d->scrub_position >= e->live_position;
}

/* ---- the state file ---- */

static void write_counts(struct json_writer *w, const struct disk_scrub_counts *c)
{
	jw_obj_open(w);
	jw_key(w, "data_bytes");
	jw_int(w, (long long)c->data_bytes);
	jw_key(w, "tree_bytes");
	jw_int(w, (long long)c->tree_bytes);
	jw_key(w, "read_errors");
	jw_int(w, (long long)c->read_errors);
	jw_key(w, "csum_errors");
	jw_int(w, (long long)c->csum_errors);
	jw_key(w, "verify_errors");
	jw_int(w, (long long)c->verify_errors);
	jw_key(w, "super_errors");
	jw_int(w, (long long)c->super_errors);
	jw_key(w, "uncorrectable_errors");
	jw_int(w, (long long)c->uncorrectable_errors);
	jw_key(w, "corrected_errors");
	jw_int(w, (long long)c->corrected_errors);
	jw_key(w, "unverified_errors");
	jw_int(w, (long long)c->unverified_errors);
	jw_obj_close(w);
}

static unsigned long long num_of(const struct json_value *obj, const char *key)
{
	double d = json_as_number(json_object_get(obj, key));

	return d > 0 ? (unsigned long long)d : 0;
}

static void read_counts(const struct json_value *obj, struct disk_scrub_counts *c)
{
	memset(c, 0, sizeof(*c));
	if (obj == NULL || obj->type != JSON_OBJECT)
		return;
	c->data_bytes = num_of(obj, "data_bytes");
	c->tree_bytes = num_of(obj, "tree_bytes");
	c->read_errors = num_of(obj, "read_errors");
	c->csum_errors = num_of(obj, "csum_errors");
	c->verify_errors = num_of(obj, "verify_errors");
	c->super_errors = num_of(obj, "super_errors");
	c->uncorrectable_errors = num_of(obj, "uncorrectable_errors");
	c->corrected_errors = num_of(obj, "corrected_errors");
	c->unverified_errors = num_of(obj, "unverified_errors");
}

char *scrub_state_json(size_t *out_len)
{
	struct json_writer w;
	int i;

	jw_init(&w);
	jw_obj_open(&w);
	jw_key(&w, "entries");
	jw_arr_open(&w);
	for (i = 0; i < SCRUB_MAX; i++) {
		const struct scrub_entry *e = &g_scrub[i];

		if (!e->used)
			continue;
		jw_obj_open(&w);
		jw_key(&w, "fs_uuid");
		jw_str(&w, e->fs_uuid);
		jw_key(&w, "devid");
		jw_int(&w, (long long)e->devid);
		jw_key(&w, "device");
		jw_str(&w, e->device);
		jw_key(&w, "state");
		jw_str(&w, scrub_state_name(e->state));
		jw_key(&w, "readonly");
		jw_bool(&w, e->readonly);
		jw_key(&w, "started_at");
		jw_int(&w, e->started_at);
		jw_key(&w, "finished_at");
		jw_int(&w, e->finished_at);
		jw_key(&w, "start_position");
		jw_int(&w, (long long)e->start_position);
		jw_key(&w, "live_position");
		jw_int(&w, (long long)e->live_position);
		jw_key(&w, "done");
		write_counts(&w, &e->done);
		jw_key(&w, "live");
		write_counts(&w, &e->live);
		jw_key(&w, "reason");
		jw_str(&w, e->reason);
		jw_obj_close(&w);
	}
	jw_arr_close(&w);
	jw_obj_close(&w);
	if (out_len != NULL)
		*out_len = w.len;
	return w.buf; /* the caller frees it */
}

int scrub_state_load(const char *text, size_t len)
{
	struct json_value *root = json_parse(text, len);
	const struct json_value *arr;
	size_t i;

	scrub_reset();
	if (root == NULL)
		return -1;
	arr = json_object_get(root, "entries");
	if (arr == NULL || arr->type != JSON_ARRAY) {
		json_free(root);
		return -1;
	}
	for (i = 0; i < arr->u.array.count; i++) {
		const struct json_value *o = arr->u.array.items[i];
		const char *uuid = json_as_string(json_object_get(o, "fs_uuid"));
		const char *device = json_as_string(json_object_get(o, "device"));
		const char *reason = json_as_string(json_object_get(o, "reason"));
		const struct json_value *ro = json_object_get(o, "readonly");
		struct scrub_entry *e;
		enum scrub_state st;

		if (scrub_state_parse(json_as_string(json_object_get(o, "state")), &st) != 0)
			continue;
		e = scrub_claim(uuid, num_of(o, "devid"));
		if (e == NULL)
			continue;
		snprintf(e->device, sizeof(e->device), "%s", device != NULL ? device : "");
		e->state = st;
		e->readonly = ro != NULL && ro->type == JSON_BOOL && ro->u.boolean;
		e->started_at = (long long)num_of(o, "started_at");
		e->finished_at = (long long)num_of(o, "finished_at");
		e->start_position = num_of(o, "start_position");
		e->live_position = num_of(o, "live_position");
		read_counts(json_object_get(o, "done"), &e->done);
		read_counts(json_object_get(o, "live"), &e->live);
		snprintf(e->reason, sizeof(e->reason), "%s", reason != NULL ? reason : "");
	}
	json_free(root);
	return 0;
}

/* ---- the storage record's member ---- */

void scrub_write_json(struct json_writer *w, const struct discovered_disk *d)
{
	const struct scrub_entry *e = scrub_find(d->fs_uuid, d->btrfs_devid);
	struct disk_scrub_counts total;
	unsigned long long position;

	if (e == NULL) {
		jw_null(w);
		return;
	}
	total = e->done;
	position = e->live_position;
	if (scrub_state_in_call(e->state)) {
		/* The running call, as the snapshot last saw it, and never a
		 * snapshot of the call before it. */
		if (scrub_snapshot_is_current(e, d)) {
			scrub_counts_add(&total, &d->scrub_counts);
			position = d->scrub_position;
		} else {
			scrub_counts_add(&total, &e->live);
		}
	}
	jw_obj_open(w);
	jw_key(w, "state");
	jw_str(w, scrub_state_name(e->state));
	jw_key(w, "readonly");
	jw_bool(w, e->readonly);
	jw_key(w, "started_at");
	jw_int(w, e->started_at);
	jw_key(w, "finished_at");
	if (e->finished_at > 0)
		jw_int(w, e->finished_at);
	else
		jw_null(w);
	jw_key(w, "position_bytes");
	jw_int(w, (long long)position);
	jw_key(w, "data_bytes_scrubbed");
	jw_int(w, (long long)total.data_bytes);
	jw_key(w, "tree_bytes_scrubbed");
	jw_int(w, (long long)total.tree_bytes);
	jw_key(w, "read_errors");
	jw_int(w, (long long)total.read_errors);
	jw_key(w, "csum_errors");
	jw_int(w, (long long)total.csum_errors);
	jw_key(w, "verify_errors");
	jw_int(w, (long long)total.verify_errors);
	jw_key(w, "super_errors");
	jw_int(w, (long long)total.super_errors);
	jw_key(w, "corrected_errors");
	jw_int(w, (long long)total.corrected_errors);
	jw_key(w, "uncorrectable_errors");
	jw_int(w, (long long)total.uncorrectable_errors);
	jw_key(w, "unverified_errors");
	jw_int(w, (long long)total.unverified_errors);
	jw_key(w, "reason");
	jw_str(w, e->reason);
	jw_obj_close(w);
}

/* ---- the calls ---- */

void scrub_call(const char *mount_path, unsigned long long devid, unsigned long long start,
                int readonly, struct scrub_result *out)
{
	static struct cix_btrfs_ioctl_scrub_args sa;
	int fd, tries;

	memset(out, 0, sizeof(*out));
	out->rc = -1;
	out->position = start;
	fd = open(mount_path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (fd < 0) {
		out->err = errno;
		return;
	}
	for (tries = 0; tries < 2; tries++) {
		memset(&sa, 0, sizeof(sa));
		sa.devid = devid;
		sa.start = start;
		sa.end = (uint64_t)-1;
		sa.flags = readonly ? CIX_BTRFS_SCRUB_READONLY : 0;
		out->rc = ioctl(fd, CIX_BTRFS_IOC_SCRUB, &sa);
		out->err = out->rc != 0 ? errno : 0;
		if (out->rc == 0 || out->err != EINPROGRESS || tries > 0)
			break;
		/* ADR-0424: a scrub of this device is already running and no
		 * cixd process knows of it -- one left by a cixd that died,
		 * since the kernel does not stop a scrub for a signal. Cancel
		 * it and start again from the recorded position. */
		if (ioctl(fd, CIX_BTRFS_IOC_SCRUB_CANCEL) != 0 && errno != ENOTCONN)
			break;
	}
	close(fd);
	out->position = sa.progress.last_physical;
	disk_scrub_counts_from(&out->counts, &sa.progress);
}

int scrub_cancel_call(const char *mount_path)
{
	int fd = open(mount_path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	int err = 0;

	if (fd < 0)
		return errno;
	if (ioctl(fd, CIX_BTRFS_IOC_SCRUB_CANCEL) != 0)
		err = errno;
	close(fd);
	return err == ENOTCONN ? 0 : err;
}
