#include "volume.h"
#include "btrfs.h"
#include "disk.h"
#include "fsflags.h"
#include "logstore.h"
#include "diskrole.h"
#include "persist.h"
#include "treecopy.h"
#include "volumebackup.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

static int volume_disk_name_present(const char *disk);

static struct volume g_volumes[VOLUME_MAX];
static char g_state_path[PATH_MAX];
static char g_volumes_dir[PATH_MAX];

int volume_name_is_valid(const char *name)
{
	size_t i, len;

	if (name == NULL || name[0] == '\0')
		return 0;
	len = strlen(name);
	if (len >= VOLUME_NAME_MAX)
		return 0;
	/*
	 * A volume name becomes a real directory name, so anything that
	 * could escape its parent or collide with path syntax is refused
	 * outright rather than sanitised: leading '.' (hidden/".."), and
	 * anything outside a conservative alnum/dash/underscore set.
	 */
	if (name[0] == '.' || name[0] == '-')
		return 0;
	for (i = 0; i < len; i++) {
		char c = name[i];

		if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
		      c == '_' || c == '-'))
			return 0;
	}
	return 1;
}

static struct volume *find_slot(const char *name)
{
	int i;

	for (i = 0; i < VOLUME_MAX; i++) {
		if (g_volumes[i].in_use && strcmp(g_volumes[i].name, name) == 0)
			return &g_volumes[i];
	}
	return NULL;
}

static int save_state(void)
{
	struct json_writer w;
	int rc;

	jw_init(&w);
	volume_write_json_list(&w);
	rc = persist_atomic_write(g_state_path, w.buf, w.len);
	jw_free(&w);
	return rc;
}

int volume_init(const char *state_path)
{
	char *buf;
	size_t len;
	struct json_value *root;
	size_t i;
	int count = 0;

	memset(g_volumes, 0, sizeof(g_volumes));
	if (snprintf(g_state_path, sizeof(g_state_path), "%s", state_path) >= (int)sizeof(g_state_path))
		return -1;

	if (persist_read_file(g_state_path, &buf, &len) != 0)
		return -1;
	if (buf == NULL)
		return 0; /* never written yet */

	root = json_parse(buf, len);
	free(buf);
	if (root == NULL || root->type != JSON_ARRAY) {
		json_free(root);
		fprintf(stderr, "%s: malformed persisted volume state\n", g_state_path);
		return -1;
	}
	for (i = 0; i < root->u.array.count && count < VOLUME_MAX; i++) {
		const struct json_value *item = root->u.array.items[i];
		const char *name = json_as_string(json_object_get(item, "name"));
		const char *disk = json_as_string(json_object_get(item, "disk"));
		const struct json_value *created = json_object_get(item, "created_at");

		if (name == NULL || !volume_name_is_valid(name))
			continue; /* skip a corrupt entry rather than fail the whole load */
		memset(&g_volumes[count], 0, sizeof(g_volumes[count]));
		snprintf(g_volumes[count].name, sizeof(g_volumes[count].name), "%s", name);
		if (disk != NULL)
			snprintf(g_volumes[count].disk, sizeof(g_volumes[count].disk), "%s", disk);
		if (created != NULL && created->type == JSON_NUMBER)
			g_volumes[count].created_at = (time_t)json_as_number(created);
		{
			/* ADR-0390. Absent means an ordinary volume, which every
			 * record written before adoption existed is. */
			const struct json_value *ad = json_object_get(item, "adopted");
			const char *du = json_as_string(json_object_get(item, "disk_uuid"));

			/* ADR-0405. Absent means copy-on-write, which every record
			 * written before the option existed is. */
			const struct json_value *nc = json_object_get(item, "nocow");

			g_volumes[count].adopted = (ad != NULL && ad->type == JSON_BOOL && ad->u.boolean);
			g_volumes[count].nocow = (nc != NULL && nc->type == JSON_BOOL && nc->u.boolean);
			if (du != NULL)
				snprintf(g_volumes[count].disk_uuid, sizeof(g_volumes[count].disk_uuid), "%s",
				         du);
		}
		{
			/* Issue #96. Absent means off with the default retention --
			 * a state file written before this existed loads as
			 * "backups not asked for", which is the correct reading of
			 * a volume nobody ever opted in. */
			const struct json_value *be = json_object_get(item, "backup_enabled");
			const struct json_value *br = json_object_get(item, "backup_retain");
			const struct json_value *bl = json_object_get(item, "backup_last_at");

			g_volumes[count].backup_enabled = (be != NULL && be->type == JSON_BOOL && be->u.boolean);
			g_volumes[count].backup_retain =
			    (br != NULL && br->type == JSON_NUMBER) ? (int)json_as_number(br) : 0;
			g_volumes[count].backup_last_at =
			    (bl != NULL && bl->type == JSON_NUMBER) ? (time_t)json_as_number(bl) : 0;
			{
				const char *wr = json_as_string(json_object_get(item, "backup_while_running"));
				const struct json_value *q = json_object_get(item, "quota_bytes");

				const struct json_value *ou = json_object_get(item, "owner_uid");
				const struct json_value *og = json_object_get(item, "owner_gid");

				g_volumes[count].backup_while_running = volume_running_mode_parse(wr);
				g_volumes[count].quota_bytes =
				    (q != NULL && q->type == JSON_NUMBER) ? (long long)json_as_number(q) : 0;
				/* Issue #102: absent means never set, which is root --
				 * exactly what a volume written before this existed
				 * already is on disk. */
				g_volumes[count].owner_uid =
				    (ou != NULL && ou->type == JSON_NUMBER) ? (int)json_as_number(ou) : -1;
				g_volumes[count].owner_gid =
				    (og != NULL && og->type == JSON_NUMBER) ? (int)json_as_number(og) : -1;
			}
		}
		g_volumes[count].disk_present = volume_disk_name_present(g_volumes[count].disk);
		g_volumes[count].in_use = 1;
		count++;
	}
	json_free(root);
	return 0;
}

