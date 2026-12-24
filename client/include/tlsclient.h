#ifndef TLSCLIENT_H
#define TLSCLIENT_H

#include "httpclient.h"

/*
 * ADR-0432: cixctl's TLS. The one place a client of this project verifies
 * a daemon's certificate, as curlfetch_perform() is for what cixd fetches.
 * A program that links only httpclient.c speaks plain HTTP and needs no
 * libssl; this file is what adds it.
 *
 * The certificate must chain to a CA this machine trusts -- its own store,
 * the CA bundle cixd stages into a container, or one given with
 * `cixctl trust add` -- and must name the host that was dialled, by name
 * or by address. There is no way to skip either check.
 */
const struct cix_transport *cix_tls_transport(void);

/* `cixctl trust [ls] | add PATH | rm FINGERPRINT`. Returns the exit code. */
int cix_trust_command(int argc, char **argv);

#endif /* TLSCLIENT_H */
