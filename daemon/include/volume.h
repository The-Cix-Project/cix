#ifndef VOLUME_H
#define VOLUME_H

#include "json.h"

#include <limits.h>
#include <time.h>

/*
 * Persistent per-container storage (issue #88).
 *
 * Everything a container writes at runtime lives in its overlay upper
 * layer, and DELETE removes that layer outright (ADR-0106). Until this
 * existed there was no way to keep ANY container-generated data across
 * a recreate -- only the recipe's own declared files[], which are
 * re-staged identically for every instance and so cannot hold anything
 * a user or workload actually produced.
 *
 * That is a sharp edge for anything an operator lives in. The case that
 * raised it: the jump box's home directories. It has follow_rolling
 * set, so an ordinary image rebuild recreates it automatically; during
 * a single working session it was recreated about a dozen times, and
 * every shell history, dotfile and scratch note went with it, silently.
 *
 * A volume is a named directory whose lifetime is INDEPENDENT of any
 * container using it. Deleting a container never deletes its volumes --
 * that is the entire point -- so a volume has its own explicit delete,
 * which refuses while any container definition still references it
 * (rather than leaving data orphaned or silently removing data still in
 * use).
 *
 * Placed by the disk-role mechanism: a disk with the "volume-storage"
 * role. That role used to be "container-storage" and placed containers'
 * overlay storage too; ADR-0360 removed that, so a volume is the one
 * thing that puts container data on a disk, and the role is named for
 * it.
 */

#define VOLUME_MAX 64
#define VOLUME_NAME_MAX 64
/* Path inside a container that a volume is mounted at. */
#define VOLUME_MOUNT_PATH_MAX 256
#define VOLUME_DISK_NAME_MAX 64

enum volume_error {
	VOLUME_OK = 0,
	VOLUME_ERR_INVALID_NAME,
	VOLUME_ERR_DUPLICATE,
	VOLUME_ERR_FULL,
	VOLUME_ERR_NOT_FOUND,
	VOLUME_ERR_IN_USE,
	VOLUME_ERR_PERSIST_FAILED,
	VOLUME_ERR_IO,
	/*
	 * Migration's own refusals. Each is a different thing to tell an
	 * operator, so each is its own value rather than one generic
	 * "cannot migrate".
	 */
	VOLUME_ERR_TARGET_NOT_FOUND,
	VOLUME_ERR_TARGET_NOT_READY,
	VOLUME_ERR_TARGET_WRONG_ROLE,
	VOLUME_ERR_SAME_PLACE,
	VOLUME_ERR_IN_USE_RUNNING,
	VOLUME_ERR_COPY_FAILED,
	/* ADR-0390: the operation would create, empty, move, re-own,
	 * limit, snapshot or restore an adopted volume's data. */
	VOLUME_ERR_ADOPTED,
	/* ADR-0390: the disk to adopt has no known filesystem UUID, or
	 * already carries a volume adopted from it. */
	VOLUME_ERR_NO_UUID,
	/* ADR-0405: "nocow" was asked for on a filesystem that has no
	 * copy-on-write to turn off (ext4, tmpfs). */
	VOLUME_ERR_NOCOW_UNSUPPORTED,
	/* #838: the disk to adopt already holds a volume Cix created. */
	VOLUME_ERR_DISK_HAS_VOLUMES,
	/* #837: something is already where a move would put the volume */
	VOLUME_ERR_DEST_EXISTS
};

/*
 * How a backup behaves when something is using the volume. Not a
 * boolean, because "pause it and copy safely" is a genuinely different
 * answer from "copy it live and accept the mess" -- collapsing them
 * would have forced the worse one.
 */
enum volume_running_mode {
	VOLUME_RUNNING_REFUSE = 0, /* the safe default, and useless for an always-on workload */
	VOLUME_RUNNING_PAUSE,      /* freeze every mounting container for the copy, then thaw */
	VOLUME_RUNNING_ALLOW       /* copy live; crash-consistent */
};

