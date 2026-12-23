#ifndef CONTAINER_INTERNAL_H
#define CONTAINER_INTERNAL_H

#include "container.h"

/*
 * Fork-like: returns 0 in the child, the child's pid in the parent,
 * -1 on error (errno set). On successful return in the parent,
 * *pidfd_out holds the child's pidfd (CLONE_PIDFD). cgroup_fd is an
 * O_PATH descriptor from cgroup_create(); flags should include
 * CLONE_INTO_CGROUP for atomic placement.
 */
long ns_clone3(unsigned long flags, int cgroup_fd, int *pidfd_out);

/*
 * Called from inside the child only, after ns_clone3 returns 0, as
 * the very first mount-related action -- before the rootfs bind or
 * any other mount, so that mount events in the child's own namespace
 * never propagate back to the host.
 */
int mountns_make_private(void);

/*
 * mountns_pivot()'s own distinct failure codes -- every current caller
 * only ever checks `!= 0`, so these are additive, not a behavior
 * change; matches the precedent of the named codes container.h documents
 * (same reasoning: a single flat -1 across ~15 real syscalls left a
 * genuine, previously-unverifiable-on-a-shell-less-box question of
 * which one actually failed -- confirmed the hard way chasing issue
 * #34's own mountns_pivot() EXDEV on 192.168.15.95, where the errno
 * alone (already surfaced) wasn't enough to know which of pivot_root()
 * itself, one of the umount2() calls, or one of the fresh-mount calls
 * was the real source). That list read "the four ... (proc/sysfs/run/
 * devpts)" when written and is six now -- /tmp and /dev/shm joined it --
 * so it names no count: the enum below is the list, and a comment that
 * restates its length is a second copy that goes stale silently.
 */
enum mountns_pivot_error {
	MOUNTNS_PIVOT_ERR_MKDIR_PUT_OLD = -1,
	MOUNTNS_PIVOT_ERR_PIVOT_ROOT = -2,
	MOUNTNS_PIVOT_ERR_CHDIR_ROOT = -3,
	MOUNTNS_PIVOT_ERR_UMOUNT_PUT_OLD = -4,
	MOUNTNS_PIVOT_ERR_MKDIR_PROC = -5,
	MOUNTNS_PIVOT_ERR_MOUNT_PROC = -6,
	MOUNTNS_PIVOT_ERR_UMOUNT_SYS = -7,
	MOUNTNS_PIVOT_ERR_MKDIR_SYS = -8,
	MOUNTNS_PIVOT_ERR_MOUNT_SYS = -9,
	MOUNTNS_PIVOT_ERR_MKDIR_RUN = -10,
	MOUNTNS_PIVOT_ERR_MOUNT_RUN = -11,
	MOUNTNS_PIVOT_ERR_MKDIR_DEV = -12,
	MOUNTNS_PIVOT_ERR_MKDIR_DEV_PTS = -13,
	MOUNTNS_PIVOT_ERR_MOUNT_DEV_PTS = -14,
	MOUNTNS_PIVOT_ERR_MKDIR_TMP = -15,
	MOUNTNS_PIVOT_ERR_MOUNT_TMP = -16,
	MOUNTNS_PIVOT_ERR_MKDIR_DEV_SHM = -17,
	MOUNTNS_PIVOT_ERR_MOUNT_DEV_SHM = -18,
};

/*
 * Called from inside the child, after mountns_make_private() and
 * the rootfs bind or attach.
 *
 * THE CALLER MUST ALREADY HAVE chdir()ed INTO THE NEW ROOT. That is the
 * whole contract, and it is a requirement rather than a convenience:
 * under a user namespace the child drops to its mapped root before it
 * gets here, and the rootfs lives under the daemon's data directory,
 * which is not guaranteed to be traversable by that uid (a test
 * daemon's mkdtemp is 0700). So the one path resolution that needs
 * host-root privilege happens once, in the caller, before the drop --
 * and everything here is relative to that cwd, resolving nothing.
 *
 * Taking new_root as a parameter and re-walking it invited exactly the
 * bug this replaces (#321), so the parameter is gone rather than
 * documented: a caller cannot pass the wrong thing if there is nothing
 * to pass.
 *
 * Pivot_roots into it, detaches the old root at mnt->put_old_rel, and
 * mounts a fresh /proc and /sys. On failure, returns a negative enum
 * mountns_pivot_error value identifying which step failed (see above)
 * -- every current caller treats any nonzero return as failure, so this
 * refines rather than changes existing behavior.
 */
