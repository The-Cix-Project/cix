#include "diskrole.h"
#include "disk.h"
#include "diskpart.h"
#include "namecheck.h"
#include "persist.h"

#include <stdio.h>
#include <stdlib.h>
#include <limits.h>
#include <string.h>
#include <strings.h> /* strcasecmp, for the UUID compare (#255) */
#include <unistd.h>

/* fs_type is empty until diskrole_set_fs_type() records a real
 * successful format (ADR-0142) -- never set by diskrole_create()
 * itself, since assigning a role has no destructive side effect. */
struct diskrole_entry {
	char disk_name[DISKROLE_DISK_NAME_MAX];
	/*
	 * The filesystem's own UUID, and the real identity of this record
	 * (#255). disk_name above is only where the kernel happened to put
	 * it last time. Empty for a record written before this existed, or
	 * for a filesystem that has no UUID to give; both fall back to the
	 * name, which is exactly the old behaviour.
	 */
	char fs_uuid[DISK_FS_UUID_MAX];
	enum diskrole_kind role;
	char fs_type[16];
	int in_use;
	/* #745: whether the disk was present at the last look, in memory
	 * only. Set at load, so a disk present at start never counts as
	 * appearing; diskrole_follow() updates it after each snapshot. */
	int present;
};

static char g_state_path[512];
static struct diskrole_entry g_roles[DISKROLE_MAX];

/*
 * #745: the names role records moved away from since this daemon
 * started, with their filesystem UUIDs. A setting saved before it kept a
 * UUID (the backup targets) still names the old disk, and finds its UUID
 * here once the role itself has moved on. Oldest overwritten first.
 */
static struct {
	char from[DISKROLE_DISK_NAME_MAX];
	char uuid[DISK_FS_UUID_MAX];
	int detach_said; /* the old name's mount was reported for detaching */
} g_moved[DISKROLE_MAX];
static int g_moved_next;

static void note_moved(const char *from, const char *uuid)
{
	if (from == NULL || uuid == NULL || uuid[0] == '\0')
		return;
	snprintf(g_moved[g_moved_next].from, sizeof(g_moved[0].from), "%s", from);
	snprintf(g_moved[g_moved_next].uuid, sizeof(g_moved[0].uuid), "%s", uuid);
	g_moved[g_moved_next].detach_said = 0;
	g_moved_next = (g_moved_next + 1) % DISKROLE_MAX;
}

/*
 * Where a recorded disk actually is now (#255).
 *
 * A kernel device name is assigned in probe order, so it is a location
 * rather than an identity: it moves when a driver set changes, when a
 * controller changes, and when a disk is added or removed. This
 * platform learned that by taking a host down -- adding SCSI low-level
 * drivers to the kernel config renamed the scratch disk from sda to
 * sdb, every record naming it went stale at once, and cixd would not
 * start.
 *
 * Given what was recorded, answers with the name to use now. Writes
 * recorded_name unchanged and returns 0 when there is no UUID to go on
 * (a pre-#255 record, or a filesystem with no UUID) or when the UUID
 * still resolves to the same name. Returns 1 when the disk was found
 * under a DIFFERENT name, having written that one. Returns -1 when a
 * UUID was recorded and nothing on this machine carries it -- the disk
 * is genuinely absent, which is a different situation from renamed and
 * the caller should not treat it as a rename.
 *
 * Shared with storageplacement.c deliberately: both persist a disk
 * reference and both were broken by the same rename, so they resolve
 * it through one function rather than two that can disagree.
 */