struct volume {
	char name[VOLUME_NAME_MAX];
	/*
	 * Which disk this volume's data sits on, a disk with the
	 * volume-storage role. Empty means the default OS-disk placement.
	 */
	char disk[VOLUME_DISK_NAME_MAX];
	time_t created_at;
	/*
	 * Issue #96: per-volume backup policy. Opt-in, because a volume
	 * holding a scratch build tree should not be snapshotted just for
	 * existing, and because copying workload data is something to be
	 * asked for rather than assumed.
	 *
	 * Retention lives here rather than in the global schedule: how much
	 * history is worth keeping is a property of what the volume holds,
	 * and a database and a home directory rarely want the same answer.
	 * The interval is global, though -- N independent timers is N ways
	 * for a schedule to be quietly wrong.
	 */
	int backup_enabled;
	int backup_retain;
	/*
	 * What to do when a container mounting this volume is running at
	 * snapshot time. This single field decides whether the volume is
	 * ever actually backed up: a service container is normally
	 * `restart: always` and never stops, so REFUSE means "never", and
	 * that was the whole feature's blind spot.
	 *
	 * PAUSE is the good answer and the reason this is not a boolean.
	 * Freezing every mounting container for the copy makes the snapshot
	 * genuinely consistent rather than crash-consistent, because the
	 * cgroup freezer stops tasks at the kernel level -- unlike SIGSTOP,
	 * a process can neither ignore nor handle it. The cost is real
	 * downtime for the length of the copy, which is a trade worth
	 * stating rather than hiding.
	 */
	enum volume_running_mode backup_while_running;
	/*
	 * Issue #93: a real, kernel-enforced hard limit on this volume's
	 * own size, in bytes. 0 means unlimited.
	 *
	 * Container overlays have had one since ADR-0062; a volume had
	 * none, which made it an unbounded way to fill whatever disk it
	 * sits on -- and sharper since scheduled backups started copying
	 * volumes onto a backup disk, where an unbounded source becomes an
	 * unbounded destination too.
	 *
	 * The mechanism is the one already proven for overlays, not a
	 * second one: an ext4 project quota (or a btrfs qgroup) applied to
	 * the volume's own directory, so a write past the limit fails with
	 * EDQUOT at the filesystem level rather than being noticed later by
	 * something watching.
	 */
	long long quota_bytes;
	/* When the scheduled sweep last took one, so it can tell what is
	 * due without re-reading the snapshot store for every volume. */
	time_t backup_last_at;
	/*
	 * Issue #102: who owns the volume's own directory. -1 means "never
	 * set", which reads as root -- the same thing a volume created
	 * before this existed already is.
	 *
	 * A volume is a directory the daemon creates as root, and until now
	 * nothing could change that. A workload that does not run as root
	 * therefore could not write to its own volume, which was found the
	 * plain way: an operator logged into the jump box and their home
	 * directory -- a volume -- belonged to root.
	 *
	 * These are the numeric ids as the CONTAINER sees them, which for
	 * every container without a user namespace are the host's own ids
	 * too. For a userns container (ADR-0179, opt-in) the host-side
	 * owner is its subordinate base plus this value, and the daemon
	 * does that arithmetic at mount time rather than making an operator
	 * think about it -- see volume_owner_host_ids().
	 */
	int owner_uid;
	int owner_gid;
	/*
	 * ADR-0390, #725: an ADOPTED volume is a filesystem Cix did not
	 * make -- an operator's existing disk -- and its tree is that
	 * filesystem's root on `disk`, not <disk>/volumes/<name>. Cix never
	 * creates, empties, moves, re-owns, limits, snapshots or restores
	 * it: every such operation refuses with VOLUME_ERR_ADOPTED, and a
	 * delete forgets the record and leaves the data. `disk_uuid` is the
	 * filesystem's UUID, so the volume follows the drive whatever the
	 * kernel names it, and a volume whose filesystem is absent has no
	 * path at all (never a fallback directory in its place).
	 */
	int adopted;
	char disk_uuid[64];
	/*
	 * ADR-0405: the volume's root was given btrfs's no-copy-on-write
	 * flag at creation, while it was certainly empty, and the flag was
	 * read back before this was recorded. Everything written into the
	 * volume inherits it. Set only by volume_create(); there is no
	 * later switch, since it can only hold for files written after it.
	 */
	int nocow;
	/*
	 * #745: whether `disk` was present at the last look, in memory only:
	 * set at load, updated by volume_follow_disks(). A volume whose disk
	 * goes from present to absent is reported, and the containers
	 * mounting it are failed.
	 */
	int disk_present;
	int in_use;
};

/*
 * Loads the persisted volume list. Volumes are real directories on
 * disk; this registry is the record of which ones exist deliberately,
 * so a stray directory is never mistaken for a volume.
 */
int volume_init(const char *state_path);

/* Sets the default directory volumes live under (BASE_DIR/volumes). */
void volume_set_dir(const char *dir);
void volume_repoint(const char *new_state_path);

/*
 * Same charset rule as a container name -- a volume name becomes a real
 * directory name, so it must never be able to escape its parent or
 * collide with path syntax.
 */
int volume_name_is_valid(const char *name);

/*
 * Creates the volume's own real directory as well as its record.
 * VOLUME_ERR_DUPLICATE if one already exists by that name. With `nocow`
 * the new, empty root is given btrfs's no-copy-on-write flag first
 * (ADR-0405); VOLUME_ERR_NOCOW_UNSUPPORTED, with nothing left behind,
 * where the filesystem has no such flag.
 */
enum volume_error volume_create(const char *name, const char *disk, int nocow,
                                struct volume **out);

/*
 * ADR-0390, #725: records the existing filesystem on `disk` (a disk with
 * the volume-storage role, mounted) as volume `name`, whose tree is that
 * filesystem's root. Nothing on the disk is created or changed. Refuses
 * VOLUME_ERR_NO_UUID when the disk's filesystem UUID is not known, or
 * when another volume already adopts it.
 */
enum volume_error volume_adopt(const char *name, const char *disk, struct volume **out);

/*
 * Removes the record AND the data. Callers must establish that nothing
 * references it first (main.c checks every container definition) --
 * this is genuinely destructive and has no undo.
 */
enum volume_error volume_delete(const char *name);