void volume_repoint(const char *new_state_path)
{
	snprintf(g_state_path, sizeof(g_state_path), "%s", new_state_path);
}

/*
 * Where a volume's data actually lives: a named, currently-mounted disk
 * puts it under that disk, anything else falls back to the default
 * location. Resolved
 * FRESH every time rather than cached, the same "look up the disk now,
 * never trust a remembered path" discipline the rest of this project's
 * storage placement already follows.
 */
int volume_host_path(const struct volume *v, char *out, size_t out_size)
{
	struct discovered_disk disks[DISK_ENUM_MAX];
	int count, i;

	if (v == NULL)
		return -1;
	/*
	 * ADR-0390: an adopted volume is its filesystem's root, found by the
	 * filesystem's UUID wherever the kernel put the disk this boot. Not
	 * mounted, or not present, is -1 -- never the default location
	 * below, which would hand a container an empty directory in place
	 * of the operator's data, and a later write would land there.
	 */
	if (v->adopted) {
		char now[VOLUME_DISK_NAME_MAX];

		if (v->disk_uuid[0] == '\0' ||
		    diskrole_resolve_recorded(v->disk, v->disk_uuid, now, sizeof(now)) < 0)
			return -1;
		count = disk_enumerate(disks, DISK_ENUM_MAX, g_volumes_dir);
		for (i = 0; i < count; i++) {
			if (strcmp(disks[i].name, now) == 0 && disks[i].mounted &&
			    disks[i].mount_path[0] != '\0') {
				snprintf(out, out_size, "%s", disks[i].mount_path);
				return 0;
			}
		}
		return -1;
	}
	/*
	 * #745: a volume placed on a disk lives only there. While the disk
	 * is absent or unmounted the volume has no path, the same as an
	 * adopted one: falling back to the default directory would hand a
	 * restarted container an empty tree on the OS disk, and its writes
	 * would land there instead of on its data. The disk is found by its
	 * filesystem's UUID when the volume recorded one, so a disk that came
	 * back under another kernel name is still this volume's.
	 */
	if (v->disk[0] != '\0') {
		char now[VOLUME_DISK_NAME_MAX];

		snprintf(now, sizeof(now), "%s", v->disk);
		if (v->disk_uuid[0] != '\0')
			(void)diskrole_resolve_recorded(v->disk, v->disk_uuid, now, sizeof(now));
		count = disk_enumerate(disks, DISK_ENUM_MAX, g_volumes_dir);
		for (i = 0; i < count; i++) {
			if (strcmp(disks[i].name, now) == 0 && disks[i].mounted) {
				snprintf(out, out_size, "%s/volumes/%s", disks[i].mount_path, v->name);
				return 0;
			}
		}
		return -1;
	}
	snprintf(out, out_size, "%s/%s", g_volumes_dir, v->name);
	return 0;
}

/* #745: whether a disk of that kernel name exists now: one stat, so a
 * disk whose identity is unknown for a moment (a touch) still counts. */
static int volume_disk_name_present(const char *disk)
{
	char path[PATH_MAX];

	if (disk == NULL || disk[0] == '\0' || strchr(disk, '/') != NULL)
		return 0;
	snprintf(path, sizeof(path), "/sys/class/block/%s/size", disk);
	return access(path, F_OK) == 0;
}