int diskrole_resolve_recorded(const char *recorded_name, const char *recorded_uuid,
                               char *out_name, size_t out_size)
{
	struct discovered_disk disks[DISK_ENUM_MAX];
	int n, i;

	if (out_size == 0)
		return 0;
	snprintf(out_name, out_size, "%s", recorded_name != NULL ? recorded_name : "");
	if (recorded_uuid == NULL || recorded_uuid[0] == '\0')
		return 0;

	/*
	 * NULL os_containers_dir: that argument only decides which disk
	 * gets flagged is_os_disk, and resolve_os_disk_name() handles NULL
	 * by leaving the flag unset. Nothing here reads it.
	 */
	n = disk_enumerate(disks, DISK_ENUM_MAX, NULL);
	for (i = 0; i < n; i++) {
		/* ADR-0377: the UUID disk_enumerate() already has -- probed by
		 * it before the loop serves, from the snapshot after. Unknown
		 * never matches. */
		const char *uuid = disks[i].identity_known ? disks[i].fs_uuid : "";

		if (uuid[0] == '\0' || strcasecmp(uuid, recorded_uuid) != 0)
			continue;
		if (recorded_name != NULL && strcmp(disks[i].name, recorded_name) == 0)
			return 0;
		snprintf(out_name, out_size, "%s", disks[i].name);
		return 1;
	}
	return -1;
}

static struct diskrole_entry *role_find(const char *disk_name)
{
	int i;

	for (i = 0; i < DISKROLE_MAX; i++) {
		if (g_roles[i].in_use && strcmp(g_roles[i].disk_name, disk_name) == 0)
			return &g_roles[i];
	}
	return NULL;
}

static const char *role_str(enum diskrole_kind role)
{
	switch (role) {
	case DISKROLE_VOLUME_STORAGE:
		return "volume-storage";
	case DISKROLE_REBUILDABLE_STORAGE:
		return "rebuildable-storage";
	case DISKROLE_LOG_STORAGE:
		return "log-storage";
	case DISKROLE_SWAP:
		return "swap";
	case DISKROLE_DATA_STORAGE:
		return "data-storage";
	case DISKROLE_BACKUP:
	default:
		return "backup";
	}
}

static int role_from_str(const char *s, enum diskrole_kind *out)
{
	if (strcmp(s, "volume-storage") == 0)
		*out = DISKROLE_VOLUME_STORAGE;
	else if (strcmp(s, "backup") == 0)
		*out = DISKROLE_BACKUP;
	else if (strcmp(s, "rebuildable-storage") == 0)
		*out = DISKROLE_REBUILDABLE_STORAGE;
	else if (strcmp(s, "log-storage") == 0)
		*out = DISKROLE_LOG_STORAGE;
	else if (strcmp(s, "swap") == 0)
		*out = DISKROLE_SWAP;
	else if (strcmp(s, "data-storage") == 0)
		*out = DISKROLE_DATA_STORAGE;
	else
		return -1;
	return 0;
}

/*
 * Is this device part of the fixed OS layout, and therefore never a
 * role-assignment candidate?
 *
 * Asks diskpart's one rule rather than testing is_os_disk directly
 * (issue #9). A partition inherits is_os_disk from its parent, so the
 * bare flag also refuses an operator-created partition in the OS disk's
 * reserved free space -- which #140 went to some trouble to allow
 * creating, and which is useless without a role.
 */
static int disk_is_os_layout(const char *disk_name, const char *os_containers_dir)
{
	struct discovered_disk disks[DISK_ENUM_MAX];
	int n = disk_enumerate(disks, DISK_ENUM_MAX, os_containers_dir);
	int i;

	for (i = 0; i < n; i++) {
		if (strcmp(disks[i].name, disk_name) == 0)
			return diskpart_os_layout_untouchable(disks[i].name, disks[i].is_os_disk,
			                                       disks[i].is_partition);
	}
	return 0; /* not currently a real disk at all */
}

/*
 * Is a block device with this name present right now?
 *
 * Answered from sysfs, with no block I/O at all -- and that is the
 * point.
 *
 * This used to call disk_enumerate(), which opens every block device it
 * finds and READS ITS SUPERBLOCK to identify the filesystem
 * (disk_probe_fs_type()). stallwatch (#100) caught the consequence:
 * GET /v1/storage/roles blocked in blk_execute_rq -- the kernel waiting on
 * a block-device command -- for six seconds, on the single-threaded
 * event loop, while the disk was busy with a build.
 *
 * The superblock read exists to fill in fs_type. This field is
 * "present", which never looks at fs_type. It was paying for an answer
 * it did not use.
 *
 * The check is faithful rather than approximate: disk_enumerate()
 * decides something is a real block device by reading its "size"
 * attribute and skipping anything without one (that is how loop-control
 * and friends are excluded), and it lists whole disks and partitions
 * alike. Testing for that same attribute asks exactly the question
 * enumeration would have answered, and costs one stat.
 */
