/*
 * test_diskrole -- the storage-role table's own rules, with no block
 * device involved (#745).
 *
 * One disk has one role record. Measured on the box, 2026-12-04: GET
 * /v1/storage/roles listed sda twice with one filesystem UUID, after the
 * disk had come back once as sdb and been given its role again under
 * that name. Load keeps the first record naming a disk or a filesystem
 * and saves the list without the rest. The disk names here exist on no
 * machine, so nothing resolves to a device: the merge is decided by the
 * records alone.
 */
#include "diskrole.h"
#include "json.h"
#include "persist.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int g_failures;

static void check(int ok, const char *what)
{
	if (!ok) {
		fprintf(stderr, "FAIL: %s\n", what);
		g_failures++;
	}
}

static int count(const char *hay, const char *needle)
{
	int n = 0;
	const char *p = hay;

	while ((p = strstr(p, needle)) != NULL) {
		n++;
		p += strlen(needle);
	}
	return n;
}

int main(void)
{
	char dir[] = "/tmp/cix_test_diskrole_XXXXXX";
	char path[256];
	static const char state[] =
	    "[{\"disk_name\":\"zzrole1\",\"role\":\"volume-storage\","
	    "\"fs_uuid\":\"0b5e7a11-0000-4000-8000-00000000d1a1\",\"fs_type\":\"btrfs\"},"
	    "{\"disk_name\":\"zzrole2\",\"role\":\"volume-storage\","
	    "\"fs_uuid\":\"0B5E7A11-0000-4000-8000-00000000D1A1\",\"fs_type\":\"btrfs\"},"
	    "{\"disk_name\":\"zzrole1\",\"role\":\"backup\"},"
	    "{\"disk_name\":\"zzrole3\",\"role\":\"backup\","
	    "\"fs_uuid\":\"0b5e7a11-0000-4000-8000-00000000d1a3\",\"fs_type\":\"btrfs\"}]";
	struct json_writer w;
	char *saved = NULL;
	size_t saved_len = 0;

	if (mkdtemp(dir) == NULL) {
		perror("mkdtemp");
		return 1;
	}
	snprintf(path, sizeof(path), "%s/diskroles.json", dir);
	if (persist_atomic_write(path, state, sizeof(state) - 1) != 0) {
		fprintf(stderr, "could not write %s\n", path);
		return 1;
	}

	check(diskrole_init(path) == 0, "the role list with duplicates loads");

	jw_init(&w);
	diskrole_write_json_list(&w, NULL);
	check(count(w.buf, "\"disk_name\":\"zzrole1\"") == 1,
	      "#745: a second record naming the same disk is dropped");
	check(count(w.buf, "\"disk_name\":\"zzrole2\"") == 0,
	      "#745: a record naming the same filesystem, whatever its case, is dropped");
	check(count(w.buf, "\"disk_name\":\"zzrole3\"") == 1, "a different disk's record is kept");
	check(count(w.buf, "\"role\":\"volume-storage\"") == 1 &&
	          count(w.buf, "\"role\":\"backup\"") == 1,
	      "the kept zzrole1 record is the first one (volume-storage), not the later backup one");
	jw_free(&w);

	check(persist_read_file(path, &saved, &saved_len) == 0 && saved != NULL,
	      "the cleaned list is saved");
	if (saved != NULL) {
		check(count(saved, "\"disk_name\"") == 2, "#745: the saved list holds two records");
		free(saved);
	}

	unlink(path);
	rmdir(dir);
	if (g_failures == 0)
		printf("DISKROLE: PASS\n");
	return g_failures == 0 ? 0 : 1;
}
