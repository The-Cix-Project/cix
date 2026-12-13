#ifndef LINUX_COMPAT_H
#define LINUX_COMPAT_H

#include <stdint.h>
#include <sys/epoll.h>
#include <sys/syscall.h>
#include <unistd.h>

#ifndef SYS_clone3
#define SYS_clone3 435
#endif

/*
 * open_tree(2)/move_mount(2) -- the new mount API (Linux 5.2+), used to
 * bind a host directory into a RUNNING container's mount namespace
 * (issue #92 part 2).
 *
 * The obvious approach fails in a way worth recording: a forked helper
 * that setns()es into the container's mount namespace and then bind
 * mounts from /proc/self/fd/<n> does not work, because the container's
 * /proc belongs to the container's PID namespace and the helper is not
 * in it -- /proc/self simply does not resolve there. open_tree() sidesteps
 * the whole problem: it detaches a mount tree into an fd BEFORE entering
 * the namespace, and move_mount() attaches that fd afterwards, so no
 * path in the host namespace ever has to be nameable from inside the
 * container's.
 *
 * No glibc wrappers exist for either, same as pivot_root/clone3 below.
 */
#ifndef SYS_open_tree
#define SYS_open_tree 428
#endif
#ifndef SYS_move_mount
#define SYS_move_mount 429
#endif
#ifndef OPEN_TREE_CLONE
#define OPEN_TREE_CLONE 1
#endif
#ifndef MOVE_MOUNT_F_EMPTY_PATH
#define MOVE_MOUNT_F_EMPTY_PATH 0x00000004
#endif
#ifndef AT_RECURSIVE
#define AT_RECURSIVE 0x8000
#endif

static inline int cix_open_tree(int dfd, const char *path, unsigned int flags)
{
	return (int)syscall(SYS_open_tree, dfd, path, flags);
}

static inline int cix_move_mount(int from_dfd, const char *from_path, int to_dfd,
                                const char *to_path, unsigned int flags)
{
	return (int)syscall(SYS_move_mount, from_dfd, from_path, to_dfd, to_path, flags);
}

/*
 * mount_setattr(2) (ADR-0207 phase 3): applies MOUNT_ATTR_IDMAP to a
 * detached mount, presenting host-uid-0 ownership as the target
 * userns's mapped ids -- the primitive ADR-0179 proved works on plain
 * mounts (and only overlay could not use). The struct is the kernel's
 * own mount_attr, all-u64, naturally aligned -- no packing concerns.
 * The syscall takes sizeof() explicitly, so the kernel knows exactly
 * which fields this caller speaks.
 */
#ifndef SYS_mount_setattr
#define SYS_mount_setattr 442
#endif
#ifndef MOUNT_ATTR_NODEV
#define MOUNT_ATTR_NODEV 0x00000004
#endif

#ifndef MOUNT_ATTR_IDMAP
#define MOUNT_ATTR_IDMAP 0x00100000
#endif
#ifndef CIX_AT_EMPTY_PATH
#define CIX_AT_EMPTY_PATH 0x1000
#endif

struct cix_mount_attr {
	uint64_t attr_set;
	uint64_t attr_clr;
	uint64_t propagation;
	uint64_t userns_fd;
};

static inline int cix_mount_setattr(int dfd, const char *path, unsigned int flags,
                                   struct cix_mount_attr *attr)
{
	return (int)syscall(SYS_mount_setattr, dfd, path, flags, attr,
	                    sizeof(struct cix_mount_attr));
}

#ifndef SYS_pivot_root
#define SYS_pivot_root 155
#endif

#ifndef SYS_pidfd_send_signal
#define SYS_pidfd_send_signal 424
#endif

#ifndef SYS_pidfd_open
#define SYS_pidfd_open 434
#endif
/* close_range(2), Linux 5.9; the number is the same on every
 * architecture that has it (asm-generic). ADR-0424's scrub worker. */
#ifndef SYS_close_range
#define SYS_close_range 436
#endif