int mountns_pivot(const struct mount_spec *mnt);

/*
 * Issue #92 part 2: bind-mount host_dir at container_path inside an
 * already-running container's mount namespace, via a short-lived forked
 * helper that setns()es in -- the same dance container_net.c has always
 * used for the net namespace, and for the same reason: setns() is
 * whole-process, so the daemon doing it itself would leave every path it
 * later resolves resolving inside that container.
 *
 * Returns 0, or -1 (diagnosed on stderr).
 */
int mountns_bind_into(pid_t child_pid, const char *host_dir, const char *container_path,
                      int read_only);

/*
 * Parent side, called after ns_clone3() returns the child's pid, only
 * if spec->net_count > 0. For each of the net_count attachments in
 * nets[], creates a veth pair (named from the child's real pid and
 * that attachment's index), moves the container-side end into the
 * child's netns, attaches the host side to that attachment's bridge,
 * brings it up, then writes the container-side veth's name through
 * ready_pipe_write -- not just a bare "ready" signal, since the child
 * can't recover that name itself via getpid() (CLONE_NEWPID means it
 * sees itself as pid 1 in its own namespace). One record per
 * attachment, same order the child will read them in. On failure, the
 * caller must close ready_pipe_write without writing, so the child's
 * read() observes EOF and fails cleanly instead of blocking forever.
 *
 * Each name travels as one fixed CONTAINER_NET_NAME_RECORD-byte record,
 * NUL-padded, and the child reads exactly that many bytes per
 * attachment (#757). A pipe is a byte stream, not a message channel:
 * when the parent wrote two names before the child read, the child's
 * single read() took one name and part of the next, so its next
 * "name" began mid-name (e.g. "-3"), if_nametoindex() failed with
 * ENODEV, and the create failed. Measured on the site box,
 * 2026-11-27: three creates of one six-network container failed this
 * way, stopping at a different attachment each time, while the same
 * create succeeded right after.
 */
#define CONTAINER_NET_NAME_RECORD 16 /* IFNAMSIZ */

/* One record each way: write NAME (shorter than a record, else
 * ENAMETOOLONG) as one NUL-padded record; read exactly one record into
 * OUT, NUL-terminated. Both return 0, or -1 with errno set (EPIPE when
 * the stream ends before a whole record). */
int container_net_name_record_write(int fd, const char *name);
int container_net_name_record_read(int fd, char out[CONTAINER_NET_NAME_RECORD]);

/* #757: on failure, step names the interface, its veth, its bridge and the
 * call that failed, for the create's error step; errno is that call's. */
int container_net_host_setup(const struct network_spec *nets, int net_count, pid_t child_pid,
                              int pidfd, int ready_pipe_write, char *step, size_t step_size);

/*
 * Child side, called after mount/root setup and sethostname(), before
 * PR_SET_PDEATHSIG/execve, only if spec->net_count > 0. For each of
 * the net_count attachments in nets[], blocks reading one veth name
 * from ready_pipe_read (failure or EOF -> -1), renames it to "eth" +
 * index, addresses it, and brings it up. After the loop, brings up
 * "lo" and installs the default route via nets[0] only -- the first
 * attachment is "primary"; any others get only their subnet's
 * connected route, which the kernel already installed as a side
 * effect of the address assignment.
 */
/* Brings loopback up in the caller's own netns. Called for every
 * container that has one, not only those with networks -- see the
 * definition for why a build sandbox needs it (#224). */
int container_net_child_loopback_up(void);

int container_net_child_configure(const struct network_spec *nets, int net_count,
                                   int ready_pipe_read);