/*
 * #745: run after each disk snapshot install. A volume on a disk follows
 * its filesystem to the disk's current name (the UUID adopted from the
 * disk's role when the volume recorded none), and is saved when either
 * changed. A volume whose disk was present at the last look and is
 * absent now is written into `gone`: a container mounting it holds a
 * mount of a filesystem that left. Returns how many.
 */
int volume_follow_disks(char gone[][VOLUME_NAME_MAX], int cap)
{
	int i, n = 0, changed = 0;

	for (i = 0; i < VOLUME_MAX; i++) {
		struct volume *v = &g_volumes[i];
		int present;

		if (!v->in_use || v->disk[0] == '\0')
			continue;
		if (diskrole_follow_reference(v->disk, sizeof(v->disk), v->disk_uuid,
		                              sizeof(v->disk_uuid)))
			changed = 1;
		present = volume_disk_name_present(v->disk);
		if (!present && v->disk_present && n < cap)
			snprintf(gone[n++], VOLUME_NAME_MAX, "%s", v->name);
		v->disk_present = present;
	}
	if (changed && save_state() != 0)
		logstore_write("cixd", "error",
		               "%s: could not save a volume that followed its disk -- the next start "
		               "follows it again (#745)",
		               g_state_path);
	return n;
}

/* #745: whether a volume placed on a disk has no path now. */
int volume_disk_missing(const struct volume *v)
{
	char path[PATH_MAX];

	return v != NULL && v->disk[0] != '\0' && volume_host_path(v, path, sizeof(path)) != 0;
}

void volume_set_dir(const char *dir)
{
	snprintf(g_volumes_dir, sizeof(g_volumes_dir), "%s", dir);
}

/*
 * A disk named for a volume has to be a real, currently-mounted device:
 * the precondition volume_host_path() applies when it resolves a
 * placement, checked here so a refusal is explicit rather than a silent
 * fall back to the default location. One check for both of the places a
 * volume is put on a disk: its create and its migrate. The create had
 * none, and on 192.168.15.95 (2026-10-28) a volume created on an
 * unmounted vda landed on the OS disk while recording vda (#661).
 * And it has to carry the volume-storage role, which is the one thing
 * that places a volume on a disk (ADR-0360); neither path checked it.
 */
static enum volume_error volume_check_disk(const char *disk_name)
{
	struct discovered_disk disks[DISK_ENUM_MAX];
	int count = disk_enumerate(disks, DISK_ENUM_MAX, g_volumes_dir);
	int i;

	for (i = 0; i < count; i++) {
		const char *role;

		if (strcmp(disks[i].name, disk_name) != 0)
			continue;
		role = diskrole_lookup(disk_name);
		if (role == NULL || strcmp(role, "volume-storage") != 0)
			return VOLUME_ERR_TARGET_WRONG_ROLE;
		return disks[i].mounted ? VOLUME_OK : VOLUME_ERR_TARGET_NOT_READY;
	}
	return VOLUME_ERR_TARGET_NOT_FOUND;
}

/*
 * ADR-0405: gives a freshly made, empty volume root btrfs's
 * no-copy-on-write flag, so every file written into it inherits it.
 * VOLUME_OK only when the flag was read back on the directory.
 */
static enum volume_error volume_root_set_nocow(const char *path)
{
	enum fsflags_nocow r;
	int fd, saved;

	fd = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (fd < 0)
		return VOLUME_ERR_IO;
	r = fsflags_set_nocow(fd);
	saved = errno;
	close(fd);
	switch (r) {
	case FSFLAGS_NOCOW_SET:
		return VOLUME_OK;
	case FSFLAGS_NOCOW_UNSUPPORTED:
		return VOLUME_ERR_NOCOW_UNSUPPORTED;
	case FSFLAGS_NOCOW_COMPRESSION:
	case FSFLAGS_NOCOW_FAILED:
		break;
	}
	logstore_write("cixd", "error", "volume: could not make %s no-copy-on-write: %s", path,
	               saved != 0 ? strerror(saved) : "the flag did not take on the empty root");
	return VOLUME_ERR_IO;
}

enum volume_error volume_create(const char *name, const char *disk, int nocow,
                                struct volume **out)
{
	struct volume *v;
	char path[PATH_MAX];
	int i, slot = -1;

	if (!volume_name_is_valid(name))
		return VOLUME_ERR_INVALID_NAME;
	if (find_slot(name) != NULL)
		return VOLUME_ERR_DUPLICATE;
	if (disk != NULL && disk[0] != '\0') {
		enum volume_error derr = volume_check_disk(disk);

		if (derr != VOLUME_OK)
			return derr;
	}
	for (i = 0; i < VOLUME_MAX; i++) {
		if (!g_volumes[i].in_use) {
			slot = i;
			break;
		}
	}
	if (slot < 0)
		return VOLUME_ERR_FULL;

