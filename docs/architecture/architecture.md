# Cix architecture

A map of the system's components and how they connect — *what exists now*, not a decision record. For why a thing is built the way it is, see [`../adr/`](../adr/); for what has shipped and how it was verified, [`../roadmap/ROADMAP.md`](../roadmap/ROADMAP.md).

**Mermaid rather than a hand-drawn SVG, deliberately** ([ADR-0334](../adr/0334-the-architecture-diagram-is-generated-from-text.md), #582). The diagram this replaced was laid out by hand, which made it expensive to change, so it was not changed: its own title said *"as of Part 92"* while ROADMAP was past 270, and it was missing most of a month's architecture. A text source diffs, reviews and greps like everything else in this tree, adding a box is adding a line, and `test_docindex` can assert that every component with a daemon source file appears here — a check that is impossible against coordinates and trivial against prose. The ADR corpus made the same argument for itself, and 335 ADRs stayed current while one SVG did not.

**Several small diagrams rather than one large one, also deliberately.** A renderer scales a chart to the page width, so one chart holding every box renders every label too small to read — measured on the first version of this page, which the owner found *"a little crazy small"*. One overview plus a diagram per layer keeps each legible, and it is what [ADR-0334](../adr/0334-the-architecture-diagram-is-generated-from-text.md)'s own clause 5 asks for: the picture carries the shape, the prose carries the detail.

## The shape

```mermaid
flowchart TB
    clients["CLIENT SURFACES<br/>cixctl, web dashboard, physical console,<br/>MCP clients through the MCP gateway<br/>pure REST, zero direct runtime access"]
    daemon["cixd<br/>the only process with runtime, network,<br/>DNS, PKI, LDAP and pkg access"]
    ext["OUTSIDE THE HOST<br/>recipe sources, package repositories,<br/>upstream projects"]
    state["PERSISTENT STATE<br/>BASE_DIR on the cix-containers partition,<br/>platform state on cix-config"]
    runtime["CONTAINER RUNTIME LIBRARY<br/>include/container.h, linked into cixd alone"]
    containers["CONTAINERS<br/>own namespaces and cgroup, driven only by cixd"]
    host["HOST OS<br/>cixd as PID 1, A/B squashfs roots, the ESP"]

    clients --> daemon
    ext -. "sync, discover, publish" .-> daemon
    daemon --> state
    daemon --> runtime
    daemon --> host
    runtime --> containers
    state -. "an image version is snapshotted into a container's rootfs" .-> containers
    runtime --> host
```

## Client surfaces

Every capability either surface offers **exists as a REST endpoint first** — the API-First Mandate ([ADR-0005](../adr/0005-api-first-mandate.md)). Neither holds namespace, cgroup, mount, rtnetlink or filesystem logic, and **no other process links `container.h`**.

- **`cixctl`** — commands generated from the contract, family by family ([ADR-0418](../adr/0418-the-cli-is-derived-from-the-contract-and-a-resource-family-is-one-name.md)), plus `console`, a real terminal over a hand-rolled WebSocket ([ADR-0043](../adr/0043-container-console-exec-websocket.md)).
- **Web dashboard** — vanilla HTML/CSS/JS, no framework and no bundler, served by cixd. `web/api.js` is generated from `openapi.yaml` by `apigen`.
- **Physical console** — video (`tty0`) and serial (`ttyS0`), a PID 1-spawned `cixctl` ([ADR-0034](../adr/0034-console-login-via-supervised-cixctl.md)).
- **MCP clients** — an LLM agent such as Claude Code, through the **MCP gateway** at `POST /v1/mcp` ([ADR-0368](../adr/0368-cixd-serves-the-api-as-mcp-tools.md)). It is part of cixd, not a separate process. Each tool is one operation the contract marks `x-cix-mcp: tool`, from a table `apigen` generates. A call is checked against that operation's own permission and runs the operation's own handler in-process. A write through it announces its `x-cix-invalidates` as a REST write does. It is off until an operator turns it on, and an agent authenticates as its own directory user in `cix-agents`.

## cixd

```mermaid
flowchart LR
    req(["a request on any surface"]) --> reactor
    reactor["epoll reactor<br/>hand-rolled HTTP/1.1 + JSON"] --> rbac
    rbac -- "a password to check:<br/>the request parks" --> credcheck
    credcheck["Credential checks -- bcrypt, LDAP bind<br/>in helper children, half the CPUs at a time"] -- "verdict: served again" --> rbac
    rbac["authorize_route in dispatch<br/>one enforcement point"] --> subsys
    sched["Scheduler<br/>pkg.sync, pkg.discover, system.roll,<br/>system.backup, volume.backup"] --> subsys
    rbac -- "a change answered 2xx" --> events
    subsys -- "the daemon's own changes" --> events
    events["Events -- a generation per read<br/>under a boot epoch"]
    reactor -. "a heartbeat per loop pass, in a shared page" .-> watchdog["Watchdog child<br/>stall records in the state directory"]
    events -- "GET /v1/events, a WebSocket<br/>which reads changed, per session" --> req

    subgraph subsys["subsystems"]
        registry["Registry -- lifecycle, restart, readiness"]
        pkgimg["Pkg / Image -- recipes, builds, images"]
        rolling["Rolling -- discover, authenticate, build, roll back"]
        network["Network -- bridges, subnets, routes"]
        dnspki["DNS / PKI -- records, leaf certs"]
        ldapntp["LDAP / NTP -- glauth, clock sync"]
        devdisk["Device / Disks / Volumes -- roles, format, quota, passthrough"]
        system["System -- shutdown, reboot, update, assembly"]
        logs["Logs / Console / Stats"]
    end
    registry -- "what each container holds or reserves" --> devstate
    devdisk -- "the host's records and what it uses" --> devstate
    devstate["Device state -- free, held, reserved, host, unavailable<br/>the one verdict every grant and the device list read"]
    devmatch["Device mappings -- a name for which device it is<br/>usb_serial, wwid, fs_uuid, mac; ambiguous is refused"] -- "the records a name resolves to" --> devstate
    kmodpolicy["Module policy and queue -- one verdict for every module load<br/>blacklist beats every origin; a sweep at start, then one modprobe at a time off the loop"]
    devdisk -- "each modalias under /sys/devices, each plugged<br/>device's uevent, and every explicit load" --> kmodpolicy
    kmodpolicy -- "an explicit load or unload's result:<br/>served again" --> rbac
    modeswitch["Mode switch -- a fake-disk USB dongle into its working mode<br/>rules from usb-modeswitch-data; usbfs in a helper child, one at a time"]
    devstate -- "free, and no disk below:<br/>the only devices switched" --> modeswitch
    modeswitch -- "the target id's own add:<br/>its driver and firmware as for any plug" --> kmodpolicy
    logs -- "a filtered log read:<br/>the request parks" --> logread
    logread["Filtered log reads<br/>in helper children, 2 at a time"] -- "result: served again" --> rbac
```

Single-threaded, non-blocking `epoll` reactor ([ADR-0007](../adr/0007-hand-rolled-daemon-no-external-libs.md), [ADR-0009](../adr/0009-cloexec-daemon-fds-before-clone3.md)); hand-rolled HTTP/1.1 and JSON, no external libraries. The reactor must not block — [ADR-0247](../adr/0247-the-reactor-does-not-block-and-that-is-the-defence.md) — so work it cannot afford to wait for is forked ([ADR-0278](../adr/0278-the-reactor-forks-work-it-cannot-afford-to-wait-for.md)). Checking a password is the most expensive thing a request does, so it is forked too, and the request waits for its verdict without holding the loop ([ADR-0340](../adr/0340-a-credential-is-checked-off-the-loop-and-the-request-waits-for-it.md)). A log read with a filter may have to read the whole store, so it waits the same way, through the same park ([ADR-0342](../adr/0342-a-log-read-never-walks-the-store-on-the-event-loop.md)); a read with no filter reads the store backwards and is answered at once. An explicit module load or unload is the third kind of work that parks a request: `modprobe` runs only in a helper child after start, one at a time, in the same queue as a plugged device's alias and a sweep ([ADR-0348](../adr/0348-a-device-gets-its-driver-and-one-policy-decides-every-module-load.md)).

**A watchdog child**, `cixd [watchdog]`, is forked at start and is the one thing that can record a wedged loop: the loop heartbeats through a shared page, and the child watches the clock, probes the listening port and appends what it finds to a stall record in the state directory.

**Authorisation is one point, not many, and it sits behind the reactor rather than in front of it.** The reactor accepts and parses first; every operation then carries an `x-cix-permission` the contract declares, `authorize_route()` inside `dispatch()` enforces it, and **every read needs a login** ([ADR-0317](../adr/0317-permissions-are-declared-by-the-api-contract.md)). A permission check in a handler is the parallel implementation that ADR forbids. The one trap: anything answered *before* `dispatch()` — the console, build-log and events WebSocket upgrades — must call `authorize_upgrade_route()` itself.

**Events: the box says what changed** ([ADR-0339](../adr/0339-the-dashboard-is-told-what-changed.md)). Every read the contract marks as announced has a generation counter under a random boot epoch. `dispatch()` raises the ones a successful change's `x-cix-invalidates` names, and the subsystems raise them for changes they make by themselves: a container exiting, a build changing state, a migration finishing. Each answer to such a read carries `X-Cix-Generation`, so a client knows which generation it holds, and `GET /v1/events` pushes the changes to every open stream, filtered to what each session may read.

**The scheduler** runs the platform's own periodic work: recipe sync, upstream discovery, the host roll, and system and volume backups. A fresh host starts with two schedules: `pkg.sync` every 6 hours ([ADR-0316](../adr/0316-a-fresh-host-syncs-recipes-on-a-schedule.md)), and `system.roll` in a nightly 03:00 window that hostbuilds a newer kernel, assembles, stages and reboots ([ADR-0327](../adr/0327-the-host-follows-its-rolling-packages-in-a-nightly-window.md)); a cix release instead moves `cix-root` and switches in place by a root-only roll ([ADR-0380](../adr/0380-cix-is-followed-in-cix-root-and-a-release-is-a-publish.md)). `pkg.discover` and the backups run when an operator schedules them.

## Outside the host

```mermaid
flowchart LR
    forge["Recipe sources<br/>git forge, public catalogue<br/>signed INDEX, upstream keys"]
    repos["Package repositories<br/>many mirrors, pull and push"]
    upstream["Upstream projects<br/>release tarballs and tags"]
    pkgimg["Pkg / Image"]
    rolling["Rolling"]
    anchors["Trust anchors<br/>public roots + the operator's CAs"]

    anchors -. "every HTTPS fetch verifies against" .-> pkgimg
    forge -. "sync: recipes, keys" .-> pkgimg
    pkgimg -. "git first, then publish" .-> forge
    upstream -. "discovery" .-> rolling
    rolling -. "build, then publish" .-> repos
    repos -. "artifacts" .-> pkgimg
```

- **Recipe sources** — a host takes recipes from any number of them ([ADR-0324](../adr/0324-many-recipe-sources-and-many-package-repositories.md)). Write is a property of the source, not the host; one package belongs to one source; a name offered by two halts until an operator chooses. A source may be signed, and then yields only what its `INDEX` lists. Upstream keys travel in the catalogue ([ADR-0326](../adr/0326-upstream-keys-travel-in-the-signed-catalogue.md)).
- **Package repositories** — many mirrors. Their order is speed, never trust; what is accepted is decided by `artifact_sha256` and the signature.
- **Upstream projects** — where a rolling package's new versions are discovered, authenticated by a signature, a signed checksum list, a signed tag, or declared origin trust ([ADR-0323](../adr/0323-every-package-can-roll-discovery-authentication-and-a-green-build.md)). A source with none of them stays pinned.

- **Trust anchors** — every HTTPS fetch cixd makes, from all three of the above, verifies against the root's own trust store (the `ca-certificates` package's public roots) plus the CAs the operator registers through `/v1/system/trust-anchors` ([ADR-0350](../adr/0350-a-host-trusts-its-operators-ca-by-registration.md)). The registered CAs live in the state directory and never enter the root, which is published inside the installer ISO.

