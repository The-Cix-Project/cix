#include "httpclient.h"
#include "iohelpers.h"

#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

void cix_client_init(struct cix_client *c, const char *host, int port)
{
	memset(c, 0, sizeof(*c));
	snprintf(c->host, sizeof(c->host), "%s", host);
	c->port = port;
}

void cix_client_set_token(struct cix_client *c, const char *token)
{
	snprintf(c->token, sizeof(c->token), "%s", token != NULL ? token : "");
}

static char g_client_error[256];

const char *cix_client_error(void)
{
	return g_client_error;
}

static int connect_one(const struct cix_client *c, const struct addrinfo *ai)
{
	int fd = socket(ai->ai_family, SOCK_STREAM | SOCK_CLOEXEC, 0);

	if (fd < 0)
		return -1;
	if (c->timeout_ms <= 0) {
		if (connect(fd, ai->ai_addr, ai->ai_addrlen) != 0) {
			close(fd);
			return -1;
		}
		return fd;
	}

	/* Bounded: a non-blocking connect waited for with poll(), then the
	 * same bound on every send and receive (SO_SNDTIMEO/SO_RCVTIMEO),
	 * so read_all_response() sees EAGAIN and the request fails. */
	{
		struct timeval tv;
		struct pollfd pfd;
		int flags = fcntl(fd, F_GETFL, 0), err = 0;
		socklen_t elen = sizeof(err);

		if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) != 0) {
			close(fd);
			return -1;
		}
		if (connect(fd, ai->ai_addr, ai->ai_addrlen) != 0) {
			if (errno != EINPROGRESS) {
				close(fd);
				return -1;
			}
			pfd.fd = fd;
			pfd.events = POLLOUT;
			pfd.revents = 0;
			if (poll(&pfd, 1, c->timeout_ms) != 1 ||
			    getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &elen) != 0 || err != 0) {
				close(fd);
				return -1;
			}
		}
		if (fcntl(fd, F_SETFL, flags) != 0) {
			close(fd);
			return -1;
		}
		tv.tv_sec = c->timeout_ms / 1000;
		tv.tv_usec = (c->timeout_ms % 1000) * 1000;
		if (setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) != 0 ||
		    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv)) != 0) {
			close(fd);
			return -1;
		}
	}
	return fd;
}

int cix_conn_open(const struct cix_client *c, struct cix_conn *conn)
{
	struct addrinfo hints, *list = NULL, *ai;
	char port[16];
	int gai;

	memset(conn, 0, sizeof(*conn));
	conn->fd = -1;
	g_client_error[0] = '\0';

	/* An address needs no resolver, and gets none. */
	memset(&hints, 0, sizeof(hints));
	hints.ai_family = AF_UNSPEC;
	hints.ai_socktype = SOCK_STREAM;
	hints.ai_flags = AI_NUMERICHOST | AI_NUMERICSERV;
	snprintf(port, sizeof(port), "%d", c->port);
	gai = getaddrinfo(c->host, port, &hints, &list);
	if (gai == EAI_NONAME) {
		hints.ai_flags = AI_NUMERICSERV;
		gai = getaddrinfo(c->host, port, &hints, &list);
	}
	if (gai != 0) {
		snprintf(g_client_error, sizeof(g_client_error), "cannot find \"%.180s\": %s", c->host,
		         gai_strerror(gai));
		return -1;
	}
	for (ai = list; ai != NULL && conn->fd < 0; ai = ai->ai_next)
		conn->fd = connect_one(c, ai);
	freeaddrinfo(list);
	if (conn->fd < 0) {
		/* A box whose CA has not been made yet has no certificate, so
		 * nothing listens there. */
		if (c->transport != NULL && errno == ECONNREFUSED)
			snprintf(g_client_error, sizeof(g_client_error),
			         "nothing answers on port %d, where it would be encrypted; a box with no CA "
			         "yet serves only plain HTTP (--plain)",
			         c->port);
		return -1;
	}

	if (c->transport != NULL) {
		conn->t = c->transport->open(conn->fd, c->host, g_client_error, sizeof(g_client_error));
		if (conn->t == NULL) {
			conn->refused = 1;
			close(conn->fd);
			conn->fd = -1;
			return -1;
		}
		conn->transport = c->transport;
	}
	return 0;
}

ssize_t cix_conn_read_once(struct cix_conn *conn, void *buf, size_t n)
{
	return conn->transport != NULL ? conn->transport->read_once(conn->t, buf, n) :
	                                 read(conn->fd, buf, n);
}

ssize_t cix_conn_read(struct cix_conn *conn, void *buf, size_t n)
{
	ssize_t r;

	do {
		r = cix_conn_read_once(conn, buf, n);
	} while (r < 0 && errno == EINTR);
	return r;
}

int cix_conn_write_all(struct cix_conn *conn, const void *buf, size_t n)
{
	return conn->transport != NULL ? conn->transport->write_all(conn->t, buf, n) :
	                                 cix_write_all(conn->fd, buf, n);
}

