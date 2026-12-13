#ifndef CIX_SCRUB_H
#define CIX_SCRUB_H

/*
 * ADR-0424: a btrfs device's scrub, kept per filesystem UUID and btrfs
 * device id (never per kernel name: a re-plugged disk can come back
 * under another, ADR-0409).
 *
 * This file holds the state and the decisions; main.c forks the worker
 * and the cancel, and calls these. cixd is the one writer of the state
 * file. The worker writes only its result, into a memfd, and the disk
 * snapshot's probe reads a running scrub's progress (disk.c), so
 * nothing here waits on a device from the event loop.
 */

#include "disk.h"
#include "json.h"

#include <stddef.h>

#define SCRUB_MAX 32
#define SCRUB_REASON_MAX 256

enum scrub_state {
	SCRUB_STATE_NONE = 0,
	SCRUB_STATE_RUNNING,
	SCRUB_STATE_PAUSING,    /* a pause was asked; the call has not returned */
	SCRUB_STATE_PAUSED,     /* resumes when cixd next starts, or after a switch that did not happen */
	SCRUB_STATE_CANCELLING, /* a cancel was asked; the call has not returned */
	SCRUB_STATE_FINISHED,
	SCRUB_STATE_CANCELLED,
	SCRUB_STATE_INTERRUPTED, /* its device left; an operator starts it again */
	SCRUB_STATE_FAILED,
};

struct scrub_entry {
	int used;
	char fs_uuid[DISK_FS_UUID_MAX];
	unsigned long long devid;
	char device[64]; /* the kernel name it was last seen under, for the log */
	enum scrub_state state;
	int readonly;
	long long started_at;
	long long finished_at; /* 0 while not ended */
	/* Where the current call started, or the next one starts. */
	unsigned long long start_position;
	/* The totals of every call that has ended. */
	struct disk_scrub_counts done;
	/* The current call as last seen: from the snapshot while it runs,
	 * from the worker's result when it ends. Folded into done when a
	 * call ends, or when one cut off by a reboot is resumed. */
	unsigned long long live_position;
	struct disk_scrub_counts live;
	char reason[SCRUB_REASON_MAX];
	/* Not persisted: a worker process for it exists now. */
	int worker_live;
	/* Not persisted: when the current call began, in Unix seconds. A
	 * disk snapshot probed at or before it may show the previous call,
	 * which resumed calls start exactly where it ended, so only a probe
	 * after it counts (scrub_snapshot_is_current()). */
	long long call_started_at;
};

const char *scrub_state_name(enum scrub_state s);
int scrub_state_parse(const char *name, enum scrub_state *out);
/* A call for it is in flight: running, pausing or cancelling. */
int scrub_state_in_call(enum scrub_state s);

/*
 * ADR-0424 decision 6: whether a scrub repairs, given whether the request
 * named `readonly` and what it asked, and whether the filesystem holds
 * an adopted volume (ADR-0390, never changed by Cix).
 */
enum scrub_mode {
	SCRUB_MODE_REPAIR,
	SCRUB_MODE_READONLY,
	SCRUB_MODE_REFUSE, /* repair asked on a filesystem holding an adopted volume */
};
enum scrub_mode scrub_mode_verdict(int readonly_given, int readonly, int holds_adopted);

/*
 * ADR-0424 decisions 4 and 7: the state a call's end leaves, from the
 * state cixd recorded before it (the intent), the call's result, and
 * whether the device is still present.
 */
enum scrub_state scrub_end_state(enum scrub_state intent, int rc, int err, int device_present);

void scrub_counts_add(struct disk_scrub_counts *acc, const struct disk_scrub_counts *c);

/* ---- the table ---- */
void scrub_reset(void);
struct scrub_entry *scrub_find(const char *fs_uuid, unsigned long long devid);
/* A new entry, or the existing one for the key; NULL when the table is full. */
struct scrub_entry *scrub_claim(const char *fs_uuid, unsigned long long devid);
struct scrub_entry *scrub_at(int i); /* NULL for an unused slot; i < SCRUB_MAX */
/* Index of an entry, for passing through a callback's context. */
int scrub_index_of(const struct scrub_entry *e);
int scrub_workers_live(void);

/*
 * Fold the current call into the totals and start the next call where it
 * reached: a call that ended, or one a reboot cut off.
 */
void scrub_fold_live(struct scrub_entry *e);

/* The snapshot record d describes e's current call: probed after the call
 * began, with a scrub running, not behind what e already recorded. */
int scrub_snapshot_is_current(const struct scrub_entry *e, const struct discovered_disk *d);

/* The state file: a JSON object with an "entries" array. */
char *scrub_state_json(size_t *out_len);
int scrub_state_load(const char *text, size_t len);

/*
 * The storage record's "scrub" member for this device: null when the
 * device has no known btrfs device id or was never scrubbed. Live
 * progress comes from the snapshot's fields on d.
 */
void scrub_write_json(struct json_writer *w, const struct discovered_disk *d);

/* ---- what the worker and the cancel child run ---- */

/* The worker's answer, written into a memfd for cixd to read. */
struct scrub_result {
	int rc;  /* the ioctl's return */
	int err; /* its errno when rc is -1 */
	unsigned long long position;
	struct disk_scrub_counts counts;
};

/*
 * One scrub call on the btrfs filesystem mounted at mount_path, for
 * device id devid from start. Blocks until the call returns. A call
 * refused with EINPROGRESS is a scrub left running with no process
 * watching it (a cixd that died): it is cancelled and the call made
 * once more.
 */
void scrub_call(const char *mount_path, unsigned long long devid, unsigned long long start,
                int readonly, struct scrub_result *out);

/* BTRFS_IOC_SCRUB_CANCEL: every scrub on that filesystem. 0, or errno. */
int scrub_cancel_call(const char *mount_path);

#endif
