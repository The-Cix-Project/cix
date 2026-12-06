#ifndef HTTPCLIENT_H
#define HTTPCLIENT_H

#include "json.h"

/*
 * A small, reusable HTTP/1.1 client for talking to the Cix REST
 * daemon (docs/api/openapi.yaml) -- used by cixctl (cli/) and by
 * the daemon's own test suite (test/test_daemon.c), so there is one
 * implementation of "how to talk to the API," not two.
 */

struct cix_client {
	char host[64];
	int port;
	/* ADR-0144: an optional session token, attached automatically by
	 * plain cix_client_request() (see cix_client_set_token() below) once
	 * set -- 64 comfortably fits the daemon's own real 48-hex-char
	 * token (HOSTAUTH_TOKEN_LEN, daemon/include/hostauth.h) without
	 * this client-side header needing to depend on that daemon-only
	 * one. Empty means "no session," identical to today's behavior. */
	char token[64];
	/* ADR-0418 decision 5: when positive, the request is one attempt
	 * (no retry), and its connect, each send and each receive give up
	 * after this many milliseconds. Completion sets it so an unreachable
	 * or slow daemon means no candidates, never a terminal that hangs.
	 * 0, what cix_client_init() leaves, retries and waits as long as
	 * the request takes. */
	int timeout_ms;
};

#define CIX_CONTENT_TYPE_MAX 64

struct cix_response {
	int status;
	char content_type[CIX_CONTENT_TYPE_MAX]; /* empty string if no Content-Type header was present */
	char *body;                             /* raw response body, NUL-terminated; NULL if empty */
	size_t body_len;
	/*
	 * What the response's own Content-Length header declared, or -1
	 * if it carried none. Distinct from body_len, which is what
	 * actually arrived -- for every ordinary response the two agree,
	 * and for a HEAD they deliberately do not (#498): a HEAD
	 * declares the size a GET would have returned and sends no
	 * bytes, so the only way to check that a HEAD described its
	 * resource correctly is to read the header rather than count
	 * the body.
	 */
	long content_length;
	/*
	 * ADR-0339: the response's X-Cix-Generation, "<epoch>.<generation>"
	 * -- which generation of an announced read this answer is. Empty
	 * when the response carried none (a change, a stream, a derived
	 * read, or a daemon that predates the header).
	 */
	char generation[48];
	struct json_value *json; /* NULL if the body was empty or not valid JSON (e.g. a 204) */
};

void cix_client_init(struct cix_client *c, const char *host, int port);

/*
 * ADR-0144: sets (or, with token == NULL/"", clears) the session token
 * every subsequent plain cix_client_request() call on c automatically
 * attaches as its own Authorization header -- callers that already
 * have a session (cixctl's own persisted-token load at startup, the
 * web dashboard's login flow) call this once instead of switching
 * every call site over to cix_client_request_with_auth() themselves.
 */
void cix_client_set_token(struct cix_client *c, const char *token);

/*
 * Opens a raw, connected TCP socket to c's host/port -- the same
 * connect logic cix_client_request() uses internally, exposed for
 * callers that need the fd itself rather than one request/response
 * round trip (currently only client/src/console.c's WebSocket upgrade,
 * which cix_client_request() has no way to express: the connection
 * outlives a single response). Returns the fd, or -1 on failure.
 */
int cix_client_connect_raw(const struct cix_client *c);

/*
 * Performs one request/response round trip: connects, sends method+
 * path+body (body may be NULL for no request body), reads the full
 * response (dynamically-sized -- no fixed cap on response size). On
 * transport failure (connect/write/read error, or a malformed status
 * line) returns -1 and *out is untouched. On success returns 0 and
 * fills *out; caller must cix_response_free() it.
 *
 * issue #20: internally retries a transport-level failure up to
 * CIX_CLIENT_MAX_ATTEMPTS times with a short fixed backoff before
 * finally giving up and returning -1 -- a single transient blip (the
 * daemon mid-restart, one dropped packet) no longer looks identical to
 * a genuinely down daemon on the very first attempt. Never retries
 * after a real HTTP response of any status -- an error status is a
 * real, deterministic answer, returned immediately, not retried.
 */
int cix_client_request(const struct cix_client *c, const char *method, const char *path,
                       const char *body, struct cix_response *out);

/*
 * Same contract as cix_client_request() (including its retry behavior),
 * with a real "Authorization: Bearer <token>" header attached --
 * ADR-0144's own host-auth work (cixctl's own login/logout, and
 * every write command once a session is active, plus this daemon's
 * own test suite). token may be NULL (identical to a plain
 * cix_client_request() call in that case) -- callers that don't yet
 * have a session use this directly rather than needing two
 * near-duplicate call sites.
 */
int cix_client_request_with_auth(const struct cix_client *c, const char *method, const char *path,
                                 const char *token, const char *body, struct cix_response *out);

void cix_response_free(struct cix_response *r);

#endif /* HTTPCLIENT_H */
