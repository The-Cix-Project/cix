/*
 * A volume's backup, restore and snapshot removal (#96, #836), as the
 * three steps cixd runs: begin and finish in the daemon, the copying in
 * a child. Here all three run in this process, on ordinary directories.
 * The disk, the volume table and the containers are this test's own.
 */
#include "volumebackup.h"

#include "disk.h"
#include "diskrole.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static char g_root[64];
static struct volume g_vol;
static int g_mounted = 1;
static int g_failures;

/* What the containers are doing, and what the hooks were asked. */
static int g_running, g_writable, g_pause_fails, g_frozen, g_thaws;

int disk_enumerate(struct discovered_disk *out, int cap, const char *os_containers_dir)
{
	(void)cap;
	(void)os_containers_dir;
	memset(&out[0], 0, sizeof(out[0]));
	snprintf(out[0].name, sizeof(out[0].name), "bk");
	out[0].mounted = g_mounted;
	snprintf(out[0].mount_path, sizeof(out[0].mount_path), "%s/disk", g_root);
	return 1;
}

int diskrole_follow_reference(char *name, size_t name_size, char *uuid, size_t uuid_size)
{
	(void)name;
	(void)name_size;
	(void)uuid;
	(void)uuid_size;
	return 0;
}

const char *diskrole_lookup_uuid(const char *disk_name)
{
	(void)disk_name;
	return NULL;
}

struct volume *volume_find(const char *name)
{
	return strcmp(name, g_vol.name) == 0 ? &g_vol : NULL;
}

int volume_list(struct volume out[], int max)
{
	(void)max;
	out[0] = g_vol;
	return 1;
}

int volume_host_path(const struct volume *v, char *out, size_t out_size)
{
	snprintf(out, out_size, "%s/volumes/%s", g_root, v->name);
	return 0;
}

void volume_note_backup_taken(const char *name, time_t when)
{
	if (strcmp(name, g_vol.name) == 0)
		g_vol.backup_last_at = when;
}

static int hook_running(const char *volume_name)
{
	(void)volume_name;
	return g_running;
}

static int hook_writable(const char *volume_name)
{
	(void)volume_name;
	return g_writable;
}

static int hook_paused(const char *volume_name, int freeze)
{
	(void)volume_name;
	if (freeze && g_pause_fails)
		return -1;
	if (!freeze)
		g_thaws++;
	g_frozen = freeze;
	return 1;
}

static const struct volumebackup_hooks g_hooks = {
	.is_running = hook_running,
	.is_writable = hook_writable,
	.set_paused = hook_paused,
};

static void expect(int cond, const char *what)
{
	if (cond)
		return;
	fprintf(stderr, "FAIL: %s\n", what);
	g_failures++;
}

static void put(const char *rel, const char *text)
{
	char path[512];
	FILE *f;

	snprintf(path, sizeof(path), "%s/%s", g_root, rel);
	f = fopen(path, "w");
	if (f == NULL || fputs(text, f) == EOF || fclose(f) != 0) {
		fprintf(stderr, "FAIL: could not write %s\n", path);
		g_failures++;
	}
}

static int has(const char *rel, const char *text)
{
	char path[512], buf[64] = {0};
	FILE *f;

	snprintf(path, sizeof(path), "%s/%s", g_root, rel);
	f = fopen(path, "r");
	if (f == NULL)
		return 0;
	if (fgets(buf, sizeof(buf), f) == NULL)
		buf[0] = '\0';
	fclose(f);
	return text == NULL || strcmp(buf, text) == 0;
}

static void make_dir(const char *rel)
{
	char path[512];

	snprintf(path, sizeof(path), "%s/%s", g_root, rel);
	if (mkdir(path, 0755) != 0) {
		fprintf(stderr, "FAIL: could not make %s\n", path);
		g_failures++;
	}
}

static int g_moved;

static int note_moved(const struct volumebackup_job *job, int copied, char *err, size_t err_size)
{
	(void)job;
	g_moved = copied;
	snprintf(err, err_size, "%s", copied ? "" : "not copied");
	return copied ? 0 : -1;
}

/* Runs a begun job to its end, the way cixd does. */
static enum volumebackup_error run(struct volumebackup_job *job, int child_ok)
{
	enum volumebackup_error e;
	int again;

	e = volumebackup_job_finish(job, volumebackup_job_run(job) == 0 && child_ok, &g_hooks,
	                            &again);
	if (again) {
		int more;

		expect(volumebackup_busy_volume() != NULL, "a take is busy until its trim has ended");
		expect(!volumebackup_holds("data"), "the trim holds no container back");
		volumebackup_job_finish(job, volumebackup_job_run(job) == 0, &g_hooks, &more);
		expect(!more, "a trim is the last step");
	}
	return e;
}

