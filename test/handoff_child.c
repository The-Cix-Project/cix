/*
 * Exec target for test_port_handoff.c (#827): listens on argv[1] and
 * writes to every client until it cannot, one process per client. A
 * client that never reads leaves this side with unsent data, which the
 * kernel goes on holding after the process has gone.
 * argv[2], when given, is an address to meet once first.
 */
#include <arpa/inet.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

/* Reads one byte from ip on port, once, and never sends to it again: after
 * this only ip's own word can change what the kernel here has for it. */
static void meet(const char *ip, unsigned short port)
{
	struct sockaddr_in a;
	char b;
	int fd, i;

	memset(&a, 0, sizeof(a));
	a.sin_family = AF_INET;
	a.sin_port = htons(port);
	inet_pton(AF_INET, ip, &a.sin_addr);
	for (i = 0; i < 100; i++) {
		fd = socket(AF_INET, SOCK_STREAM, 0);
		if (connect(fd, (struct sockaddr *)&a, sizeof(a)) == 0 && read(fd, &b, 1) == 1) {
			close(fd);
			return;
		}
		close(fd);
		usleep(100000);
	}
}

int main(int argc, char **argv)
{
	struct sockaddr_in a;
	static char block[65536];
	int lfd = socket(AF_INET, SOCK_STREAM, 0), fd, one = 1;

	memset(&a, 0, sizeof(a));
	a.sin_family = AF_INET;
	a.sin_port = htons((unsigned short)(argc > 1 ? atoi(argv[1]) : 0));
	a.sin_addr.s_addr = htonl(INADDR_ANY);
	setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	if (lfd < 0 || bind(lfd, (struct sockaddr *)&a, sizeof(a)) != 0 || listen(lfd, 16) != 0) {
		perror("handoff_child");
		return 1;
	}
	signal(SIGCHLD, SIG_IGN);
	if (argc > 2)
		meet(argv[2], (unsigned short)atoi(argv[1]));
	signal(SIGPIPE, SIG_DFL);
	for (;;) {
		fd = accept(lfd, NULL, NULL);
		if (fd < 0)
			continue;
		if (fork() == 0) {
			close(lfd);
			while (write(fd, block, sizeof(block)) > 0)
				;
			_exit(0);
		}
		close(fd);
	}
}
