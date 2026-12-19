# 0425 — A container's veth host end is named from its pidfd

## Status

Accepted on 2026-12-15, by the engineer on #795, within the design the project manager delegated to the engineer (wanted item 2 only: a name that cannot collide with a leftover).

## Context

The host end of a container's Nth veth was named `vh<child pid>-<idx>` (`src/container_net.c`), and a live attach `vh<pid>-a<idx>`. A link name is host-global, and a pid is reused: the site box's pids wrap low (highest seen in a host link name: 32262). A container whose pid equals that of an earlier container whose link leaked was refused with `rtnl_veth_create: File exists`. Three such refusals in seven days on the site box (#795), each retried successfully by ADR-0346 seconds later. 66 leaked `vh*` links were measured on one bridge. Why they leak is not established and is not decided here.

The name was derived at four places (create, live attach, the ports listing, the stats read) from `e->handle.pid`.

## Decision

The host end is `vh<hex pidfs inode of the container's pidfd>-<idx>`. A pidfs inode is a 64-bit id allocated once per pid structure and not reused within a boot, so a leftover from an earlier container can never carry the name of a later one. Links do not survive a reboot.

- `container_veth_host_name_for(pidfd, idx, ...)` in `src/container_net.c` is the one rule. Create and live attach call it; the registry records the result. There is no second spelling.
- A name that would not fit a 15-character link name is an error, never truncated.
- A live attach no longer carries an `a` in the name; its index is the container's `net_count` before the attach, which no create-time index of the same process reaches.
- The container end (`vc<pid>-<idx>`) is created in the host namespace only for an instant and is moved out; a leftover one lives in the leaked namespace, so it cannot collide. It is unchanged.
- **The name is recorded, never derived again.** `registry_create()` stores each creation-time host end in the attachment's `host_end`; a live attach keeps its name in `veth_host`. `container_veth_host_name()` reads those two and nothing else, so it needs no pidfd and a container started before this release keeps the name it really has. The handover record carries `host_end` as an optional field (ADR-0375); a record from a predecessor without it gets `vh<pid>-<idx>` for each creation-time attachment, once, when it is read, because that is the name that predecessor gave. After the next start the container has a new-rule name.
- No alias for the old spelling anywhere else: nothing creates a link in the old scheme, and a leftover one is nothing's.

## Consequences

- A create no longer fails on another container's debris.
- A leaked link is still a bug; finding what holds the namespaces and listing and removing leaked ports are separate tickets.
- Pidfs inode numbers need kernel 6.9 or later, which the platform's kernel (7.x) has.
- Not verified on real hardware: the leftover-collision case against a real leaked link, because no root test host exists (IT, 2026-12-15). The build container covers the name rule and that the old `vh<pid>-<idx>` name is free while the container lives.

## Alternatives

- **Pid plus the process start time:** a short hash can still collide, so it only shrinks the problem.
- **A per-daemon counter:** it restarts with the daemon, so leftovers of an earlier daemon could collide.
- **A kernel-assigned name (`vh%d`):** the registry would have to store every host end, and the handover record would grow, for no gain over an id the kernel already makes unique.
- **Deleting a link in the way before creating:** it would remove a live link that something else holds, hiding the leak.
