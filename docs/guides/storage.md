# Disks, roles and filesystems

What the disks in a Cix host are for, what to create one for, and what
choosing btrfs or ext4 actually changes.

Task-oriented. For field-by-field endpoint detail see
[`docs/api/README.md`](../api/README.md); for exact CLI flags see
[`cli-reference.md`](cli-reference.md); for *why* a decision was made,
each section links the ADR that owns it.

**The short answer.** A Cix host works with no extra disks at all —
everything lives on the OS disk. You add a disk when you want one
particular kind of content to live somewhere bigger, faster or
separately failing: container data, package/image content, logs, swap,
or backups. You never add a disk to "install Cix on"; that is what the
OS disk already is.

---

## 1. What is already there

`cix-install` lays down five fixed partitions on the OS disk, in this
order:

| # | Label | Holds | Yours to change |
|---|---|---|---|
| 1 | `cix-esp` | The EFI system partition — the bootloader and both slots' kernels | No — protected |
| 2 | `cix-root-a` | Root slot A: one complete operating system | No — protected; replaced by an A/B upgrade |
| 3 | `cix-root-b` | Root slot B: the other one | No — protected; replaced by an A/B upgrade |
| 4 | `cix-config` | `net.conf`, and the platform's own state under `/config/state` (networks, DNS/DHCP/NTP/LDAP/syslog, PKI, container definitions, device maps, site identity) | No — protected, but its *contents* are what every configuration endpoint writes |
| 5 | `cix-containers` | The data directory, `/var/lib/cix` — container data, and anything not placed on another disk | **Partly** — it can be grown, never shrunk, moved or unmounted; see below |

**The first four are protected.** They can never be given a role,
formatted, unmounted or deleted — destroying one makes the machine
unbootable, so the API refuses regardless of what you type. The rule is
keyed on the partition *number*, not the label, because a label can be
briefly empty just after boot and a protection a rename can lift is not
a protection.

