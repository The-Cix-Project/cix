/*
 * ADR-0421: rootfsdiff_write_json(), the walk behind
 * GET /v1/containers/{name}/rootfs/changes.
 *
 * A container's rootfs is a btrfs snapshot of its image, whose untouched
 * files are the image's own inodes, ctime included. A hard link shares
 * an inode the same way, so a tree of hard links to the "image" stands
 * in for an unchanged snapshot here, with no root and no btrfs. The
 * daemon test holds the same rule on a real snapshot.
 */
#include "json.h"
#include "rootfsdiff.h"
#include "container.h" /* CIX_RUNTIME_MOUNT_POINTS */
#include "internal.h"  /* container_dev_stage_links() */

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int g_failed;

static void fail(const char *what)
{
	fprintf(stderr, "  FAIL: %s\n", what);
	g_failed = 1;
}

static void put(const char *base, const char *rel, const char *content)
{
	char p[4096];
	int fd;

	snprintf(p, sizeof(p), "%s%s", base, rel);
	fd = open(p, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (fd < 0 || write(fd, content, strlen(content)) != (ssize_t)strlen(content))
		fail(p);
	if (fd >= 0)
		close(fd);
}

static void dir(const char *base, const char *rel)
{
	char p[4096];

	snprintf(p, sizeof(p), "%s%s", base, rel);
	if (mkdir(p, 0755) != 0)
		fail(p);
}

static void hardlink(const char *from_base, const char *to_base, const char *rel)
{
	char a[4096], b[4096];

	snprintf(a, sizeof(a), "%s%s", from_base, rel);
	snprintf(b, sizeof(b), "%s%s", to_base, rel);
	if (link(a, b) != 0)
		fail(b);
}

static void sym(const char *base, const char *rel, const char *target)
{
	char p[4096];

	snprintf(p, sizeof(p), "%s%s", base, rel);
	if (symlink(target, p) != 0)
		fail(p);
}

static long diff(const char *ctr, const char *img, const char *const *staged, size_t n,
                 struct json_writer *w)
{
	long count;

	jw_init(w);
	jw_obj_open(w);
	jw_key(w, "changes");
	jw_arr_open(w);
	count = rootfsdiff_write_json(w, ctr, img, staged, n);
	jw_arr_close(w);
	jw_obj_close(w);
	return count;
}

/*
 * CIX_RUNTIME_MOUNT_POINTS is a copy of what mountns_pivot() makes, so it
 * is held to src/mountns.c: every mkdir("/...") there, outside a comment,
 * is in the list, and every entry is one of them. Comments are skipped
 * because the file discusses mkdir("/dev/pts", ...) in prose.
 */
static void check_mount_points_match_mountns(void)
{
	static const char *const listed[] = {
#define ROOTFSDIFF_TEST_MP_(p) p,
		CIX_RUNTIME_MOUNT_POINTS(ROOTFSDIFF_TEST_MP_)
#undef ROOTFSDIFF_TEST_MP_
	};
	size_t nlisted = sizeof(listed) / sizeof(listed[0]), i;
	int seen[sizeof(listed) / sizeof(listed[0])] = { 0 };
	FILE *f = fopen("src/mountns.c", "r");
	char line[1024];
	int found = 0;

	if (f == NULL) {
		fail("open src/mountns.c (run from the repository root)");
		return;
	}
	while (fgets(line, sizeof(line), f) != NULL) {
		const char *s = line, *p;

		while (*s == ' ' || *s == '\t')
			s++;
		if (*s == '*' || (s[0] == '/' && (s[1] == '*' || s[1] == '/')))
			continue;
		for (p = strstr(s, "mkdir(\"/"); p != NULL; p = strstr(p + 1, "mkdir(\"/")) {
			const char *b = p + 7, *e = strchr(b, '"');
			char path[256];
			int hit = 0;

			if (e == NULL || (size_t)(e - b) >= sizeof(path))
				continue;
			memcpy(path, b, (size_t)(e - b));
			path[e - b] = '\0';
			found++;
			for (i = 0; i < nlisted; i++)
				if (strcmp(listed[i], path) == 0) {
					seen[i] = 1;
					hit = 1;
				}
			if (!hit) {
				fprintf(stderr, "  src/mountns.c makes %s, which CIX_RUNTIME_MOUNT_POINTS "
				                "does not list\n",
				        path);
				fail("a mount point missing from include/container.h");
			}
		}
	}
	fclose(f);
	for (i = 0; i < nlisted; i++)
		if (!seen[i]) {
			fprintf(stderr, "  CIX_RUNTIME_MOUNT_POINTS lists %s, which src/mountns.c "
			                "does not make\n",
			        listed[i]);
			fail("a mount point listed that nothing makes");
		}
	if (found == 0)
		fail("no mkdir(\"/...\") found in src/mountns.c -- the scan is broken");
}

/*
 * The links every container's /dev has (#831), made the way a userns
 * container's are, from outside. A plain file left where a link belongs,
 * by a program that wrote to /dev/stderr before there was one, gives way
 * to it.
 */
static int baseline_links_check(void)
{
	static const char *const want[][2] = {
		{ "ptmx", "pts/ptmx" },
		{ "fd", "/proc/self/fd" },
		{ "stdin", "/proc/self/fd/0" },
		{ "stdout", "/proc/self/fd/1" },
		{ "stderr", "/proc/self/fd/2" },
	};
	char root[] = "/tmp/cix_dev_links_XXXXXX", dev[128], path[256], target[64], cmd[300];
	FILE *f;
	size_t i;
	int rc = 0;

	if (mkdtemp(root) == NULL)
		return -1;
	snprintf(dev, sizeof(dev), "%s/dev", root);
	if (mkdir(dev, 0755) != 0)
		rc = -1;
	snprintf(path, sizeof(path), "%s/dev/stderr", root);
	f = fopen(path, "w");
	if (f != NULL) {
		fputs("a message nobody read\n", f);
		fclose(f);
	}
	/* twice, as a container that keeps its rootfs is started twice */
	if (container_dev_stage_links(dev, 0) != 0 || container_dev_stage_links(dev, 0) != 0) {
		perror("container_dev_stage_links");
		rc = -1;
	}
	for (i = 0; rc == 0 && i < sizeof(want) / sizeof(want[0]); i++) {
		ssize_t n;

		snprintf(path, sizeof(path), "%s/dev/%s", root, want[i][0]);
		n = readlink(path, target, sizeof(target) - 1);
		target[n > 0 ? n : 0] = '\0';
		if (strcmp(target, want[i][1]) != 0) {
			fprintf(stderr, "/dev/%s is \"%s\", not a link to %s\n", want[i][0], target,
			        want[i][1]);
			rc = -1;
		}
	}
	snprintf(cmd, sizeof(cmd), "rm -rf %s", root);
	if (system(cmd) != 0)
		fprintf(stderr, "(could not remove %s)\n", root);
	return rc;
}

int main(void)
{
	char base[] = "/tmp/test_rootfsdiff_XXXXXX";
	char img[4200], ctr[4200], cmd[8500];
	static const char *const staged[] = { "/etc/new" };
	static const char *const want[] = {
		"{\"path\":\"/etc/gone\",\"change\":\"removed\",\"type\":\"file\",\"staged\":false}",
		"{\"path\":\"/etc/link\",\"change\":\"changed\",\"type\":\"symlink\",\"staged\":false}",
		"{\"path\":\"/etc/mod\",\"change\":\"changed\",\"type\":\"file\",\"staged\":false}",
		"{\"path\":\"/etc/new\",\"change\":\"added\",\"type\":\"file\",\"staged\":true}",
		"{\"path\":\"/etc/same\",\"change\":\"changed\",\"type\":\"file\",\"staged\":false}",
		"{\"path\":\"/newdir\",\"change\":\"added\",\"type\":\"dir\",\"staged\":false}",
		"{\"path\":\"/newdir/f\",\"change\":\"added\",\"type\":\"file\",\"staged\":false}",
		"{\"path\":\"/var\",\"change\":\"changed\",\"type\":\"dir\",\"staged\":false}",
	};
	struct json_writer w;
	const char *at;
	long count;
	size_t i;

	umask(022);
	if (baseline_links_check() != 0)
		fail("the links in a container's /dev");
	if (mkdtemp(base) == NULL) {
		perror("mkdtemp");
		return 1;
	}
	snprintf(img, sizeof(img), "%s/img", base);
	snprintf(ctr, sizeof(ctr), "%s/ctr", base);

	/* The image. */
	dir(img, "");
	dir(img, "/etc");
	dir(img, "/var");
	dir(img, "/usr");
	put(img, "/etc/keep", "k");
	put(img, "/etc/mod", "m");
	put(img, "/etc/gone", "g");
	put(img, "/usr/tool", "t");
	put(img, "/etc/same", "aa");
	sym(img, "/etc/link", "keep");
	sym(img, "/etc/samelink", "keep");

	/* The container, as a snapshot would start: the same inodes. */
	dir(ctr, "");
	dir(ctr, "/etc");
	dir(ctr, "/var");
	dir(ctr, "/usr");
	hardlink(img, ctr, "/etc/keep");
	hardlink(img, ctr, "/etc/mod");
	hardlink(img, ctr, "/etc/gone");
	put(ctr, "/usr/tool", "t"); /* a copy: a new inode, the same bytes */
	hardlink(img, ctr, "/etc/same");
	sym(ctr, "/etc/link", "keep");
	sym(ctr, "/etc/samelink", "keep");

	/* 1. Nothing written: nothing differs, symlinks compared by target. */
	count = diff(ctr, img, NULL, 0, &w);
	if (count != 0) {
		fprintf(stderr, "  %s\n", w.buf);
		fail("an unchanged tree reports changes");
	}
	jw_free(&w);

	/* 2. What a container would do. */
	{
		char p[4300];

		snprintf(p, sizeof(p), "%s/etc/mod", ctr);
		if (unlink(p) != 0)
			fail("unlink mod");
		put(ctr, "/etc/mod", "m2"); /* a rewrite: a new inode */
		snprintf(p, sizeof(p), "%s/etc/gone", ctr);
		if (unlink(p) != 0)
			fail("unlink gone");
		snprintf(p, sizeof(p), "%s/etc/link", ctr);
		if (unlink(p) != 0)
			fail("unlink link");
		sym(ctr, "/etc/link", "mod"); /* a new target */
		snprintf(p, sizeof(p), "%s/etc/same", ctr);
		if (unlink(p) != 0)
			fail("unlink same");
		put(ctr, "/etc/same", "ab"); /* the same size, other bytes */
		put(ctr, "/etc/new", "n");
		dir(ctr, "/newdir");
		put(ctr, "/newdir/f", "f");
		snprintf(p, sizeof(p), "%s/var", ctr);
		if (chmod(p, 0700) != 0) /* a directory's own mode */
			fail("chmod var");
	}
	count = diff(ctr, img, staged, 1, &w);
	if (count != (long)(sizeof(want) / sizeof(want[0]))) {
		fprintf(stderr, "  %s\n", w.buf);
		fail("the changed tree reports the wrong number of entries");
	}
	at = w.buf;
	for (i = 0; i < sizeof(want) / sizeof(want[0]); i++) {
		const char *hit = strstr(at, want[i]);

		if (hit == NULL) {
			fprintf(stderr, "  missing, or out of order: %s\n  in %s\n", want[i], w.buf);
			fail("an expected entry");
			break;
		}
		at = hit + strlen(want[i]);
	}
	/* Untouched, beside changed ones: never listed. */
	if (strstr(w.buf, "/etc/keep") != NULL || strstr(w.buf, "/usr") != NULL ||
	    strstr(w.buf, "/etc/samelink") != NULL)
		fail("an untouched path is listed");
	jw_free(&w);

	/*
	 * 2b. A directory staging created for a staged file is staged; a
	 * directory the container made is not. /cfg holds a staged file,
	 * /cfgx (a name with /cfg as its prefix) does not.
	 */
	dir(ctr, "/cfg");
	put(ctr, "/cfg/app.conf", "c");
	dir(ctr, "/cfgx");
	{
		static const char *const staged2[] = { "/cfg/app.conf", "/etc/new" };
		static const char *const want2[] = {
			"{\"path\":\"/cfg\",\"change\":\"added\",\"type\":\"dir\",\"staged\":true}",
			"{\"path\":\"/cfg/app.conf\",\"change\":\"added\",\"type\":\"file\",\"staged\":true}",
			"{\"path\":\"/cfgx\",\"change\":\"added\",\"type\":\"dir\",\"staged\":false}",
		};

		count = diff(ctr, img, staged2, 2, &w);
		at = w.buf;
		for (i = 0; i < sizeof(want2) / sizeof(want2[0]); i++) {
			const char *hit = strstr(at, want2[i]);

			if (hit == NULL) {
				fprintf(stderr, "  missing, or out of order: %s\n  in %s\n", want2[i],
				        w.buf);
				fail("a staged parent directory");
				break;
			}
			at = hit + strlen(want2[i]);
		}
		jw_free(&w);
	}

	/* 3. A root that cannot be read is an error, not an empty list. */
	{
		char missing[4300];

		snprintf(missing, sizeof(missing), "%s/nope", base);
		count = diff(missing, img, NULL, 0, &w);
		if (count != -1)
			fail("a missing root is not -1");
		jw_free(&w);
	}

	check_mount_points_match_mountns();

	snprintf(cmd, sizeof(cmd), "rm -rf '%s'", base);
	if (system(cmd) != 0)
		fprintf(stderr, "  (could not remove %s)\n", base);
	printf("ROOTFSDIFF RESULT: %s\n", g_failed ? "FAIL" : "PASS");
	return g_failed ? 1 : 0;
}
