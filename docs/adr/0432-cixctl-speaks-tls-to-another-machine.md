# 0432 — cixctl speaks TLS to another machine

## Status

Accepted on 2026-12-24, for #830. The owner asked for the work to go on after it was named as next. It was reported to the owner before release, since it changes how every remote `cixctl` is called.

## Context

`cixctl` spoke plain HTTP only. The password at `login`, the session on every later request, a deployment's secrets, and everything typed into a console crossed the network readable by anyone on the way. cixd has served HTTPS since ADR-0059, with a certificate from the box's own CA, and the dashboard uses it.

The host's certificate named only its DNS name. `cixctl` took only an IPv4 address.

## Decision

**To any other machine, `cixctl` connects over TLS on port 443 and verifies the certificate: a CA this machine trusts must have signed it, and it must name the host that was dialled. There is no option to skip either check.**

1. **Plain HTTP is asked for by name.** `--plain` uses port 80 and says on the terminal that passwords and answers cross unencrypted. Loopback stays plain, since nothing leaves the machine.
2. **What is trusted:** the machine's own store, the CA bundle cixd stages into every container, and the CAs given with `cixctl trust add FILE`, kept in `~/.cixctl_ca.pem`. A container on the box needs nothing. Another machine needs the box's root CA once, unless its system store already has it.
3. **A name or an address.** `--host=` is resolved, and the host's certificate carries the address its API is served on beside its FQDN, so both verify. cixd reissues that certificate when its names no longer match, at ADR-0431's hourly look.
4. **A refusal says what to do:** an unknown CA names `cixctl trust add`, a wrong name says which name was asked for, and a port without TLS says to leave `--port` out.
5. **One transport for the client.** `struct cix_conn` carries requests and console sessions alike, and `client/src/tlsclient.c` is the only TLS client code. The daemon's tests link the client without it, and need no libssl.
6. **An answer cut short is an error.** Its length is compared with `Content-Length`, over either transport, and a request that was answered is not sent again.

## Alternatives

- **Remember the certificate at first contact, as ssh does.** The first contact is then the one nobody checks, and the box has a CA whose certificate can be checked. The dashboard gives that certificate out, and a machine that already trusts it needs no step at all.
- **An `--insecure` flag.** It would end up in every script. `--plain` is at least honest about what it gives.
- **Fall back to plain HTTP when TLS fails.** Whoever sits on the network could make it fail.
- **Take plain HTTP away from cixd too.** Decided against by the owner on 2026-12-24 (*"we need to keep it, and it's cool configurable on cix"*). cixd keeps serving it, and an operator turns it off with `daemon-config set --http-enabled=false`.

## Consequences

- **A script that says `--port=80` to another machine stops working** until it drops the port, or adds `--plain`.
- The `cixctl` package needs `openssl` at run time.
- A box with no CA yet has no certificate and serves only plain HTTP; `cixctl` says so when the encrypted port does not answer.

## Live checks

- `cixctl --host=<name> boot` from another machine, with no port, answers.
- `test_https_chain` refuses an unknown CA and a certificate for another name, accepts the box by address once its CA is trusted, and gets an error from the plain port in bounded time.