#ifndef SYS_bpf
#define SYS_bpf 321
#endif

/*
 * glibc declares no wrapper for clone3(2); the kernel uapi struct is
 * ABI-stable, so we declare it ourselves rather than pull in
 * <linux/sched.h>, which clashes with glibc's <sched.h> over CLONE_*
 * and struct sched_param.
 */
struct clone_args {
	uint64_t flags;
	uint64_t pidfd;
	uint64_t child_tid;
	uint64_t parent_tid;
	uint64_t exit_signal;
	uint64_t stack;
	uint64_t stack_size;
	uint64_t tls;
	uint64_t set_tid;
	uint64_t set_tid_size;
	uint64_t cgroup;
};

#ifndef CLONE_INTO_CGROUP
#define CLONE_INTO_CGROUP 0x200000000ULL
#endif

/*
 * prctl(PR_SET_MEMORY_MERGE) -- opt this process's anonymous memory into
 * KSM (issue #260). Not in this platform's glibc headers, confirmed by a
 * standalone probe that failed to compile on the name, so it is declared
 * here rather than assumed. 67 is the kernel's own value.
 *
 * The whole-process form is deliberate over madvise(MADV_MERGEABLE) per
 * mapping: a container's payload is an arbitrary program this daemon
 * does not control, so there is no per-mapping call site to add. Marking
 * the process before execve covers whatever it goes on to allocate.
 */
#ifndef PR_SET_MEMORY_MERGE
#define PR_SET_MEMORY_MERGE 67
#endif

#ifndef CLONE_NEWCGROUP
#define CLONE_NEWCGROUP 0x02000000
#endif

#ifndef CLONE_PIDFD
#define CLONE_PIDFD 0x00001000
#endif

static inline long sys_clone3(struct clone_args *args, size_t size)
{
	return syscall(SYS_clone3, args, size);
}

static inline int sys_pivot_root(const char *new_root, const char *put_old)
{
	return (int)syscall(SYS_pivot_root, new_root, put_old);
}

static inline int sys_pidfd_send_signal(int pidfd, int sig)
{
	return (int)syscall(SYS_pidfd_send_signal, pidfd, sig, NULL, 0);
}

/*
 * TCC's bundled/system header view doesn't declare pidfd_open() even
 * though glibc 2.36 on this system actually has it (confirmed: only
 * SYS_pidfd_open, the syscall number macro, resolves) -- same class
 * of gap as pivot_root/clone3, raw syscall per ADR-0002. Needed for
 * async-tracking a plain fork()'d subprocess (e.g. Phase 10's package
 * fetch step) the same non-blocking way clone3()'s CLONE_PIDFD
 * already gives containers their pidfd for free.
 */
static inline int sys_pidfd_open(pid_t pid, unsigned int flags)
{
	return (int)syscall(SYS_pidfd_open, pid, flags);
}

/*
 * glibc declares no wrapper for bpf(2), and the real kernel uapi
 * union bpf_attr (<linux/bpf.h>) isn't safe to include directly: it
 * pulls in <linux/types.h>'s __u8/__u32/__u64 family, the same class
 * of clash struct clone_args already avoids by not including
 * <linux/sched.h>. We self-declare only the two bpf_attr variants
 * this project actually uses (BPF_PROG_LOAD, BPF_PROG_ATTACH/DETACH),
 * not the kernel's full union, for the same reason struct clone_args
 * only declares the clone3(2) fields it needs.
 *
 * This is safe against a newer kernel whose real union bpf_attr has
 * grown extra trailing fields (prog_btf_fd, func_info*, core_relo*,
 * ...): bpf(2)'s own size-negotiation contract treats a user-supplied
 * attr shorter than the kernel's own struct as having every
 * unsupplied trailing field implicitly zero, and only rejects a
 * *longer* user attr whose extra tail bytes are nonzero. Field order
 * and types below match linux/bpf.h's union bpf_attr exactly, offset
 * for offset, confirmed directly against /usr/include/linux/bpf.h.
 * No #pragma pack needed: every field is a naturally-aligned uint32_t
 * or uint64_t, same posture as struct clone_args.
 */