int cix_conn_pending(struct cix_conn *conn)
{
	return conn->transport != NULL ? conn->transport->pending(conn->t) : 0;
}

void cix_conn_close(struct cix_conn *conn)
{
	if (conn->transport != NULL)
		conn->transport->close(conn->t);
	if (conn->fd >= 0)
		close(conn->fd);
	conn->fd = -1;
	conn->transport = NULL;
}

/* Dynamically-growing read buffer -- same doubling pattern already
 * used by daemon/src/http.c's http_conn_feed(), so a large container
 * listing is never silently truncated by a fixed-size cap. */
struct read_buf {
	char *buf;
	size_t len;
	size_t cap;
};

static int read_buf_grow(struct read_buf *rb, size_t want_extra)
{
	size_t ncap;
	char *nb;

	if (rb->len + want_extra <= rb->cap)
		return 0;

	ncap = rb->cap != 0 ? rb->cap * 2 : 4096;
	while (ncap < rb->len + want_extra)
		ncap *= 2;

	nb = realloc(rb->buf, ncap);
	if (nb == NULL)
		return -1;
	rb->buf = nb;
	rb->cap = ncap;
	return 0;
}

static int read_all_response(struct cix_conn *conn, struct read_buf *rb)
{
	ssize_t n;

	rb->buf = NULL;
	rb->len = 0;
	rb->cap = 0;

	for (;;) {
		if (read_buf_grow(rb, 4096) != 0)
			return -1;
		n = cix_conn_read(conn, rb->buf + rb->len, rb->cap - rb->len);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			return -1;
		}
		if (n == 0)
			break;
		rb->len += (size_t)n;
	}
	return 0;
}

/* headers spans the status line plus every header line (each ending
 * "\r\n"), i.e. the header block excluding the final blank-line
 * "\r\n" that terminates it -- same convention as daemon/src/http.c's
 * find_content_length(), applied here to a response instead of a
 * request. Writes an empty string to out if name isn't present. */
static void find_header_value(const char *headers, size_t headers_len, const char *name,
                               char *out, size_t out_size)
{
	size_t name_len = strlen(name);
	size_t i = 0;

	out[0] = '\0';

	while (i < headers_len && !(headers[i] == '\r' && i + 1 < headers_len && headers[i + 1] == '\n'))
		i++;
	if (i < headers_len)
		i += 2;

	while (i < headers_len) {
		size_t line_start = i;
		size_t line_len;
		size_t colon;

		while (i < headers_len &&
		       !(headers[i] == '\r' && i + 1 < headers_len && headers[i + 1] == '\n'))
			i++;
		line_len = i - line_start;

		colon = 0;
		while (colon < line_len && headers[line_start + colon] != ':')
			colon++;

		if (colon < line_len && colon == name_len &&
		    strncasecmp(headers + line_start, name, name_len) == 0) {
			size_t vstart = colon + 1;
			size_t vlen;

			while (vstart < line_len && headers[line_start + vstart] == ' ')
				vstart++;
			vlen = line_len - vstart;
			if (vlen >= out_size)
				vlen = out_size - 1;
			memcpy(out, headers + line_start + vstart, vlen);
			out[vlen] = '\0';
			return;
		}

		i += 2;
	}
}

int cix_client_request(const struct cix_client *c, const char *method, const char *path,
                       const char *body, struct cix_response *out)
{
	return cix_client_request_with_auth(c, method, path, c->token[0] != '\0' ? c->token : NULL, body,
	                                    out);
}

/* do_one_request(): failed, and trying again would not help or would
 * make the request twice. */
#define CIX_CLIENT_FINAL (-2)

