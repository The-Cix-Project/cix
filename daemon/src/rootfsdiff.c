#include "rootfsdiff.h"
#include "container.h" /* CIX_BASELINE_DEVICES: the device nodes every container gets */

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/*
 * ADR-0421. How "differs" is decided, per type, with both sides lstat'd:
 *
 *   - a regular file differs when its size, mode or owner does, or else
 *     its bytes. A rootfs is usually a btrfs snapshot of the image
 *     version (ADR-0341), which keeps every inode as it was, number and
 *     ctime included, and any write moves the ctime; so the same inode
 *     with the same ctime is unchanged without a read. A rootfs seeded
 *     from an image version that is not a subvolume is a copy
 *     (cix_btrfs_snapshot_or_copy()), every file a new inode: measured
 *     in compile probe 904, where a ctime-only rule called every file
 *     of the image changed. Those, and a file rewritten in place, are
 *     compared byte for byte. test_rootfsdiff holds both: hard links
 *     share an inode the way a snapshot's files do, and a copy does not.
 *   - a directory differs when its own mode or owner does. Its times
 *     move whenever an entry is added or removed, which is reported as
 *     that entry, so they are not compared.
 *   - a symlink differs when its target or owner does.
 *   - anything else (a device node, a fifo, a socket) when its mode,
 *     owner or device number does.
 *
 * A name on one side only is `added` or `removed`. Everything beneath an
 * added directory is listed too, since that is what was written; a
 * removed directory is listed once. A directory on another filesystem
 * than its tree's root (a nested subvolume) is compared but not entered.
 * An entry that vanishes or cannot be opened while the walk runs is
 * skipped: the container may be writing as it is read, and the answer
 * is a reading, not a lock.
 */

struct rd_ctx {
	struct json_writer *w;
	const char *const *staged;
	size_t nstaged;
	dev_t a_dev, b_dev;
	long count;
};

/*
 * What every start makes outside cixd's staging record, the same for
 * every container: container_dev_stage_baseline()'s nodes and the
 * links it makes beside them, host-side.
 */
static const char *const g_fixed_paths[] = {
#define ROOTFSDIFF_DEV_(name, maj, min) "/dev/" name,
	CIX_BASELINE_DEVICES(ROOTFSDIFF_DEV_)
#undef ROOTFSDIFF_DEV_
#define ROOTFSDIFF_LINK_(name, target) "/dev/" name,
	CIX_BASELINE_LINKS(ROOTFSDIFF_LINK_)
#undef ROOTFSDIFF_LINK_
	/* And the directories mountns_pivot() makes to mount over. Fixed,
	 * so they need no record, and a container that has not started
	 * since its record began still has them marked (measured on dns-1,
	 * the first 0.2.57-769 read). */
#define ROOTFSDIFF_MP_(p) p,
	CIX_RUNTIME_MOUNT_POINTS(ROOTFSDIFF_MP_)
#undef ROOTFSDIFF_MP_
};

static int cmp_name(const void *a, const void *b)
{
	return strcmp(*(char *const *)a, *(char *const *)b);
}

static void free_names(char **v, size_t n)
{
	size_t i;

	for (i = 0; i < n; i++)
		free(v[i]);
	free(v);
}

/* One directory's names, sorted, without . and ..; dfd stays open. */
static int read_names(int dfd, char ***out, size_t *out_n)
{
	int fd = dup(dfd);
	DIR *d;
	struct dirent *de;
	char **v = NULL;
	size_t n = 0, cap = 0;

	if (fd < 0)
		return -1;
	d = fdopendir(fd);
	if (d == NULL) {
		close(fd);
		return -1;
	}
	while ((de = readdir(d)) != NULL) {
		if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0)
			continue;
		if (n == cap) {
			size_t ncap = cap > 0 ? cap * 2 : 32;
			char **nv = realloc(v, ncap * sizeof(*v));

			if (nv == NULL)
				goto fail;
			v = nv;
			cap = ncap;
		}
		v[n] = strdup(de->d_name);
		if (v[n] == NULL)
			goto fail;
		n++;
	}
	closedir(d);
	if (n > 1)
		qsort(v, n, sizeof(*v), cmp_name);
	*out = v;
	*out_n = n;
	return 0;
fail:
	closedir(d);
	free_names(v, n);
	return -1;
}

static const char *type_of(mode_t m)
{
	if (S_ISREG(m))
		return "file";
	if (S_ISDIR(m))
		return "dir";
	if (S_ISLNK(m))
		return "symlink";
	return "other";
}