/*
 * Parent side, called right after ns_clone3() returns the child's
 * pid, alongside (but independent of, no shared pipe/coordination
 * needed) container_net_host_setup() -- a passthrough interface gets
 * no address from this daemon at all, so there is nothing the child
 * needs to be told. Each interface is downed and, when its ifname
 * differs, renamed ON THE HOST before it moves (ADR-0345): the kernel
 * keeps the name across the move, so it arrives already named and no
 * process inside ever sees the host's name. interface_count
 * == 0 is a no-op (*out_netns_fd = -1, returns 0). Otherwise: opens
 * *out_netns_fd on /proc/child_pid/ns/net FIRST, before moving
 * anything (this is the fd the caller must then keep open for the
 * container's entire lifetime and hand to
 * container_net_teardown_interfaces() at removal -- see that
 * function's own comment for why). Moves each of interfaces[] into
 * the child's netns by pid, then brings each one up from a forked,
 * short-lived helper that briefly enters that same netns (via
 * *out_netns_fd) to do it -- confirmed directly, not assumed, that
 * the kernel administratively downs a link as part of
 * dev_change_net_namespace(), so bringing it up beforehand (while
 * still addressable via the caller's own root-netns socket) doesn't
 * stick; a netlink socket can only address interfaces visible in its
 * own netns, so "up" has to happen from inside the netns the
 * interface actually landed in, the same reason
 * container_net_teardown_interfaces() below needs its own helper for
 * the reverse move. No address -- the operator's own userspace inside
 * the container owns that once installed via `pkg install`.
 */
/*
 * ADR-0335 step 2 (#344): the bring-up helper is NOT waited for. Its pid
 * and the read end of its timing-split pipe come back in the two out
 * params, for the caller to reap through whatever it already uses to
 * track children -- for the daemon, its own epoll. 0 and -1 when no
 * helper was forked. See struct container_handle's own comment for why
 * neither the wait nor the pipe read can happen here.
 */
int container_net_host_attach_interfaces(const struct container_interface *interfaces,
                                          int interface_count, pid_t child_pid, int *out_netns_fd,
                                          pid_t *out_helper_pid, int *out_split_fd);

/*
 * Called at container removal (registry_remove()), regardless of
 * whether the owning process is still alive. netns_fd (whatever
 * container_net_host_attach_interfaces() returned) is what makes this
 * safe even after the process has already exited: an open fd on
 * /proc/<pid>/ns/net keeps that namespace (and everything still in
 * it) alive for as long as the fd itself stays open, exactly like a
 * live process would. A netlink socket can only address interfaces
 * visible in ITS OWN netns, so moving one back out means briefly
 * entering netns_fd to open a socket scoped to it -- done in a
 * forked, short-lived helper (setns() is a whole-process operation;
 * isolating it in a throwaway child -- the same posture this codebase
 * already takes for curl fetches and package builds -- means the
 * long-lived daemon process's own netns is never at risk). Blocks
 * until the helper exits (bounded, real work -- a handful of netlink
 * round trips). Always closes netns_fd itself before returning, even
 * on failure -- nothing further this daemon can do differs based on
 * netns_fd staying open past this call. interface_count == 0
 * (netns_fd == -1) is a no-op. Returns 0 on success, -1 if the helper
 * couldn't be spawned or exited non-zero (logged -- on failure the
 * interface may be left in the now-orphaned netns, exactly the
 * kernel's own default fallback behavior this function exists to
 * avoid in the first place, not a new failure mode of its own).
 *
 * ADR-0345: the helper moves each interface out by its ifname, and the
 * caller then renames it back to its host name from the host side,
 * where that name is free -- it left with the interface. Renaming back
 * inside the container first could collide with one of the
 * container's own interfaces.
 */
int container_net_teardown_interfaces(const struct container_interface *interfaces,
                                       int interface_count, int netns_fd);

/*
 * ADR-0156/task #861: live network attach/detach on an already-running
 * container -- see container_net.c's own doc comments for exactly how
 * each works. attach's veth_host/veth_ctr must be caller-generated,
 * unique host-wide names (main.c names veth_host through
 * container_veth_host_name_for() with the container's own current
 * net_count, the same rule container_net_host_setup() uses, and veth_ctr
 * vc<pid>-<idx>). ifname is the name the
 * interface gets inside the container's own netns (main.c: "eth<idx>",
 * continuing the same numbering create-time attachments already use).
 */
int container_net_attach_running(const char *bridge, uint32_t container_ip_be, int prefix_len,
                                  pid_t child_pid, const char *veth_host, const char *veth_ctr,
                                  const char *ifname);
int container_net_detach_running(const char *veth_host);

/* #827: removes the host ends of a container that has exited, which takes
 * its own ends with them. One already gone is fine. How many could not be
 * removed, errno from the last. */
