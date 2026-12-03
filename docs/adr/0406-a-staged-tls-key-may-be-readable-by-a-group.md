# 0406 — A staged TLS key may be readable by a group

## Status

Accepted on 2026-12-03 by the owner (*"continue"*, in this session, to the proposal stated below; and *"What's area you waiting for"*, relayed from the session that runs the site's operations), for the site's PostgreSQL pair and any TLS server that does not run as root.

## Context

A container with `pki_issue` or `pki_cert` gets `tls.crt` (0644) and `tls.key` (0600) staged into `pki_cert_dir`, both owned by root as the container sees it. A server that drops to its own user cannot read that key. PostgreSQL runs as uid 70, refuses to run as root, and reads `ssl_key_file` only when it is 0600 and owned by its own user, or 0640, owned by root and readable by its group. The `postgresql` image carries no `chown`, and a container that changes its own key's ownership after start would be a second writer of an identity the daemon stages (ADR-0389: a container's identity is never written after it starts).

`stage_container_file()` already takes a mode, an owner and a group, and shifts both ids by the container's id offset; the key's call passed neither.

## Decision

**A container definition may carry `pki_key_gid`: a group id, as the container sees it. With it, `tls.key` is staged root:<gid>, mode 0640. The certificate is unchanged.**

- **Root keeps the key; the group only reads it.** That is the form PostgreSQL accepts, and it suits any server that starts as a service user: the user is put in the group, and nothing it runs can rewrite the key.
- **Only with a certificate to stage.** Without `pki_issue` or `pki_cert` it is a 400, checked before the create's first write, so a re-apply is refused before anything stops (ADR-0403). A value outside 0-65535 or not a whole number is a 400.
- **The declared mode is set every time.** `open()` applies a mode only when it creates the file, and through the umask. `stage_container_file()` now sets the declared mode with `fchmod()` after the chown, so a key staged again over an earlier copy, or a definition that gains `pki_key_gid`, gets the mode it asks for. Every caller already passes a deliberate mode, so nothing else changes.

## Consequences

- Any process in that group can read the private key. The group is the operator's choice, and it should hold only the service that serves TLS.
- No change for a container without the field: the key stays root-only 0600.

## Alternatives

- **An owner uid as well** (`tls.key` 0600 owned by the service user). PostgreSQL accepts it too, but it gives the service the right to change the key's mode and to replace the file's contents in place; a group read is the smaller grant.
- **`chown` in the container's start script.** Needs a tool the image does not carry, and makes the container a second writer of the identity the daemon staged.