static int disk_currently_present(const char *disk_name)
{
	char path[PATH_MAX];

	if (disk_name == NULL || disk_name[0] == '\0' || strchr(disk_name, '/') != NULL)
		return 0;
	snprintf(path, sizeof(path), "/sys/class/block/%s/size", disk_name);
	return access(path, F_OK) == 0;
}

static int save_state(void)
{
	struct json_writer w;
	int rc, i;

	jw_init(&w);
	jw_arr_open(&w);
	for (i = 0; i < DISKROLE_MAX; i++) {
		if (!g_roles[i].in_use)
			continue;
		jw_obj_open(&w);
		jw_key(&w, "disk_name");
		jw_str(&w, g_roles[i].disk_name);
		jw_key(&w, "role");
		jw_str(&w, role_str(g_roles[i].role));
		/* #255: the record's real identity. Written whenever we have
		 * one, so a pre-#255 file gains it on the first save after a
		 * successful resolve. */
		if (g_roles[i].fs_uuid[0] != '\0') {
			jw_key(&w, "fs_uuid");
			jw_str(&w, g_roles[i].fs_uuid);
		}
		if (g_roles[i].fs_type[0] != '\0') {
			jw_key(&w, "fs_type");
			jw_str(&w, g_roles[i].fs_type);
		}
		jw_obj_close(&w);
	}
	jw_arr_close(&w);
	rc = persist_atomic_write(g_state_path, w.buf, w.len);
	jw_free(&w);
	return rc;
}

/*
 * #255, ADR-0377 part 2: every role with no recorded filesystem UUID
 * takes its disk's, when the disk's identity is known and it has one.
 * Read through disk_identity_of(), so before the loop serves it is a
 * probe and after it is the disk snapshot -- no device is read on the
 * loop. Returns how many were adopted; the caller saves.
 */
static int adopt_uuids(void)
{
	int i, adopted = 0;

	for (i = 0; i < DISKROLE_MAX; i++) {
		char uuid[DISK_FS_UUID_MAX];

		if (!g_roles[i].in_use || g_roles[i].fs_uuid[0] != '\0')
			continue;
		if (disk_identity_of(g_roles[i].disk_name, NULL, 0, uuid, sizeof(uuid)) != 1 ||
		    uuid[0] == '\0')
			continue;
		snprintf(g_roles[i].fs_uuid, sizeof(g_roles[i].fs_uuid), "%s", uuid);
		adopted++;
	}
	return adopted;
}

void diskrole_adopt_uuids(void)
{
	if (adopt_uuids() > 0 && save_state() != 0)
		fprintf(stderr, "%s: could not persist adopted filesystem UUIDs -- the next "
		                "snapshot tries again (ADR-0377)\n",
		        g_state_path);
}