enum cix_bpf_cmd {
	CIX_BPF_PROG_LOAD = 5,
	CIX_BPF_PROG_ATTACH = 8,
	CIX_BPF_PROG_DETACH = 9,
};

enum cix_bpf_prog_type {
	CIX_BPF_PROG_TYPE_CGROUP_DEVICE = 15,
};

enum cix_bpf_attach_type {
	CIX_BPF_CGROUP_DEVICE = 6,
};

struct cix_bpf_prog_load_attr {
	uint32_t prog_type;
	uint32_t insn_cnt;
	uint64_t insns;			/* (uintptr_t) struct cix_bpf_insn[] */
	uint64_t license;		/* (uintptr_t) NUL-terminated string */
	uint32_t log_level;
	uint32_t log_size;
	uint64_t log_buf;
	uint32_t kern_version;		/* unused for this prog type */
	uint32_t prog_flags;
	char prog_name[16];		/* BPF_OBJ_NAME_LEN */
	uint32_t prog_ifindex;
	uint32_t expected_attach_type;	/* CIX_BPF_CGROUP_DEVICE */
};

struct cix_bpf_prog_attach_attr {
	uint32_t target_fd;		/* the cgroup's O_PATH fd */
	uint32_t attach_bpf_fd;	/* fd returned by CIX_BPF_PROG_LOAD */
	uint32_t attach_type;		/* CIX_BPF_CGROUP_DEVICE */
	uint32_t attach_flags;		/* 0: one program per cgroup leaf,
					 * every container owns its leaf
					 * 1:1, so there's never a sibling
					 * program to stack with. */
	uint32_t replace_bpf_fd;	/* 0 */
};

/*
 * struct bpf_insn (<linux/bpf.h>) packs dst_reg/src_reg into a single
 * byte via two 4-bit C bitfields. This project has never trusted
 * TCC's bitfield layout for a syscall-ABI struct (see the
 * cix_epoll_event note below -- TCC already silently mishandles
 * __attribute__((packed)) on a struct of our own writing), so the
 * combined register byte is built by hand with plain bit ops
 * (dst_reg in the low nibble, src_reg in the high nibble, matching
 * the x86_64 kernel/GCC bitfield layout) rather than declared as a
 * C bitfield here. 8 bytes total (1+1+2+4), no padding either
 * compiler could disagree on -- same "plain fields, no pragma needed"
 * posture as struct clone_args.
 */
struct cix_bpf_insn {
	uint8_t code;
	uint8_t regs;	/* (dst_reg & 0xf) | ((src_reg & 0xf) << 4) */
	int16_t off;
	int32_t imm;
};

static inline long sys_bpf(int cmd, void *attr, size_t size)
{
	return syscall(SYS_bpf, cmd, attr, size);
}

/*
 * TCC ignores __attribute__((packed)) entirely -- confirmed even on a
 * struct we write ourselves with the attribute, not just on system
 * headers. The real kernel ABI for struct epoll_event is 12 bytes
 * (uint32_t events at offset 0, an 8-byte data union at offset 4, no
 * padding), which is exactly why <sys/epoll.h> marks it packed in the
 * first place. Under TCC's default alignment the system struct
 * compiles to 16 bytes with data at offset 8, so every epoll_ctl()/
 * epoll_wait() call silently corrupts the data field -- intermittently,
 * depending on what garbage ends up at the misread offset.
 *
 * TCC does honor #pragma pack, so we define our own byte-exact
 * replacement and use it everywhere in place of the system struct.
 * The glibc epoll_ctl()/epoll_wait() wrappers only forward the
 * pointer to the kernel syscall -- they never interpret the struct's
 * fields themselves -- so casting our correctly-laid-out pointer to
 * `struct epoll_event *` at the call site is safe.
 */