**`cix-containers` is not protected, and can be grown but never
shrunk, moved or reclaimed.** It grows into contiguous free space
immediately after it — online, in place, because `cix-install` formats
it btrfs — which is the supported way to give the data directory more
room (`POST /storage/{name}/partitions/{partition_name}/resize`, issue
#94). What it cannot do is move or go away: it carries the data
directory itself, fixed when the control plane is assembled
(`cixd --data-dir=`), and no endpoint relocates it. So
`POST /storage/{name}/unmount` naming this partition (its device name,
e.g. `vda5`) is refused with a `409` saying why
(#249).

Moving everything *out* of it does not change that. `rebuildable-storage`
and `log-storage` each move with their own call, and each volume moves
with `volume migrate`; do all of that and the
partition is nearly empty, but `/var/lib/cix` is still the data
directory and still lives there. Emptying its **contents** changes
nothing about its **mount**.

The practical consequence is that **the size you give this partition at
install time is a decision you keep**. If you intend to put container
storage on a dedicated disk later, size `cix-containers` small at
install rather than large. The free space you leave after it is
ordinary space: `cixctl storage partition add vda ...` appends into it
without touching the four structural partitions
(#140). The space you
put inside it does not come back.

**Attached disks mount at `/mnt/cix/<device>`**, on a tmpfs, outside the
data directory, so they never pin `cix-containers` in place
([ADR-0231](../adr/0231-attached-disks-do-not-mount-inside-the-data-directory.md)).

---

## 2. Two steps, always: assign a role, then format

```
cixctl storage role create --disk=sdb --role=volume-storage
cixctl storage format sdb
cixctl storage format status sdb
```

They are separate because they are not comparably dangerous.

- **Assigning a role** writes one line of metadata. It is reversible
  (`cixctl storage role rm sdb`) and touches no bytes on the disk. It
  says what the disk is *for*.
- **Formatting** destroys everything on the device. It requires a role
  to already be assigned, and double-confirms by making you type the
  disk name back. It is asynchronous — poll `format status`
  (`none` / `running` / `ready` / `failed`).

A disk with no role cannot be formatted. That ordering is the point:
you have to say what a disk is for before you are allowed to wipe it.

---

## 3. The roles you assign

The five OS-disk partitions have fixed jobs (section 1). Every other
disk or partition takes one of these roles:

| Role | One per host? | What lives there | What puts it there |
|---|---|---|---|
| `volume-storage` | No — many disks can have it | Volumes: the data that outlives a container ([ADR-0183](../adr/0183-persistent-volumes.md)). A container has no disk of its own; a volume is how its data reaches a disk ([ADR-0360](../adr/0360-the-container-store-is-btrfs-and-build-containers-are-snapshots.md)) | `cixctl volume create --name=NAME --disk=DISK`; an existing volume moves with `cixctl volume migrate NAME --disk=DISK` |
| `rebuildable-storage` | Yes | Anything regenerable from recipes and sources: container images, every container's rootfs, installed packages, build artifacts, staged ISOs. **btrfs, required** ([ADR-0360](../adr/0360-the-container-store-is-btrfs-and-build-containers-are-snapshots.md)): a move or a format onto anything else is refused | `cixctl storage rebuildable migrate --disk=NAME` |
| `log-storage` | Yes | The consolidated log store | `cixctl storage logs migrate --disk=NAME` |
| `swap` | Yes | Backs a host swap file | `cixctl swap enable --size-mb=N --disk=NAME` ([ADR-0069](../adr/0069-host-swap-file.md)) |
| `backup` | Yes | Scheduled configuration snapshots | `cixctl backup config set --disk=NAME --enable` |

**Assigning a role never moves anything.** For the four singleton roles,
the role marks a disk as an *eligible candidate*. A separate, explicit
migrate call is what makes one of them the active placement. You can
have three disks carrying `backup` and none of them in use.

**The platform's own state has no role.** It lives on the config
partition, and its durability is a backup (`cixctl backup`,
`backup config`), not a disk placement. A `state-storage` role left on
an upgraded box is dropped at boot with a log line; the disk and its
contents are untouched (`daemon/src/diskrole.c`,
#251).

**The split between state and rebuildable content matters.** State is
what you cannot get back — lose it and your CA, your networks and your
container definitions are gone. Rebuildable content is everything the
platform can reconstruct from recipes given time and bandwidth. They
live in different places for that reason: state on the config
partition, which is small and survives an upgrade, and rebuildable
content wherever you point `rebuildable-storage`, which is usually the
largest thing on the box. A backup only has to cover the first.

---

## 4. So what should I create a disk for?

In rough order of how often it is worth doing:

- **Container data outgrowing the OS disk** → `rebuildable-storage`,
  which holds every container's rootfs beside its image, and a
  `volume-storage` disk for the data a volume holds.
- **Package and image content filling the box** → `rebuildable-storage`.
  This is usually the largest consumer: images, every installed
  package's files, build artifacts, staged ISOs. Moving it off the OS
  disk is often the single biggest win, and it is the safest thing to
  lose.
- **Logs you want to keep, or keep off the OS disk** → `log-storage`.
- **Swap** → `swap`, then `cixctl swap enable --disk=`. The role only
  makes the disk eligible; the swap file is still created on demand.
- **Backups landing somewhere other than the machine they protect** →
  `backup`.

You do **not** need a disk per role. One extra disk given
`rebuildable-storage` is a complete and sensible setup.

---

## 5. btrfs or ext4

Both are supported. They are not equivalent.

**btrfs is the platform's own substrate**
([ADR-0207](../adr/0207-btrfs-storage-substrate-userns-by-default.md)).
The image store, container rootfs and the platform's own writable data
are btrfs, and that is what makes containers cheap — see snapshots
below. It also gives per-subvolume quota accounting (qgroups),
copy-on-write, and checksummed metadata.

**ext4 is the older option** and is on a retirement path for platform
storage. It has no snapshots and no CoW, so with the image store on an
ext4 disk a container cannot share extents with its image.

**btrfs is the default.** `format` with no `--fs-type` gives you btrfs,
which is what you want in almost every case:

```
cixctl storage format sdb                  # btrfs
cixctl storage format sdb --fs-type=ext4   # only if you have a reason
```

Reach for `--fs-type=ext4` only when something outside Cix needs to read
the disk and cannot read btrfs.

---

## 6. Snapshots, and why container storage is cheap

This is the part that explains the disk-usage numbers you will see.

An image version is a **btrfs subvolume**. Creating a container on btrfs
is a `BTRFS_IOC_SNAP_CREATE_V2` of that subvolume — an O(1),
copy-on-write, writable clone. The container gets a full, real, writable
root filesystem, and on disk it costs only the extents it actually
changes. Ten containers from one image cost one image plus ten sets of
differences.

There is no other way. The image store is **btrfs, required**
([ADR-0360](../adr/0360-the-container-store-is-btrfs-and-build-containers-are-snapshots.md)):
every container's rootfs is a snapshot, a user-namespaced one presented
through an id-mapped mount, and build containers are snapshots of their
build environment too. A host whose image store is not btrfs runs no
container, and a create says so. There is no overlay or copy fallback.

Consequences worth knowing:

- **A container has a real subvolume as its rootfs**, not a union mount.
- **Snapshots are per-filesystem.** That is why a container's rootfs
  lives beside the image store
  ([ADR-0341](../adr/0341-a-containers-rootfs-is-a-snapshot-on-its-images-filesystem.md)),
  and why `rebuildable-storage` can only move to, or be formatted as,
  btrfs.
- **`used_bytes` on a btrfs disk counts shared extents once.** Adding up
  per-container usage will exceed the disk's own figure. That is
  correct, not a bug.
- **The rootfs is derived from the image version.** By default it is a
  new snapshot at every start, so anything a container writes outside
  its volumes is gone after a restart; one that declares
  `rootfs: "persistent"` keeps it until its image version moves. Data
  that must outlive either belongs on a volume
  ([ADR-0421](../adr/0421-a-container-starts-from-its-image-unless-it-declares-otherwise.md),
  [ADR-0277](../adr/0277-a-container-rootfs-is-derived-from-its-image.md),
  [`containers-and-services.md`](containers-and-services.md#volumes)).

---

## 7. Disk quotas

A container can be given a real, kernel-enforced limit on its own
storage:

```
cixctl container run --name=web --image=base --disk-quota=2147483648 \
    --service="web=/usr/bin/some-server --port=8080"
```

It is a btrfs qgroup limit on the exclusive bytes of the container's
rootfs snapshot: what it has written that its image does not hold. It
is set after the files the daemon stages are written, so even a small
limit bounds what the container writes rather than refusing the create.
Volumes have their own size limit
(`cixctl volume quota NAME BYTES`, see
[`containers-and-services.md`](containers-and-services.md#volumes)).

### How btrfs counts it: simple or full

A btrfs counts quota usage in one of two modes
([ADR-0359](../adr/0359-a-filesystems-quota-mode-is-chosen-when-it-is-made.md)):

- **simple**, the default, charges each block to the subvolume that wrote
  it. A container is charged what it writes, and an image keeps being
  charged for the blocks its containers share with it.
- **full** charges a subvolume only the blocks no other subvolume
  shares. It costs more on every snapshot delete, and on a large tree it
  can mark the filesystem's accounting inconsistent until a rescan.

A container's quota limits what the container writes in both modes, and
its usage figure is the same in both.

```
cixctl storage quota                  # the setting, and each mounted btrfs's mode
cixctl storage quota --mode=full      # what a btrfs formatted from now on gets
```

The mode is chosen when the filesystem is made, and a filesystem keeps it
for life. cixd's format and the installer turn quotas on at `mkfs`,
before anything is written, because simple accounting never counts what
was written before it was switched on. So changing the setting changes
no existing filesystem; formatting one again is the only way to change
its mode. A filesystem that had quotas off gets full accounting when it is
first given a limit, because it may already hold data.

---

## 8. Splitting one disk into several roles

A whole disk with no role and no partitions can be divided, and each
partition is then an ordinary disk name everywhere in the API:

```
cixctl storage partition table sdc
cixctl storage partition add sdc --name=volumes --size-mib=51200
cixctl storage partition add sdc --name=backups
cixctl storage role create --disk=sdc1 --role=volume-storage
cixctl storage role create --disk=sdc2 --role=backup
cixctl storage format sdc1
cixctl storage format sdc2
```

`partition-table` writes a fresh, empty GPT and is destructive, with the
same double-confirmation as `format`. `add-partition` appends one at a
time and never disturbs an existing partition; omit `--size-mib` on the
last one to take the remaining space. `cixctl storage partition rm sdc
sdc2` removes one — `409` if it still has a role, so
`storage role rm` it first.

---

## 9. Moving something after the fact

Every singleton placement has a migrate call, and they are the supported
way to change your mind. Each is asynchronous and has a status to poll:

```
cixctl storage rebuildable migrate --disk=sdb
cixctl storage rebuildable migrate status
cixctl storage logs migrate --disk=sdb
cixctl storage logs migrate status
```

Omit `--disk=` to move a placement back to the OS disk. The REST calls
are `POST /v1/system/rebuildable-storage/migrate` and
`POST /v1/system/logs/storage/migrate`, each with `{"disk": ...}`. A
volume moves with `cixctl volume migrate NAME --disk=DISK`
(`POST /v1/volumes/{volume_name}/migrate`), which answers when it has
moved, with its owner, size limit and no-copy-on-write setting kept. A container
has nothing of its own to move: its rootfs is a snapshot beside the
image store, and moves with `rebuildable-storage`
([ADR-0360](../adr/0360-the-container-store-is-btrfs-and-build-containers-are-snapshots.md)).

A disk that is the active placement for any of these cannot be
unmounted — the daemon refuses with a message naming the reason, because
unmounting it would break whatever relies on it. Migrate away first,
then `cixctl storage unmount NAME`.

The data directory itself cannot be moved; see section 1.

---

## 10. What survives what

The OS disk has three tiers, and they exist so that different things
survive different events:

| | A/B upgrade | Full reinstall | Factory reset |
|---|---|---|---|
| **Root slots** (`cix-root-a`/`b`) | Replaced — that *is* the upgrade | Replaced | Not touched |
| **`/config`** (`cix-config`) | Survives | Reformatted, unless it holds a CA (below) | Not touched by the wipe — see below |
| **`cix-containers`** (`/var/lib/cix`) | Survives | Reformatted | Its `state`, `containers`, `rebuildable`, `logs` and `volumes` directories are removed |
| **Attached disks** | Survive | Survive (not touched by the installer) | Their mountpoints under `/mnt/cix` are removed; the disks themselves are never reformatted |

- **An upgrade replaces the operating system and nothing else.**
  The host roll writes the inactive root slot and the ESP, then switches
  to it in place or reboots into it
  ([`staying-updated.md`](staying-updated.md)). It does not touch
  `/config` or `cix-containers`.
- **A reinstall is a clean slate for the OS disk.** `cix-install`
  rewrites the partition table and makes new filesystems. The one
  exception: if `cix-config` already carries a CA, the installer keeps
  that partition instead of formatting it, unless given `--wipe-config`
  ([`security.md`](security.md#carrying-the-ca-across-a-reinstall)).
  Anything else you need to keep across a reinstall must be on another
  disk or in a backup.
- **A factory reset** (`cixctl factory-reset --confirm=<instance
  name>`) arms a sentinel and reboots. On the way back up, before any
  subsystem loads, `factory_reset_apply_if_pending()`
  (`daemon/src/main.c`) removes `state`, `containers`, `rebuildable`,
  `logs` and `volumes` under the data directory, and the attached-disk
  mountpoint directory. That is the whole list. On an installed host
  the platform's state directory is `/config/state` (`STATE_DIR`,
  `daemon/src/main.c`), which is not among the paths the reset removes.
  The host keeps its IP either way, because `net.conf` is on
  `cix-config`.
- **Attached disks are never reformatted by any of the three.** Losing a
  role assignment is not losing data; re-assign the role and the
  filesystem is still there.

### A disk that leaves and comes back

When a disk with a role is unplugged, Cix detaches its mount and fails
every container with a volume on it, so nothing writes into an empty
directory on the OS disk in its place. When the disk is plugged back in,
Cix mounts it under the same name and starts those containers again
([ADR-0409](../adr/0409-a-disk-that-leaves-is-followed-and-its-volumes-wait-for-it.md)).

A btrfs filesystem that loses its device while mounted shuts down at
once. To see whether the disk recorded errors, read its btrfs error
counters, which `cixctl storage ls` prints under the device as
`btrfs errors: write=… read=… flush=… corruption=… generation=…` (and
the dashboard shows on the disk's page). The kernel keeps them on the
disk across mounts, and reading them never resets them. A non-zero
`corruption` or `generation` means data read from that disk failed its
checksum or was stale. Zeros only cover what has been read since the
last reset.

### Checking every block: a scrub

The counters only cover what has been read. To check everything a btrfs
disk holds, scrub it:

```
cixctl storage scrub sda
cixctl storage ls          # the scrub: line shows its state, position and errors
cixctl storage scrub cancel sda
```

The dashboard offers **Scrub** and **Cancel scrub** on the disk's page
and in its right-click menu. A scrub runs in the background and reads
the whole disk, so it competes with what the containers on that disk are
doing; nothing starts one by itself
([ADR-0424](../adr/0424-a-btrfs-scrub-pauses-for-a-switch-and-resumes-after-it.md)).

- **It repairs by default.** A block that fails its checksum is rewritten
  from a good copy, where the filesystem has one. On a single disk that
  is usually metadata only, since data has one copy. Pass
  `--readonly=true` to count errors and change nothing.
- **An adopted disk is never repaired.** A filesystem holding an adopted
  volume is scrubbed read-only, and asking for a repair there is refused.
- **Volumes created with `nocow` have no data checksums**, so a scrub
  checks their metadata only.
- **It survives a release and a reboot.** An in-place switch pauses the
  scrub and the next cixd continues it. A reboot continues it from the
  position last written, at most a minute behind.
- **It holds its mount.** While a disk is scrubbed, unmounting it,
  formatting it and removing its role are refused. Cancel the scrub first.
- **A disk that leaves mid-scrub** ends it as `interrupted`. Start it
  again once the disk is back and it continues from where it reached.

## Where the decisions live

| Topic | ADR |
|---|---|
| Roles, format and mount as separate confirmed actions | [ADR-0071](../adr/0071-disk-format-mount.md) |
| Choosing a filesystem at format time | [ADR-0104](../adr/0104-btrfs-disk-format.md) |
| The image and container store is btrfs, and a container has no disk of its own | [ADR-0360](../adr/0360-the-container-store-is-btrfs-and-build-containers-are-snapshots.md) |
| A container starts from its image unless it declares otherwise | [ADR-0421](../adr/0421-a-container-starts-from-its-image-unless-it-declares-otherwise.md) |
| A disk with an operator's data is adopted, never formatted | [ADR-0390](../adr/0390-a-volume-can-adopt-an-existing-filesystem.md) |
| State / rebuildable / log placement model | [ADR-0141](../adr/0141-multi-disk-storage-placement.md) |
| btrfs substrate and snapshot-backed containers | [ADR-0207](../adr/0207-btrfs-storage-substrate-userns-by-default.md) |
| A container's rootfs is derived from its image | [ADR-0277](../adr/0277-a-container-rootfs-is-derived-from-its-image.md) |
| A container's rootfs is a snapshot on its image's filesystem | [ADR-0341](../adr/0341-a-containers-rootfs-is-a-snapshot-on-its-images-filesystem.md) |
| Where attached disks mount | [ADR-0231](../adr/0231-attached-disks-do-not-mount-inside-the-data-directory.md) |
| Host swap | [ADR-0069](../adr/0069-host-swap-file.md) |
| A btrfs scrub, and how it meets an in-place switch | [ADR-0424](../adr/0424-a-btrfs-scrub-pauses-for-a-switch-and-resumes-after-it.md) |