static int load_state(void)
{
	char *buf;
	size_t len;
	struct json_value *root;
	size_t i;
	int count = 0;
	int renamed = 0;

	if (persist_read_file(g_state_path, &buf, &len) != 0)
		return -1;
	if (buf == NULL)
		return 0;

	root = json_parse(buf, len);
	free(buf);
	if (root == NULL || root->type != JSON_ARRAY) {
		json_free(root);
		fprintf(stderr, "%s: malformed persisted disk roles\n", g_state_path);
		return -1;
	}
	if (root->u.array.count > DISKROLE_MAX) {
		json_free(root);
		fprintf(stderr, "%s: more disk roles persisted than DISKROLE_MAX\n", g_state_path);
		return -1;
	}

	for (i = 0; i < root->u.array.count; i++) {
		const struct json_value *item = root->u.array.items[i];
		const char *disk_name = json_as_string(json_object_get(item, "disk_name"));
		const char *role = json_as_string(json_object_get(item, "role"));
		const char *fs_type = json_as_string(json_object_get(item, "fs_type"));
		const char *fs_uuid = json_as_string(json_object_get(item, "fs_uuid"));
		char resolved[DISKROLE_DISK_NAME_MAX];
		enum diskrole_kind role_kind;

		/*
		 * A retired role is skipped, not fatal (#251).
		 *
		 * "state-storage" was a real, assignable role, so an upgraded
		 * box can have one persisted. Treating it like any other
		 * unknown value would fail diskrole_init() and refuse the
		 * boot -- turning the retirement of an unused feature into an
		 * unbootable machine. The disk keeps its filesystem and its
		 * data; it simply has no role any more, which is exactly what
		 * retiring the role means.
		 */
		if (role != NULL && strcmp(role, "state-storage") == 0) {
			fprintf(stderr,
			        "%s: dropping retired 'state-storage' role on %s -- state lives on the "
			        "config partition now (#251); the disk and its contents are untouched\n",
			        g_state_path, disk_name != NULL ? disk_name : "?");
			continue;
		}
		/*
		 * ADR-0360 decision 6: "container-storage" is "volume-storage".
		 * A container has no disk any more, so the role places volumes
		 * and nothing else, and its name says so. A stored assignment
		 * of the old name is renamed here, said once, and saved below,
		 * so the next start reads the new name.
		 */
		if (role != NULL && strcmp(role, "container-storage") == 0) {
			fprintf(stderr,
			        "%s: renaming the 'container-storage' role on %s to 'volume-storage' "
			        "(ADR-0360) -- it places volumes, which are untouched\n",
			        g_state_path, disk_name != NULL ? disk_name : "?");
			role = "volume-storage";
			renamed++;
		}
		if (!simple_name_is_valid(disk_name, DISKROLE_DISK_NAME_MAX) || role == NULL ||
		    role_from_str(role, &role_kind) != 0) {
			json_free(root);
			fprintf(stderr, "%s: invalid entry at index %zu\n", g_state_path, i);
			return -1;
		}

		/*
		 * #255: follow the filesystem, not the name it had last boot.
		 *
		 * A rename is reported and adopted rather than treated as a
		 * missing disk -- that is the whole point, and the failure it
		 * prevents was a real one: a kernel config change renamed sda
		 * to sdb and the box would not boot. An absent UUID is left
		 * alone; the record simply keeps its recorded name, which is
		 * the pre-#255 behaviour, and the disk is then either present
		 * under that name or it is not.
		 */
		if (diskrole_resolve_recorded(disk_name, fs_uuid, resolved, sizeof(resolved)) == 1) {
			fprintf(stderr,
			        "%s: %s now appears as %s (same filesystem %s) -- following it (#255)\n",
			        g_state_path, disk_name, resolved, fs_uuid);
			note_moved(disk_name, fs_uuid);
			disk_name = resolved;
		}

		/*
		 * #745: one disk, one record. A record naming the same disk, or
		 * the same filesystem, as one already loaded is a duplicate:
		 * measured on the box, 2026-12-04, GET /v1/storage/roles listed
		 * sda twice with one fs_uuid, after the disk had come back once
		 * as sdb and been given its role again under that name. The
		 * first is kept, and the list is saved without the rest.
		 */
		{
			int j;
			int dup = 0;

			for (j = 0; j < count && !dup; j++)
				dup = strcmp(g_roles[j].disk_name, disk_name) == 0 ||
				      (fs_uuid != NULL && fs_uuid[0] != '\0' &&
				       strcasecmp(g_roles[j].fs_uuid, fs_uuid) == 0);
			if (dup) {
				fprintf(stderr,
				        "%s: a second role record for %s (filesystem %s) -- one disk has one "
				        "record, so it is dropped (#745)\n",
				        g_state_path, disk_name, fs_uuid != NULL ? fs_uuid : "unknown");
				renamed++;
				continue;
			}
		}

		memset(&g_roles[count], 0, sizeof(g_roles[count]));
		snprintf(g_roles[count].disk_name, sizeof(g_roles[count].disk_name), "%s", disk_name);
		if (fs_uuid != NULL)
			snprintf(g_roles[count].fs_uuid, sizeof(g_roles[count].fs_uuid), "%s", fs_uuid);
		g_roles[count].role = role_kind;
		if (fs_type != NULL)
			snprintf(g_roles[count].fs_type, sizeof(g_roles[count].fs_type), "%s", fs_type);
		g_roles[count].in_use = 1;
		count++;
	}
	json_free(root);

	/*
	 * #255: adopt a UUID for any record written before this existed.
	 *
	 * Without this the fix would only protect disks whose roles were
	 * assigned after the upgrade -- every disk already carrying a role
	 * would stay identified by a name, which is exactly the state that
	 * broke. Read once, here, from the disk the record currently names,
	 * and saved so the next boot has it even if the name has moved by
	 * then.
	 *
	 * A filesystem with no UUID (vfat, squashfs) yields nothing and is
	 * left as it was: still name-identified, because there is nothing
	 * better to use.
	 */
	{
		int adopted = adopt_uuids();

		if (adopted > 0)
			fprintf(stderr, "%s: adopted filesystem UUIDs for %d disk role(s) (#255)\n",
			        g_state_path, adopted);
		if ((adopted > 0 || renamed > 0) && save_state() != 0)
			fprintf(stderr, "%s: could not persist adopted UUIDs or renamed roles -- they "
			                "will be read again next boot\n", g_state_path);
	}
	{
		int i;

		for (i = 0; i < DISKROLE_MAX; i++)
			if (g_roles[i].in_use)
				g_roles[i].present = disk_currently_present(g_roles[i].disk_name);
	}
	return 0;
}