	v = &g_volumes[slot];
	memset(v, 0, sizeof(*v));
	/* Issue #102: "never set", not uid 0. memset() would otherwise make
	 * every new volume claim to be deliberately owned by root, which is
	 * a different statement from nobody having said anything -- and the
	 * one the API reports as null. */
	v->owner_uid = -1;
	v->owner_gid = -1;
	snprintf(v->name, sizeof(v->name), "%s", name);
	if (disk != NULL) {
		/* #745: the disk's filesystem, so the volume follows it. */
		const char *u = diskrole_lookup_uuid(disk);

		snprintf(v->disk, sizeof(v->disk), "%s", disk);
		snprintf(v->disk_uuid, sizeof(v->disk_uuid), "%s", u != NULL ? u : "");
	}
	v->disk_present = v->disk[0] != '\0' ? volume_disk_name_present(v->disk) : 0;
	v->created_at = time(NULL);
	v->in_use = 1;

	/*
	 * A SUBVOLUME on btrfs, a plain directory anywhere else -- which is
	 * what cix_btrfs_subvol_create_or_dir() already means, and is how
	 * container rootfs and the image store are created.
	 *
	 * #364: this used to be persist_mkdir_p() unconditionally, so every
	 * volume on the default substrate was an ordinary directory. A
	 * qgroup attaches to a subvolume and not to a directory, so a size
	 * limit could not be applied to any of them, and PUT .../quota
	 * refused every volume on this platform's own filesystem. Born as a
	 * subvolume, a volume needs no conversion later.
	 *
	 * persist_mkdir_p() still runs first, for the PARENT: the helper
	 * creates one leaf and needs somewhere to create it.
	 */
	if (volume_host_path(v, path, sizeof(path)) != 0) {
		memset(v, 0, sizeof(*v));
		return VOLUME_ERR_IO;
	}
	{
		char parent[PATH_MAX];
		char *slash;

		snprintf(parent, sizeof(parent), "%s", path);
		slash = strrchr(parent, '/');
		if (slash != NULL && slash != parent) {
			*slash = '\0';
			if (persist_mkdir_p(parent) != 0) {
				memset(v, 0, sizeof(*v));
				return VOLUME_ERR_IO;
			}
		}
	}
	if (cix_btrfs_subvol_create_or_dir(path) != 0) {
		memset(v, 0, sizeof(*v));
		return VOLUME_ERR_IO;
	}
	/*
	 * ADR-0405: the root has just been made and nothing has written
	 * into it, the one moment the flag can be set on it. A volume that
	 * cannot have it is not created as something it is not: the empty
	 * root goes again and the record is never saved.
	 */
	if (nocow) {
		enum volume_error nerr = volume_root_set_nocow(path);

		if (nerr != VOLUME_OK) {
			cix_btrfs_subvol_delete_or_rmtree(path);
			memset(v, 0, sizeof(*v));
			return nerr;
		}
		v->nocow = 1;
	}
	if (save_state() != 0) {
		memset(v, 0, sizeof(*v));
		return VOLUME_ERR_PERSIST_FAILED;
	}
	if (out != NULL)
		*out = v;
	return VOLUME_OK;
}

enum volume_error volume_adopt(const char *name, const char *disk, struct volume **out)
{
	struct discovered_disk disks[DISK_ENUM_MAX];
	struct volume *v;
	const char *uuid = NULL;
	int count, i, slot = -1;

	if (!volume_name_is_valid(name))
		return VOLUME_ERR_INVALID_NAME;
	if (find_slot(name) != NULL)
		return VOLUME_ERR_DUPLICATE;
	if (disk == NULL || disk[0] == '\0')
		return VOLUME_ERR_TARGET_NOT_FOUND;
	{
		/* The same check volume_create() makes: the volume-storage
		 * role, and mounted -- which is how the role found the
		 * existing filesystem and mounted it, unformatted (#660). */
		enum volume_error derr = volume_check_disk(disk);

		if (derr != VOLUME_OK)
			return derr;
	}
	count = disk_enumerate(disks, DISK_ENUM_MAX, g_volumes_dir);
	for (i = 0; i < count; i++) {
		if (strcmp(disks[i].name, disk) == 0 && disks[i].identity_known &&
		    disks[i].fs_uuid[0] != '\0') {
			uuid = disks[i].fs_uuid;
			break;
		}
	}
	if (uuid == NULL)
		return VOLUME_ERR_NO_UUID;
	for (i = 0; i < VOLUME_MAX; i++) {
		if (g_volumes[i].in_use && g_volumes[i].adopted &&
		    strcasecmp(g_volumes[i].disk_uuid, uuid) == 0)
			return VOLUME_ERR_NO_UUID;
		/* #838: adopting it would put that volume's files inside this
		 * one, for whoever may mount this one. */
		if (g_volumes[i].in_use && !g_volumes[i].adopted && strcmp(g_volumes[i].disk, disk) == 0)
			return VOLUME_ERR_DISK_HAS_VOLUMES;
		if (!g_volumes[i].in_use && slot < 0)
			slot = i;
	}
	if (slot < 0)
		return VOLUME_ERR_FULL;

