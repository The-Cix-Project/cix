/*
 * #807: a fetch that was cut off and whose server ignores byte ranges
 * (GitHub's generated tag archives) must succeed on the next attempt
 * inside curlfetch_perform(), by fetching from the start.
 *
 * A local server drops the first download after 5000 of 20000 bytes and
 * answers every request, a Range one included, with the whole body and a
 * 200. libcurl reports that as CURLE_RANGE_ERROR ("HTTP server does not
 * seem to support byte ranges. Cannot resume."). Before the fix every
 * retry resumed from the partial file and failed the same way.
 */
#include "curlfetch.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define BODY_LEN 20000
#define CUT_AT 5000

static char body_byte(int i)
{
	return (char)('a' + (i % 26));
}

static void serve(int lsock)
{
	int n;

	for (n = 0; n < 16; n++) {
		char req[4096];
		char hdr[128];
		char body[BODY_LEN];
		int c = accept(lsock, NULL, NULL);
		int i, len;

		if (c < 0)
			_exit(1);
		(void)read(c, req, sizeof(req) - 1);
		for (i = 0; i < BODY_LEN; i++)
			body[i] = body_byte(i);
		len = snprintf(hdr, sizeof(hdr),
		               "HTTP/1.1 200 OK\r\nContent-Length: %d\r\nConnection: close\r\n\r\n", BODY_LEN);
		(void)write(c, hdr, (size_t)len);
		(void)write(c, body, n == 0 ? CUT_AT : BODY_LEN);
		close(c);
	}
	_exit(0);
}

int main(void)
{
	struct sockaddr_in sa;
	socklen_t sl = sizeof(sa);
	struct curlfetch_opts opts;
	char url[64], path[] = "/tmp/test_curlfetch_resume_XXXXXX";
	char err[256] = "";
	struct stat st;
	FILE *f;
	pid_t srv;
	int lsock, fd, i, failures = 0;

	signal(SIGPIPE, SIG_IGN);
	lsock = socket(AF_INET, SOCK_STREAM, 0);
	memset(&sa, 0, sizeof(sa));
	sa.sin_family = AF_INET;
	sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	if (lsock < 0 || bind(lsock, (struct sockaddr *)&sa, sizeof(sa)) != 0 || listen(lsock, 8) != 0 ||
	    getsockname(lsock, (struct sockaddr *)&sa, &sl) != 0) {
		fprintf(stderr, "FAIL: cannot listen\n");
		return 1;
	}
	snprintf(url, sizeof(url), "http://127.0.0.1:%d/archive.tar.gz", ntohs(sa.sin_port));
	fd = mkstemp(path);
	if (fd < 0) {
		fprintf(stderr, "FAIL: mkstemp\n");
		return 1;
	}
	close(fd);

	srv = fork();
	if (srv == 0)
		serve(lsock);
	close(lsock);

	memset(&opts, 0, sizeof(opts));
	opts.url = url;
	opts.path = path;
	opts.retry_count = 3;
	opts.retry_all_errors = 1;
	opts.retry_delay = 1;
	opts.resume = 1;
	opts.connect_timeout = 5;
	opts.low_speed_limit = 512;
	opts.low_speed_time = 10;

	if (curlfetch_perform(&opts, NULL, err, sizeof(err)) != 0) {
		fprintf(stderr, "FAIL: fetch did not recover: %s\n", err);
		failures++;
	} else if (stat(path, &st) != 0 || st.st_size != BODY_LEN) {
		fprintf(stderr, "FAIL: fetched file is %ld bytes, want %d\n",
		        stat(path, &st) == 0 ? (long)st.st_size : -1L, BODY_LEN);
		failures++;
	} else {
		f = fopen(path, "rb");
		for (i = 0; f != NULL && i < BODY_LEN; i++) {
			if (fgetc(f) != body_byte(i)) {
				fprintf(stderr, "FAIL: byte %d differs\n", i);
				failures++;
				break;
			}
		}
		if (f != NULL)
			fclose(f);
	}

	kill(srv, SIGKILL);
	waitpid(srv, NULL, 0);
	unlink(path);
	printf("CURLFETCH RESUME: %s\n", failures == 0 ? "PASS" : "FAIL");
	return failures == 0 ? 0 : 1;
}