#pragma pack(push, 1)
union cix_epoll_data {
	void *ptr;
	int fd;
	uint32_t u32;
	uint64_t u64;
};
struct cix_epoll_event {
	uint32_t events;
	union cix_epoll_data data;
};
#pragma pack(pop)

static inline int cix_epoll_ctl(int epfd, int op, int fd, struct cix_epoll_event *ev)
{
	return epoll_ctl(epfd, op, fd, (struct epoll_event *)ev);
}

static inline int cix_epoll_wait(int epfd, struct cix_epoll_event *events, int maxevents,
                                 int timeout)
{
	return epoll_wait(epfd, (struct epoll_event *)events, maxevents, timeout);
}

/*
 * Real ext4/XFS-style project-quota tagging (Part 4, bare-metal-
 * readiness plan, ADR-0062) needs struct fsxattr and the
 * FS_IOC_FSGETXATTR/FS_IOC_FSSETXATTR ioctls -- declared here rather
 * than pulling in the kernel uapi <linux/fs.h> directly, which clashes
 * with glibc's own <fcntl.h> (SYNC_FILE_RANGE_WRITE_AND_WAIT defined
 * with a different value by each -- confirmed directly, the same class
 * of kernel-uapi-vs-glibc clash this file already works around for
 * clone3/epoll_event). ABI-stable, taken verbatim from the real kernel
 * header.
 */
struct cix_fsxattr {
	uint32_t fsx_xflags;
	uint32_t fsx_extsize;
	uint32_t fsx_nextents;
	uint32_t fsx_projid;
	uint32_t fsx_cowextsize;
	unsigned char fsx_pad[8];
};

#define CIX_FS_XFLAG_PROJINHERIT 0x00000200

#define CIX_FS_IOC_FSGETXATTR 0x801c581f
#define CIX_FS_IOC_FSSETXATTR 0x401c5820

/*
 * Real btrfs qgroup-based quota enforcement (task #678, ADR-0103) --
 * the btrfs-native counterpart to the ext4/XFS project-quota pair
 * above, needed because btrfs has no quotactl(2)/project-quota
 * support at all: quotas are per-subvolume (qgroups), addressed via
 * these ioctls directly, never quotactl(2). Declared here for the
 * exact same reason as the fsxattr pair -- <linux/btrfs.h> can't be
 * included directly (same class of kernel-uapi-vs-glibc header clash
 * this file already works around elsewhere) -- struct layouts and
 * ioctl numbers below are transcribed verbatim from the real kernel
 * header (confirmed against a live copy of <linux/btrfs.h> in this
 * checkout's own build environment) and the ioctl numbers independently
 * re-derived by hand from the standard _IOC(dir,type,nr,size) encoding
 * as a cross-check -- both agree, and the same derivation correctly
 * reproduces CIX_FS_IOC_FSGETXATTR/FSSETXATTR above byte for byte,
 * confirming the encoding is right.
 */
#define CIX_BTRFS_IOCTL_MAGIC 0x94
#define CIX_BTRFS_PATH_NAME_MAX 4087

struct cix_btrfs_ioctl_vol_args {
	int64_t fd;
	char name[CIX_BTRFS_PATH_NAME_MAX + 1];
};

/*
 * The v2 vol_args, used by SNAP_CREATE_V2 (ADR-0207): a writable
 * snapshot of the subvolume named by `fd` is created under the parent
 * the ioctl is issued on, with leaf name `name`. flags=0 means a
 * writable snapshot (BTRFS_SUBVOL_RDONLY, unused here, would make it
 * read-only). The struct is exactly 4096 bytes -- 8+8+8+32+4040 --
 * which the ioctl number below encodes; all members are naturally
 * 8-byte aligned before the trailing char array, so TCC's default
 * layout matches the kernel's without any packing (unlike the
 * epoll_event case, ADR-0008). `unused` stands in for the kernel's
 * size/qgroup_inherit union, which this project does not use.
 */
