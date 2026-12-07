# 0421 — A container starts from its image unless it declares otherwise

## Status

Accepted on 2026-12-06 by the owner (*"Ok agree, yes adr accepted"*), with `ephemeral` as the default after weighing `persistent` (*"Do we want persistent as default?"*): a persistent tree is kept only until the next roll, so a persistent default loses state at an unplanned moment. The owner chose the shape the same day: *"it's a container setting, with ephemeral as default"*.

## Context

A container's rootfs is a btrfs snapshot of its image version ([ADR-0341](0341-a-containers-rootfs-is-a-snapshot-on-its-images-filesystem.md)). [ADR-0277](0277-a-container-rootfs-is-derived-from-its-image.md) keeps that snapshot across starts for as long as it was seeded from the image version the container runs, and sets it aside only when that version changes. So a write outside a volume survives every restart until the next roll or a delete.

Measured on the site box on 2026-12-06 with a throwaway container on `base`, `restart: always`, whose one service printed `FRESH` and wrote `/etc/rootfs-probe` when the file was absent, `PERSISTED` when it was present, and then exited 1 with `on_exit: fail-container`. The first run printed `FRESH`, and the next two crash restarts printed `PERSISTED`.

The owner's expectation was the opposite: a container is ephemeral except for its volumes. It surfaced when the site engineer asked whether a test runner could reset itself by exiting. The current rule has three costs:

- **A start is not reproducible.** The same container on the same image version behaves differently depending on what an earlier run left behind, and a roll erases it without warning. ADR-0277 states the rule ("anything that must outlive an image version belongs on a volume") but enforces it only at a roll.
- **State hides outside volumes.** A service that keeps keys or a database under `/etc` or `/var` works until the next roll and then loses it. Nothing shows the operator that the state exists.
- **Resetting needs a delete.** A container cannot return to its image except by being deleted and created again, which needs `containers:write`.

## Decision

**A container's rootfs is a new snapshot of its image version at every start, unless its definition declares `rootfs: "persistent"`. Volumes are unaffected.**

1. **The field.** `rootfs` is `"ephemeral"` (the default) or `"persistent"`, on the container's definition, in the contract, cixctl, the dashboard and deployments. `persistent` is today's ADR-0277 rule, kept exactly.
2. **What a start is:** every time cixd creates the container's processes. That covers a crash restart, the restart timer, boot autostart, an operator's start, a re-apply that restarts (ADR-0392), a roll and ADR-0346's retried restarts. It is not a start when the container's processes keep running: an in-place control-plane switch (ADR-0375), pause and unpause, or cix-init restarting one service inside a running container (`on_exit: restart`). A service that wants a fresh tree exits the container (`on_exit: fail-container`).
3. **One place.** The create's rootfs block decides keep or reseed with one function, `rootfs_needs_reseed()`, which gains the field. The old tree leaves through ADR-0341's discard queue, never deleted on the loop. A reseed is one snapshot ioctl, the same cost as a roll.
4. **A live field.** Changing `rootfs` is stored without a restart (ADR-0399's live-field rule): nothing derived from it is held anywhere but the body, and it takes effect at the next start.
5. **What a container wrote is a read.** `GET /v1/containers/{name}/rootfs/changes` lists the paths that differ between the container's rootfs and the image version it was seeded from: added, changed (content, mode or owner) and removed. It is walked in a helper child and the request parks on it (ADR-0342's park, one more kind), because it walks two trees. It is useful in its own right ("what has this container written outside its volumes") and it is the audit for the default's change. For an ephemeral container it shows what the current run wrote.

### Two releases

- **A:** the read (5) and the field (1 to 4), with the default still `persistent`, so no running container changes behaviour. The site's containers are audited with the read. Each container that needs its writes is given a volume, which is preferred, or `rootfs: "persistent"` in its deployment, in the site's own repository.
- **B:** the default becomes `ephemeral`, once the site's deployments declare what A's audit found. A container read reports the effective value, so no client has to know the default.

## Consequences

- A start is reproducible: the image plus the volumes, nothing else. A roll no longer erases writes that every restart had been keeping.
- State outside volumes becomes visible (the changes read) and deliberate (`persistent`).
- A test runner resets itself by exiting, with no credential.
- A service that today keeps state outside a volume loses it at its first start after release B unless its deployment declares `persistent` or gives it a volume. That is why A ships first and the audit is done before B.
- ADR-0277's keep rule stays, as the `persistent` mode.

## Alternatives

- **Ephemeral for every container, no setting.** Simplest, but some services need a writable tree that outlives a restart and have no volume yet. The owner chose a setting.
- **Persistent by default, ephemeral as an opt-in.** Changes nothing for anyone, and leaves the platform's default contradicting what the owner expects a container to be.
- **Reset on request (`POST /v1/containers/{name}/reset`).** A second operation where a property of the container is the fact, and it still needs a credential to call.

## Implementation note (2026-12-07)

Release A shipped as 0.2.57-769 and -770, and release B as 0.2.57-771. The audit between them was done the same day, read-only, at the owner's direction (*"I don't think we should wait for an ok, this is the right think to do"*), rather than by the site engineer after a restart of every container. A read with no staging record only over-reports, since cixd's own files show unstaged, and it never hides a container's own write, so a restart was not needed to audit. Of the 38 site containers, the 35 readable without an owner's session wrote nothing worth keeping outside their volumes: Python bytecode caches (dav, searxng), keepalived's `rt_addrprotos.d` file (cr-1, cr-2), chrony's socket (ntp-1, ntp-2) and dhcpcd leases (br-1, br-2), all made again at a start. git, chat and chat-web are owner-only (ADR-0412) and were left to the owner to read.