	v = &g_volumes[slot];
	memset(v, 0, sizeof(*v));
	v->owner_uid = -1;
	v->owner_gid = -1;
	snprintf(v->name, sizeof(v->name), "%s", name);
	snprintf(v->disk, sizeof(v->disk), "%s", disk);
	snprintf(v->disk_uuid, sizeof(v->disk_uuid), "%s", uuid);
	v->adopted = 1;
	v->disk_present = volume_disk_name_present(v->disk);
	v->created_at = time(NULL);
	v->in_use = 1;
	/* Nothing is created on the disk: the volume IS what is there. */
	if (save_state() != 0) {
		memset(v, 0, sizeof(*v));
		return VOLUME_ERR_PERSIST_FAILED;
	}
	if (out != NULL)
		*out = v;
	return VOLUME_OK;
}

enum volume_error volume_delete(const char *name)
{
	struct volume *v = find_slot(name);
	char path[PATH_MAX];

	if (v == NULL)
		return VOLUME_ERR_NOT_FOUND;
	/*
	 * The data goes with the record. This is the one genuinely
	 * destructive volume operation and there is no undo -- the caller
	 * is responsible for having established that nothing references it
	 * (main.c refuses while any container definition still names it).
	 */
	/* ADR-0390: an adopted volume's data was never Cix's. Deleting it
	 * forgets the record and leaves the filesystem exactly as it is. */
	if (!v->adopted && volume_host_path(v, path, sizeof(path)) == 0)
		persist_remove_tree(path);
	memset(v, 0, sizeof(*v));
	return save_state() == 0 ? VOLUME_OK : VOLUME_ERR_PERSIST_FAILED;
}

struct volume *volume_find(const char *name)
{
	return find_slot(name);
}

int volume_list(struct volume out[], int max)
{
	int i, n = 0;

	for (i = 0; i < VOLUME_MAX && n < max; i++) {
		if (g_volumes[i].in_use)
			out[n++] = g_volumes[i];
	}
	return n;
}

void volume_write_json_one(const struct volume *v, struct json_writer *w)
{
	char path[PATH_MAX];

	jw_obj_open(w);
	jw_key(w, "name");
	jw_str(w, v->name);
	jw_key(w, "disk");
	if (v->disk[0] != '\0')
		jw_str(w, v->disk);
	else
		jw_null(w);
	jw_key(w, "created_at");
	jw_int(w, (long long)v->created_at);
	/* ADR-0390: an adopted volume is an existing filesystem's root,
	 * which Cix never changes; disk_uuid is what it follows. */
	jw_key(w, "adopted");
	jw_bool(w, v->adopted);
	jw_key(w, "disk_uuid");
	if (v->disk_uuid[0] != '\0')
		jw_str(w, v->disk_uuid);
	else
		jw_null(w);
	/* ADR-0405: created with btrfs's no-copy-on-write flag on its root. */
	jw_key(w, "nocow");
	jw_bool(w, v->nocow);
	/* Issue #96: the volume's own backup policy. Persisted through the
	 * same writer the state file uses, so the API response and the
	 * on-disk record can never describe different policies. */
	jw_key(w, "backup_enabled");
	jw_bool(w, v->backup_enabled);
	jw_key(w, "backup_retain");
	jw_int(w, v->backup_retain > 0 ? v->backup_retain : VOLUMEBACKUP_DEFAULT_RETAIN);
	jw_key(w, "backup_last_at");
	jw_int(w, (long long)v->backup_last_at);
	jw_key(w, "backup_while_running");
	jw_str(w, volume_running_mode_name(v->backup_while_running));
	jw_key(w, "quota_bytes");
	jw_int(w, v->quota_bytes);
	/* Issue #102: null rather than 0 for "never set" -- 0 is a real
	 * uid (root), and a field that cannot tell "root" from "nobody
	 * said" is a field that will eventually be read wrong. */
	jw_key(w, "owner_uid");
	if (v->owner_uid >= 0)
		jw_int(w, v->owner_uid);
	else
		jw_null(w);
	jw_key(w, "owner_gid");
	if (v->owner_gid >= 0)
		jw_int(w, v->owner_gid);
	else
		jw_null(w);
	/* Reported so an operator can see where the data is. Null while the
	 * volume's disk is absent or unmounted: since #745 such a volume
	 * has no path, never the default location in its place. */
	jw_key(w, "host_path");
	if (volume_host_path(v, path, sizeof(path)) == 0)
		jw_str(w, path);
	else
		jw_null(w);
	jw_obj_close(w);
}

