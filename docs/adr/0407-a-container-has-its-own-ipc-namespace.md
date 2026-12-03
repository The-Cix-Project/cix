# 0407 — A container has its own IPC namespace

## Status

Accepted on 2026-12-03 by the owner (*"Build it, reboot now"*, to the kernel change this decision completes), for PostgreSQL and every container after it.

## Context

PostgreSQL's postmaster creates a small System V shared-memory segment that guards its data directory against a second postmaster, whatever `shared_memory_type` says. The kernel had no System V IPC, so psql-1's bootstrap failed with `could not create shared memory segment: Function not implemented` (measured on the box, 2026-12-03). The kernel config had left System V IPC, POSIX message queues and the IPC namespace out together while nothing used them, and said all three would go in together when a package needed them. kernel@7.3.5-10 (cix aaeccb20) enables `SYSVIPC`, `POSIX_MQUEUE` and `IPC_NS`.

The kernel option alone isolates nothing. cixd created containers with new PID, mount, UTS, network and cgroup namespaces, and no IPC namespace, so every container would share the host's System V IPC: one container could see, attach to or remove another's segments, semaphores and queues, and two PostgreSQL servers would compete for keys in one space.

## Decision

**Every container cixd creates, build containers included, gets its own IPC namespace (`CLONE_NEWIPC`), and a console or exec into a container joins it.**

- **Both create sites ask for it**: an ordinary container (`main.c`) and a package build container (`pkg.c`).
- **A console joins the container's IPC namespace** with its others (`exec.c`'s `join_namespaces()`), so what a shell there sees (`ipcs`) is the container's.
- **It ships after the kernel.** `clone3()` with `CLONE_NEWIPC` on a kernel without `IPC_NS` fails, so the cix release that carries this is published only once the box runs kernel@7.3.5-10. A slot's root and kernel are staged together, so a rollback returns both.

## Consequences

- Containers running when the release switches in place keep the IPC namespace they started with, the host's, until they next restart. PostgreSQL works either way; the isolation is complete once every container has restarted.
- POSIX message queues work through their system calls; nothing mounts an `mqueue` filesystem, which only `ls /dev/mqueue` would need.

## Alternatives

- **The kernel option without the namespace.** PostgreSQL would run, but every container would share one System V IPC space with the host, which is the cross-container visibility every other namespace here exists to prevent.
- **An IPC namespace only for containers that ask for one.** A per-container option for something every container should have is a default that can be forgotten.
