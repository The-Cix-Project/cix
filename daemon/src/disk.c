#include "disk.h"

#include "partlabel.h"
#include "diskpart.h"

#include "diskrole.h"
#include "linux_compat.h"

#include <fcntl.h>

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/statvfs.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

/* #797: the number encodes the size, so check both (linux_compat.h). */
_Static_assert(sizeof(struct cix_btrfs_ioctl_fs_info_args) == 1024, "btrfs fs_info_args size");
_Static_assert(sizeof(struct cix_btrfs_ioctl_dev_info_args) == 4096, "btrfs dev_info_args size");
_Static_assert(sizeof(struct cix_btrfs_ioctl_get_dev_stats) == 1032, "btrfs get_dev_stats size");
_Static_assert(CIX_BTRFS_IOC_FS_INFO == _IOR(0x94, 31, struct cix_btrfs_ioctl_fs_info_args),
               "BTRFS_IOC_FS_INFO number");
_Static_assert(CIX_BTRFS_IOC_DEV_INFO == _IOWR(0x94, 30, struct cix_btrfs_ioctl_dev_info_args),
               "BTRFS_IOC_DEV_INFO number");
_Static_assert(CIX_BTRFS_IOC_GET_DEV_STATS ==
                   _IOWR(0x94, 52, struct cix_btrfs_ioctl_get_dev_stats),
               "BTRFS_IOC_GET_DEV_STATS number");
/* ADR-0424 */
_Static_assert(sizeof(struct cix_btrfs_scrub_progress) == 120, "btrfs scrub_progress size");
_Static_assert(sizeof(struct cix_btrfs_ioctl_scrub_args) == 1024, "btrfs scrub_args size");
_Static_assert(CIX_BTRFS_IOC_SCRUB == _IOWR(0x94, 27, struct cix_btrfs_ioctl_scrub_args),
               "BTRFS_IOC_SCRUB number");
_Static_assert(CIX_BTRFS_IOC_SCRUB_CANCEL == _IO(0x94, 28), "BTRFS_IOC_SCRUB_CANCEL number");
_Static_assert(CIX_BTRFS_IOC_SCRUB_PROGRESS ==
                   _IOWR(0x94, 29, struct cix_btrfs_ioctl_scrub_args),
               "BTRFS_IOC_SCRUB_PROGRESS number");

#define SYS_BLOCK_DIR "/sys/class/block"

/* Same small helper device.c's own read_sysfs_attr() is, duplicated
 * rather than shared across modules with no other coupling -- this
 * project's own established precedent (each device-class module reads
 * its own sysfs attributes directly, see device.c/devicemap.c). */
static int read_sysfs_attr(const char *path, char *out, size_t out_size)
{
	FILE *f;
	size_t n;

	out[0] = '\0';
	f = fopen(path, "r");
	if (f == NULL)
		return -1;
	if (fgets(out, (int)out_size, f) == NULL) {
		fclose(f);
		out[0] = '\0';
		return -1;
	}
	fclose(f);
	n = strlen(out);
	while (n > 0 && (out[n - 1] == '\n' || out[n - 1] == '\r' || out[n - 1] == ' '))
		out[--n] = '\0';
	return 0;
}

static int sysfs_path_exists(const char *path)
{
	struct stat st;

	return stat(path, &st) == 0;
}

/*
 * Maps a partition device name (e.g. "vda5", "sda1", "nvme0n1p3") back
 * to its parent whole-disk name ("vda", "sda", "nvme0n1"). Strips a
 * trailing run of digits, then -- only for the nvme-style "pN" suffix
 * convention -- also strips a trailing 'p'. A name with no trailing
 * digits at all (already a whole disk) is returned unchanged.
 */
/*
 * Both of these used to be defined here. They now live in
 * partlabel.c, because the boot path needs the identical answers
 * (#305) and two copies of a GPT parser is exactly the duplication
 * this project refuses everywhere else -- one of them would have
 * drifted, and the one that matters runs as pid 1.
 */
static void disk_name_from_partition(const char *part_name, char *out, size_t out_size)
{
	partlabel_parent_name(part_name, out, out_size);
}

/*
 * Resolves os_containers_dir to its backing partition's parent whole
 * disk name via /proc/mounts -- mirrors main.c's own
 * resolve_backing_device() (longest-matching mountpoint wins), kept as
 * a separate, self-contained copy here rather than shared: the two
 * differ in what they do with the result (a quotactl(2) "special"
 * argument there, a disk name here) and in the input this module
 * genuinely has no daemon-layer state to reach for on its own (see
 * disk.h's own doc comment on the os_containers_dir parameter).
 */