**Git is authoritative for recipes, and a change made on a box writes back.** A recipe authored on a host is committed to its source first and only then published.

## Persistent state

```mermaid
flowchart LR
    base["BASE_DIR<br/>the cix-containers partition"] --> rebuild["rebuildable/, btrfs<br/>its own disk when one carries rebuildable-storage"]
    rebuild --> imgs["images/<br/>one immutable rootfs per version"]
    rebuild --> rootfs["rootfs/<br/>each container's rootfs, build containers too,<br/>a snapshot of its image version"]
    imgs -. "snapshot, O(1), same filesystem" .-> rootfs
    rebuild --> arts["artifacts/, pkg/<br/>hostbuild output, package cache"]
    base --> ctrs["containers/<br/>per-container base: the userns pivot mountpoint"]
    base --> vols["volumes/<br/>outlive their containers, own backups"]
    base --> logs["logs/<br/>the log store, unless log storage has a disk"]
    config["cix-config partition<br/>mounted at /config"] --> cfg["state/<br/>networks, dns, pki, ldap, ntp,<br/>site, definitions, schedules"]
```

Everything cixd owns lives under `BASE_DIR` on the real `cix-containers` partition ([ADR-0018](../adr/0018-containers-partition-for-base-dir-persistence.md)), except what a storage role moves to a disk of its own — and the platform's own definition of itself. That is configuration, so `STATE_DIR` is `/config/state` on the OS disk's `cix-config` partition (#250), which an A/B update does not touch.

An **image** is a set of immutable, content-addressed rootfs trees, one per version, the version being a hash of the installed package set ([ADR-0107](../adr/0107-package-image-versioning.md), [ADR-0108](../adr/0108-image-version-content-hash.md)). **An image's content comes only from its packages** ([ADR-0333](../adr/0333-an-images-content-comes-only-from-packages.md)) — the platform writes nothing into one. A container pins the version current when it was created and keeps running it.

**A container's rootfs is a btrfs snapshot of that version, kept beside the image store** ([ADR-0341](../adr/0341-a-containers-rootfs-is-a-snapshot-on-its-images-filesystem.md)), because a snapshot cannot cross a filesystem. A roll is one snapshot ioctl however many containers follow the image, and a discarded tree is set aside into a `.discard` directory on its own filesystem and deleted by a helper child, at most two at a time, off the event loop. **An image keeps a bounded history** ([ADR-0343](../adr/0343-an-image-keeps-a-bounded-history-and-a-version-leaves-it-off-the-loop.md)): every version something references plus its newest `keep` unreferenced ones, and a collected version leaves through that same queue, in a pass that never runs while a package job is in flight.

## Container runtime library

```mermaid
flowchart LR
    hdr["include/container.h<br/>linked into cixd and nothing else"] --> ns["Namespaces + cgroups<br/>clone3 directly, no runc"]
    hdr --> ovl["A snapshot rootfs per container<br/>btrfs, required"]
    hdr --> netplane["netplane<br/>rtnetlink and nl80211 directly"]
    hdr --> devcg["BPF_CGROUP_DEVICE<br/>default-deny allow-list"]
    ns --> ctr["a container"]
    ovl --> ctr
    netplane --> ctr
    devcg --> ctr
```

`include/container.h`, linked directly into cixd and nothing else.

- **Namespaces and cgroups**, via `clone3` directly — no runc, no libcontainer. User namespaces are the default ([ADR-0179](../adr/0179-user-namespaces-by-default-subordinate-id-allocation.md), [ADR-0207](../adr/0207-btrfs-storage-substrate-userns-by-default.md)), and a userns container sees its snapshot rootfs through an id-mapped mount rather than a per-inode chown.
- **A btrfs snapshot** of the image version is every container's rootfs, build containers included ([ADR-0207](../adr/0207-btrfs-storage-substrate-userns-by-default.md), [ADR-0341](../adr/0341-a-containers-rootfs-is-a-snapshot-on-its-images-filesystem.md), [ADR-0360](../adr/0360-the-container-store-is-btrfs-and-build-containers-are-snapshots.md)). The image store is btrfs, required: there is no OverlayFS and no copy, and a host whose image store is not btrfs runs no container.
- **netplane** talks to the kernel over rtnetlink sockets directly, never shelling out to `ip`/iproute2 — and over `nl80211` for a radio, because a wireless netdev belongs to a wiphy and cannot move alone. cixd also sends the host's **wireless country** over `nl80211`, at start and on `PUT /v1/system/wireless`: the kernel keeps one regulatory domain for the whole host and takes it only from the initial user namespace, so no container's access point can set it ([ADR-0354](../adr/0354-the-wireless-regulatory-domain-is-a-host-setting.md)).
- **`BPF_CGROUP_DEVICE`** is a default-deny allow-list ([ADR-0017](../adr/0017-ebpf-cgroup-device-filter-for-hardware-passthrough.md)): the devices a container declared plus the standard nodes, then a deny epilogue. A container declaring no devices gets no program, and so no restriction.

**What a container is given, and how — and the two halves are different.** The *platform* stages device nodes and the standard `/dev` set at creation ([ADR-0333](../adr/0333-an-images-content-comes-only-from-packages.md)), `/etc/nsswitch.conf`, the host CA bundle, and `/etc/os-release`, re-rendered at every create. The *operator* supplies `/etc/passwd`, `/etc/group` and `/etc/resolv.conf` — as ordinary `files[]` content and `dns_servers`, where omitting the field stages nothing at all ([ADR-0143](../adr/0143-container-dns-servers-field.md)). Nothing here guesses what accounts or resolvers a container should have. Separately, a real NIC or an entire wiphy can be **moved into its network namespace** — a different mechanism from device passthrough.

**Whether a device may be given is one verdict** ([ADR-0344](../adr/0344-a-device-is-one-record-with-one-state-and-every-grant-asks-it.md)). Every device is one record in a tree — a partition under its disk, an interface under its PHY under its USB dongle — and **device state** decides each record's state from the host's own use of it and every container's grants and reservations: free, held, reserved, host or unavailable. Creating, starting, live-attaching and hotplugging all ask it, and `GET /v1/devices` reports it, so the dashboard's list and a refusal cannot disagree. A moved interface stays in that list, held, because the grant was recorded when it was made.

**What a block device holds is read in one place, off the loop** ([ADR-0377](../adr/0377-a-block-device-is-read-only-in-a-helper-child.md)). The **disk snapshot** (`disksnap.c`) keeps each device's filesystem type, UUID and partition label, and each mounted filesystem's capacity. A helper child fills it, refreshing when a device is touched (a format, a partition write, a kernel block event) and every 30 s. Every storage, volume, quota and device read takes those values from the snapshot, and reads only topology and mounts live, so no API call waits on a busy disk.

**A btrfs scrub runs in a worker of its own** ([ADR-0424](../adr/0424-a-btrfs-scrub-pauses-for-a-switch-and-resumes-after-it.md)). The scrub state (`scrub.c`) is kept by filesystem UUID and device id, and cixd is its only writer. One long-lived child per scrub makes the blocking scrub call, and the disk snapshot's probe reads its progress with the error counters. An in-place switch pauses every scrub before its exec, and the next cixd continues it from where it reached.

**A multi-mode USB device is switched by cixd** ([ADR-0398](../adr/0398-cixd-switches-a-multi-mode-usb-device-into-its-working-mode.md)). The **Mode switch** (`modeswitch.c`, `modeswitchd.c`, `modeswitch_usb.c`) chooses a device's rule from the `usb-modeswitch-data` package's files, decides from the device state every grant reads, and sends the rule's messages over usbfs from a helper child. The device's return as its target id is an ordinary plug: the module policy gives it a driver and the firmware scan its firmware.

**Firmware is a host's own image, read in place** ([ADR-0381](../adr/0381-a-device-gets-its-firmware-after-install.md)). The root and the installer carry none. `firmware.c` keeps `REBUILDABLE_DIR/firmware` naming the `firmware` image's current version's `lib/firmware`, and points the kernel's firmware path (`/sys/module/firmware_class/parameters/path`) at that link before the boot's module sweep. The loader searches it before `/lib/firmware`, resolved in cixd's own root. `fwscan.c` runs in a helper child: it reads each device's driver modules and their `.modinfo` firmware declarations, and device records say which names the host lacks.

## Containers

Each has its own namespaces and cgroup and is driven by cixd, never by a client. `cix-init` is PID 1 inside every one: freestanding, no libc, its own `_start` and syscall trampoline ([ADR-0260](../adr/0260-a-container-declares-services-not-a-command.md)) — a container declares *services*, not a command. A container stops by a message over the control socket cixd already holds, because a signal sent to a namespace's PID 1 before it installs a handler is discarded.

**Container self-view** ([ADR-0262](../adr/0262-a-container-sees-its-own-limits.md), [ADR-0286](../adr/0286-a-container-sees-its-own-disk.md)): the runtime bind-mounts files served by `cix-procfuse` — per-cgroup `/proc/meminfo`, `cpuinfo`, `stat`, `uptime`, `loadavg`, `swaps` and `partitions`, and `/sys/devices/system/cpu/online`, `present` and `possible` — over the container's own views, so a process inside reads its own limits rather than the host's. It is one FUSE server for every container, a child cixd forks (`cixd [procfuse]`), and it also samples each container cgroup's running and uninterruptible threads every 5 s into a page shared with cixd, so `/proc/loadavg` and `GET /v1/containers/{name}/stats` serve the same load average ([ADR-0349](../adr/0349-a-containers-load-average-is-sampled-from-its-own-threads.md)).

## Host OS

```mermaid
flowchart LR
    fw["EFI firmware"] --> esp["ESP<br/>cix-boot, boot entries,<br/>tries-left counter"]
    esp -. "LoadImage, with the entry's load options" .-> kernel["Mainline Linux kernel<br/>EFI stub, no initramfs"]
    kernel -. "mounts the root those options name" .-> slots["Root A / Root B<br/>squashfs control-plane image"]
    slots --> pid1["cixd as PID 1"]
    pid1 -. "confirm_boot renames the healthy entry" .-> esp
```

**cixd runs as PID 1 directly** — no initramfs, no init system ([ADR-0016](../adr/0016-reboot-syscall-for-cixd-shutdown.md); `boot_init()` in `daemon/src/main.c` is where the absence of one is load-bearing). Mainline Linux, EFI stub boot.

**A/B root slots**: one boots, the other is the write target for the next update and is never touched live. The control-plane root is a self-built squashfs ([ADR-0014](../adr/0014-squashfs-ab-root-with-native-boot-counting.md), whose systemd-boot counting ADR-0215 later replaced with cix-boot). The root is the `cix-root` image's current version: every program, library and file in it comes from that image's packages: `cixd` and `cixctl` as rolling entries, so a cix release is that image moving, and `kernel-modules` at the kernel hostbuild's version. The release's own `mkbootroot`, shipped in `cixd` ([ADR-0380](../adr/0380-cix-is-followed-in-cix-root-and-a-release-is-a-publish.md)), adds only the mount points, `/etc/resolv.conf` and `/etc/os-release` before refusing to seal a tree missing a listed program or whose `DT_NEEDED` closure is incomplete ([ADR-0371](../adr/0371-the-control-plane-root-is-one-image.md), [ADR-0337](../adr/0337-the-root-is-derived-from-one-list-with-no-build-host-fallback.md)). The ESP holds the boot entries and an assessment tries-left counter; `confirm_boot()` renames the healthy slot's entry once it is serving, which is the rollback ([ADR-0031](../adr/0031-host-and-package-update-mechanism.md), [ADR-0202](../adr/0202-the-esp-is-reachable-over-rest.md), [ADR-0215](../adr/0215-our-own-efi-boot-manager.md)).

**A handover upgrades cixd in place** ([ADR-0375](../adr/0375-the-control-plane-upgrades-in-place.md), live since 2026-11-07). When the staged root carries the running kernel, cixd execs its successor as the same PID, so every container stays its child and keeps running. `handover.c` holds the record the old process writes last and the new one validates first. That record carries each container's runtime state and the descriptors passed across the exec. The once-per-kernel startup steps are listed in `include/startup_steps.h`, and a start with `--handover` skips them. `rootswitch.c` moves the running root's mounts into the staged slot and pivots into it, so the successor is the staged root's cixd. Until the new cixd confirms the slot, its boot entry is held, so a reboot boots the slot that was running.

**The root follows its image** ([ADR-0379](../adr/0379-the-host-roll-deploys-the-root-when-cix-root-has-moved.md)). `rootslot.c` records, in `/config/state/root-slots.json`, which `cix-root` version each slot holds, the slot last confirmed, a switch in flight, and any version that failed to deploy. When `cix-root` settles at a version the running root was not sealed from, a root-only host roll assembles, stages the root alone and switches in place, through the same handover.

## Keeping this current

`test_docindex` asserts that every component with a daemon source file is named in this document — a string check, which is the whole reason this is text. If you add a subsystem and the gate fails, add it to whichever diagram owns that layer; if you remove one, remove it from the diagram and the prose together. The gate is what the hand-drawn SVG made impossible, and its absence is why that diagram fell 34 ADRs behind.

**The gate checks names, not arrows.** It would have caught that drift seventeen ADRs early, and it passed green on a first version of this page that drew authorisation as a gateway in front of the reactor and inverted the boot path — eight wrong edges in all. Asserting the shape is not mechanically checkable, so the practice is the safeguard: a new or rewired diagram gets its edges read against the code once, deliberately, rather than trusted because the gate is green.
