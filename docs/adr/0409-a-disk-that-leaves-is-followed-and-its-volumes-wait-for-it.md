# 0409 — A disk that leaves is followed, and its volumes wait for it

## Status

Accepted on 2026-12-04 by the owner (*"Let's fix the drive and disk naming issue"*, then *"Let's fix that?"* for the containers using a disk that left), for #745.

## Context

Measured on the box, 2026-12-04. The backup disk was unplugged and plugged back in while the daemon ran. It came back as `sdc`, its role still named `sdb` and nothing mounted it, so volume backups and configuration snapshots had nowhere to write until a reboot. Start already followed a disk to a new kernel name by its filesystem UUID (#255); nothing did while the daemon ran. Three further faults sat beside that one:

- **The role list showed one disk twice.** sda appeared with one filesystem UUID under two records, after the 5 TB disk had once come back as sdb and been given its role again under that name.
- **The old mount stayed.** It held the vanished device, which is the likely reason the disk could not have its name back (not established). Nothing stopped a backup writing into a filesystem that was gone.
- **A volume on an absent disk got a fallback directory.** `volume_host_path()` gave a volume placed on a disk the default directory when the disk was absent or unmounted. A container restarted then got an empty tree on the OS disk and wrote its data there. A running container keeps a mount of the vanished filesystem.

## Decision

**A disk is its filesystem, wherever the kernel puts it. A role, a backup target and a volume follow the filesystem; a disk that leaves gives its name back; and what depends on it waits for it rather than using something else.**

- **Follow at run time.** After each disk snapshot, a role whose filesystem UUID appears under another name moves to it (`diskrole_follow()`). The volume-backup and configuration-backup targets keep the UUID beside the name and move with it (`diskrole_follow_reference()`), as do volumes placed on a disk (`volume_follow_disks()`).
- **Mount on appearance only.** A role disk that appears is mounted in a helper child, and only when it carries the role's own filesystem. Presence is the device's existence, so an operator's unmount is never undone.
- **One disk, one record.** Load drops a record naming a disk or filesystem already loaded, and a role for a filesystem that already has one is refused (409).
- **A leaving disk is detached.** When a backup or volume-storage disk leaves, its mount is detached (`MNT_DETACH`, helper child), as is a dead mount under a name a role moved away from. A disk holding the daemon's own data, rebuildable or log storage is never detached.
- **A volume on a disk lives only there.** While the disk is absent or unmounted, the volume has no path and `host_path` is null. A create mounting it is a 409, checked before the create's first write (`body_reference_gone()`).
- **Its containers wait for it.** A running container mounting a volume whose disk left is failed, as ADR-0347 does for an interface. Its restart is refused while the volume has no path and retried on ADR-0346's backoff, so it comes back by itself once the disk is back and mounted.

## Consequences

- Unplugging a disk with volumes on it stops the containers that use them, which is what their mounts already were: a dead filesystem.
- A placement was never a soft preference, and a volume with data no longer behaves as one; an empty fallback directory is gone as an outcome.
- Return is bounded by the restart backoff (ADR-0027), not immediate.

## Alternatives

- **Keep the fallback directory.** It turns an absent disk into silent data split across two places, the worst outcome for the operator's data.
- **Re-bind a running container's volume live.** A process cannot be handed a new mount in place of one it holds open; ADR-0347 rejected the same for interfaces.
- **Mount every unmounted role disk on each snapshot.** It would undo an operator's unmount before unplugging.