/*
 * #745: a role disk that leaves and comes back while the daemon runs.
 *
 * Measured on the box, 2026-12-04: the backup disk, unplugged and
 * plugged back in, returned as sdc with the same filesystem while its
 * role still named sdb, so nothing mounted it and every backup had
 * nowhere to go until a reboot. Start already follows a filesystem to
 * its new name (#255); this is the same rule, run after each disk
 * snapshot install.
 *
 * A record whose filesystem UUID now appears under another name moves
 * to that name, and is saved. Every record whose disk is present now
 * and was not at the last look is reported as appeared, for the caller
 * to mount: a disk is mounted when it APPEARS, never because it is
 * unmounted, so an operator's deliberate unmount (before unplugging it)
 * is left alone. Logs nothing (test binaries link this file without
 * the log store); the caller says what happened.
 */
void diskrole_follow(struct diskrole_follow_result *out)
{
	int i;

	memset(out, 0, sizeof(*out));
	for (i = 0; i < DISKROLE_MAX; i++) {
		struct diskrole_entry *r = &g_roles[i];
		char resolved[DISKROLE_DISK_NAME_MAX];
		int present;

		if (!r->in_use)
			continue;
		/* The UUID decides only a rename. A disk whose identity is
		 * unknown for a moment (a touch, ADR-0377) matches nothing and
		 * stays where it is. */
		if (r->fs_uuid[0] != '\0' &&
		    diskrole_resolve_recorded(r->disk_name, r->fs_uuid, resolved, sizeof(resolved)) == 1 &&
		    role_find(resolved) == NULL && out->renamed_n < DISKROLE_MAX) {
			snprintf(out->renamed_from[out->renamed_n], DISKROLE_DISK_NAME_MAX, "%s",
			         r->disk_name);
			snprintf(out->renamed_to[out->renamed_n], DISKROLE_DISK_NAME_MAX, "%s", resolved);
			out->renamed_n++;
			note_moved(r->disk_name, r->fs_uuid);
			snprintf(r->disk_name, sizeof(r->disk_name), "%s", resolved);
			/* A role that follows its filesystem to a new name is a disk
			 * that appeared there, whatever the old name showed. Measured
			 * on the box, 2026-12-04: two disks replugged at once, the
			 * other disk took this one's old name, this role counted it
			 * as present (refusing to mount it, correctly), then followed
			 * its own disk to sdb and never mounted it. */
			r->present = 0;
		}
		/* Presence is the device's existence, one stat, so an unmount
		 * (which touches the disk) never reads as leaving and coming
		 * back. */
		present = disk_currently_present(r->disk_name);
		if (present && !r->present)
			snprintf(out->appeared[out->appeared_n++], DISKROLE_DISK_NAME_MAX, "%s",
			         r->disk_name);
		/* A backup or volume-storage disk that left: its mount is the
		 * caller's to detach. Never a disk holding the daemon's own
		 * data, rebuildable or log storage. */
		if (!present && r->present &&
		    (r->role == DISKROLE_BACKUP || r->role == DISKROLE_VOLUME_STORAGE))
			snprintf(out->left[out->left_n++], DISKROLE_DISK_NAME_MAX, "%s", r->disk_name);
		r->present = present;
	}
	/* A name a role moved away from, at start or just now, may still
	 * carry the old, dead mount of that same filesystem: reported once
	 * for detaching, when no device has that name now. */
	for (i = 0; i < DISKROLE_MAX; i++) {
		if (g_moved[i].from[0] == '\0' || g_moved[i].detach_said ||
		    out->left_n >= DISKROLE_MAX || role_find(g_moved[i].from) != NULL)
			continue;
		g_moved[i].detach_said = 1;
		if (!disk_currently_present(g_moved[i].from))
			snprintf(out->left[out->left_n++], DISKROLE_DISK_NAME_MAX, "%s", g_moved[i].from);
	}
	if (out->renamed_n > 0 && save_state() != 0)
		out->save_failed = 1;
}

