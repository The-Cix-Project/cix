/*
 * Exec target for test_container_stdio.c (#833): stops being root, as a
 * server does once it has its ports, and then opens /dev/stdout and
 * /dev/stderr by name to write one line to each.
 */
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int say(const char *path, const char *what, unsigned uid)
{
	char line[128];
	int n, fd = open(path, O_WRONLY | O_APPEND | O_CREAT, 0644);

	if (fd < 0) {
		n = snprintf(line, sizeof(line), "%s refused uid %u: %s\n", path, uid, strerror(errno));
		(void)!write(STDERR_FILENO, line, (size_t)n);
		return -1;
	}
	n = snprintf(line, sizeof(line), "%s by name, uid %u\n", what, uid);
	n = write(fd, line, (size_t)n) == n ? 0 : -1;
	close(fd);
	return n;
}

int main(int argc, char **argv)
{
	uid_t uid = argc > 1 ? (uid_t)atoi(argv[1]) : 0;

	if (uid != 0 && (setgroups(0, NULL) != 0 || setgid(uid) != 0 || setuid(uid) != 0)) {
		perror("stdio_child: dropping root");
		return 2;
	}
	return say("/dev/stdout", "stdout", (unsigned)uid) != 0 ||
	               say("/dev/stderr", "stderr", (unsigned)uid) != 0
	           ? 1
	           : 0;
}