#define CIX_BTRFS_SUBVOL_NAME_MAX 4039
struct cix_btrfs_ioctl_vol_args_v2 {
	int64_t fd;
	uint64_t transid;
	uint64_t flags;
	uint64_t unused[4];
	char name[CIX_BTRFS_SUBVOL_NAME_MAX + 1];
};

struct cix_btrfs_qgroup_limit {
	uint64_t flags;
	uint64_t max_rfer;
	uint64_t max_excl;
	uint64_t rsv_rfer;
	uint64_t rsv_excl;
};

struct cix_btrfs_ioctl_qgroup_limit_args {
	uint64_t qgroupid;
	struct cix_btrfs_qgroup_limit lim;
};

struct cix_btrfs_ioctl_quota_ctl_args {
	uint64_t cmd;
	uint64_t status;
};

#define CIX_BTRFS_QGROUP_LIMIT_MAX_RFER (1ULL << 0)
#define CIX_BTRFS_QGROUP_LIMIT_MAX_EXCL (1ULL << 1)
#define CIX_BTRFS_QUOTA_CTL_ENABLE 1

/* _IOW(0x94, 14, struct cix_btrfs_ioctl_vol_args) -- sizeof() 4096 */
#define CIX_BTRFS_IOC_SUBVOL_CREATE 0x5000940e
/* _IOW(0x94, 15, struct cix_btrfs_ioctl_vol_args) -- sizeof() 4096 */
#define CIX_BTRFS_IOC_SNAP_DESTROY 0x5000940f
/* _IOW(0x94, 23, struct cix_btrfs_ioctl_vol_args_v2) -- sizeof() 4096 */
#define CIX_BTRFS_IOC_SNAP_CREATE_V2 0x50009417
/* _IOWR(0x94, 40, struct cix_btrfs_ioctl_quota_ctl_args) -- sizeof() 16 */
#define CIX_BTRFS_IOC_QUOTA_CTL 0xc0109428
/* _IOR(0x94, 43, struct cix_btrfs_ioctl_qgroup_limit_args) -- sizeof() 48 */
#define CIX_BTRFS_IOC_QGROUP_LIMIT 0x8030942b

/*
 * #797: a btrfs device's error counters, read in the disk snapshot's
 * helper child (daemon/src/disk.c). FS_INFO gives the highest device id,
 * DEV_INFO a device id's path, and GET_DEV_STATS its five counters. The
 * layouts are the kernel's include/uapi/linux/btrfs.h. disk.c asserts
 * each size and each number against _IOR/_IOWR, because the number
 * encodes the size and a wrong one fails as ENOTTY with nothing else.
 */
struct cix_btrfs_ioctl_fs_info_args {
	uint64_t max_id;
	uint64_t num_devices;
	uint8_t fsid[16];
	uint32_t nodesize;
	uint32_t sectorsize;
	uint32_t clone_alignment;
	uint16_t csum_type;
	uint16_t csum_size;
	uint64_t flags;
	uint64_t generation;
	uint8_t metadata_uuid[16];
	uint8_t reserved[944];
};

struct cix_btrfs_ioctl_dev_info_args {
	uint64_t devid;
	uint8_t uuid[16];
	uint64_t bytes_used;
	uint64_t total_bytes;
	uint8_t fsid[16];
	uint64_t unused[377];
	uint8_t path[1024];
};

#define CIX_BTRFS_DEV_STAT_WRITE_ERRS 0
#define CIX_BTRFS_DEV_STAT_READ_ERRS 1
#define CIX_BTRFS_DEV_STAT_FLUSH_ERRS 2
#define CIX_BTRFS_DEV_STAT_CORRUPTION_ERRS 3
#define CIX_BTRFS_DEV_STAT_GENERATION_ERRS 4
#define CIX_BTRFS_DEV_STAT_VALUES_MAX 5

