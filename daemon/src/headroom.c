#include "headroom.h"
#include "linux_compat.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#ifndef SYS_close_range
#define SYS_close_range 436
#endif

void headroom_raise_nofile(void)
{
	struct rlimit rl, want;

	if (getrlimit(RLIMIT_NOFILE, &rl) != 0) {
		perror("getrlimit(RLIMIT_NOFILE)");
		return;
	}
	if (rl.rlim_cur >= HEADROOM_NOFILE)
		return;
	want.rlim_cur = HEADROOM_NOFILE;
	want.rlim_max = rl.rlim_max > HEADROOM_NOFILE ? rl.rlim_max : HEADROOM_NOFILE;
	if (setrlimit(RLIMIT_NOFILE, &want) == 0)
		return;
	/* Not allowed to raise the hard limit: take all of it. */
	rl.rlim_cur = rl.rlim_max;
	if (setrlimit(RLIMIT_NOFILE, &rl) != 0)
		perror("setrlimit(RLIMIT_NOFILE)");
}

/* The number after the slash in /proc/loadavg's "running/total". */
static long tasks_now(void)
{
	double a, b, c;
	long running, total = -1;
	FILE *f = fopen("/proc/loadavg", "re");

	if (f == NULL)
		return -1;
	if (fscanf(f, "%lf %lf %lf %ld/%ld", &a, &b, &c, &running, &total) != 5)
		total = -1;
	fclose(f);
	return total;
}

static long tasks_limit(void)
{
	long max = -1;
	FILE *f = fopen("/proc/sys/kernel/pid_max", "re");

	if (f == NULL)
		return -1;
	if (fscanf(f, "%ld", &max) != 1)
		max = -1;
	fclose(f);
	return max;
}

void headroom_read(struct headroom *h)
{
	struct rlimit rl;
	struct dirent *de;
	DIR *d;

	h->descriptors_limit = getrlimit(RLIMIT_NOFILE, &rl) == 0 ? (long)rl.rlim_cur : -1;
	h->descriptors_open = 0;
	d = opendir("/proc/self/fd");
	if (d == NULL) {
		h->descriptors_open = errno == EMFILE ? h->descriptors_limit : -1;
	} else {
		while ((de = readdir(d)) != NULL)
			if (de->d_name[0] != '.')
				h->descriptors_open++;
		closedir(d);
		h->descriptors_open--; /* the one this read opened */
	}
	h->tasks = tasks_now();
	h->tasks_limit = tasks_limit();
}

int headroom_low(long used, long limit)
{
	return used >= 0 && limit > 0 && used >= limit - limit / 5;
}

pid_t fork_watched(int *pidfd)
{
	int hold = open("/", O_PATH | O_CLOEXEC);
	pid_t pid;

	*pidfd = -1;
	if (hold < 0)
		return -1;
	pid = fork();
	if (pid <= 0) {
		int saved = errno;

		close(hold);
		errno = saved;
		return pid;
	}
	close(hold);
	*pidfd = sys_pidfd_open(pid, 0);
	if (*pidfd < 0) {
		/* Not for want of a descriptor: that slot was just freed. The
		 * child has done nothing yet, so this wait is short. */
		int saved = errno;

		kill(pid, SIGKILL);
		while (waitpid(pid, NULL, 0) < 0 && errno == EINTR)
			;
		errno = saved;
		return -1;
	}
	return pid;
}

void close_from(int first)
{
	int fd;

	if (syscall(SYS_close_range, (unsigned)first, ~0U, 0U) == 0)
		return;
	for (fd = first; fd < HEADROOM_NOFILE; fd++)
		close(fd);
}