static int resolve_os_disk_name(const char *os_containers_dir, char *out, size_t out_size)
{
	char real_path[PATH_MAX];
	FILE *f;
	char line[PATH_MAX * 2];
	char best_device[PATH_MAX] = "";
	size_t best_len = 0;
	const char *base;

	if (os_containers_dir == NULL || realpath(os_containers_dir, real_path) == NULL)
		return -1;

	f = fopen("/proc/mounts", "r");
	if (f == NULL)
		return -1;

	while (fgets(line, sizeof(line), f) != NULL) {
		char device[PATH_MAX];
		char mountpoint[PATH_MAX];
		size_t mp_len;

		if (sscanf(line, "%4095s %4095s", device, mountpoint) != 2)
			continue;
		mp_len = strlen(mountpoint);
		if (strncmp(real_path, mountpoint, mp_len) != 0)
			continue;
		if (real_path[mp_len] != '\0' && real_path[mp_len] != '/')
			continue;
		if (mp_len < best_len)
			continue;
		best_len = mp_len;
		snprintf(best_device, sizeof(best_device), "%s", device);
	}
	fclose(f);

	if (best_device[0] == '\0')
		return -1;

	base = strrchr(best_device, '/');
	base = (base != NULL) ? base + 1 : best_device;
	disk_name_from_partition(base, out, out_size);
	return 0;
}

/*
 * ADR-0142: fills in e's own I/O counters from /sys/block/<name>/stat
 * -- a fixed-format line of whitespace-separated integers (see
 * Documentation/admin-guide/iostats.rst upstream); this project only
 * ever reads fields 1 (reads completed), 3 (sectors read), 5 (writes
 * completed), 7 (sectors written), and 10 (time spent doing I/Os, ms).
 * Leaves every field 0 (already the case, out is always memset by the
 * caller) if the file can't be read or doesn't parse -- never fatal to
 * the rest of disk_enumerate().
 */
static void fill_io_stats(struct discovered_disk *e)
{
	char path[PATH_MAX];
	FILE *f;
	unsigned long long f1, f2, f3, f4, f5, f6, f7, f8, f9, f10;

	snprintf(path, sizeof(path), "%s/%s/stat", SYS_BLOCK_DIR, e->name);
	f = fopen(path, "r");
	if (f == NULL)
		return;
	if (fscanf(f, "%llu %llu %llu %llu %llu %llu %llu %llu %llu %llu", &f1, &f2, &f3, &f4, &f5, &f6,
	           &f7, &f8, &f9, &f10) == 10) {
		e->reads_completed = f1;
		e->sectors_read = f3;
		e->writes_completed = f5;
		e->sectors_written = f7;
		e->io_time_ms = f10;
	}
	fclose(f);
}

/*
 * ADR-0142: real statvfs(2) capacity for e's own mount_path -- caller's
 * responsibility to only call this once e->mounted is already known
 * true (fill_mount_status() below runs first). Leaves both fields 0, and returns -1,
 * on any statvfs(2) failure -- never fatal.
 */
static int fill_capacity(struct discovered_disk *e)
{
	struct statvfs st;

	if (statvfs(e->mount_path, &st) != 0)
		return -1;
	e->used_bytes = ((unsigned long long)st.f_blocks - (unsigned long long)st.f_bfree) *
	                (unsigned long long)st.f_frsize;
	e->free_bytes = (unsigned long long)st.f_bavail * (unsigned long long)st.f_frsize;
	return 0;
}

void disk_scrub_counts_from(struct disk_scrub_counts *out, const struct cix_btrfs_scrub_progress *p)
{
	out->data_bytes = p->data_bytes_scrubbed;
	out->tree_bytes = p->tree_bytes_scrubbed;
	out->read_errors = p->read_errors;
	out->csum_errors = p->csum_errors;
	out->verify_errors = p->verify_errors;
	out->super_errors = p->super_errors;
	out->uncorrectable_errors = p->uncorrectable_errors;
	out->corrected_errors = p->corrected_errors;
	out->unverified_errors = p->unverified_errors;
}

/*
 * #797: this device's btrfs error counters, for a mounted btrfs device
 * only, in the probe (ADR-0377: called only from disk_enumerate_probe(),
 * which runs in the disk snapshot's child). The filesystem may have
 * several devices, so the counters are the ones of the device id whose
 * path is this device, matched by device number rather than by name.
 * Flags are 0: reading never resets them. Returns 0 with all five set,
 * -1 when they could not be read (the API reports null).
 */
