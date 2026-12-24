#ifndef VOLUMEBACKUP_H
#define VOLUMEBACKUP_H

#include "json.h"
#include "volume.h"

#include <limits.h>
#include <time.h>

/*
 * Scheduled snapshots of a volume's CONTENTS (issue #96).
 *
 * The platform backup bundle (ADR-0033) deliberately carries
 * configuration only -- container definitions, networks, DNS, the
 * volume registry -- and never workload data, on the same reasoning
 * that keeps image content out of it. That boundary still stands. But
 * it left volumes with no recovery story at all: a volume exists
 * precisely because its contents should outlive the container that
 * wrote them, and "whatever you arranged yourself outside Cix" was
 * the only answer available, with no way to arrange anything inside it
 * either, since a volume is a host directory no container can reach.
 *
 * This is the answer, deliberately narrow:
 *
 * - **Opt-in per volume.** Nothing is copied unless someone asked. A
 *   volume holding a scratch build tree should not be snapshotted
 *   hourly just because it exists.
 * - **Owned by the volume, not the container.** A volume is the thing
 *   with data; a container merely mounts one, and two containers can
 *   mount the same volume. Hanging the policy on the container would
 *   mean two policies over one set of bytes, and would still exclude a
 *   container's own overlay, which is ephemeral by design. A container
 *   page shows the backups of the volumes it mounts, derived -- the
 *   same way it already shows which volumes those are.
 * - **One global schedule** -- which, since ADR-0257, is an actual
 *   schedule (`GET /v1/schedules`) rather than an interval of its own,
 *   with per-volume retention. N independent timers is N ways for a
 *   schedule to be quietly wrong.
 * - **Onto a disk carrying the `backup` role**, the same role the
 *   configuration snapshots already use -- one answer to "where do
 *   backups go", not two.
 */

/* A volume that never says otherwise keeps this many snapshots. Seven
 * is a week of dailies at the default interval, which is the shape most
 * people mean by "keep some history" without being asked. */
#define VOLUMEBACKUP_DEFAULT_RETAIN 7
#define VOLUMEBACKUP_MAX_RETAIN 365
#define VOLUMEBACKUP_MAX_SNAPSHOTS 512
/* "YYYYmmddTHHMMSSZ" -- deliberately lexicographically sortable, which
 * is what makes retention a plain sort-and-trim rather than a date
 * parse. */
#define VOLUMEBACKUP_STAMP_MAX 24

enum volumebackup_error {
	VOLUMEBACKUP_OK = 0,
	VOLUMEBACKUP_ERR_NOT_FOUND,
	VOLUMEBACKUP_ERR_DISABLED,
	VOLUMEBACKUP_ERR_NO_DISK,
	VOLUMEBACKUP_ERR_DISK_NOT_READY,
	VOLUMEBACKUP_ERR_IN_USE_RUNNING,
	VOLUMEBACKUP_ERR_NO_SUCH_SNAPSHOT,
	VOLUMEBACKUP_ERR_COPY_FAILED,
	VOLUMEBACKUP_ERR_PERSIST_FAILED,
	VOLUMEBACKUP_ERR_INVALID,
	/* ADR-0390: an adopted volume is never snapshotted or restored. */
	VOLUMEBACKUP_ERR_ADOPTED,
	/* #836: another backup, restore or removal is under way; one at a time. */
	VOLUMEBACKUP_ERR_BUSY
};

struct volumebackup_snapshot {
	char stamp[VOLUMEBACKUP_STAMP_MAX];
	unsigned long long bytes;
};

/* Loads the global schedule from state_path. */
int volumebackup_init(const char *state_path);
void volumebackup_repoint(const char *new_state_path);

/* The global schedule: whether the sweep runs at all, how often, and
 * which backup-role disk it writes to. Per-volume opt-in and retention
 * live on the volume itself (volume.h). */
int volumebackup_enabled(void);
/*
 * ADR-0257: read once at init from an older config file, for the
 * one-time migration that turns it into a schedule. WHEN the sweep runs
 * is a schedule now; this config says only where snapshots go and
 * whether the sweep is on.
 */
int volumebackup_legacy_interval_hours(void);
void volumebackup_clear_legacy_interval(void);
/* #745: follow the configured disk to its filesystem's current name, and save
 * if that or its UUID changed. Called from the loop after each disk snapshot. */
void volumebackup_follow_and_save(void);
const char *volumebackup_disk(void);
enum volumebackup_error volumebackup_set(const char *disk_name, int enabled);
void volumebackup_write_config_json(struct json_writer *w);

/* Every snapshot of volume_name, newest first. Returns the count. */
int volumebackup_list(const char *volume_name, struct volumebackup_snapshot *out, int cap);
void volumebackup_write_list_json(struct json_writer *w, const char *volume_name);

struct volumebackup_job; /* below */