void volume_write_json_list(struct json_writer *w)
{
	int i;

	jw_arr_open(w);
	for (i = 0; i < VOLUME_MAX; i++) {
		if (g_volumes[i].in_use)
			volume_write_json_one(&g_volumes[i], w);
	}
	jw_arr_close(w);
}


/*
 * Issue #102: recursive chown, done by hand rather than by shelling out
 * -- this walks a directory the daemon owns, and a subprocess for it
 * would be a second way to do something this file can already do.
 *
 * lchown(), never chown(): a symlink inside the volume must have ITS
 * own ownership changed, never the thing it points at, which may be
 * anywhere on the host. Directory recursion likewise never follows a
 * symlink, so a link to / cannot turn a volume chown into a host-wide
 * one.
 */
static int chown_tree(const char *path, uid_t uid, gid_t gid)
{
	DIR *d;
	struct dirent *de;
	int rc = 0;

	if (lchown(path, uid, gid) != 0)
		rc = -1;

	d = opendir(path);
	if (d == NULL)
		return rc; /* a plain file, or unreadable -- nothing to walk */
	while ((de = readdir(d)) != NULL) {
		char child[PATH_MAX];
		struct stat st;

		if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0)
			continue;
		if (snprintf(child, sizeof(child), "%s/%s", path, de->d_name) >= (int)sizeof(child)) {
			rc = -1;
			continue;
		}
		if (lstat(child, &st) != 0) {
			rc = -1;
			continue;
		}
		if (S_ISDIR(st.st_mode)) {
			if (chown_tree(child, uid, gid) != 0)
				rc = -1;
		} else if (lchown(child, uid, gid) != 0) {
			rc = -1;
		}
	}
	closedir(d);
	return rc;
}

enum volume_error volume_set_owner(const char *name, int uid, int gid)
{
	struct volume *v = find_slot(name);

	if (v == NULL)
		return VOLUME_ERR_NOT_FOUND;
	/* ADR-0390: an adopted volume's data is never changed by Cix. */
	if (v->adopted)
		return VOLUME_ERR_ADOPTED;
	/* Both or neither: a volume owned by one user and one unrelated
	 * group is almost always a typo, and "leave the other alone" is
	 * expressible by passing the value it already has. */
	v->owner_uid = uid;
	v->owner_gid = gid;
	return save_state() == 0 ? VOLUME_OK : VOLUME_ERR_PERSIST_FAILED;
}

enum volume_error volume_apply_owner(const struct volume *v, int recursive)
{
	char path[PATH_MAX];

	if (v == NULL)
		return VOLUME_ERR_NOT_FOUND;
	/* ADR-0390: an adopted volume's data is never changed by Cix. */
	if (v->adopted)
		return VOLUME_ERR_ADOPTED;
	if (v->owner_uid < 0 && v->owner_gid < 0)
		return VOLUME_OK; /* nothing asked for -- root, as it always was */
	if (volume_host_path(v, path, sizeof(path)) != 0)
		return VOLUME_ERR_IO;

	if (recursive) {
		if (chown_tree(path, (uid_t)(v->owner_uid < 0 ? -1 : v->owner_uid),
		                (gid_t)(v->owner_gid < 0 ? -1 : v->owner_gid)) != 0)
			return VOLUME_ERR_IO;
		return VOLUME_OK;
	}
	if (lchown(path, (uid_t)(v->owner_uid < 0 ? -1 : v->owner_uid),
	            (gid_t)(v->owner_gid < 0 ? -1 : v->owner_gid)) != 0)
		return VOLUME_ERR_IO;
	return VOLUME_OK;
}

/*
 * Moves a volume's data, then repoints it.
 *
 * The order is the whole safety property: copy, persist the new
 * placement, and only then remove the old copy. A failure at any step
 * leaves the volume pointing at data that exists -- whereas repointing
 * first would open a window where it points at a location the data has
 * not reached yet.
 *
 * Deliberately synchronous, unlike the container-storage migration that
 * ADR-0360 removed, which was an async job with a poll endpoint because
 * it moved a container's whole overlay while the container kept
 * running. This refuses to run while anything using the volume is
 * running at all, so there is nothing to keep alive during the copy and
 * an async job would be machinery with no purpose. If volumes large
 * enough to need one show up, that is a real reason to revisit it --
 * "it might be big" is not.
 */