/* below is beneath dir: "/etc/x" is beneath "/etc", "/etcx" is not. */
static int is_beneath(const char *below, const char *dir)
{
	size_t n = strlen(dir);

	return strncmp(below, dir, n) == 0 && below[n] == '/';
}

/*
 * A path is staged when cixd makes it at every start: it is in the
 * create's record, or it is a baseline device. A directory is staged
 * too when a staged path lies beneath it, since staging creates the
 * parents of what it writes.
 */
static int is_staged(const struct rd_ctx *c, const char *path, mode_t mode)
{
	size_t i, nbase = sizeof(g_fixed_paths) / sizeof(g_fixed_paths[0]);

	if (c->nstaged > 0 &&
	    bsearch(&path, c->staged, c->nstaged, sizeof(*c->staged), cmp_name) != NULL)
		return 1;
	for (i = 0; i < nbase; i++)
		if (strcmp(path, g_fixed_paths[i]) == 0)
			return 1;
	if (!S_ISDIR(mode))
		return 0;
	for (i = 0; i < c->nstaged; i++)
		if (is_beneath(c->staged[i], path))
			return 1;
	for (i = 0; i < nbase; i++)
		if (is_beneath(g_fixed_paths[i], path))
			return 1;
	return 0;
}

static void emit(struct rd_ctx *c, const char *path, const char *change, mode_t mode)
{
	jw_obj_open(c->w);
	jw_key(c->w, "path");
	jw_str(c->w, path);
	jw_key(c->w, "change");
	jw_str(c->w, change);
	jw_key(c->w, "type");
	jw_str(c->w, type_of(mode));
	jw_key(c->w, "staged");
	jw_bool(c->w, is_staged(c, path, mode));
	jw_obj_close(c->w);
	c->count++;
}

/* `dir` + "/" + `name` into out; 0 when it does not fit, which skips it. */
static int child_path(char *out, size_t out_size, const char *dir, const char *name)
{
	int n = snprintf(out, out_size, "%s/%s", dir, name);

	return n > 0 && (size_t)n < out_size;
}

