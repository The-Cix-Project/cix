# 0431 — Certificates renew themselves

## Status

Accepted on 2026-12-24, for #841. It follows from the owner's direction of that day that updates cost the operator nothing (*"I want it completely frictionless"*), said about a container's packages; it was reported to the owner with the release that carries it.

## Context

A certificate made with `pki_issue` or `POST /v1/pki/certs` is valid for a year unless told otherwise, and nothing looked at its end. A restart staged the same certificate again. It was made anew only when its names changed (#778), or when the container was deleted and created. So every certificate on a host would have stopped being accepted a year after it was made, the directory servers' and the host's own among them, with nothing said beforehand.

## Decision

**cixd looks at every certificate once an hour. One in the last third of its life gets a new certificate, and what runs on the old one is put on the new one, by itself.**

1. **A third of the length, not a number of days.** A year's certificate is renewed about four months before its end, and a week's a little over two days before. An outage of the CA or the host has that long to be put right.
2. **The same key.** The new certificate has the old one's key, names, owner and length. A certificate no container owns is a durable identity (ADR-0280), and a client may have pinned its key, or be holding the key from the one time the API gave it. `GET /v1/pki/certs/{name}` then gives such a holder all it needs. It also makes a renewal a signature and nothing more, so it is done on the event loop.
3. **A container restarts onto it.** Each running container remembers the serial of the certificate it was started with, across an in-place switch too. When the certificate by that name has another serial, the container is restarted through the rolling restart, so a roll group keeps its other members up (ADR-0385) and a version marked bad is not brought in. It restarts once.
4. **It compares, rather than acting on the renewal.** So a certificate replaced any other way (an operator's, a CA reset, an import) is put in force the same way within the hour, and a restart lost to a reboot is not lost.
5. **The host's own certificate** is loaded into the running HTTPS listener. An open session keeps the one it began with.
6. **Containers with `restart: "no"`** are never restarted by the daemon, for this either. They take the new certificate at their next start.
7. **A renewal that fails is logged once** and tried again every hour.

An owner-only container renews like any other (ADR-0412): it is the daemon's own work, as its rolls are.

## Alternatives

- **Renew at a container's start.** Containers restart often, since their images roll, so most would be renewed in passing. A container that does not restart is exactly the one that would expire, and the check would then live in two places.
- **A new key each time.** The usual advice for a public web server. Here it would break whoever holds or pins a durable identity's key. An operator who wants a new key deletes the certificate and makes it again.
- **Write the new files and signal the service** (ADR-0384's `reload_signal`). Not every program re-reads a certificate on its signal, and nothing would say which did not. One short restart every eight months is certain.
- **A schedule the operator can see and change.** It would exist only on hosts installed after it, since a saved schedule file is never added to (ADR-0316).

## Consequences

- A year's certificate means one restart of its container about every eight months, if nothing else restarted it before.
- A container that was already running when this release arrived has no recorded serial. It is left alone until its next start, which records one.
- **The intermediate CA is renewed too, since 0.3.0-39 (#844)**: by the root, for the same key and name, so what it signed still verifies. A container counts as holding an older certificate when either of the two it was given is not the one there is now. No certificate is made to outlive its issuer.
- **The root is not renewed.** What trusts it is outside the host, so a new end date reaches a device only when someone gives it the new certificate. #844 stays open for saying so in time.

## Live checks

- `GET /v1/pki/certs` shows a later `not_after`, and the log says `its certificate was near its end and has been renewed`.
- `test_cert_renewal` delays setup past the old deadline and checks that the intermediate still has its original serial (#865). After recording serials, keys and process IDs, it creates `test-cert-renewal-ready` in the data directory. The daemon then advances the date by 300 days for one check. During that check, both certificates are renewed with their keys kept, both containers restart onto them once, and a `restart: "no"` container keeps running.