static int snapshots(struct volumebackup_snapshot *s)
{
	return volumebackup_list("data", s, VOLUMEBACKUP_MAX_SNAPSHOTS);
}

int main(void)
{
	static struct volumebackup_snapshot s[VOLUMEBACKUP_MAX_SNAPSHOTS];
	struct volumebackup_job job, second;
	char state[128], rel[256], cmd[128];
	char names[4][VOLUME_NAME_MAX];
	struct stat before, after;
	int again;
	char data[128];

	snprintf(g_root, sizeof(g_root), "/tmp/cix_volbackup_XXXXXX");
	if (mkdtemp(g_root) == NULL) {
		perror("mkdtemp");
		return 1;
	}
	make_dir("disk");
	make_dir("volumes");
	make_dir("volumes/data");
	make_dir("volumes/data/sub");
	put("volumes/data/a", "one");
	put("volumes/data/sub/b", "two");
	snprintf(g_vol.name, sizeof(g_vol.name), "data");
	g_vol.backup_enabled = 1;
	g_vol.backup_retain = 2;
	snprintf(state, sizeof(state), "%s/state.json", g_root);
	volumebackup_init(state);

	/* Nothing to write to: refused, with nothing left busy. */
	expect(volumebackup_begin_take("data", &g_hooks, &job) == VOLUMEBACKUP_ERR_NO_DISK,
	       "no backup disk is refused");
	expect(volumebackup_set("bk", 1) == VOLUMEBACKUP_OK, "the disk is set");
	g_mounted = 0;
	expect(volumebackup_begin_take("data", &g_hooks, &job) == VOLUMEBACKUP_ERR_DISK_NOT_READY,
	       "an unmounted backup disk is refused");
	g_mounted = 1;
	expect(volumebackup_begin_take("nothere", &g_hooks, &job) == VOLUMEBACKUP_ERR_NOT_FOUND,
	       "no such volume");
	expect(volumebackup_busy_volume() == NULL, "a refusal leaves nothing busy");

	/* A backup, listed only once it is whole; one job at a time. */
	expect(volumebackup_begin_take("data", &g_hooks, &job) == VOLUMEBACKUP_OK, "a take begins");
	expect(volumebackup_holds("data"), "a clean copy holds container starts back");
	expect(volumebackup_begin_take("data", &g_hooks, &second) == VOLUMEBACKUP_ERR_BUSY,
	       "a second job is refused while one runs");
	expect(volumebackup_job_run(&job) == 0, "the copy is made");
	expect(snapshots(s) == 0, "a copy still being made is not listed");
	{
		int again;

		expect(volumebackup_job_finish(&job, 1, &g_hooks, &again) == VOLUMEBACKUP_OK && again,
		       "the take ends, and asks for its trim");
		expect(volumebackup_job_run(&job) == 0, "the trim runs");
		volumebackup_job_finish(&job, 1, &g_hooks, &again);
	}
	expect(volumebackup_busy_volume() == NULL && !volumebackup_holds("data"),
	       "a finished job holds nothing");
	expect(snapshots(s) == 1, "the snapshot is listed");
	expect(g_vol.backup_last_at != 0, "the volume notes its backup");
	snprintf(rel, sizeof(rel), "disk/volume-backups/data/%s/sub/b", s[0].stamp);
	expect(has(rel, "two"), "the snapshot holds the data");

	/* A copy that failed is never listed, and the next take clears it. */
	make_dir("disk/volume-backups/data/.20200101T000000Z");
	put("disk/volume-backups/data/.20200101T000000Z/x", "half");
	expect(snapshots(s) == 1, "a leftover is not listed");
	make_dir("disk/volume-backups/data/20200102T000000Z");
	make_dir("disk/volume-backups/data/20200103T000000Z");
	snprintf(cmd, sizeof(cmd), "%s", s[0].stamp);
	do {
		expect(volumebackup_begin_take("data", &g_hooks, &job) == VOLUMEBACKUP_OK,
		       "a later take begins");
		if (strcmp(job.stamp, cmd) != 0)
			break;
		volumebackup_job_abort(&job, &g_hooks); /* the same second */
	} while (g_failures == 0);
	expect(run(&job, 1) == VOLUMEBACKUP_OK, "a later take ends");
	expect(!has("disk/volume-backups/data/.20200101T000000Z/x", NULL), "the leftover is gone");
	expect(snapshots(s) == 2, "the oldest beyond the retention are gone");
	expect(strcmp(s[1].stamp, cmd) == 0, "the newest are the ones kept");

	/* A child that failed. */
	expect(volumebackup_begin_take("data", &g_hooks, &job) == VOLUMEBACKUP_OK, "a take begins");
	snprintf(job.stamp, sizeof(job.stamp), "20990101T000000Z");
	expect(run(&job, 0) == VOLUMEBACKUP_ERR_COPY_FAILED, "a failed child fails the take");
	expect(snapshots(s) == 2, "and leaves no snapshot");
	expect(volumebackup_last_error()[0] != '\0', "and says why");
	expect(volumebackup_busy_volume() == NULL, "and leaves nothing busy");

	/* A running container, under each policy. */
	g_running = 1;
	g_writable = 1;
	g_vol.backup_while_running = VOLUME_RUNNING_REFUSE;
	expect(volumebackup_begin_take("data", &g_hooks, &job) == VOLUMEBACKUP_ERR_IN_USE_RUNNING,
	       "a running container refuses the take");
	expect(volumebackup_sweep_names(names, 4, &g_hooks) == 0, "and the sweep passes it by");
	g_vol.backup_while_running = VOLUME_RUNNING_PAUSE;
	expect(volumebackup_sweep_names(names, 4, &g_hooks) == 1 && strcmp(names[0], "data") == 0,
	       "one that may be paused is swept");
	g_pause_fails = 1;
	expect(volumebackup_begin_take("data", &g_hooks, &job) == VOLUMEBACKUP_ERR_IN_USE_RUNNING,
	       "a pause that fails refuses the take");
	expect(volumebackup_busy_volume() == NULL, "and leaves nothing busy");
	g_pause_fails = 0;

	g_thaws = 0;
	expect(volumebackup_begin_take("data", &g_hooks, &job) == VOLUMEBACKUP_OK && g_frozen,
	       "the containers are paused for the copy");
	g_writable = 0;
	snprintf(job.stamp, sizeof(job.stamp), "20990102T000000Z");
	expect(run(&job, 0) == VOLUMEBACKUP_ERR_COPY_FAILED && !g_frozen && g_thaws == 1,
	       "a failed copy still thaws them, once");
	expect(volumebackup_begin_take("data", &g_hooks, &job) == VOLUMEBACKUP_OK, "paused again");
	volumebackup_job_abort(&job, &g_hooks);
	expect(!g_frozen && volumebackup_busy_volume() == NULL, "an aborted job thaws them");
	expect(volumebackup_begin_take("data", &g_hooks, &job) == VOLUMEBACKUP_OK, "and again");
	g_writable = 1; /* an operator unpaused it during the copy */
	snprintf(job.stamp, sizeof(job.stamp), "20990103T000000Z");
	expect(run(&job, 1) == VOLUMEBACKUP_ERR_COPY_FAILED, "a copy written to meanwhile is no backup");
	expect(snapshots(s) == 2, "and is not listed");
	g_vol.backup_while_running = VOLUME_RUNNING_ALLOW;
	g_frozen = 0;
	expect(volumebackup_begin_take("data", &g_hooks, &job) == VOLUMEBACKUP_OK && !g_frozen &&
	           !volumebackup_holds("data"),
	       "a live copy pauses nothing and holds nothing back");
	snprintf(job.stamp, sizeof(job.stamp), "20990104T000000Z");
	expect(run(&job, 1) == VOLUMEBACKUP_OK, "and is a backup");

	/* A restore replaces the contents, and keeps the directory itself. */
	expect(volumebackup_begin_restore("data", "20990104T000000Z", &g_hooks, &job) ==
	           VOLUMEBACKUP_ERR_IN_USE_RUNNING,
	       "a restore is refused while a container runs, whatever the policy");
	g_running = 0;
	expect(volumebackup_begin_restore("data", "nosuch", &g_hooks, &job) ==
	           VOLUMEBACKUP_ERR_NO_SUCH_SNAPSHOT,
	       "no such snapshot");
	expect(volumebackup_begin_restore("data", "..", &g_hooks, &job) == VOLUMEBACKUP_ERR_INVALID,
	       "a name with a leading dot is no snapshot");
	put("volumes/data/a", "changed");
	put("volumes/data/new", "added");
	snprintf(data, sizeof(data), "%s/volumes/data", g_root);
	snprintf(cmd, sizeof(cmd), "%s/volumes/data/dangling", g_root);
	expect(symlink("nowhere", cmd) == 0, "a dangling link in the volume");
	expect(stat(data, &before) == 0, "stat before");
	expect(volumebackup_begin_restore("data", "20990104T000000Z", &g_hooks, &job) ==
	           VOLUMEBACKUP_OK,
	       "a restore begins");
	expect(volumebackup_holds("data"), "and holds container starts back");
	expect(run(&job, 1) == VOLUMEBACKUP_OK, "and ends");
	expect(has("volumes/data/a", "one") && has("volumes/data/sub/b", "two"),
	       "the contents are the snapshot's");
	expect(!has("volumes/data/new", NULL) && lstat(cmd, &after) != 0,
	       "and nothing else is left");
	expect(stat(data, &after) == 0 && after.st_ino == before.st_ino,
	       "the volume's own directory is the same one");
	expect(volumebackup_begin_restore("data", "20990104T000000Z", &g_hooks, &job) ==
	           VOLUMEBACKUP_OK,
	       "a restore begins");
	expect(run(&job, 0) == VOLUMEBACKUP_ERR_COPY_FAILED &&
	           strstr(volumebackup_last_error(), "incomplete") != NULL,
	       "a restore that did not finish says the volume is incomplete");

	/* Removing one. */
	expect(volumebackup_begin_delete("data", "20990104T000000Z", &job) == VOLUMEBACKUP_OK,
	       "a removal begins");
	expect(!volumebackup_holds("data"), "it holds nothing back");
	expect(run(&job, 1) == VOLUMEBACKUP_OK, "and ends");
	expect(volumebackup_begin_delete("data", "20990104T000000Z", &job) ==
	           VOLUMEBACKUP_ERR_NO_SUCH_SNAPSHOT,
	       "and the snapshot is gone");

	/* #837: a move uses the same worker, holds the volume, and says why
	 * its copy failed in the job itself. */
	{
		struct volumebackup_hooks h = g_hooks;

		h.moved = note_moved;
		expect(volumebackup_begin_work("data", VOLUMEBACKUP_JOB_MOVE, 1, &job) == VOLUMEBACKUP_OK &&
		           volumebackup_holds("data"),
		       "a move begins, and holds container starts back");
		expect(volumebackup_begin_work("data", VOLUMEBACKUP_JOB_OWNER, 0, &second) ==
		           VOLUMEBACKUP_ERR_BUSY,
		       "and nothing else begins beside it");
		snprintf(job.move.from, sizeof(job.move.from), "%s/volumes/data", g_root);
		snprintf(job.move.copy, sizeof(job.move.copy), "%s/volumes/.moving-data", g_root);
		expect(volumebackup_job_run(&job) == 0 &&
		           has("volumes/.moving-data/sub/b", "two") && has("volumes/data/sub/b", "two"),
		       "the copy is whole and the original still there");
		g_moved = -1;
		expect(volumebackup_job_finish(&job, 1, &h, &again) == VOLUMEBACKUP_OK && g_moved == 1 &&
		           volumebackup_busy_volume() == NULL,
		       "and the daemon is told it was copied");
		expect(volumebackup_begin_work("data", VOLUMEBACKUP_JOB_MOVE, 1, &job) == VOLUMEBACKUP_OK,
		       "a second move begins");
		snprintf(job.move.from, sizeof(job.move.from), "%s/volumes/nothere", g_root);
		snprintf(job.move.copy, sizeof(job.move.copy), "%s/volumes/.moving-x", g_root);
		expect(volumebackup_job_run(&job) != 0 && strstr(job.error, "nothere") != NULL,
		       "a copy that fails names what it failed on");
		expect(volumebackup_job_finish(&job, 0, &h, &again) != VOLUMEBACKUP_OK && g_moved == 0,
		       "and the daemon is told it was not copied");
	}

	g_vol.adopted = 1;
	expect(volumebackup_begin_take("data", &g_hooks, &job) == VOLUMEBACKUP_ERR_ADOPTED &&
	           volumebackup_begin_restore("data", "x", &g_hooks, &job) == VOLUMEBACKUP_ERR_ADOPTED &&
	           volumebackup_sweep_names(names, 4, &g_hooks) == 0,
	       "an adopted volume is never backed up or restored");

	snprintf(cmd, sizeof(cmd), "rm -rf %s", g_root);
	if (system(cmd) != 0)
		fprintf(stderr, "could not remove %s\n", g_root);
	printf("VOLUMEBACKUP: %s\n", g_failures == 0 ? "PASS" : "FAIL");
	return g_failures == 0 ? 0 : 1;
}
