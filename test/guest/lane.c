/*
 * lane NAME COMMAND...: runs a test with a network, a cgroup tree, a /run
 * and a /tmp of its own, so several can run at once in one guest.
 *
 * cixd makes bridges and turns cgroup controllers on, and two of them in
 * one network or one cgroup root would meet. Processes stay visible to
 * each other: only a test that looks for "any cixd" could tell, and a
 * test looks for its own by pid.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <net/if.h>
#include <sched.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#define CG "/sys/fs/cgroup"

static int put(const char *path, const char *text)
{
	int fd = open(path, O_WRONLY | O_CLOEXEC);
	ssize_t n = fd >= 0 ? write(fd, text, strlen(text)) : -1;

	if (fd >= 0)
		close(fd);
	if (n < 0)
		perror(path);
	return n < 0 ? -1 : 0;
}

static int bad(const char *what)
{
	perror(what);
	return 125;
}

int main(int argc, char **argv)
{
	char dir[256], path[300];
	struct ifreq ifr;
	int s;

	if (argc < 3) {
		fprintf(stderr, "usage: lane NAME COMMAND...\n");
		return 125;
	}
	/* The namespace's root is the cgroup this process is in when it is
	 * made, so it enters the lane's first. */
	snprintf(dir, sizeof(dir), CG "/lane-%.200s", argv[1]);
	if (mkdir(dir, 0755) != 0 && errno != EEXIST)
		return bad(dir);
	snprintf(path, sizeof(path), "%s/cgroup.procs", dir);
	if (put(path, "0") != 0)
		return 125;
	if (unshare(CLONE_NEWCGROUP | CLONE_NEWNET | CLONE_NEWNS) != 0)
		return bad("unshare");
	if (mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) != 0)
		return bad("make the mounts private");
	/* A sysfs shows the network it was mounted in. */
	if (mount("sysfs", "/sys", "sysfs", 0, NULL) != 0 ||
	    mount("cgroup2", CG, "cgroup2", 0, NULL) != 0 ||
	    mount("tmpfs", "/run", "tmpfs", 0, NULL) != 0 ||
	    mount("tmpfs", "/tmp", "tmpfs", 0, NULL) != 0)
		return bad("the lane's own mounts");
	/* Below the lane's root: a cgroup that holds a process cannot turn
	 * controllers on for its children, and cixd does that at the root. */
	if (mkdir(CG "/test", 0755) != 0 && errno != EEXIST)
		return bad(CG "/test");
	if (put(CG "/test/cgroup.procs", "0") != 0)
		return 125;
	/* As cixd does on a host: a test that starts a container without a
	 * cixd must not depend on another test's having done it. */
	if (put(CG "/cgroup.subtree_control", "+cpu +cpuset +io +memory +pids") != 0)
		return 125;
	s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	memset(&ifr, 0, sizeof(ifr));
	strcpy(ifr.ifr_name, "lo");
	ifr.ifr_flags = IFF_UP | IFF_RUNNING;
	if (s < 0 || ioctl(s, SIOCSIFFLAGS, &ifr) != 0)
		return bad("lo up");
	close(s);
	execvp(argv[2], argv + 2);
	return bad(argv[2]);
}