static int do_one_request(const struct cix_client *c, const char *method, const char *path,
                           const char *token, const char *body, struct cix_response *out)
{
	struct cix_conn conn;
	char header[2048];
	int header_len;
	char auth_line[128];
	struct read_buf rb;
	char *body_start;
	int status;
	size_t json_len;

	if (cix_conn_open(c, &conn) != 0)
		return conn.refused ? CIX_CLIENT_FINAL : -1;

	auth_line[0] = '\0';
	if (token != NULL && token[0] != '\0')
		snprintf(auth_line, sizeof(auth_line), "Authorization: Bearer %s\r\n", token);

	if (body != NULL) {
		header_len = snprintf(header, sizeof(header),
		                       "%s %s HTTP/1.1\r\nHost: %s\r\n%s"
		                       "Content-Type: application/json\r\nContent-Length: %zu\r\n\r\n",
		                       method, path, c->host, auth_line, strlen(body));
	} else {
		header_len = snprintf(header, sizeof(header), "%s %s HTTP/1.1\r\nHost: %s\r\n%s\r\n", method,
		                       path, c->host, auth_line);
	}
	if (header_len < 0 || (size_t)header_len >= sizeof(header)) {
		cix_conn_close(&conn);
		return -1;
	}

	if (cix_conn_write_all(&conn, header, (size_t)header_len) != 0) {
		cix_conn_close(&conn);
		return -1;
	}
	if (body != NULL && cix_conn_write_all(&conn, body, strlen(body)) != 0) {
		cix_conn_close(&conn);
		return -1;
	}

	if (read_all_response(&conn, &rb) != 0) {
		cix_conn_close(&conn);
		free(rb.buf);
		return -1;
	}
	cix_conn_close(&conn);

	/* Guarantee a trailing NUL so sscanf()/strstr() below never read
	 * past what we actually received. */
	if (read_buf_grow(&rb, 1) != 0) {
		free(rb.buf);
		return -1;
	}
	rb.buf[rb.len] = '\0';

	if (sscanf(rb.buf, "HTTP/1.1 %d", &status) != 1) {
		free(rb.buf);
		return -1;
	}
	out->status = status;

	body_start = strstr(rb.buf, "\r\n\r\n");
	out->json = NULL;
	out->body = NULL;
	out->body_len = 0;
	out->content_length = -1;
	out->content_type[0] = '\0';
	out->generation[0] = '\0';
	if (body_start != NULL) {
		size_t headers_len = (size_t)(body_start - rb.buf);
		char clen[32];

		find_header_value(rb.buf, headers_len, "Content-Type", out->content_type,
		                   sizeof(out->content_type));
		/* ADR-0339: the generation of an announced read's answer. */
		find_header_value(rb.buf, headers_len, "X-Cix-Generation", out->generation,
		                  sizeof(out->generation));
		/*
		 * Read rather than assumed from body_len, because a HEAD
		 * response declares a length it does not send (#498).
		 * Absent or unparseable leaves -1, which is "the response
		 * did not say" and not "zero".
		 */
		find_header_value(rb.buf, headers_len, "Content-Length", clen, sizeof(clen));
		if (clen[0] != '\0') {
			char *end = NULL;
			long v = strtol(clen, &end, 10);

			if (end != clen && v >= 0)
				out->content_length = v;
		}

		body_start += 4;
		json_len = rb.len - (size_t)(body_start - rb.buf);
		/* Cut short: an answer that is not whole is not an answer. The
		 * request itself arrived, so it is not made again. */
		if (out->content_length >= 0 && strcmp(method, "HEAD") != 0 && status != 204 &&
		    status != 304 && json_len < (size_t)out->content_length) {
			snprintf(g_client_error, sizeof(g_client_error),
			         "the answer was cut short (%zu of %ld bytes)", json_len,
			         out->content_length);
			free(rb.buf);
			return CIX_CLIENT_FINAL;
		}
		if (json_len > 0) {
			out->body = malloc(json_len + 1);
			if (out->body != NULL) {
				memcpy(out->body, body_start, json_len);
				out->body[json_len] = '\0';
				out->body_len = json_len;
			}
			out->json = json_parse(body_start, json_len);
		}
	}

	free(rb.buf);
	return 0;
}

/*
 * issue #20: do_one_request() above returns -1 for any transport-level
 * failure (connect/write/read error, or a malformed status line) -- a
 * momentary blip (the daemon mid-restart, a dropped packet) used to be
 * indistinguishable from a genuinely down daemon, both surfacing as
 * "cixctl: could not reach daemon" on the very first failed attempt.
 * Retries up to CIX_CLIENT_MAX_ATTEMPTS times with a short, fixed
 * backoff between attempts -- only ever on a transport failure, never
 * after a real HTTP response (even an error status like a 404/500 is a
 * real, deterministic answer, not a transient connectivity problem, and
 * is returned immediately on the first attempt). Total added latency in
 * the worst case (every attempt fails) is small and bounded
 * (CIX_CLIENT_RETRY_DELAY_MS * (CIX_CLIENT_MAX_ATTEMPTS - 1)), not an
 * open-ended hang -- this is deliberately just enough tolerance for a
 * real transient blip, not a substitute for a genuinely down daemon
 * eventually still failing.
 */
#define CIX_CLIENT_MAX_ATTEMPTS 3
#define CIX_CLIENT_RETRY_DELAY_MS 250

int cix_client_request_with_auth(const struct cix_client *c, const char *method, const char *path,
                                 const char *token, const char *body, struct cix_response *out)
{
	int attempt;

	/* A bounded request is one attempt: its timeout is the whole wait. */
	int attempts = c->timeout_ms > 0 ? 1 : CIX_CLIENT_MAX_ATTEMPTS;

	for (attempt = 1; attempt <= attempts; attempt++) {
		int rc = do_one_request(c, method, path, token, body, out);

		if (rc == 0)
			return 0;
		if (rc == CIX_CLIENT_FINAL)
			break;
		if (attempt < attempts)
			usleep(CIX_CLIENT_RETRY_DELAY_MS * 1000);
	}
	/* A bounded request is completion's, which says nothing. */
	if (g_client_error[0] != '\0' && c->timeout_ms <= 0)
		fprintf(stderr, "cixctl: %s: %s\n", c->host, g_client_error);
	return -1;
}

void cix_response_free(struct cix_response *r)
{
	json_free(r->json);
	r->json = NULL;
	free(r->body);
	r->body = NULL;
	r->body_len = 0;
}
