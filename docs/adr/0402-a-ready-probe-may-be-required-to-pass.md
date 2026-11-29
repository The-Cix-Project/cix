# 0402 — A ready probe may be required to pass

## Status

Accepted on 2026-11-29, when the owner asked for this work (*"yes"*, to doing cix#776 with cix#774). That a rolled container whose required probe never passes goes back and marks its version bad (Consequences) follows from ADR-0323 unchanged, and was reported to the owner with the release.

## Context

A service's `ready` probe (ADR-0260) has a timeout, default 30 s and at most 300. When it expires, cix-init reports `CIXINIT_FAIL_PROBE`, marks the service ready anyway, and cixd logs `service X ready (probe timed out; proceeding)`. That is right for start order: one slow probe must not hold every service after it for ever.

It is wrong when ready is what something else waits on. A roll group (ADR-0385) waits for every member to be running and ready before the next one restarts. ADR-0401 makes a group's first member a canary, judged by whether it stays ready through its rollback window. The site's two VPN exits carry a probe that passes only when the WireGuard tunnel has a recent handshake, so that a rolled exit with a dead tunnel holds the other one. After the timeout it does not: the dead exit counts as ready and the second exit is taken down (cix#774).

Reading cix-init for this found a second fault. For a `command` probe the supervision turn returned before the deadline check, so a command probe that never passed was never timed out. The service stayed not ready for ever, which is the opposite of what the contract says of every probe.

## Decision

**A probe may declare `required: true`. A required probe that has not passed by its timeout keeps the service not ready: the timeout is reported once, probing goes on, and the service becomes ready the moment the probe passes.**

1. **A field of the probe.** `ready: {tcp_port: 51821, timeout_seconds: 60, required: true}`. It is false by default, so every existing deployment keeps its behaviour.
2. **Reported, not failed.** At the deadline cix-init sends `CIXINIT_EV_FAILED` with `CIXINIT_FAIL_PROBE` and detail 1, once per start of the service, and cixd logs it as a warning that the service stays not ready. The service's state stays starting, so the container is not ready, and nothing ends: the service is not killed, restarted or failed.
3. **The deadline holds for all three kinds.** A `command` probe now meets the same deadline as `tcp_port` and `socket`: treated as ready when not required, kept not ready when required. A command probe still running when it is treated as ready is killed.
4. **One wire field.** `struct cixinit_service` gives one of its reserved ints to `ready_required`, and `CIXINIT_VERSION` becomes 5. A container gets the cix-init of the cixd that starts it, so the two always agree. A container that keeps running across an in-place switch (ADR-0375) keeps its old cix-init until its next start: its read shows `required` from its definition, and the behaviour arrives with the restart.

## Alternatives

- **Make every probe required.** Simpler, and it breaks start order for every service whose probe is slow or whose check depends on something outside the container. The default stays as it was.
- **A per-roll-group setting instead.** What must pass is a property of the service, known to whoever writes its probe. A group-level switch would make a member's readiness mean different things depending on which group it is in.
- **A longer timeout.** At most 300 s, and it only delays the same wrong answer.

## Consequences

- Services that declare `after` a service with a required probe wait for it for ever if it never passes. That is what required means, and the deployment says it.
- **A rolled container whose required probe never passes goes back** after its rollback window (ADR-0323), and the package versions the roll brought are marked bad, even when the cause was outside the container: a dead upstream, a peer that is down. The mark holds that version back until a newer one arrives or an operator clears it (`DELETE /v1/pkg/bad-versions/...`). That is the safe direction for a redundant pair, and it is the reason the probe exists.
- A container with a required probe that never passes is running and not ready, and every surface already shows that.

## Live checks

- A service whose required probe never passes: after its timeout the log says it stays not ready, its container reads `ready: false`, and it becomes ready when the probe starts passing.
- A command probe that never passes, not required: after its timeout the service is treated as ready.