enum volume_error volume_migrate(const char *name, const char *disk_name)
{
	struct volume *v = volume_find(name);
	char old_path[PATH_MAX];
	char new_path[PATH_MAX];
	char old_disk[VOLUME_DISK_NAME_MAX];
	char old_uuid[sizeof(((struct volume *)0)->disk_uuid)];

	if (v == NULL)
		return VOLUME_ERR_NOT_FOUND;
	/* ADR-0390: an adopted volume's data is never changed by Cix. */
	if (v->adopted)
		return VOLUME_ERR_ADOPTED;
	if (disk_name == NULL)
		disk_name = "";

	if (strcmp(v->disk, disk_name) == 0)
		return VOLUME_ERR_SAME_PLACE;

	if (disk_name[0] != '\0') {
		enum volume_error terr = volume_check_disk(disk_name);

		if (terr != VOLUME_OK)
			return terr;
	}

	if (volume_host_path(v, old_path, sizeof(old_path)) != 0)
		return VOLUME_ERR_IO;

	snprintf(old_disk, sizeof(old_disk), "%s", v->disk);
	snprintf(old_uuid, sizeof(old_uuid), "%s", v->disk_uuid);
	snprintf(v->disk, sizeof(v->disk), "%s", disk_name);
	/* #745: the UUID moves with the disk, or the old one would resolve
	 * the volume back to the disk it is leaving. */
	{
		const char *u = disk_name[0] != '\0' ? diskrole_lookup_uuid(disk_name) : NULL;

		snprintf(v->disk_uuid, sizeof(v->disk_uuid), "%s", u != NULL ? u : "");
	}
	if (volume_host_path(v, new_path, sizeof(new_path)) != 0) {
		snprintf(v->disk, sizeof(v->disk), "%s", old_disk);
		snprintf(v->disk_uuid, sizeof(v->disk_uuid), "%s", old_uuid);
		return VOLUME_ERR_IO;
	}

	/* Copy with the placement already flipped so new_path resolves,
	 * but nothing persisted yet -- an in-memory field is trivially
	 * restored, a written one is not. */
	if (treecopy_recursive(old_path, new_path) != 0) { /* creates new_path, parents too */
		snprintf(v->disk, sizeof(v->disk), "%s", old_disk);
		snprintf(v->disk_uuid, sizeof(v->disk_uuid), "%s", old_uuid);
		return VOLUME_ERR_COPY_FAILED;
	}
	if (save_state() != 0) {
		snprintf(v->disk, sizeof(v->disk), "%s", old_disk);
		snprintf(v->disk_uuid, sizeof(v->disk_uuid), "%s", old_uuid);
		return VOLUME_ERR_PERSIST_FAILED;
	}

	/*
	 * Only now is the old copy removable. If this fails the volume is
	 * still correct and complete at its new location -- the cost is
	 * disk space left behind, which is a far better failure than data
	 * that is gone.
	 */
	persist_remove_tree(old_path);
	return VOLUME_OK;
}

/*
 * #364: turn an existing volume's plain DIRECTORY into a btrfs
 * SUBVOLUME, in place, preserving its contents.
 *
 * Volumes created before this were ordinary directories (see
 * volume_create()), and a qgroup cannot attach to one -- so a size
 * limit was refused on the whole of this platform's default substrate.
 * New volumes are born as subvolumes and never reach here; this is only
 * for the ones that predate that.
 *
 * A directory cannot become a subvolume in place, so this is the same
 * copy-and-swap volume_migrate() performs between disks, with the same
 * failure ordering and for the same reason: build the replacement
 * completely, put it in place with a rename, and only then remove what
 * it replaced. A failure at any earlier step leaves the volume exactly
 * as it was, complete and readable at its own path.
 *
 * Two things make this cheaper and safer than the disk migration it is
 * modelled on. It PERSISTS NOTHING -- a volume's path is derived from
 * its name, so it is identical before and after, and there is no field
 * to unwind. And it is therefore IDEMPOTENT: a volume that is already a
 * subvolume returns VOLUME_OK having done nothing, so a caller may ask
 * without checking first, and a run interrupted before the swap simply
 * leaves a stale staging directory that the next attempt replaces.
 *
 * THE CALLER MUST HAVE ESTABLISHED THAT NO CONTAINER MOUNTING THIS
 * VOLUME IS RUNNING. A bind mount resolves to a host path once, when
 * the container starts (ADR-0183), and pins that directory's inode --
 * so renaming underneath a live container leaves it writing into the
 * tree this function is about to delete, which is a silent split-brain
 * rather than an error. handle_volume_quota_put() is the one caller and
 * applies exactly the guard handle_volume_migrate() already uses.
 */