int container_net_remove_ports(const char *const *veth_hosts, int count);

/*
 * Child side, called after container_net_child_configure() (if any)
 * succeeds, before PR_SET_PDEATHSIG/execve. Installs each of routes[]
 * in order via one rtnetlink session; a no-op that returns 0
 * immediately if route_count == 0. Needs no pipe synchronization --
 * unlike the interface setup above, this only touches the child's own
 * already-established netns, nothing the parent needs to coordinate.
 */
int container_net_install_routes(const struct route_spec *routes, int route_count);

/*
 * Child side, called if spec->ip_forward is set. Enables
 * net.ipv4.ip_forward inside the container's own netns by writing
 * directly to /proc/sys/net/ipv4/ip_forward -- a per-netns sysctl, so
 * this only affects this one container, never the host or siblings.
 */
int container_net_enable_ip_forward(void);

/*
 * Child side, called once per spec->sysctls[] entry, same call site as
 * container_net_enable_ip_forward() above and for the same reason
 * (already validated by the daemon -- daemon/src/main.c -- to start
 * with "net." and use only a safe key charset before ever reaching
 * here). Writes value to /proc/sys/<key with every '.' replaced by
 * '/'>. Returns -1 on any open()/write() failure (e.g. an unknown
 * sysctl name -- validated shape doesn't guarantee the kernel actually
 * has that entry).
 */
int container_net_apply_sysctl(const char *key, const char *value);

/*
 * #447: the same writes, into a container that is ALREADY RUNNING.
 * A throwaway helper forks, setns()es into child_pid's netns and calls
 * container_net_apply_sysctl() for each entry in order -- a net sysctl
 * under /proc/sys/net resolves against the opener's netns, so the open
 * has to happen in there, and setns() is whole-process, so the daemon
 * never does it itself. Stops at the first failure. Returns 0 when every
 * entry was written; -1 otherwise, with *failed_index set to the entry
 * that failed (-1 if the helper never got that far, e.g. the netns
 * could not be joined) and *failed_errno to the errno it failed with.
 */
int container_net_apply_sysctls_running(pid_t child_pid, const struct container_sysctl *sysctls,
                                        int count, int *failed_index, int *failed_errno);

/*
 * Parent side, called right after cgroup_create() and before
 * ns_clone3(). device_count == 0 is a no-op (*out_prog_fd = -1,
 * returns 0 immediately) -- a container that hasn't been granted any
 * devices gets no BPF program at all, identical to today's behavior.
 * Otherwise hand-assembles a BPF_PROG_TYPE_CGROUP_DEVICE program (one
 * unrolled comparison block per granted (type, major, minor),
 * default-deny) and attaches it to cgroup_fd via BPF_CGROUP_DEVICE.
 * Must run before ns_clone3(): CLONE_INTO_CGROUP places the child
 * into the cgroup atomically as part of that syscall, so the policy
 * has to already be attached for there to be no race window, and
 * because a non-userns child's container_dev_mknod() calls are themselves
 * subject to a BPF_DEVCG_ACC_MKNOD check under this same program. On
 * success *out_prog_fd is the loaded program's own fd, kept open for
 * the container's lifetime (closed alongside cgroup_fd/pidfd on
 * removal). On failure, errno is set and nothing is attached.
 */
int container_dev_bpf_attach(int cgroup_fd, const struct device_spec *devices, int device_count,
                              int *out_prog_fd);

/*
 * ADR-0161 Phase D: the explicit counterpart container_dev_bpf_attach()
 * itself has never needed until now -- creation-time device_count == 0
 * deliberately attaches nothing at all (a container with no requested
 * devices simply inherits whatever its ancestor cgroup's own policy
 * is), which is correct there but WRONG for a live detach down to zero
 * devices: the cgroup already has a real program attached (granting
 * exactly the device just being revoked), and simply not replacing it
 * would leave that grant silently in effect forever. This performs a
 * real BPF_PROG_DETACH, reverting the cgroup to "no explicit program"
 * -- the same end state creation-time's own zero-device case already
 * has, just reached from the other direction. prog_fd is the daemon's
 * own currently-held reference to the program being detached (still
 * closed by the caller afterward, same as any other now-superseded
 * prog_fd). Returns 0, or -1 (errno set) on failure -- nothing is
 * closed by this function itself, in or out.
 */
