# 0435 — A container can be given the host's virtualisation

## Status

Accepted on 2026-12-27 as an ordinary device under [ADR-0344](0344-a-device-is-one-record-with-one-state-and-every-grant-asks-it.md). The owner was told what it opens before it was built. It is needed first to measure whether a test can run inside a virtual machine ([ADR-0434](0434-a-change-is-tested-on-the-server-and-publishes-nothing.md)).

## Context

The site box has `kvm` and `kvm_amd` loaded, and `GET /v1/devices` did not list `/dev/kvm` (both read on 2026-12-27). So no container could be given it, and a virtual machine in a container ran only by software emulation.

## Decision

**`/dev/kvm` is one record, `misc:kvm`, granted like any other device.**

1. **A new kind, `misc`**, for a node the host offers as a whole and that belongs to no hardware of its own. It has no parent. `misc:kvm` is the only one, and another needs a reason of its own.
2. **It never conflicts.** Each machine belongs to whoever opened it, so several containers may hold the device at once, as they may `gpu:kfd`.
3. **It is listed only while the kernel has it.**
4. **Nothing gets it by default.** A container's definition names it.

## Consequences

- A container that holds it can run virtual machines at the processor's speed. It gains nothing on the host's disks or network by that.
- It can reach one more part of the kernel, and a fault in KVM would then be a way out of the container. So it is for a container that needs it, and that container should have no other rights it can do without.

## Alternatives

- **Give it as part of `privileged` or a capability.** Cix grants devices by name, one at a time. A second way to the same node would be a second answer to who holds it.
- **List it under `pci`, with the processor.** The processor is no PCI function, and a record's parent is a fact, not a picture.