/* flags 0 reads. BTRFS_DEV_STATS_RESET (1) would zero them: never sent. */
struct cix_btrfs_ioctl_get_dev_stats {
	uint64_t devid;
	uint64_t nr_items;
	uint64_t flags;
	uint64_t values[CIX_BTRFS_DEV_STAT_VALUES_MAX];
	uint64_t unused[128 - 2 - CIX_BTRFS_DEV_STAT_VALUES_MAX];
};

/* _IOR(0x94, 31, struct cix_btrfs_ioctl_fs_info_args) -- sizeof() 1024 */
#define CIX_BTRFS_IOC_FS_INFO 0x8400941f
/* _IOWR(0x94, 30, struct cix_btrfs_ioctl_dev_info_args) -- sizeof() 4096 */
#define CIX_BTRFS_IOC_DEV_INFO 0xd000941e
/* _IOWR(0x94, 52, struct cix_btrfs_ioctl_get_dev_stats) -- sizeof() 1032 */
#define CIX_BTRFS_IOC_GET_DEV_STATS 0xc4089434

/*
 * ADR-0424: a btrfs device's scrub. The layouts are 7.3.5's
 * include/uapi/linux/btrfs.h (probe-scrubsrc@1-1); scrub.c asserts the
 * sizes and numbers. Every call's counts start at zero, and
 * last_physical is where the call reached, which a later call takes as
 * its start to continue.
 */
struct cix_btrfs_scrub_progress {
	uint64_t data_extents_scrubbed;
	uint64_t tree_extents_scrubbed;
	uint64_t data_bytes_scrubbed;
	uint64_t tree_bytes_scrubbed;
	uint64_t read_errors;
	uint64_t csum_errors;
	uint64_t verify_errors;
	uint64_t no_csum;
	uint64_t csum_discards;
	uint64_t super_errors;
	uint64_t malloc_errors;
	uint64_t uncorrectable_errors;
	uint64_t corrected_errors;
	uint64_t last_physical;
	uint64_t unverified_errors;
};

#define CIX_BTRFS_SCRUB_READONLY 1

struct cix_btrfs_ioctl_scrub_args {
	uint64_t devid;
	uint64_t start;
	uint64_t end;
	uint64_t flags;
	struct cix_btrfs_scrub_progress progress;
	uint64_t unused[(1024 - 32 - sizeof(struct cix_btrfs_scrub_progress)) / 8];
};

/* _IOWR(0x94, 27, struct cix_btrfs_ioctl_scrub_args) -- sizeof() 1024 */
#define CIX_BTRFS_IOC_SCRUB 0xc400941b
/* _IO(0x94, 28): cancels every scrub on the filesystem */
#define CIX_BTRFS_IOC_SCRUB_CANCEL 0x941c
/* _IOWR(0x94, 29, struct cix_btrfs_ioctl_scrub_args) -- sizeof() 1024 */
#define CIX_BTRFS_IOC_SCRUB_PROGRESS 0xc400941d

/*
 * Reading a qgroup back (issue #369). Setting one needs a single
 * ioctl; reading one means searching the filesystem's quota tree,
 * because btrfs exposes no "tell me about this qgroup" call at all --
 * btrfs-progs' own `qgroup show` walks the same tree these structures
 * describe.
 *
 * Transcribed verbatim from <linux/btrfs.h> and <linux/btrfs_tree.h>
 * for the reason the block above gives, and cross-checked the same
 * way: a probe compiled against the real headers reported
 * sizeof(search_key)=104, sizeof(search_args)=4096,
 * sizeof(search_header)=32, sizeof(ino_lookup_args)=4096 and both
 * qgroup items at 40, and hand-derivation from _IOC(dir,type,nr,size)
 * reproduced 0xd0009411/0xd0009412 independently.
 *
 * WHY THE PACKED ITEMS ARE SAFE HERE, given TCC ignores
 * __attribute__((packed)) entirely (ADR-0008): both qgroup items are
 * five __le64 and nothing else, so natural alignment and packed
 * alignment are the same layout -- the probe measured 40 bytes, which
 * is 5*8 with no padding either way. This is a coincidence of these
 * two structs rather than a general rule, so any FUTURE btrfs item
 * added here must be re-measured rather than assumed. __le64 is read
 * directly because this platform is x86_64; a big-endian port would
 * have to byte-swap.
 */
