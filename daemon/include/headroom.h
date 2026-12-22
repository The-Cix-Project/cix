#ifndef HEADROOM_H
#define HEADROOM_H

#include <sys/types.h>

/*
 * #810: the two things cixd can run out of that stop the whole host --
 * its own descriptors, and the kernel's process slots.
 *
 * On 2026-12-18 the site box ran out of both. pid 1 starts with 1024
 * descriptors and each container costs at least 7 of them; once they
 * were gone the event loop spun on a client it could not accept, and a
 * per-pass job started a helper it could not watch on every turn, each
 * one left as a zombie, until no process on the host could fork.
 */

/* What cixd asks for. Descriptors cost memory only while open. */
#define HEADROOM_NOFILE 65536

/*
 * Raises this process's descriptor limit to HEADROOM_NOFILE, or to its
 * hard limit where it may not raise that. Once, at start; an exec keeps
 * it. A container never inherits it (container_default_limits()).
 */
void headroom_raise_nofile(void);

/*
 * #826: raises kernel.pid_max from the kernel's own default, 32768 for
 * the host and every container together, to the most a 64-bit kernel
 * takes. One container with no pids_max could use all of the old number.
 * kernel.threads-max, which the kernel sizes by memory, is the limit
 * after it.
 *
 * Only from the default, and never when the operator configured the key
 * (`configured`): their number stands, whatever it is. Returns what it
 * set, 0 when there was nothing to do, or -1 with errno set.
 */
long headroom_raise_pid_max(int configured);

/* That decision alone: the number to set, or 0 to leave it. */
long headroom_pid_max_wanted(long current, int configured);

struct headroom {
	long descriptors_open;	/* of this process */
	long descriptors_limit;
	long tasks;		/* processes and threads on the host, zombies too; -1 unknown */
	long tasks_limit;	/* the lower of kernel.pid_max and threads-max; -1 unknown */
};

/* Reads both, now. A read that itself finds no descriptor free reports
 * descriptors_open as the limit, which is what that failure means. */
void headroom_read(struct headroom *h);

/* 1 when used is at 80% of limit or more. */
int headroom_low(long used, long limit);

/*
 * fork(), for a child the caller will watch through a pidfd. The
 * descriptor is reserved BEFORE the fork, so with none free this is -1
 * with EMFILE and no process was created: a child that cannot be
 * watched cannot be reaped without blocking the event loop.
 *
 * In the parent, *pidfd is the child's. In the child, 0 is returned and
 * *pidfd is -1. fork() and not clone3(CLONE_PIDFD): a helper child runs
 * libc and libcrypto for as long as its work takes, and fork() is what
 * keeps their state right in it.
 */
pid_t fork_watched(int *pidfd);

/* Closes every descriptor from first up, whatever the limit is. */
void close_from(int first);

#endif
