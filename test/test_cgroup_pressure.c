/*
 * cgroup_read_pressure(): a pressure value that is not known is reported
 * as not known, never as 0.
 *
 * Before, a file that could not be read left *out zeroed and said nothing,
 * so a kernel without CONFIG_PSI (every cpu.pressure/io.pressure/
 * memory.pressure absent) read as "nothing ever waited" for the host and
 * for every container, including one held at its CPU limit for hours.
 *
 * The reader is run on a directory of ordinary files that stand in for a
 * cgroup, so this needs neither PSI nor a cgroup.
 */
#include "container.h"
#include "pressure_json.h"

#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int g_ok = 1;

static void fail(const char *what)
{
	fprintf(stderr, "FAIL: %s\n", what);
	g_ok = 0;
}

static void put(const char *dir, const char *name, const char *text)
{
	char path[PATH_MAX];
	FILE *f;

	snprintf(path, sizeof(path), "%s/%s", dir, name);
	f = fopen(path, "w");
	if (f == NULL || fputs(text, f) == EOF) {
		fail("could not write a stand-in pressure file");
		return;
	}
	fclose(f);
}

static void check_json(const struct cgroup_pressure *p, int some, int full)
{
	struct json_writer w;
	struct json_value *root;
	const struct json_value *pressure, *line, *value;

	jw_init(&w);
	jw_obj_open(&w);
	write_pressure_field(&w, p);
	jw_obj_close(&w);
	root = json_parse(w.buf, w.len);
	jw_free(&w);
	if (!root || root->type != JSON_OBJECT) {
		fail("pressure writer did not produce an object");
		json_free(root);
		return;
	}
	pressure = json_object_get(root, "pressure");
	if (!some) {
		if (pressure)
			fail("unknown pressure must be absent from JSON");
	} else {
		line = json_object_get(pressure, "some");
		value = json_object_get(line, "total_usec");
		if (!value || value->type != JSON_NUMBER || json_as_number(value) != p->some_total)
			fail("measured some total missing or wrong in JSON");
		line = json_object_get(pressure, "full");
		if (!full && line)
			fail("unknown full must be absent from JSON");
		if (full) {
			value = json_object_get(line, "total_usec");
			if (!value || value->type != JSON_NUMBER || json_as_number(value) != p->full_total)
				fail("measured full total missing or wrong in JSON");
		}
	}
	json_free(root);
}

int main(void)
{
	char dir[] = "/tmp/cix-psi-XXXXXX";
	char path[PATH_MAX];
	struct cgroup_pressure p;
	int fd;
	size_t i;
	static const char *invalid[] = {
		"some\n",
		"some avg10=0 avg60=0 avg300=0\n",
		"some avg10=bad avg60=0 avg300=0 total=0\n",
		"some avg10=0 avg60=0 avg300=0 total=42x\n",
		"some avg10=0 avg60=0 avg300=0 total=\n",
	};

	if (mkdtemp(dir) == NULL) {
		perror("mkdtemp");
		return 1;
	}
	fd = open(dir, O_PATH | O_DIRECTORY);
	if (fd < 0) {
		perror("open");
		return 1;
	}

	/* 1. No file at all (a kernel without PSI): not known, not 0. */
	memset(&p, 0x55, sizeof(p));
	if (cgroup_read_pressure(fd, "cpu.pressure", &p) != -1)
		fail("a missing pressure file must return -1");
	if (p.known != 0)
		fail("a missing pressure file must leave known == 0");
	check_json(&p, 0, 0);

	/* 2. A file without a "some" line holds no value either. */
	put(dir, "empty.pressure", "");
	if (cgroup_read_pressure(fd, "empty.pressure", &p) != -1 || p.known != 0)
		fail("an empty pressure file must be not known");

	/* 3. A real file: known, and its values, however small, are read. */
	put(dir, "cpu.pressure",
	    "some avg10=12.50 avg60=3.25 avg300=0.75 total=987654\n"
	    "full avg10=0.00 avg60=0.00 avg300=0.00 total=0\n");
	if (cgroup_read_pressure(fd, "cpu.pressure", &p) != 0 || !p.known)
		fail("a readable pressure file must be known");
	if (p.some_avg10 != 12.5 || p.some_avg60 != 3.25 || p.some_avg300 != 0.75 || p.some_total != 987654)
		fail("some line was not read as written");
	check_json(&p, 1, 1);

	/* 4. A genuine all-zero reading is known: 0 is a measurement. */
	put(dir, "io.pressure",
	    "some avg10=0.00 avg60=0.00 avg300=0.00 total=0\n"
	    "full avg10=0.00 avg60=0.00 avg300=0.00 total=0\n");
	if (cgroup_read_pressure(fd, "io.pressure", &p) != 0 || !p.known)
		fail("a real zero reading must be known");

	check_json(&p, 1, 1);

	/* A valid some line survives a missing or malformed full line. */
	put(dir, "cpu.pressure", "some avg10=1.00 avg60=0.50 avg300=0.25 total=42\n");
	if (cgroup_read_pressure(fd, "cpu.pressure", &p) || !p.known || p.some_total != 42)
		fail("some alone must be preserved");
	check_json(&p, 1, 0);
	put(dir, "cpu.pressure",
	    "some avg10=1.00 avg60=0.50 avg300=0.25 total=42\n"
	    "full avg10=0 avg60=0 avg300=0 total=bad\n");
	if (cgroup_read_pressure(fd, "cpu.pressure", &p) || !p.known || p.some_total != 42)
		fail("bad full must not discard some");
	check_json(&p, 1, 0);

	for (i = 0; i < sizeof(invalid) / sizeof(invalid[0]); i++) {
		put(dir, "cpu.pressure", invalid[i]);
		if (cgroup_read_pressure(fd, "cpu.pressure", &p) != -1 || p.known)
			fail("incomplete or malformed some was accepted");
		check_json(&p, 0, 0);
	}

	close(fd);
	snprintf(path, sizeof(path), "%s/cpu.pressure", dir);
	unlink(path);
	snprintf(path, sizeof(path), "%s/io.pressure", dir);
	unlink(path);
	snprintf(path, sizeof(path), "%s/empty.pressure", dir);
	unlink(path);
	rmdir(dir);

	printf("CGROUP PRESSURE RESULT: %s\n", g_ok ? "PASS" : "FAIL");
	return g_ok ? 0 : 1;
}