struct volume *volume_find(const char *name);
int volume_list(struct volume out[], int max);

/*
 * Resolves a volume's real host directory, honouring its disk
 * placement. Returns 0 on success.
 */
int volume_host_path(const struct volume *v, char *out, size_t out_size);

/*
 * #745: after each disk snapshot install. Volumes placed on a disk follow
 * its filesystem to its current kernel name, and each whose disk went
 * from present to absent is written into `gone` (the containers mounting
 * it hold a mount of a filesystem that left). Returns how many.
 */
int volume_follow_disks(char gone[][VOLUME_NAME_MAX], int cap);

/* #745: 1 when a volume placed on a disk has no path now (the disk is
 * absent or unmounted), so a container mounting it cannot start. */
int volume_disk_missing(const struct volume *v);

void volume_write_json_one(const struct volume *v, struct json_writer *w);
void volume_write_json_list(struct json_writer *w);

/*
 * Moving a volume's data to another disk, in three steps (#837): begin and
 * finish run in the daemon, and treecopy_recursive(from, copy) between them
 * in a helper child, since it costs as long as the volume is big. After
 * VOLUME_OK from begin, finish must follow; with copied == 0 it removes
 * what was made and the volume stays where it was.
 *
 * The caller refuses it while any container that mounts this volume is
 * running: a bind mount resolves to a host path at container start, so
 * moving the data underneath a running container would leave it writing
 * to the old location with no indication anything had changed.
 */
struct volume_move {
	char from[PATH_MAX];
	char copy[PATH_MAX]; /* beside `to`, and renamed onto it once whole */
	char to[PATH_MAX];
	char disk[VOLUME_DISK_NAME_MAX];
	char disk_uuid[sizeof(((struct volume *)0)->disk_uuid)];
};

enum volume_error volume_move_begin(const char *name, const char *disk_name,
                                    struct volume_move *m);
enum volume_error volume_move_finish(const char *name, const struct volume_move *m, int copied);

/* The daemon's delete queue (rootfsdiscard.h), for a deleted volume's tree
 * and for what a move leaves behind. */
void volume_set_discard(int (*fn)(const char *name, const char *path, const char *trash_parent));

/* Calls fn for every directory such trees are set aside beneath. */
void volume_each_trash_parent(void (*fn)(const char *dir));

/*
 * Issue #96: set a volume's own backup policy. A retain of 0 means
 * "leave whatever is already set" -- the caller validates any explicit
 * value, so 0 only ever reaches here when the field was omitted, and a
 * volume that has never had one set falls back to the default when it
 * is read.
 */
enum volume_error volume_set_backup_policy(const char *name, int enabled, int retain,
                                          enum volume_running_mode while_running);

/* Parses the API's own spelling; anything unrecognised is REFUSE, the
 * safe reading of a value this daemon does not understand. */
/*
 * #364: convert an existing volume's plain directory into a btrfs
 * subvolume in place, preserving contents, so a qgroup size limit can
 * attach to it. Volumes created since #364 are born as subvolumes and
 * never need this.
 *
 * Idempotent and persists nothing: a volume already a subvolume, or not
 * on btrfs at all, returns VOLUME_OK having done nothing. A failure at
 * any step leaves the volume complete and readable at its own path.
 *
 * THE CALLER MUST HAVE ESTABLISHED THAT NO CONTAINER MOUNTING THIS
 * VOLUME IS RUNNING -- a bind mount pins the directory's inode
 * (ADR-0183), so a rename underneath a live container leaves it writing
 * into the tree this replaces. Same guard handle_volume_migrate() uses.
 */
enum volume_error volume_convert_to_subvolume(const char *name);

enum volume_running_mode volume_running_mode_parse(const char *s);
const char *volume_running_mode_name(enum volume_running_mode m);

/* Records that a scheduled snapshot was taken, so the sweep knows what
 * is due. Persisted, so a restart does not re-snapshot everything. */
void volume_note_backup_taken(const char *name, time_t when);

/*
 * Issue #93: set a volume's size limit. 0 removes it. The limit is
 * applied to the real directory by the caller (the daemon owns the
 * quota syscalls); this records the intent so it survives a restart
 * and can be re-applied after a migrate.
 */
enum volume_error volume_set_quota(const char *name, long long quota_bytes);

/*
 * Issue #102: set (or clear) a volume's owner. uid/gid of -1 clears it
 * back to root. Records the intent; applying it to the real directory
 * is volume_apply_owner()'s job, so a restart or a migrate can re-apply
 * the same answer rather than losing it.
 */
enum volume_error volume_set_owner(const char *name, int uid, int gid);

/*
 * chown()s the volume's own directory to its recorded owner, and nothing in
 * it. Rewriting everything inside too is deliberately a caller's choice
 * (treecopy_chown(), in a helper child, #837),
 * never a default: a volume that has been in use holds files whose
 * ownership an operator may have set deliberately, and rewriting those
 * without being asked is data loss of a quiet kind.
 *
 * Returns VOLUME_OK when there is nothing to do (no owner set), so a
 * caller can apply unconditionally.
 */
enum volume_error volume_apply_owner(const struct volume *v);

#endif /* VOLUME_H */