enum volume_error volume_convert_to_subvolume(const char *name)
{
	struct volume *v = volume_find(name);
	char path[PATH_MAX];
	char staging[PATH_MAX];
	char displaced[PATH_MAX];

	if (v == NULL)
		return VOLUME_ERR_NOT_FOUND;
	/* ADR-0390: an adopted volume's data is never changed by Cix. */
	if (v->adopted)
		return VOLUME_ERR_ADOPTED;
	if (volume_host_path(v, path, sizeof(path)) != 0)
		return VOLUME_ERR_IO;
	/* Not on btrfs, or already a subvolume: nothing to do, and saying
	 * so is not an error -- the caller's precondition is met. */
	if (!cix_btrfs_is_backing(path) || cix_btrfs_is_subvolume(path))
		return VOLUME_OK;

	if (snprintf(staging, sizeof(staging), "%s.converting", path) >= (int)sizeof(staging) ||
	    snprintf(displaced, sizeof(displaced), "%s.replaced", path) >= (int)sizeof(displaced))
		return VOLUME_ERR_IO;

	/* A staging tree left by an interrupted earlier attempt is debris,
	 * not state: remove it rather than copying into it, or its contents
	 * would survive into the result. */
	persist_remove_tree(staging);
	if (cix_btrfs_subvol_create_or_dir(staging) != 0)
		return VOLUME_ERR_IO;
	if (treecopy_recursive(path, staging) != 0) {
		cix_btrfs_subvol_delete_or_rmtree(staging);
		return VOLUME_ERR_COPY_FAILED;
	}

	/*
	 * The swap. Two renames rather than one, so the volume's own path
	 * never names nothing: if the second fails the first is put back,
	 * and the volume is still exactly where it was.
	 */
	if (rename(path, displaced) != 0) {
		cix_btrfs_subvol_delete_or_rmtree(staging);
		return VOLUME_ERR_IO;
	}
	if (rename(staging, path) != 0) {
		rename(displaced, path);
		cix_btrfs_subvol_delete_or_rmtree(staging);
		return VOLUME_ERR_IO;
	}

	/*
	 * Only now is the old copy removable, and its removal is not
	 * allowed to fail the operation: the volume is already correct and
	 * complete at its own path. The cost of a failure here is disk
	 * space left behind, which is a far better failure than data that
	 * is gone -- the same trade volume_migrate() makes.
	 */
	persist_remove_tree(displaced);
	return VOLUME_OK;
}

enum volume_running_mode volume_running_mode_parse(const char *s)
{
	if (s == NULL)
		return VOLUME_RUNNING_REFUSE;
	if (strcmp(s, "pause") == 0)
		return VOLUME_RUNNING_PAUSE;
	if (strcmp(s, "allow") == 0)
		return VOLUME_RUNNING_ALLOW;
	return VOLUME_RUNNING_REFUSE;
}

const char *volume_running_mode_name(enum volume_running_mode m)
{
	switch (m) {
	case VOLUME_RUNNING_PAUSE:
		return "pause";
	case VOLUME_RUNNING_ALLOW:
		return "allow";
	default:
		return "refuse";
	}
}

enum volume_error volume_set_backup_policy(const char *name, int enabled, int retain,
                                          enum volume_running_mode while_running)
{
	struct volume *v = volume_find(name);

	if (v == NULL)
		return VOLUME_ERR_NOT_FOUND;
	/* ADR-0390: an adopted volume is never snapshotted (a restore
	 * would empty it first); turning backups off is always allowed. */
	if (v->adopted && enabled)
		return VOLUME_ERR_ADOPTED;
	v->backup_enabled = enabled ? 1 : 0;
	v->backup_while_running = while_running;
	if (retain > 0)
		v->backup_retain = retain;
	if (save_state() != 0)
		return VOLUME_ERR_PERSIST_FAILED;
	return VOLUME_OK;
}

void volume_note_backup_taken(const char *name, time_t when)
{
	struct volume *v = volume_find(name);

	if (v == NULL)
		return;
	v->backup_last_at = when;
	/* Persisted deliberately: without it a daemon restart would make
	 * every opted-in volume look overdue and re-snapshot the lot. */
	save_state();
}

enum volume_error volume_set_quota(const char *name, long long quota_bytes)
{
	struct volume *v = volume_find(name);

	if (v == NULL)
		return VOLUME_ERR_NOT_FOUND;
	/* ADR-0390: an adopted volume's data is never changed by Cix. */
	if (v->adopted)
		return VOLUME_ERR_ADOPTED;
	if (quota_bytes < 0)
		return VOLUME_ERR_INVALID_NAME;
	v->quota_bytes = quota_bytes;
	if (save_state() != 0)
		return VOLUME_ERR_PERSIST_FAILED;
	return VOLUME_OK;
}