/*
 * Callbacks the caller supplies so this module needs no knowledge of
 * the registry or of container definitions.
 *
 * is_running: does any running container mount the volume.
 * is_writable: does any that is running and not paused.
 * set_paused freezes EVERY running container mounting the volume, or
 * thaws the ones its own last call froze, and returns how many it acted
 * on, or -1 on failure. All of them, not just one: any container with
 * the volume mounted could be writing, so freezing a subset would leave
 * the copy exposed to the rest.
 */
struct volumebackup_hooks {
	int (*is_running)(const char *volume_name);
	int (*is_writable)(const char *volume_name);
	int (*set_paused)(const char *volume_name, int freeze);
	/* A move whose copy has ended: record it, or undo it. 0, or -1 with
	 * the reason in err. */
	int (*moved)(const struct volumebackup_job *job, int copied, char *err, size_t err_size);
};

/*
 * A backup, a restore or a removal costs as long as the volume is big,
 * so its copying and deleting run in a helper child (#836). Before that
 * the daily sweep held the event loop 111,771 ms for five volumes
 * (2026-12-23). One job is three steps, one job at a time:
 *
 *   begin   in the daemon: the checks, and the pause. It changes nothing
 *           on a refusal. After VOLUMEBACKUP_OK the job must be ended,
 *           by finish or abort, or its containers stay paused.
 *   run     in the child: the copy or the removal, and nothing else.
 *   finish  in the daemon, when the child has ended: the thaw, the
 *           snapshot's name, the record. *again asks for one more run
 *           and finish of the same job: the oldest snapshots, removed
 *           once the new one is kept.
 */
enum volumebackup_job_kind {
	VOLUMEBACKUP_JOB_TAKE,
	VOLUMEBACKUP_JOB_TRIM, /* what a finished take becomes */
	VOLUMEBACKUP_JOB_RESTORE,
	VOLUMEBACKUP_JOB_DELETE,
	/* #837: the same worker for a volume's other whole-tree work */
	VOLUMEBACKUP_JOB_MOVE,
	VOLUMEBACKUP_JOB_OWNER
};

struct volumebackup_job {
	enum volumebackup_job_kind kind;
	char volume[VOLUME_NAME_MAX];
	char data[PATH_MAX]; /* the volume's own directory */
	char dir[PATH_MAX];  /* its snapshots' directory on the backup disk */
	char stamp[VOLUMEBACKUP_STAMP_MAX];
	int retain;
	int quiet;  /* a take whose copy no running container may write during */
	int paused; /* begin froze the containers; finish or abort thaws them */
	struct volume_move move; /* MOVE */
	int uid, gid;            /* OWNER, -1 to leave one alone */
	/* Why the child failed. The job is in memory the two share
	 * (volbackup_park()), so what the child writes here is read back. */
	char error[256];
};

/*
 * Refuses while a container mounting the volume is running, unless its
 * policy says to pause it or to copy anyway: a tree copied out from
 * under a live writer is a snapshot of a half-written state, which is
 * worse than no snapshot because it looks like one.
 */
enum volumebackup_error volumebackup_begin_take(const char *volume_name,
                                                const struct volumebackup_hooks *hooks,
                                                struct volumebackup_job *job);
/*
 * Replaces the volume's contents with the named snapshot. Destructive,
 * and refused while a container mounting it is running whatever its
 * policy says, since swapping the data underneath a live process is a
 * silent split-brain rather than an error.
 */
enum volumebackup_error volumebackup_begin_restore(const char *volume_name, const char *stamp,
                                                   const struct volumebackup_hooks *hooks,
                                                   struct volumebackup_job *job);
enum volumebackup_error volumebackup_begin_delete(const char *volume_name, const char *stamp,
                                                  struct volumebackup_job *job);
/*
 * A move or a change of owner of everything in a volume, whose checks the
 * caller has made and whose fields it fills in. Refused only while another
 * job runs. With holds, no container may start on the volume meanwhile.
 */
enum volumebackup_error volumebackup_begin_work(const char *volume_name,
                                                enum volumebackup_job_kind kind, int holds,
                                                struct volumebackup_job *job);
int volumebackup_job_run(struct volumebackup_job *job);
enum volumebackup_error volumebackup_job_finish(struct volumebackup_job *job, int child_ok,
                                                const struct volumebackup_hooks *hooks,
                                                int *again);
/* The child could not be started. */
void volumebackup_job_abort(struct volumebackup_job *job, const struct volumebackup_hooks *hooks);

/* The volume a job is working on, or NULL. */
const char *volumebackup_busy_volume(void);
/* May no container start on this volume now: it is being moved, a restore
 * is replacing its contents, or a copy that must see no writer is reading
 * them. */
int volumebackup_holds(const char *volume_name);
/* Why the last job that failed did. */
const char *volumebackup_last_error(void);

/* The volumes a scheduled sweep backs up, into names. Returns the count. */
int volumebackup_sweep_names(char names[][VOLUME_NAME_MAX], int cap,
                             const struct volumebackup_hooks *hooks);

/* Outcome of the most recent attempt for one volume, for the API. */
void volumebackup_write_status_json(struct json_writer *w, const char *volume_name);

#endif /* VOLUMEBACKUP_H */