#define CIX_BTRFS_QUOTA_TREE_OBJECTID 8ULL
#define CIX_BTRFS_FIRST_FREE_OBJECTID 256ULL
#define CIX_BTRFS_QGROUP_STATUS_KEY 240
#define CIX_BTRFS_QGROUP_INFO_KEY 242
#define CIX_BTRFS_QGROUP_LIMIT_KEY 244

/*
 * Quota accounting state, from the status item at (0, 240, 0). It
 * matters to a reader: after quotas are first enabled the kernel marks
 * accounting inconsistent and rescans, and until that finishes `excl`
 * for pre-existing data reads low. Reporting that number as a usage
 * figure would be the "claims headroom it does not have" failure this
 * project already has scars from, so a caller is told instead.
 *
 * SIMPLE_MODE is squota (ADR-0359). Shared extents stay charged to the
 * subvolume that wrote them, so an image keeps its full size and a
 * snapshot is charged only what it writes; a container's own `excl`
 * means the same in both modes (measured on 192.168.15.95, #613). The
 * four values are kernel 7.2.13's include/uapi/linux/btrfs_tree.h
 * :1260-1279 (probe-squota@2-1).
 */
#define CIX_BTRFS_QGROUP_STATUS_FLAG_ON (1ULL << 0)
#define CIX_BTRFS_QGROUP_STATUS_FLAG_RESCAN (1ULL << 1)
#define CIX_BTRFS_QGROUP_STATUS_FLAG_INCONSISTENT (1ULL << 2)
#define CIX_BTRFS_QGROUP_STATUS_FLAG_SIMPLE_MODE (1ULL << 3)

#define CIX_BTRFS_INO_LOOKUP_PATH_MAX 4080
struct cix_btrfs_ioctl_ino_lookup_args {
	uint64_t treeid;
	uint64_t objectid;
	char name[CIX_BTRFS_INO_LOOKUP_PATH_MAX];
};

struct cix_btrfs_ioctl_search_key {
	uint64_t tree_id;
	uint64_t min_objectid;
	uint64_t max_objectid;
	uint64_t min_offset;
	uint64_t max_offset;
	uint64_t min_transid;
	uint64_t max_transid;
	uint32_t min_type;
	uint32_t max_type;
	uint32_t nr_items;
	uint32_t unused;
	uint64_t unused1;
	uint64_t unused2;
	uint64_t unused3;
	uint64_t unused4;
};

struct cix_btrfs_ioctl_search_header {
	uint64_t transid;
	uint64_t objectid;
	uint64_t offset;
	uint32_t type;
	uint32_t len;
};

#define CIX_BTRFS_SEARCH_ARGS_BUFSIZE (4096 - sizeof(struct cix_btrfs_ioctl_search_key))
struct cix_btrfs_ioctl_search_args {
	struct cix_btrfs_ioctl_search_key key;
	char buf[CIX_BTRFS_SEARCH_ARGS_BUFSIZE];
};

struct cix_btrfs_qgroup_info_item {
	uint64_t generation;
	uint64_t rfer;
	uint64_t rfer_cmpr;
	uint64_t excl;
	uint64_t excl_cmpr;
};

struct cix_btrfs_qgroup_limit_item {
	uint64_t flags;
	uint64_t max_rfer;
	uint64_t max_excl;
	uint64_t rsv_rfer;
	uint64_t rsv_excl;
};

/*
 * Only `flags` is read, and only when the item is long enough to carry
 * it -- the status item grew across kernel versions, so its length is
 * checked against the offset actually read rather than assumed.
 */
struct cix_btrfs_qgroup_status_item {
	uint64_t version;
	uint64_t generation;
	uint64_t flags;
	uint64_t rescan;
};

