# 0405 — A volume can be created without copy-on-write

## Status

Accepted on 2026-11-30 by the owner (*"2/yes"*, relayed from the session that runs the site's operations, to the proposal stated below), for the site's PostgreSQL pair and any database volume after it.

## Context

A volume on btrfs storage is a subvolume, and every write to it is copy-on-write. A database rewrites its own files in place, page by page, all day. Under copy-on-write each rewritten page lands somewhere new, so a busy table file fragments into thousands of extents, and every page carries a btrfs data checksum on top of the database's own. Tuwunel warns about it at start, and PostgreSQL's documentation recommends turning it off for the data directory. The site is moving its forge, Grafana and Vaultwarden onto a PostgreSQL primary and standby.

btrfs turns copy-on-write off per inode with `FS_NOCOW_FL` (`chattr +C`). Its rules, from `btrfs_ioctl_setflags()` and already applied by the daemon to the host swap file (`swap.c`):

- The flag only takes on an empty file. On a file with data it is silently ignored. A file created in a directory carrying the flag inherits it, so a flag set on an empty directory covers everything written into it afterwards.
- It cannot be set while the inode carries a compression flag, so that flag is cleared first, in its own call.
- It turns off btrfs data checksums too (`NODATASUM`) for those files.

Volumes had no way to ask for it.

## Decision

**`POST /v1/volumes` takes `nocow: true`. The daemon sets `FS_NOCOW_FL` on the new volume's root while it is certainly empty, records the choice, and every volume read shows it.**

- **Only at creation.** The moment a volume exists is the only moment its root is certainly empty, the same reasoning as `owner_uid` (#102). There is no later switch: setting the flag on a volume with data would leave every existing file copy-on-write while reporting otherwise.
- **Refused where it cannot hold.** On a filesystem with no such flag (ext4, or the tmpfs a test daemon uses) the create is refused with 409 and the half-made volume removed, rather than recorded as something it is not. `nocow` with `adopt` is a 400: an adopted volume is the operator's existing data, which Cix never changes (ADR-0390).
- **One implementation.** Swap's `set_nocow()` becomes `fsflags_set_nocow()` in `fsflags.c`, and both swap and volumes call it. It answers whether the flag was set, whether the filesystem has no such flag, or that setting it failed, and it reads the flag back rather than trusting the call.
- **The record is what was asked and verified at creation.** The API reports `nocow` from the volume's saved record. Nothing in Cix clears the flag afterwards.

## Consequences

- **No btrfs data checksums for that volume's files.** btrfs can no longer detect a damaged block in them. PostgreSQL's own data checksums (`initdb --data-checksums`) cover that, and a database volume should enable them.
- **A btrfs snapshot still copies on the first write after it.** Cix's own volume backups do not take one: they copy the files (`treecopy_recursive()` in `volumebackup.c`, read 2026-12-03). A snapshot of the volume taken any other way would make the first rewrite of each page after it a copy, as with any btrfs snapshot.
- Quota works as for any volume. Whether a restore or a move keeps the flag depends on where they write the copied files, and is verified on the box before the site relies on either.

## Alternatives

- **A `nodatacow` mount option.** It applies to a whole filesystem, so every volume and image on the volume store would lose copy-on-write and checksums. Too wide.
- **Leaving it to the container** (`chattr +C` in an init step). The container cannot know whether its data directory is still empty, and a volume would then be no-copy-on-write without the platform knowing or showing it.
- **A setting that can be turned on later.** Rejected for the reason above: it can only be true of files written after it.