static int open_dir_at(int dfd, const char *name)
{
	return openat(dfd, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
}

/* Everything beneath an added directory, as added. */
static void walk_added(struct rd_ctx *c, int dfd, const char *path)
{
	char **names = NULL;
	size_t n = 0, i;

	if (read_names(dfd, &names, &n) != 0)
		return;
	for (i = 0; i < n; i++) {
		char p[PATH_MAX];
		struct stat st;

		if (!child_path(p, sizeof(p), path, names[i]) ||
		    fstatat(dfd, names[i], &st, AT_SYMLINK_NOFOLLOW) != 0)
			continue;
		emit(c, p, "added", st.st_mode);
		if (S_ISDIR(st.st_mode) && st.st_dev == c->a_dev) {
			int sub = open_dir_at(dfd, names[i]);

			if (sub >= 0) {
				walk_added(c, sub, p);
				close(sub);
			}
		}
	}
	free_names(names, n);
}

static int links_differ(int afd, int bfd, const char *name)
{
	char ta[PATH_MAX], tb[PATH_MAX];
	ssize_t la = readlinkat(afd, name, ta, sizeof(ta));
	ssize_t lb = readlinkat(bfd, name, tb, sizeof(tb));

	return la < 0 || lb < 0 || la != lb || memcmp(ta, tb, (size_t)la) != 0;
}

/* Two regular files of equal size: do their bytes differ? An unreadable
 * side counts as different, so a doubt is reported rather than hidden. */
static int bytes_differ(int afd, int bfd, const char *name)
{
	static char ba[65536], bb[65536];
	int fa = openat(afd, name, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
	int fb = openat(bfd, name, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
	int differ = 1;

	if (fa >= 0 && fb >= 0) {
		for (;;) {
			ssize_t na = read(fa, ba, sizeof(ba)), nb, got = 0;

			if (na < 0)
				break;
			while (got < na) {
				nb = read(fb, bb + got, (size_t)(na - got));
				if (nb <= 0)
					break;
				got += nb;
			}
			if (got != na || memcmp(ba, bb, (size_t)na) != 0)
				break;
			if (na == 0) {
				differ = read(fb, bb, 1) != 0; /* both at their end */
				break;
			}
		}
	}
	if (fa >= 0)
		close(fa);
	if (fb >= 0)
		close(fb);
	return differ;
}

static int attrs_differ(int afd, int bfd, const char *name, const struct stat *a,
                        const struct stat *b)
{
	if ((a->st_mode & S_IFMT) != (b->st_mode & S_IFMT) || a->st_uid != b->st_uid ||
	    a->st_gid != b->st_gid)
		return 1;
	if (S_ISDIR(a->st_mode))
		return a->st_mode != b->st_mode;
	if (S_ISLNK(a->st_mode))
		return links_differ(afd, bfd, name);
	if (S_ISREG(a->st_mode)) {
		if (a->st_mode != b->st_mode || a->st_size != b->st_size)
			return 1;
		/* The snapshot's own inode, untouched since: no read needed. */
		if (a->st_ino == b->st_ino && a->st_ctim.tv_sec == b->st_ctim.tv_sec &&
		    a->st_ctim.tv_nsec == b->st_ctim.tv_nsec)
			return 0;
		return bytes_differ(afd, bfd, name);
	}
	return a->st_mode != b->st_mode || a->st_rdev != b->st_rdev;
}

static void walk(struct rd_ctx *c, int afd, int bfd, const char *path)
{
	char **an = NULL, **bn = NULL;
	size_t na = 0, nb = 0, i = 0, j = 0;

	if (read_names(afd, &an, &na) != 0)
		return;
	if (read_names(bfd, &bn, &nb) != 0) {
		free_names(an, na);
		return;
	}
	while (i < na || j < nb) {
		int cmp = i >= na ? 1 : j >= nb ? -1 : strcmp(an[i], bn[j]);
		const char *name = cmp <= 0 ? an[i] : bn[j];
		char p[PATH_MAX];
		struct stat sa, sb;

		if (!child_path(p, sizeof(p), path, name)) {
			if (cmp <= 0)
				i++;
			if (cmp >= 0)
				j++;
			continue;
		}
		if (cmp < 0) {
			i++;
			if (fstatat(afd, name, &sa, AT_SYMLINK_NOFOLLOW) != 0)
				continue;
			emit(c, p, "added", sa.st_mode);
			if (S_ISDIR(sa.st_mode) && sa.st_dev == c->a_dev) {
				int sub = open_dir_at(afd, name);

				if (sub >= 0) {
					walk_added(c, sub, p);
					close(sub);
				}
			}
			continue;
		}
		if (cmp > 0) {
			j++;
			if (fstatat(bfd, name, &sb, AT_SYMLINK_NOFOLLOW) == 0)
				emit(c, p, "removed", sb.st_mode);
			continue;
		}
		i++;
		j++;
		if (fstatat(afd, name, &sa, AT_SYMLINK_NOFOLLOW) != 0)
			continue;
		if (fstatat(bfd, name, &sb, AT_SYMLINK_NOFOLLOW) != 0) {
			emit(c, p, "added", sa.st_mode);
			continue;
		}
		if (attrs_differ(afd, bfd, name, &sa, &sb))
			emit(c, p, "changed", sa.st_mode);
		if (!S_ISDIR(sa.st_mode) || sa.st_dev != c->a_dev)
			continue;
		{
			int asub = open_dir_at(afd, name), bsub;

			if (asub < 0)
				continue;
			if (!S_ISDIR(sb.st_mode) || sb.st_dev != c->b_dev ||
			    (bsub = open_dir_at(bfd, name)) < 0) {
				/* Was not a directory in the image: all of it is new. */
				walk_added(c, asub, p);
				close(asub);
				continue;
			}
			walk(c, asub, bsub, p);
			close(asub);
			close(bsub);
		}
	}
	free_names(an, na);
	free_names(bn, nb);
}

long rootfsdiff_write_json(struct json_writer *w, const char *rootfs, const char *image_rootfs,
                           const char *const *staged, size_t nstaged)
{
	struct rd_ctx c;
	struct stat sa, sb;
	int afd, bfd;

	if (w == NULL || rootfs == NULL || image_rootfs == NULL)
		return -1;
	afd = open(rootfs, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (afd < 0)
		return -1;
	bfd = open(image_rootfs, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (bfd < 0) {
		close(afd);
		return -1;
	}
	if (fstat(afd, &sa) != 0 || fstat(bfd, &sb) != 0) {
		close(afd);
		close(bfd);
		return -1;
	}
	memset(&c, 0, sizeof(c));
	c.w = w;
	c.staged = staged;
	c.nstaged = staged != NULL ? nstaged : 0;
	c.a_dev = sa.st_dev;
	c.b_dev = sb.st_dev;
	walk(&c, afd, bfd, "");
	close(afd);
	close(bfd);
	return c.count;
}