int container_dev_bpf_detach(int cgroup_fd, int prog_fd);

/*
 * The nodes a container was GRANTED (devices[]), mknod()ed under
 * rootfs_dir with their parent directories (e.g. /dev/bus/usb/002/),
 * mode 0666 -- the real access gate is the BPF program
 * container_dev_bpf_attach() attached before clone3(), not these POSIX
 * bits. A no-op if device_count == 0.
 *
 * TWO CALLERS, and the split is container_dev_stage_baseline()'s, for
 * the same kernel reason (#621):
 *
 *   - a USERNS container: the PARENT, before clone3(), into the
 *     container's own rootfs. mknod is gated on CAP_MKNOD against the
 *     INITIAL user namespace, which no userns child holds (#321). Until
 *     #621 this was child-only, so every userns container granted a
 *     device died at "child: container_dev_mknod: Operation not
 *     permitted" -- measured on 192.168.15.95, 0.2.57-556 -- while the
 *     baseline nodes beside it had already moved to the parent.
 *   - a NON-USERNS container: the CHILD, after pivot_root, with
 *     rootfs_dir "" (its own root), since it is real root and holds
 *     CAP_MKNOD (see container_dev_stage_baseline()).
 *
 * owner_offset follows the baseline's rule: the subordinate base for a
 * chowned userns copy, 0 for an id-mapped rootfs or no userns.
 */
int container_dev_mknod(const char *rootfs_dir, uid_t owner_offset,
                        const struct device_spec *devices, int device_count);

/*
 * PARENT side, before clone3(): the standard device nodes every
 * container gets, created into its own rootfs at rootfs_dir
 * (ADR-0333, #581). They used to be staged into every IMAGE by
 * pkg_seed_image_baseline(), which made the platform a writer of image
 * content beside the package manager.
 *
 * Not the child's job, and that is a kernel constraint rather than a
 * preference: mknod is gated on CAP_MKNOD against the INITIAL user
 * namespace, which no userns container holds (#321), and userns is the
 * default. The daemon's own process is real root there.
 *
 * rootfs_dir is a HOST path: the container's rootfs (spec->rootfs.path),
 * the snapshot of its image. container_create() picks it.
 *
 * owner_offset is the container's subordinate uid base, or 0 when it is
 * not id-mapped: the same convention every other staged file uses.
 * Idempotent, so a re-created container over a surviving rootfs is
 * fine.
 */
int container_dev_stage_baseline(const char *rootfs_dir, uid_t owner_offset);

/*
 * The part of it that needs no privilege: the links of CIX_BASELINE_LINKS,
 * made in dev_dir. A plain file under one of their names is replaced.
 */
int container_dev_stage_links(const char *dev_dir, uid_t owner_offset);

/*
 * Child side, called right before the final execve() in container_create()
 * -- the last point still running as the pre-exec setup code (mount,
 * pivot_root, cgroup join all already done, so this needs no privilege
 * beyond what's already held). Permanently lowers this process's capability
 * bounding set to a small default-safe list via a real prctl(PR_CAPBSET_DROP,
 * ...) loop (see src/container_caps.c for the exact list and why), plus
 * prctl(PR_SET_NO_NEW_PRIVS, 1). No capset() call needed: every container's
 * cmd runs as real root (ADR-0017's own comment on this) executing plain,
 * non-file-capability binaries, so the kernel's own documented legacy-root
 * exec rule (capabilities(7), "Capabilities and execution of programs by
 * root") already recomputes each subsequent exec's effective/permitted sets
 * from this now-trimmed bounding set -- which is exactly the coverage
 * needed: the drop persists through the whole process tree a container ever
 * spawns (e.g. jumpbox1's bash -> sshd -> a user's own login shell), not
 * just the immediate cmd. cap_add/cap_add_count name opt-in exceptions
 * (capability name strings, e.g. "CAP_SYS_TIME") to the fixed default list.
 * Returns 0, or -1 (errno set, EINVAL for an unrecognized cap_add name) on
 * failure.
 */
int container_caps_drop(const char cap_add[][CONTAINER_CAP_NAME_MAX], int cap_add_count);

#endif /* CONTAINER_INTERNAL_H */