static int fill_btrfs_errors(struct discovered_disk *e)
{
	struct cix_btrfs_ioctl_fs_info_args fi;
	struct stat self;
	unsigned long long id;
	int fd, rc = -1;

	if (stat(e->dev_path, &self) != 0 || !S_ISBLK(self.st_mode))
		return -1;
	fd = open(e->mount_path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (fd < 0)
		return -1;
	memset(&fi, 0, sizeof(fi));
	if (ioctl(fd, CIX_BTRFS_IOC_FS_INFO, &fi) != 0)
		goto out;
	for (id = 1; id <= fi.max_id && rc != 0; id++) {
		static struct cix_btrfs_ioctl_dev_info_args di;
		struct cix_btrfs_ioctl_get_dev_stats ds;
		struct stat st;
		int k;

		memset(&di, 0, sizeof(di));
		di.devid = id;
		if (ioctl(fd, CIX_BTRFS_IOC_DEV_INFO, &di) != 0)
			continue; /* ENODEV: no device has this id */
		di.path[sizeof(di.path) - 1] = '\0';
		if (stat((const char *)di.path, &st) != 0 || !S_ISBLK(st.st_mode) ||
		    st.st_rdev != self.st_rdev)
			continue;
		memset(&ds, 0, sizeof(ds));
		ds.devid = id;
		ds.nr_items = CIX_BTRFS_DEV_STAT_VALUES_MAX;
		ds.flags = 0;
		if (ioctl(fd, CIX_BTRFS_IOC_GET_DEV_STATS, &ds) != 0 ||
		    ds.nr_items < CIX_BTRFS_DEV_STAT_VALUES_MAX)
			break;
		for (k = 0; k < CIX_BTRFS_DEV_STAT_VALUES_MAX; k++)
			e->btrfs_errors[k] = ds.values[k];
		rc = 0;
		/* ADR-0424: the device id a scrub names, and a running scrub's
		 * progress. ENOTCONN is "none running"; any other failure is the
		 * same, since the next probe looks again. */
		e->btrfs_devid = id;
		{
			static struct cix_btrfs_ioctl_scrub_args sa;

			memset(&sa, 0, sizeof(sa));
			sa.devid = id;
			if (ioctl(fd, CIX_BTRFS_IOC_SCRUB_PROGRESS, &sa) == 0) {
				e->scrub_live = 1;
				e->scrub_position = sa.progress.last_physical;
				disk_scrub_counts_from(&e->scrub_counts, &sa.progress);
			}
		}
	}
out:
	close(fd);
	return rc;
}

/*
 * One real pass over /proc/mounts (the same ground-truth source
 * resolve_os_disk_name() above already trusts), recording the first
 * mountpoint found for each entry in out[]. O(disks * mounts) with both
 * counts always small in practice (a real host has a handful of disks
 * and a few dozen mounts at most) -- not worth a hash table for this.
 *
 * Two distinct things are recorded, and conflating them was a real bug
 * (see disk.h's own `mounted` comment): the mounted device's OWN entry
 * gets mounted/mount_path, and its parent whole disk separately gets
 * has_mounted_partition. Before partitions were enumerated at all, only
 * the second existed and was stored in the first's fields, which read
 * correctly right up until ADR-0158 put partitions in out[] too.
 */
void disk_fill_mount_status_from(const char *mounts_path, struct discovered_disk *out,
                                 int count)
{
	FILE *f;
	char line[PATH_MAX * 2];

	f = fopen(mounts_path, "r");
	if (f == NULL)
		return;

	while (fgets(line, sizeof(line), f) != NULL) {
		char device[PATH_MAX];
		char mountpoint[PATH_MAX];
		char disk_name[32];
		const char *base;
		int i;

		if (sscanf(line, "%4095s %4095s", device, mountpoint) != 2)
			continue;
		base = strrchr(device, '/');
		base = (base != NULL) ? base + 1 : device;
		if (base[0] == '\0')
			continue;
		disk_name_from_partition(base, disk_name, sizeof(disk_name));
		for (i = 0; i < count; i++) {
			/* The device that is actually mounted. */
			if (!out[i].mounted && strcmp(out[i].name, base) == 0) {
				out[i].mounted = 1;
				snprintf(out[i].mount_path, sizeof(out[i].mount_path), "%s", mountpoint);
			}
			/* Its parent whole disk, when the mount is a partition --
			 * disk_name_from_partition() returns `base` unchanged for a
			 * whole-disk device, so the strcmp keeps this to the
			 * genuine parent case only. */
			if (strcmp(base, disk_name) != 0 && strcmp(out[i].name, disk_name) == 0)
				out[i].has_mounted_partition = 1;
		}
	}
	fclose(f);
}

/*
 * The real-host entry point. Split from the function above purely so a
 * test can feed it a synthetic mounts file: the attribution logic is
 * safety-critical (it gates whether a mounted partition can be deleted)
 * and had a real bug in it, but /proc/mounts cannot be arranged to order
 * inside a test, and this sandbox has no loop devices to mount anything
 * on. See test_diskpart.c.
 */
static void fill_mount_status(struct discovered_disk *out, int count)
{
	disk_fill_mount_status_from("/proc/mounts", out, count);
}

/*
 * What filesystem, if any, is on this device -- read from the device's
 * own superblock rather than from anything this daemon remembers.
 *
 * There was already a remembered fs_type (diskrole_set_fs_type(),
 * persisted), but only for disks carrying a role, so nothing could
 * answer the question for the OS layout or for a freshly-partitioned
 * disk -- which is exactly where an operator most wants it, since a
 * partition with no role and no reported filesystem reads as empty
 * whether or not it is. The device is the truth; the remembered value
 * is a cache for choosing a mount type.
 *
 * Deliberately a direct read rather than shelling out to blkid: this
 * project has just been bitten once by a compiled-in binary path that
 * was never staged into the control-plane image (issue #9's sfdisk), and
 * these magics are a handful of fixed offsets.
 *
 * Only the filesystems this platform actually produces or boots from
 * are recognised. Anything else reports "" -- honestly unknown, not
 * guessed. Opened O_RDONLY with no O_EXCL, so this is safe against a
 * device that is currently mounted and in use.
 *
 * It is the one superblock reader: the type, and for ext4 and btrfs the
 * UUID, from one open of the device. Either output may be NULL.
 * Enumeration asks for both, so a device walk opens each device once
 * (ADR-0345).
 */
static void fs_uuid_at(int fd, off_t off, char *out, size_t out_size);

static void probe_fs(const char *dev_path, char *out, size_t out_size, char *uuid,
                     size_t uuid_size)
{
	unsigned char buf[4096];
	char type_buf[16];
	int fd;

	if (out == NULL) {
		out = type_buf;
		out_size = sizeof(type_buf);
	}
	if (out_size == 0)
		return;
	out[0] = '\0';
	if (uuid != NULL && uuid_size > 0)
		uuid[0] = '\0';

	fd = open(dev_path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return; /* removable with no media (sr0), or genuinely unreadable */

	/* squashfs: "hsqs" at offset 0. */
	if (pread(fd, buf, 4, 0) == 4 && memcmp(buf, "hsqs", 4) == 0) {
		snprintf(out, out_size, "squashfs");
		close(fd);
		return;
	}
	/* FAT: the type string sits at 0x36 for FAT12/16 and 0x52 for
	 * FAT32. This is the ESP's own filesystem, so it matters here. */
	if (pread(fd, buf, 512, 0) == 512) {
		if (memcmp(buf + 0x52, "FAT32", 5) == 0 || memcmp(buf + 0x36, "FAT", 3) == 0) {
			snprintf(out, out_size, "vfat");
			close(fd);
			return;
		}
	}
	/*
	 * btrfs BEFORE ext4, and the order is load-bearing rather than
	 * stylistic. mkfs.btrfs does not zero the ext4 superblock at offset
	 * 1024, so a disk converted from ext4 to btrfs still carries a
	 * valid-looking 0xEF53 there. With ext4 checked first, every such
	 * disk was reported as ext4 forever after -- which is precisely the
	 * ADR-0207 migration path, where the answer matters most and the
	 * wrong one is most convincing.
	 *
	 * Confirmed on 192.168.15.95: sda, freshly and successfully made
	 * btrfs, reported fs_type "ext4" here while diskrole's own
	 * persisted value (written by the format that had just succeeded)
	 * correctly said btrfs.
	 *
	 * btrfs's magic sits at 0x10040, far outside anything ext4 writes,
	 * so testing it first is unambiguous in both directions: a real
	 * ext4 filesystem has nothing there, and a btrfs one is no longer
	 * shadowed by a stale signature underneath it.
	 */
	if (pread(fd, buf, 8, 0x10040) == 8 && memcmp(buf, "_BHRfS_M", 8) == 0) {
		snprintf(out, out_size, "btrfs");
		/* fsid, at +0x20 of the superblock at 0x10000. */
		if (uuid != NULL)
			fs_uuid_at(fd, 0x10000 + 0x20, uuid, uuid_size);
		close(fd);
		return;
	}
	/* ext2/3/4: magic 0xEF53 at byte 56 of the superblock, which
	 * itself starts at 1024. Reported as "ext4" -- the only ext
	 * variant this project's own mkfs ever produces, and the string
	 * mount(2) is given. */
	if (pread(fd, buf, 2, 1024 + 56) == 2 && buf[0] == 0x53 && buf[1] == 0xEF) {
		snprintf(out, out_size, "ext4");
		/* s_uuid, at +104 of the superblock at 1024. */
		if (uuid != NULL)
			fs_uuid_at(fd, 1024 + 104, uuid, uuid_size);
		close(fd);
		return;
	}
	/* swap: the signature lives at the end of the first page. */
	if (pread(fd, buf, 4096, 0) == 4096 &&
	    (memcmp(buf + 4096 - 10, "SWAPSPACE2", 10) == 0 ||
	     memcmp(buf + 4096 - 10, "SWAP-SPACE", 10) == 0)) {
		snprintf(out, out_size, "swap");
		close(fd);
		return;
	}
	close(fd);
}

/*
 * The filesystem UUID of a device, as the canonical lowercase
 * 8-4-4-4-12 string, or "" when there is nothing to read (issue #255).
 *
 * This exists because a kernel device NAME is not an identity. It is
 * assigned in probe order, so it moves when a driver set changes, when
 * a controller changes, and when a disk is added or removed. That is
 * not theoretical: adding SCSI low-level drivers to the kernel config
 * renamed this platform's scratch disk from sda to sdb, every record
 * that named it went stale at once, and the box would not boot.
 *
 * Only ext4 and btrfs are read, and deliberately so: they are the two
 * filesystems this platform puts on a role disk, and a UUID that
 * cannot be trusted to identify the thing it names is worse than
 * admitting there isn't one. vfat has a 32-bit volume id rather than a
 * UUID and squashfs has none at all; both correctly yield "", and
 * callers fall back to the recorded name.
 *
 * Offsets match disk_probe_fs_type() above, which is the point -- one
 * pair of superblock layouts described in one place. btrfs is checked
 * first for the identical reason given there: mkfs.btrfs does not zero
 * the ext4 superblock, so a converted disk still carries a convincing
 * 0xEF53 at 1024+56.
 */
static void fs_uuid_at(int fd, off_t off, char *out, size_t out_size)
{
	unsigned char sb[16];

	if (out_size < 37 || pread(fd, sb, 16, off) != 16)
		return; /* refuse to emit a truncated identifier */
	snprintf(out, out_size,
	         "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
	         sb[0], sb[1], sb[2], sb[3], sb[4], sb[5], sb[6], sb[7],
	         sb[8], sb[9], sb[10], sb[11], sb[12], sb[13], sb[14], sb[15]);
}

void disk_probe_fs_type(const char *dev_path, char *out, size_t out_size)
{
	probe_fs(dev_path, out, out_size, NULL, 0);
}

void disk_probe_fs_uuid(const char *dev_path, char *out, size_t out_size)
{
	probe_fs(dev_path, NULL, 0, out, out_size);
}


/*
 * Fills in the fields common to both a whole disk and a partition entry
 * (name/dev_path/size_bytes/io_stats) -- everything disk_enumerate()'s
 * two passes below share. model/removable/is_os_disk are set by the
 * caller afterward, since they differ (or need a parent lookup) between
 * the two passes.
 */
/* ADR-0377: the disk snapshot, once cixd has registered one. */
static disk_identity_fn g_identity_source;

void disk_set_identity_source(disk_identity_fn fn)
{
	g_identity_source = fn;
}

/* ADR-0424: cixd's scrub state, once registered. */
static disk_scrub_writer_fn g_scrub_writer;

void disk_set_scrub_writer(disk_scrub_writer_fn fn)
{
	g_scrub_writer = fn;
}

static void fill_common(struct discovered_disk *e, const char *d_name, const char *size_str,
                        int probe)
{
	memset(e, 0, sizeof(*e));
	snprintf(e->name, sizeof(e->name), "%s", d_name);
	snprintf(e->dev_path, sizeof(e->dev_path), "/dev/%s", d_name);
	if (probe) {
		probe_fs(e->dev_path, e->fs_type, sizeof(e->fs_type), e->fs_uuid,
		         sizeof(e->fs_uuid));
		e->identity_known = 1;
	}
	/* sysfs "size" is always in 512-byte sectors, regardless of the
	 * device's own real logical block size. */
	e->size_bytes = strtoull(size_str, NULL, 10) * 512ULL;
	fill_io_stats(e);
}

/*
 * Orders the enumerated set so it reads the way a person expects.
 *
 * readdir() returns whatever order the filesystem feels like, which is
 * why the OS disk's partitions came back as vda4, vda2, vda5, vda3,
 * vda1 -- arbitrary, unstable between boots, and read as a bug because
 * it looks like one.
 *
 * Whole disks sort by name, with a natural numeric comparison so dm-2
 * comes before dm-10 rather than after it. Partitions sort by
 * START SECTOR within their parent, which is their real order on the
 * disk -- the physically meaningful one, and the order that makes
 * "the free space after this partition" obvious when reading a list.
 */
static int name_compare_natural(const char *a, const char *b)
{
	while (*a != '\0' && *b != '\0') {
		if (*a >= '0' && *a <= '9' && *b >= '0' && *b <= '9') {
			unsigned long long na = strtoull(a, (char **)&a, 10);
			unsigned long long nb = strtoull(b, (char **)&b, 10);

			if (na != nb)
				return na < nb ? -1 : 1;
			continue;
		}
		if (*a != *b)
			return (unsigned char)*a < (unsigned char)*b ? -1 : 1;
		a++;
		b++;
	}
	if (*a == *b)
		return 0;
	return *a == '\0' ? -1 : 1;
}

static int disk_order_compare(const void *va, const void *vb)
{
	const struct discovered_disk *a = va;
	const struct discovered_disk *b = vb;
	int c;

	/* Group each partition with its parent, and put the parent first. */
	c = name_compare_natural(a->is_partition ? a->parent_disk : a->name,
	                         b->is_partition ? b->parent_disk : b->name);
	if (c != 0)
		return c;
	if (a->is_partition != b->is_partition)
		return a->is_partition ? 1 : -1;
	if (a->is_partition && a->start_sector != b->start_sector)
		return a->start_sector < b->start_sector ? -1 : 1;
	return name_compare_natural(a->name, b->name);
}

/*
 * The one walk. `probe` reads each device's superblock and GPT label and
 * each mounted filesystem's capacity (block I/O); without it those come
 * from the registered identity source (ADR-0377).
 */
static int enumerate(struct discovered_disk *out, int cap, const char *os_containers_dir,
                     int probe)
{
	DIR *d;
	struct dirent *ent;
	int count = 0;
	char os_disk_name[32] = "";

	resolve_os_disk_name(os_containers_dir, os_disk_name, sizeof(os_disk_name));

	/* Pass 1: whole disks only -- every partition's own is_os_disk
	 * (pass 2 below) is propagated from its parent's entry here, so
	 * every whole disk must already be in out[] before pass 2 looks
	 * any of them up; readdir() order is not guaranteed to put a
	 * parent before its own partitions. */
	d = opendir(SYS_BLOCK_DIR);
	if (d == NULL)
		return 0;

	while (count < cap && (ent = readdir(d)) != NULL) {
		char base[PATH_MAX];
		char attr_path[PATH_MAX];
		char partition_marker[PATH_MAX];
		char size_str[32];
		struct discovered_disk *e;

		if (ent->d_name[0] == '.')
			continue;

		snprintf(base, sizeof(base), "%s/%s", SYS_BLOCK_DIR, ent->d_name);

		snprintf(partition_marker, sizeof(partition_marker), "%s/partition", base);
		if (sysfs_path_exists(partition_marker))
			continue; /* handled in pass 2 below */

		snprintf(attr_path, sizeof(attr_path), "%s/size", base);
		if (read_sysfs_attr(attr_path, size_str, sizeof(size_str)) != 0)
			continue; /* not a real block device (e.g. "loop-control") */

		e = &out[count];
		fill_common(e, ent->d_name, size_str, probe);

		snprintf(attr_path, sizeof(attr_path), "%s/device/model", base);
		read_sysfs_attr(attr_path, e->model, sizeof(e->model));

		{
			char removable_str[8];

			snprintf(attr_path, sizeof(attr_path), "%s/removable", base);
			if (read_sysfs_attr(attr_path, removable_str, sizeof(removable_str)) == 0)
				e->removable = (strcmp(removable_str, "1") == 0);
		}

		if (os_disk_name[0] != '\0' && strcmp(e->name, os_disk_name) == 0)
			e->is_os_disk = 1;

		count++;
	}
	closedir(d);

	/* Pass 2: partitions -- a second, fresh directory walk (cheap;
	 * /sys/class/block has at most a few dozen entries on a real
	 * host) rather than buffering dirents from pass 1, since nothing
	 * else in this function needs to remember them. */
	d = opendir(SYS_BLOCK_DIR);
	if (d == NULL)
		return count;

	while (count < cap && (ent = readdir(d)) != NULL) {
		char base[PATH_MAX];
		char attr_path[PATH_MAX];
		char partition_marker[PATH_MAX];
		char size_str[32];
		char parent_name[32];
		struct discovered_disk *e;
		int i;

		if (ent->d_name[0] == '.')
			continue;

		snprintf(base, sizeof(base), "%s/%s", SYS_BLOCK_DIR, ent->d_name);

		snprintf(partition_marker, sizeof(partition_marker), "%s/partition", base);
		if (!sysfs_path_exists(partition_marker))
			continue; /* a whole disk -- already handled in pass 1 */

		snprintf(attr_path, sizeof(attr_path), "%s/size", base);
		if (read_sysfs_attr(attr_path, size_str, sizeof(size_str)) != 0)
			continue;

		e = &out[count];
		fill_common(e, ent->d_name, size_str, probe);
		e->is_partition = 1;
		/*
		 * Where this partition begins on its parent disk, in 512-byte
		 * sectors, straight from sysfs. Needed to tell whether a free
		 * extent is CONTIGUOUS with this partition (issue #94): free
		 * space elsewhere on the disk cannot grow it, so the total is
		 * the wrong number to reason with.
		 */
		{
			char start_str[64];

			snprintf(attr_path, sizeof(attr_path), "%s/start", base);
			if (read_sysfs_attr(attr_path, start_str, sizeof(start_str)) == 0)
				e->start_sector = strtoull(start_str, NULL, 10);
		}
		/*
		 * MUST come before the GPT-name read below, which needs it.
		 *
		 * It used to come after, and `parent_name` is declared inside
		 * this loop -- so the read below was using UNINITIALISED stack,
		 * or whatever the previous iteration happened to leave in that
		 * slot. It picked which disk's GPT to open and where the
		 * partition number started from that garbage.
		 *
		 * This survived the platform's whole life because a Cix host
		 * had exactly one partitioned disk: the leftover value was
		 * always the OS disk, so the answer was always accidentally
		 * right. It surfaced the moment a second GPT disk existed --
		 * `vda1` reported `cix-cstore` and `vdb1` reported `cix-esp`,
		 * each disk's partition 1 wearing the other's label.
		 *
		 * Reads only (O_RDONLY), so nothing was ever written to the
		 * wrong disk. But CLAUDE.md's note that a `part_label` is a
		 * late-arriving, untrustworthy attribute, and #140's decision
		 * to key protection on the partition NUMBER rather than the
		 * label, are both better founded than they knew.
		 */
		disk_name_from_partition(ent->d_name, parent_name, sizeof(parent_name));
		{
			/* The partition number is this device's own name minus its
			 * parent's, the same split disk_name_from_partition() makes
			 * in reverse (and the same "p" separator an nvme-style
			 * parent uses). */
			const char *suffix = ent->d_name + strlen(parent_name);
			char parent_dev[PATH_MAX];

			if (suffix[0] == 'p' && suffix[1] >= '0' && suffix[1] <= '9')
				suffix++;
			snprintf(parent_dev, sizeof(parent_dev), "/dev/%s", parent_name);
			if (probe)
				partlabel_read(parent_dev, (unsigned int)strtoul(suffix, NULL, 10),
				               e->part_label, sizeof(e->part_label));
		}

		snprintf(e->parent_disk, sizeof(e->parent_disk), "%s", parent_name);
		for (i = 0; i < count; i++) {
			if (strcmp(out[i].name, parent_name) == 0) {
				e->is_os_disk = out[i].is_os_disk;
				break;
			}
		}

		count++;
	}
	closedir(d);

	fill_mount_status(out, count);
	{
		long long now = (long long)time(NULL);
		int i;

		for (i = 0; i < count; i++) {
			if (probe) {
				out[i].probed_at = now;
				if (out[i].mounted)
					out[i].capacity_known = fill_capacity(&out[i]) == 0;
				if (out[i].mounted && strcmp(out[i].fs_type, "btrfs") == 0)
					out[i].btrfs_errors_known = fill_btrfs_errors(&out[i]) == 0;
			} else {
				g_identity_source(&out[i]);
			}
		}
	}
	qsort(out, (size_t)count, sizeof(out[0]), disk_order_compare);
	return count;
}

int disk_enumerate(struct discovered_disk *out, int cap, const char *os_containers_dir)
{
	return enumerate(out, cap, os_containers_dir, g_identity_source == NULL);
}

int disk_enumerate_probe(struct discovered_disk *out, int cap, const char *os_containers_dir)
{
	return enumerate(out, cap, os_containers_dir, 1);
}

int disk_identity_of(const char *name, char *fs_type, size_t fs_size, char *uuid,
                     size_t uuid_size)
{
	static struct discovered_disk disks[DISK_ENUM_MAX];
	int n = disk_enumerate(disks, DISK_ENUM_MAX, NULL);
	int i;

	if (fs_type != NULL && fs_size > 0)
		fs_type[0] = '\0';
	if (uuid != NULL && uuid_size > 0)
		uuid[0] = '\0';
	for (i = 0; i < n; i++) {
		if (name == NULL || strcmp(disks[i].name, name) != 0)
			continue;
		if (!disks[i].identity_known)
			return 0;
		if (fs_type != NULL && fs_size > 0)
			snprintf(fs_type, fs_size, "%s", disks[i].fs_type);
		if (uuid != NULL && uuid_size > 0)
			snprintf(uuid, uuid_size, "%s", disks[i].fs_uuid);
		return 1;
	}
	return -1;
}

void disk_write_json_one(const struct discovered_disk *d, struct json_writer *w)
{
	jw_obj_open(w);
	jw_key(w, "name");
	jw_str(w, d->name);
	jw_key(w, "dev_path");
	jw_str(w, d->dev_path);
	jw_key(w, "model");
	jw_str(w, d->model);
	jw_key(w, "size_bytes");
	jw_int(w, (long long)d->size_bytes);
	jw_key(w, "removable");
	jw_bool(w, d->removable);
	jw_key(w, "is_os_disk");
	jw_bool(w, d->is_os_disk);
	jw_key(w, "mounted");
	jw_bool(w, d->mounted);
	jw_key(w, "mount_path");
	jw_str(w, d->mount_path);
	/* Whole disks only, and always false for a partition. Reported
	 * because it is the reason a repartition gets refused, and an
	 * operator with no shell has no other way to see it. */
	jw_key(w, "has_mounted_partition");
	jw_bool(w, d->has_mounted_partition);
	/*
	 * Issue #90. fs_type is probed from the device itself, so it is
	 * answered for every disk and partition, role or not -- "" means
	 * no recognised filesystem, which for a partition genuinely means
	 * unformatted. role is joined here rather than leaving every client
	 * to fetch GET /diskroles and match by name itself.
	 */
	/* ADR-0377: null while the disk snapshot has no current probe of
	 * this device -- "" keeps meaning "probed, and there is none". */
	jw_key(w, "fs_type");
	if (d->identity_known)
		jw_str(w, d->fs_type);
	else
		jw_null(w);
	jw_key(w, "fs_uuid");
	if (d->identity_known)
		jw_str(w, d->fs_uuid);
	else
		jw_null(w);
	/* Partitions only: the name in the partition table, which is what
	 * whoever created it actually called it -- the fixed OS layout's
	 * own cix-esp/cix-root-a/... names, or whatever POST
	 * .../partitions was given. Write-only until now. */
	jw_key(w, "part_label");
	if (d->identity_known)
		jw_str(w, d->part_label);
	else
		jw_null(w);
	jw_key(w, "probed_at");
	if (d->probed_at > 0)
		jw_int(w, d->probed_at);
	else
		jw_null(w);
	/* Partitions only: where it starts on its parent, in 512-byte
	 * sectors. Reported because it is what tells a client whether a
	 * free extent is adjacent to this partition and can therefore grow
	 * it (issue #94) -- free space elsewhere on the disk cannot. */
	jw_key(w, "start_sector");
	jw_int(w, (long long)d->start_sector);
	jw_key(w, "role");
	{
		const char *role = diskrole_lookup(d->name);

		if (role != NULL)
			jw_str(w, role);
		else
			jw_null(w);
	}
	jw_key(w, "reads_completed");
	jw_int(w, (long long)d->reads_completed);
	jw_key(w, "writes_completed");
	jw_int(w, (long long)d->writes_completed);
	jw_key(w, "sectors_read");
	jw_int(w, (long long)d->sectors_read);
	jw_key(w, "sectors_written");
	jw_int(w, (long long)d->sectors_written);
	jw_key(w, "io_time_ms");
	jw_int(w, (long long)d->io_time_ms);
	/* A mounted filesystem whose capacity the snapshot has not read
	 * since it was mounted is null; an unmounted one is 0, as before,
	 * with `mounted` saying why. */
	jw_key(w, "used_bytes");
	if (d->mounted && !d->capacity_known)
		jw_null(w);
	else
		jw_int(w, (long long)d->used_bytes);
	jw_key(w, "free_bytes");
	if (d->mounted && !d->capacity_known)
		jw_null(w);
	else
		jw_int(w, (long long)d->free_bytes);
	/* #797: null unless the probe read them for this mount. */
	jw_key(w, "btrfs_errors");
	if (!d->btrfs_errors_known) {
		jw_null(w);
	} else {
		jw_obj_open(w);
		jw_key(w, "write");
		jw_int(w, (long long)d->btrfs_errors[CIX_BTRFS_DEV_STAT_WRITE_ERRS]);
		jw_key(w, "read");
		jw_int(w, (long long)d->btrfs_errors[CIX_BTRFS_DEV_STAT_READ_ERRS]);
		jw_key(w, "flush");
		jw_int(w, (long long)d->btrfs_errors[CIX_BTRFS_DEV_STAT_FLUSH_ERRS]);
		jw_key(w, "corruption");
		jw_int(w, (long long)d->btrfs_errors[CIX_BTRFS_DEV_STAT_CORRUPTION_ERRS]);
		jw_key(w, "generation");
		jw_int(w, (long long)d->btrfs_errors[CIX_BTRFS_DEV_STAT_GENERATION_ERRS]);
		jw_obj_close(w);
	}
	/* ADR-0424: this device's scrub, or null. */
	jw_key(w, "scrub");
	if (g_scrub_writer != NULL)
		g_scrub_writer(w, d);
	else
		jw_null(w);
	jw_key(w, "is_partition");
	jw_bool(w, d->is_partition);
	jw_key(w, "parent_disk");
	jw_str(w, d->parent_disk);
	/*
	 * Issue #140: whether this partition is structurally untouchable.
	 *
	 * Reported by the daemon rather than re-derived by each client. The
	 * dashboard was deciding what to offer from `is_os_disk` in five
	 * separate places, which made the policy a second source of truth
	 * living outside the code that enforces it -- and the issue asks
	 * for protected partitions to have "no option offered at all",
	 * which a client can only get right if it is told which they are.
	 */
	jw_key(w, "protected");
	/*
	 * diskpart_os_layout_untouchable(), not diskpart_partition_
	 * protected(): the whole OS disk is refused a role, a format and an
	 * unmount exactly like its four structural partitions are, and
	 * reporting it as unprotected made this field disagree with the
	 * rule the daemon enforces. A client that trusts the field then
	 * offers an action that can only ever 400.
	 */
	jw_bool(w, diskpart_os_layout_untouchable(d->name, d->is_os_disk, d->is_partition));
	jw_obj_close(w);
}

void disk_write_json_list(struct json_writer *w, const char *os_containers_dir)
{
	struct discovered_disk disks[DISK_ENUM_MAX];
	int n = disk_enumerate(disks, DISK_ENUM_MAX, os_containers_dir);
	int i;

	jw_arr_open(w);
	for (i = 0; i < n; i++)
		disk_write_json_one(&disks[i], w);
	jw_arr_close(w);
}
