# 0417 — A roll whose create is refused is retried, not rolled back

## Status

Accepted on 2026-12-06 as the fix #756 asks for. The ask is the issue's own; the owner has not ruled on it separately, and can reverse it with a superseding ADR. It supersedes one trigger of [ADR-0323](0323-every-package-can-roll-discovery-authentication-and-a-green-build.md)'s runtime rollback, "the rolled version cannot be created at all, on the roll or on a crash restart". The other two triggers stand.

## Context

ADR-0323 rolls a container back to the image version it ran before a roll, and marks bad every package that differs between the two versions, when the rolled container is not ready at the end of its window, exits three times quickly, or cannot be created.

Measured on the site box on 2026-11-27 (#756): a router container's roll onto a version that added two packages failed at create with `container_create: container_net_host_setup: Input/output error`.
- The kernel log showed veths created and moved for interfaces 0 to 4, and none for interface 5.
- The daemon marked both new packages bad and rolled the container back. The re-create on the old version succeeded in the same second.
- The container's roll-group peer had been created on the new version nine seconds earlier with the same six networks.

A create fails before the container's own process runs: cgroup, network, mounts, staging, and the wait for cix-init, which the daemon stages and which is freestanding (ADR-0260). None of it reads the rolled version's packages. So the mark named the wrong cause and held two good packages until an operator cleared them. An image that cannot run at all already has its own wait (ADR-0270), which ADR-0346 routes to.

## Decision

**A rolled container whose create is refused is retried on ADR-0346's backoff, with its roll still pending, and nothing is marked bad.**

- **Both entry points:** the rolling-restart replay and the crash-restart timer call `roll_create_refused()`. That logs the refusal once and hands it to `restart_was_refused()`, the one remedy ADR-0346 defines.
- **The probation starts when a create succeeds.** A retried create that comes up on the rolled version starts the roll watch then (`start_roll_watch()`). The verdicts that do judge the version still roll back and mark it: not ready at the window's end, or three quick exits.
- **The roll group stays held** while the roll is pending, as ADR-0401 decides for any unconfirmed roll. The peer that is still on the old version therefore keeps serving.
- **Clearing a mark runs the rolling pass at once** (`DELETE /v1/pkg/bad-versions/{name}/{version}`). The followers it held back roll then, not when some unrelated package job next ends.

## Consequences

- A host-side failure no longer withholds a good package version from every follower.
- **The cost:** a container whose rolled create keeps being refused stays down on its retries, where ADR-0323 brought it back on the old version. The retries are said once and bounded by ADR-0346's cap. The roll group keeps a redundant pair serving. A stop or a DELETE ends the retries, and an operator who wants the old version back re-applies the deployment pinned to it.
- Why `container_net_host_setup` failed on that attempt is not established; that is #757.

## Alternatives considered

- **Roll back without marking.** This keeps the container up. But the rolling pass would roll it straight back onto the same version, and with no mark and no backoff that is a loop. It would also need a second retry mechanism beside ADR-0346's.
- **Mark only on a repeated refusal.** A host-side cause can repeat too, and the mark would still name the wrong thing.