int diskrole_follow_reference(char *name, size_t name_size, char *uuid, size_t uuid_size)
{
	char now[DISKROLE_DISK_NAME_MAX];
	int changed = 0;

	if (name == NULL || name[0] == '\0')
		return 0;
	if (uuid[0] == '\0') {
		const char *u = diskrole_lookup_uuid(name);

		if (u == NULL)
			return 0;
		snprintf(uuid, uuid_size, "%s", u);
		changed = 1;
	}
	if (diskrole_resolve_recorded(name, uuid, now, sizeof(now)) == 1) {
		snprintf(name, name_size, "%s", now);
		changed = 1;
	}
	return changed;
}

void diskrole_forget_present(const char *disk_name)
{
	struct diskrole_entry *r = disk_name != NULL ? role_find(disk_name) : NULL;

	if (r != NULL)
		r->present = 0;
}

const char *diskrole_lookup_uuid(const char *disk_name)
{
	struct diskrole_entry *r = disk_name != NULL ? role_find(disk_name) : NULL;
	int i;

	if (r != NULL)
		return r->fs_uuid[0] != '\0' ? r->fs_uuid : NULL;
	/* #745: a name a role moved away from since start. */
	for (i = 0; disk_name != NULL && i < DISKROLE_MAX; i++)
		if (g_moved[i].from[0] != '\0' && strcmp(g_moved[i].from, disk_name) == 0)
			return g_moved[i].uuid;
	return NULL;
}

int diskrole_init(const char *state_path)
{
	if (snprintf(g_state_path, sizeof(g_state_path), "%s", state_path) >= (int)sizeof(g_state_path))
		return -1;
	memset(g_roles, 0, sizeof(g_roles));
	return load_state();
}

enum diskrole_error diskrole_create(const char *disk_name, const char *role_str_in,
                                     const char *os_containers_dir)
{
	enum diskrole_kind role;
	char uuid[DISK_FS_UUID_MAX];
	int slot = -1;
	int i;

	if (!simple_name_is_valid(disk_name, DISKROLE_DISK_NAME_MAX))
		return DISKROLE_ERR_INVALID_DISK_NAME;
	if (role_str_in == NULL || role_from_str(role_str_in, &role) != 0)
		return DISKROLE_ERR_INVALID_ROLE;

	if (disk_is_os_layout(disk_name, os_containers_dir))
		return DISKROLE_ERR_IS_OS_DISK;

	if (role_find(disk_name) != NULL)
		return DISKROLE_ERR_DUPLICATE;
	/* #745: one filesystem, one role. A disk that came back under
	 * another name already has its role, under that name until the role
	 * follows it; a second record is how one disk was listed twice. */
	if (disk_identity_of(disk_name, NULL, 0, uuid, sizeof(uuid)) == 1 && uuid[0] != '\0') {
		for (i = 0; i < DISKROLE_MAX; i++)
			if (g_roles[i].in_use && strcasecmp(g_roles[i].fs_uuid, uuid) == 0)
				return DISKROLE_ERR_DUPLICATE;
	} else {
		uuid[0] = '\0';
	}

	for (i = 0; i < DISKROLE_MAX; i++) {
		if (!g_roles[i].in_use) {
			slot = i;
			break;
		}
	}
	if (slot < 0)
		return DISKROLE_ERR_FULL;

	memset(&g_roles[slot], 0, sizeof(g_roles[slot]));
	snprintf(g_roles[slot].disk_name, sizeof(g_roles[slot].disk_name), "%s", disk_name);
	snprintf(g_roles[slot].fs_uuid, sizeof(g_roles[slot].fs_uuid), "%s", uuid);
	g_roles[slot].role = role;
	g_roles[slot].in_use = 1;
	g_roles[slot].present = disk_currently_present(disk_name);

	if (save_state() != 0) {
		memset(&g_roles[slot], 0, sizeof(g_roles[slot]));
		return DISKROLE_ERR_PERSIST_FAILED;
	}
	return DISKROLE_OK;
}