/*
 * ADR-0343: settling and rescanning quota accounting after a batch of
 * subvolume deletes.
 *
 * A deleted subvolume is unlinked at once and freed later by the
 * kernel's cleaner thread. Until it is freed, the root tree carries an
 * orphan item for it, keyed (BTRFS_ORPHAN_OBJECTID, BTRFS_ORPHAN_ITEM_KEY,
 * <root id>), so "are drops still pending" is a search for any such
 * key. The constants are transcribed from <linux/btrfs_tree.h>:
 * ROOT_TREE_OBJECTID 1, ORPHAN_OBJECTID -5ULL, ORPHAN_ITEM_KEY 48.
 *
 * The rescan args are transcribed from <linux/btrfs.h>: flags, progress,
 * reserved[6], all __u64, so 64 bytes with no padding either way. The
 * ioctl numbers are derived from _IOC(dir,type,nr,size) the same way as
 * the ones above.
 */
#define CIX_BTRFS_ROOT_TREE_OBJECTID 1ULL
#define CIX_BTRFS_ORPHAN_OBJECTID ((uint64_t)-5)
#define CIX_BTRFS_ORPHAN_ITEM_KEY 48

struct cix_btrfs_ioctl_quota_rescan_args {
	uint64_t flags;
	uint64_t progress;
	uint64_t reserved[6];
};

/* _IOW(0x94, 44, struct btrfs_ioctl_quota_rescan_args) -- sizeof() 64 */
#define CIX_BTRFS_IOC_QUOTA_RESCAN 0x4040942c

/* _IOWR(0x94, 17, struct btrfs_ioctl_search_args) -- sizeof() 4096 */
#define CIX_BTRFS_IOC_TREE_SEARCH 0xd0009411
/* _IOWR(0x94, 18, struct btrfs_ioctl_ino_lookup_args) -- sizeof() 4096 */
#define CIX_BTRFS_IOC_INO_LOOKUP 0xd0009412

/* statfs(2) f_type value for a btrfs filesystem (statfs.h's own
 * BTRFS_SUPER_MAGIC) -- no header clash risk for this one (it's a
 * bare integer constant, not a struct/ioctl-number pair), but kept
 * alongside the rest of this project's own btrfs constants for
 * locality rather than pulled from a system header inconsistently. */
#define CIX_BTRFS_SUPER_MAGIC 0x9123683e

/*
 * The inode flags chattr(1) sets, and the two ioctls that read and
 * write them: the x86_64 encodings of _IOR('f', 1, long) and
 * _IOW('f', 2, long). Self-declared rather than via <linux/fs.h>,
 * which clashes with glibc headers under TCC the same way
 * <linux/sched.h> does.
 *
 * Here rather than in the files that use them because there are now
 * two: daemon/src/esp.c clears IMMUTABLE to write an efivarfs file,
 * and daemon/src/swap.c sets NOCOW so btrfs will accept a swap file
 * (#472). Two hand-copied magic numbers that must agree is exactly
 * the duplicate state `One Source of Truth` is about, and a
 * transcription error in one of them would fail as an ioctl that
 * quietly does nothing.
 *
 * Hold the value in a ZERO-INITIALISED long. The ioctl numbers encode
 * sizeof(long), but the kernel reads and writes an int at that address
 * (`get_user`/`put_user` on an `int __user *`), so on little-endian
 * x86_64 the value lands in the low four bytes and the rest must
 * already be zero. That is what esp.c has always done; it is written
 * down here because it looks like a type mismatch and is not.
 */
#define CIX_FS_IOC_GETFLAGS 0x80086601UL
#define CIX_FS_IOC_SETFLAGS 0x40086602UL
#define CIX_FS_COMPR_FL 0x00000004L
#define CIX_FS_IMMUTABLE_FL 0x00000010L
#define CIX_FS_NOCOMP_FL 0x00000400L
#define CIX_FS_NOCOW_FL 0x00800000L

#endif /* LINUX_COMPAT_H */