enum diskrole_error diskrole_delete(const char *disk_name)
{
	struct diskrole_entry *r = role_find(disk_name);

	if (r == NULL)
		return DISKROLE_ERR_NOT_FOUND;
	memset(r, 0, sizeof(*r));
	if (save_state() != 0)
		return DISKROLE_ERR_PERSIST_FAILED;
	return DISKROLE_OK;
}

const char *diskrole_lookup(const char *disk_name)
{
	struct diskrole_entry *r = role_find(disk_name);

	return (r != NULL) ? role_str(r->role) : NULL;
}

enum diskrole_error diskrole_set_fs_type(const char *disk_name, const char *fs_type)
{
	struct diskrole_entry *r = role_find(disk_name);

	if (r == NULL)
		return DISKROLE_ERR_NOT_FOUND;
	snprintf(r->fs_type, sizeof(r->fs_type), "%s", fs_type);
	/*
	 * #255: a format has just created a new filesystem, so the UUID on
	 * record is the previous filesystem's and is dropped here. Doing it
	 * here rather than at role creation is deliberate -- at creation
	 * there may be no filesystem yet.
	 *
	 * ADR-0377 part 2: the new UUID is not read here. The format's own
	 * completion has just touched the disk, so the snapshot does not
	 * know it yet, and reading the device would be block I/O on the
	 * loop. The first snapshot install that knows the disk adopts it
	 * (diskrole_adopt_uuids(), from main.c), within one probe.
	 */
	r->fs_uuid[0] = '\0';
	(void)adopt_uuids();
	if (save_state() != 0)
		return DISKROLE_ERR_PERSIST_FAILED;
	return DISKROLE_OK;
}

const char *diskrole_lookup_fs_type(const char *disk_name)
{
	struct diskrole_entry *r = role_find(disk_name);

	return (r != NULL && r->fs_type[0] != '\0') ? r->fs_type : NULL;
}

static void write_role_json_one(const struct diskrole_entry *r, struct json_writer *w)
{
	jw_obj_open(w);
	jw_key(w, "disk_name");
	jw_str(w, r->disk_name);
	jw_key(w, "role");
	jw_str(w, role_str(r->role));
	jw_key(w, "present");
	jw_bool(w, disk_currently_present(r->disk_name));
	if (r->fs_type[0] != '\0') {
		jw_key(w, "fs_type");
		jw_str(w, r->fs_type);
	}
	if (r->fs_uuid[0] != '\0') {
		jw_key(w, "fs_uuid");
		jw_str(w, r->fs_uuid);
	}
	jw_obj_close(w);
}

int diskrole_write_json_one(const char *disk_name, struct json_writer *w,
                             const char *os_containers_dir)
{
	struct diskrole_entry *r = role_find(disk_name);

	(void)os_containers_dir; /* presence no longer needs an enumeration */
	if (r == NULL)
		return 0;
	write_role_json_one(r, w);
	return 1;
}

void diskrole_write_json_list(struct json_writer *w, const char *os_containers_dir)
{
	int i;

	(void)os_containers_dir; /* presence no longer needs an enumeration */
	jw_arr_open(w);
	for (i = 0; i < DISKROLE_MAX; i++) {
		if (g_roles[i].in_use)
			write_role_json_one(&g_roles[i], w);
	}
	jw_arr_close(w);
}
