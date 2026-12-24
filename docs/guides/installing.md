# Installing Cix

Building and using the installer ISO — from a set of already-built binaries (`build/cixd`, `build/cix-install`, a kernel `build-inputs/bzImage`, see [`building-cix.md`](building-cix.md) and [`kernel-build-and-ab-updates.md`](kernel-build-and-ab-updates.md)) to a real, booted, network-reachable install.

## One-time: the Cix Secure Boot signing key

The current certificate is published as [`docs/keys/cix-secureboot-2026-11.crt`](../keys/README.md). Media built before 2026-11-22 was signed with an older key, so a machine that enrolled that one enrols this one once to boot newer media; the retired certificates stay in [`docs/keys/`](../keys/README.md). The private key is held by the one host that cuts media, installed with `cixctl signing-keys set` ([ADR-0212](../adr/0212-signing-keys-over-rest.md)), and `cixctl iso build` signs with that pair. Nothing in `image/keys/` is committed: it is the local place for the pair a hand build below uses, and it must be the *same* pair as that host's, since every machine that has enrolled the certificate (see [Secure Boot](#secure-boot) below) needs the same key for future installs to keep working. A new pair, made only when the key itself is replaced, comes from:

```sh
openssl req -x509 -newkey rsa:2048 -nodes -sha256 -days 7300 \
    -keyout image/keys/cix-signing.key -out image/keys/cix-signing.crt \
    -subj "/CN=Cix Secure Boot Signing Key/O=Cix Project"
openssl x509 -in image/keys/cix-signing.crt -outform DER -out image/keys/cix-signing.cer
```

## GPU firmware, for GPU passthrough

Only needed if you plan to grant a `gpu:N` device to a container (ADR-0028/ADR-0029). The kernel's own `CONFIG_DRM_AMDGPU`/`CONFIG_HSA_AMD` drivers load firmware at driver probe, before any container exists, so it has to be on the host, not in a container image. Nothing needs doing at install: firmware is never on the ISO or in the root. Once installed, cixd reads which firmware a loaded driver declares, and installs the `linux-firmware` output that provides it (`amdgpu-firmware` here) into the host's own `firmware` image, where the kernel's firmware path points ([ADR-0381](../adr/0381-a-device-gets-its-firmware-after-install.md)). A device whose probe failed for want of it is probed again when it arrives. `cixctl device ls` shows each device's firmware state.

## Building the ISO

This section covers the dev-machine path (`mkbootroot`/`mkinstalleriso` run by hand). A running Cix host can also assemble a fresh ISO itself, no separate dev machine involved — see [`building-cix.md`'s "Build a fresh installer ISO, server-side"](building-cix.md#4-build-a-fresh-installer-iso-server-side) (`POST /system/iso` / `cixctl iso build`, ADR-0064). Either path produces the same kind of ISO, described below.

Once `build/cixd`, `build/cixctl`, `build/cix-install`, `build/cix-recover`, `build/cix-boot.efi`, `build-inputs/bzImage`, and the signing key above all exist:

```sh
sudo build/mkbootroot /path/to/cix-root-rootfs /tmp/cixd-root.squashfs /tmp/root_stage
sudo build/mkinstalleriso build/iso_stage build/cix-install build/cix-recover \
     build/cix-boot.efi build-inputs/bzImage \
     /tmp/cixd-root.squashfs \
     image/keys/cix-signing.key image/keys/cix-signing.crt image/keys/cix-signing.cer \
     build/cix-install.iso \
     "" \
     /path/to/iso-builder-rootfs \
     /path/to/seed \
     /path/to/kernel-hostbuild-artifact/lib/modules \
     /path/to/kmod-usr-bin \
     <gpt-disk-guid>
```

`mkbootroot` takes three arguments: an image tree, the squashfs to write, and a staging directory. The tree is the rootfs of a `cix-root` image version ([ADR-0371](../adr/0371-the-control-plane-root-is-one-image.md)): on a host, `image_version_rootfs_path()` of its current version, which is what `cixd` passes. Every program, library and file in the root comes from that image's packages, the firmware and the kernel's module tree included; `mkbootroot` copies it, adds the mount points, an empty `/etc/resolv.conf` and `/etc/os-release`, and refuses to seal a tree missing `cixd`, `cix-init`, the dashboard, a program `include/controlplane_programs.h` lists, or a library something in it needs. It runs the tree's own `mksquashfs`.

`mkinstalleriso` takes sixteen. The last five are worth a word. **isotools-root** is a rootfs with the ISO toolchain's packages installed: on a host, the `iso-builder` image's ([ADR-0358](../adr/0358-the-installer-iso-is-built-from-the-iso-builder-image.md)). `mkinstalleriso` reads `grub-mkrescue`, `xorriso`, `sbsign`, `mokutil`, shim, `mkfs.fat` and their libraries at their package paths beneath it. It is an argument because the control-plane root carries none of them.

**kernel-modules-dir** and **kmod-bin-dir** are a kernel hostbuild's module tree and an image's `kmod` tools, and here they supply the installer's NIC drivers (#429). The six NIC drivers this platform supports are kernel *modules*, so without them `cix-install` can list only interfaces whose driver is built into the kernel, which in practice is `virtio_net` alone. Only the NIC modules and their dependency closure are staged, read from the tree's own `modules.dep` (`ixgbe`, `r8169` and `tg3` all pull in `libphy`/`mdio_bus`), plus `modprobe` to load them. With both `""` the media still installs on virtio, and `cix-install` says on screen which of the two it lacks.

**seed** is optional (`""` for none) and is what makes a freshly installed box able to run a container without a network: a directory of `recipes/` and `artifacts/` copied onto the installed system's own package directories, from which the daemon installs a C library into the default image at first boot (#189). Without it, a fresh install comes up healthy but its default image has no C library, and `POST /v1/containers` refuses with a message naming what to install.

**gpt-disk-guid** is required: the media's GPT disk GUID, as 8-4-4-4-12 lowercase hex, from which `mkinstalleriso` derives the PARTUUID the USB entries boot from (below). `cixd` derives it from the release string with the fourth group's low byte zeroed (`iso_disk_guid_derive()`); a hand-built ISO needs that byte low enough to add the partition number to.

The generated media carries a "Cix Recovery" entry per media kind — a break-glass tool for resetting host-auth admin_groups on an already-installed system if you're ever locked out of the API; see [`security.md`'s recovery section](security.md#break-glass-recovery-adr-0146) and [ADR-0146](../adr/0146-ldap-startup-resync-and-break-glass-recovery.md). It never reformats or reinstalls anything, so keeping this same ISO around after a normal install is worthwhile on its own.

This produces `build/cix-install.iso`, which boots from a USB stick or an optical drive. Write it to a stick with a plain byte copy (`dd if=cix-install.iso of=/dev/sdX bs=4M` against the *whole device*, not a partition), or attach it as a CD-ROM to a VM.

**Pick the entry matching your media at the GRUB menu** — "Cix Install (USB media)" or "Cix Install (CD/DVD media)". With no initramfs there is nothing to go and find the installer's own filesystem, so the device holding it is named on the kernel command line, and the two are named differently.

The **USB** entries name the media by `root=PARTUUID=`, so they work whatever the stick enumerates as (#430, [ADR-0336](../adr/0336-the-installer-iso-carries-a-partition-over-its-own-filesystem.md)). This matters more than it sounds: these entries used to say `/dev/sda`, and an installer's target machine usually has a disk of its own that is just as likely to be `sda` as the stick is. The PARTUUID is derived from the release, so every ISO built from one release carries the same one and two different releases never collide.

The **CD/DVD** entries still name `/dev/sr0`, and always will — the kernel creates no partition devices for an optical drive, so there is nothing for a PARTUUID to name. An optical drive is also not enumerated among the disks, so the ambiguity does not arise there anyway. That is why there are four entries rather than two, and it is the correct shape rather than something awaiting a tidy-up.

Choosing the wrong entry for your media fails immediately and legibly with `Cannot open root device`, and installs nothing — pick the other and boot again.

Nothing else needs editing: the empty kernel-args argument above passes the installer nothing, and it asks. It lists the machine's own disks with their sizes, has you pick one by number, and makes you type `ERASE` against that specific disk before it touches it. Then it lists the real network interfaces and asks for the management interface, address, prefix and gateway, defaulting where there is a sensible default.

Supply real values in that argument instead to build media that installs one specific machine unattended — a fleet of identical boxes, say. Mixing works too: a fixed `--disk=` with the address left to be asked.

**Secure Boot**: if the firmware is not enforcing it, the installer says so and skips key enrolment entirely — no password. When it *is* enforcing, you are asked for a one-time password and asked again at the next boot in MokManager, which is shim's proof that a human is physically present and cannot be skipped while enrolling. If enrolment fails the install still completes and says what is left to do.

**Why an interface name at all**: this is a one-time bootstrap value, used to attach a physical NIC to the network `cixd`'s management address sits on at first boot. It does *not* need to be perfect. That network is an ordinary, API-managed network afterward (`GET /v1/networks`), and its interfaces can be changed without reinstalling.

**Kernel modules** (ADR-0061): the installed system's module tree and `kmod`'s tools are packages in the `cix-root` image -- `kernel-modules`, an output of the `kernel` recipe, and `kmod` -- so they are in the root `mkbootroot` seals, and `cixd`'s boot-time `modprobe` (a curated set of common NICs; see the ADR) has something to load on hardware whose driver is not built into the kernel. `mkinstalleriso`'s two module arguments are for the installer itself: `/path/to/kernel-hostbuild-artifact/lib/modules` is the `kernel-modules` package's tree for the host's kernel hostbuild (see [`kernel-build-and-ab-updates.md`](kernel-build-and-ab-updates.md)); `/path/to/kmod-usr-bin` is a `usr/bin` holding `kmod`'s `modprobe` and `modinfo`, such as the `cix-root` image's; only those two are staged. Pass `""` for both for a QEMU/CI boot test, where nothing needs a driver module.

**Target disk**: **VirtIO Block** (`/dev/vda`), **VirtIO SCSI** and **SATA/PATA** (`/dev/sda`) disks work, as do NVMe (`/dev/nvme0n1`) and software RAID (`/dev/mdN`). The kernel config (`image/kernel/qemu-part1.config`) builds in `CONFIG_SCSI_VIRTIO` and the common hardware RAID/HBA drivers, since a kernel with no initramfs cannot load a module off a disk it cannot yet see.

**Partitioning** — two ways; the first needs no flag:

- **(no flag, the default)**: `cix-install` partitions the disk itself, non-interactively, with the standard layout below — no typing required. This is what the example above uses, and what `test/test_installer.c`'s own install session actually exercises.

  There is no interactive partitioning ([ADR-0214](../adr/0214-no-interactive-partitioning.md)). `cix-install` reads partition **roles back from GPT names**, which fixes the structure, and the layout sizes itself to the disk.

  **It does not take the whole disk** ([ADR-0190](../adr/0190-install-leaves-the-disk-mostly-unallocated.md), issue #104). The system partitions take 896 MiB (ESP 64, two root slots of 160, `cix-config` 512). `cix-containers` is the smaller of 16 GiB and half of what remains, and everything past it is left unallocated for you. The installer prints what it did:

  ```
  partitioning /dev/sda: 1907729 MiB total, 896 MiB system, 16384 MiB data, 1890441 MiB left unallocated for you to use
  ```

  Grow that data partition into the free space whenever you want (`cixctl storage partition grow DISK PARTITION` with kernel names, e.g. `sda sda5`, since `cix-containers` is the fifth partition; issues #94 and #163. It is btrfs, so it grows online), or partition the remainder yourself and give it a role (see [`storage.md`](storage.md)). Growing into free space is safe; shrinking a filesystem that holds the system's state is not, so the default leaves the reversible direction open.
- **`--wipe-config`**: format the `cix-config` partition even if it already holds a CA. **By default an existing CA on that partition is kept, not destroyed** — `cix-install` mounts it read-only, looks for `/state/pki/ca.key`, and if it finds one says so plainly and skips the format, preserving the PKI along with the DNS records, networks and container definitions that live beside it (#415). A mount failure means "format it", which is the right answer for both a fresh disk and a partition whose geometry moved. Carrying a CA across deliberately — to new hardware, or after a disk failure, where there is nothing on the disk to preserve — is [`cixctl pki export`](security.md#carrying-the-ca-across-a-reinstall).
- **`--skip-partition`**: the disk is already partitioned correctly by other means (e.g. scripted provisioning that ran `sfdisk` itself beforehand) — `cix-install` just reads the existing table back. It must carry all five partitions, named exactly `cix-esp`, `cix-root-a`, `cix-root-b`, `cix-config` and `cix-containers`, since that is how roles are identified.

Omitting `--skip-partition` is the default: `cix-install` writes the layout itself.

It then formats, writes the system, and reboots into a running `cixd` at the IP you gave it — reachable at that address directly (`cixd` binds to the exact IP given via `--ip=`, not just loopback).

**You can also install with no network at all.** Pick `lo` and the box comes up running, answering on `127.0.0.1`, with no off-box address. Give it one once it has booted, from the console:

```
cixctl network create --name=lan --subnet=192.0.2.0 --prefix=24
cixctl network attach-interface lan --interface=eth0
cixctl management-address set --address=192.0.2.10
cixctl routes add --default --gateway=192.0.2.1
```

`management-address set` requires the address to fall inside an existing network's subnet, and the network follows from the address ([ADR-0287](../adr/0287-the-management-address-is-the-single-truth.md)). It applies immediately and persists across reboots, and it is also how an addressed box moves to another address later. The default route is separate, under `routes`. This is the route to take whenever the port you want is not in the installer's list: install on loopback, boot, and set it then.

The installer stages the six NIC drivers and `modprobe` and loads them before it lists interfaces (#429). If the list still shows no real NIC, the installer says which of three things happened: the media carries no module tools (a media defect — it was built on a host whose `cix-root` image has no `kmod`), a driver load failed and here is what `modprobe` said (a media defect — the module tree is missing, is for another kernel release, or was built from another config), or all six loaded cleanly and this machine's Ethernet simply is not one of them (not a media defect at all). The recorded driver gap is Broadcom NetXtreme II (`bnx2`, needs a firmware blob).

### Installing over a serial console

Fully supported, and often the only console a rack or hypervisor VM offers. Both
the GRUB menu and the installer's own output reach the serial port, as does the
MokManager Secure Boot screen at first reboot (verified from real serial
captures). Configure the machine's serial port as you normally would; nothing
extra is needed on the Cix side.

The video console works too: the ISO's `grub.cfg` loads `all_video` so the
kernel receives a framebuffer. If GRUB prints
`error: no suitable video mode found / Booting in blind mode` and the screen stays
black, the media lacks that line and should be rebuilt; the install is still
proceeding, and the serial console shows it.

### If the first boot comes up without its network

If the interface named by `--interface=` is not present when the daemon starts,
the box **does not fail** — it logs exactly what it looked for and what it found,
then continues without an uplink:

```
bootstrap_management_network: cannot attach uplink "eth0" (error 13) --
interfaces present: [lo sit0 management]. Continuing WITHOUT an uplink ...
```

`cixd` is still running and the console shell still works; attach the real
interface live and no reinstall is needed:

```
network attach-interface management --interface=<the right name>
```

### Outbound DNS on a fresh install

Set the host's resolvers with `cixctl resolv set --nameservers=A.B.C.D[,A.B.C.D...]` (up to three). It takes effect immediately, with no reboot, and anything the box fetches for itself (an artifact cache, a package source) resolves through them.

The platform's own `.internal` DNS, served by registered DNS containers, is a
separate mechanism; see [`network-services.md`](network-services.md) and the DNS
section of [`docs/api/README.md`](../api/README.md).

### Recipes and artifacts on a fresh install

A host that has never had its package sources set starts on the public ones ([ADR-0315](../adr/0315-the-public-catalogue-and-cache-are-the-defaults.md)):

| | Default | Changed with |
|---|---|---|
| Recipe catalogue | `https://github.com/The-Cix-Project/cix-recipes`, kind `github`, ref `main`, no token | `cixctl pkg source set cix-public` or `pkg source rm cix-public` (ADR-0324) |
| Package repository | `cix-public` → `https://cache.cix.world`, pull-only (no token, push off) | `cixctl pkg repository set cix-public` or `pkg repository rm cix-public` (ADR-0324) |

The host fetches the catalogue at first boot and every 6 hours after, through the `recipe-sync` schedule ([ADR-0316](../adr/0316-a-fresh-host-syncs-recipes-on-a-schedule.md)); `cixctl pkg sync-status` says how the last one went, and `cixctl pkg sync --wait` runs one now. A first-boot sync fails if DNS was not set yet, so after setting it, run one by hand rather than waiting 6 hours. Once the catalogue is in, `pkg install` fetches a package from the cache instead of building it when its recipe carries an artifact checksum (`artifact_sha256`), or when the artifact is signed by a key this host trusts. Both need the outbound DNS above. A package missing from the cache, or a cache that cannot be reached, is built from its recipe instead.

**The host keeps itself current too.** Two paths, both driven by the `host-roll` schedule (`system.roll`, nightly at 03:00 with a 3-hour window, [ADR-0327](../adr/0327-the-host-follows-its-rolling-packages-in-a-nightly-window.md)):
- **A cix release** is a new `cixd` in the `cix-root` image. Once `cix-root` settles on it, a root-only roll assembles the root, stages it on the inactive slot and switches into it in place, at any hour; every container keeps running ([ADR-0379](../adr/0379-the-host-roll-deploys-the-root-when-cix-root-has-moved.md), [ADR-0380](../adr/0380-cix-is-followed-in-cix-root-and-a-release-is-a-publish.md), [ADR-0375](../adr/0375-the-control-plane-upgrades-in-place.md)).
- **A new kernel** is built by the nightly roll, staged with a fresh root, and booted by a reboot inside the window.

Either way, a slot that does not confirm falls back to the one that ran. `cixctl schedule show host-roll` says what the roll is doing, and `cixctl logs` names each step. To roll now rather than at 03:00, run `cixctl schedule run host-roll`. To hold cix releases for the window, set the job's params to `{"root":"window"}`; to stop both paths, store the schedule disabled. `schedule set` replaces the whole job, so give its action and time again:

```sh
cixctl schedule set host-roll --action=system.roll --daily-at=03:00 --window-minutes=180 \
    --params='{"root":"window"}'
cixctl schedule set host-roll --action=system.roll --daily-at=03:00 --window-minutes=180 --disabled
```

To use your own sources, set them; to use none, remove them (`cixctl pkg source rm NAME`, `cixctl pkg repository rm NAME`). To change how often it syncs, or stop it, edit or delete the schedule (`cixctl schedule`). Each of these is saved and survives reboots and upgrades, and a cleared source or deleted schedule stays that way. The defaults apply only to a host that has never saved that setting.

**Console login**: the installed system drops straight into an interactive `cixctl` shell on both the video console and the serial console once boot completes, with no username or password to start it ([ADR-0034](../adr/0034-console-login-via-supervised-cixctl.md)). The shell is an ordinary API client on `127.0.0.1`: once any user holds `identity:write` ([ADR-0317](../adr/0317-permissions-are-declared-by-the-api-contract.md)), commands there, reads included, need `login` like anywhere else. Typing `exit`/`quit`/Ctrl-D ends the session and a fresh one starts automatically a couple of seconds later.

## Changing the address, port, or enabling HTTPS after install

The `--ip=`/`--prefix=`/`--gateway=`/`--interface=` values above are a one-time bootstrap. After install, where `cixd` answers off-box is the management address (`cixctl management-address show|set|rm`, `GET`/`PUT`/`DELETE /v1/system/management-address`), the default route is under `cixctl routes`, and `cixd`'s listen ports and HTTP/HTTPS exposure are `daemon-config` (`GET`/`PUT /v1/system/daemon-config`). See [The management address and cixd's own listeners](../api/README.md#the-management-address-and-cixds-own-listeners) for the contract, and [`cli-reference.md`](cli-reference.md) for the commands:

```sh
cixctl --host=<install-ip> daemon-config show
cixctl --host=<install-ip> daemon-config set --port=8080
cixctl --host=<install-ip> daemon-config set --https-enabled=true
cixctl --host=<install-ip> management-address set --address=192.0.2.20
```

`--plain` is for a box that has no CA yet. Once it has one and this machine trusts it, leave it out ([security.md](security.md#trusting-the-ca-on-your-own-device)).

The same calls with `curl`:

```sh
curl http://<install-ip>:80/v1/system/daemon-config
curl -X PUT http://<install-ip>:80/v1/system/daemon-config \
     -d '{"port": 8080}'
curl -X PUT http://<install-ip>:80/v1/system/daemon-config \
     -d '{"https_enabled": true}'
```

Once any user holds `identity:write`, every `curl` call here, read or write, needs `-H "Authorization: Bearer <token>"`.

Every change here is applied live (no reboot, no restart — `cixd` runs as real PID 1 on an installed system, so there is no restart to fall back on) and persisted, so it survives a real one too. `https_enabled` (and `http_enabled`) both already default to `true` on a fresh install (ADR-0171), on ports 80/443 — but HTTPS has nothing to actually serve TLS with until a PKI root CA is bootstrapped (`POST /v1/pki/ca`, which also auto-issues the `"host"` leaf certificate HTTPS reuses), so a genuinely fresh install's own first boot just has the HTTPS listener silently not come up (logged, non-fatal). Once PKI is bootstrapped, re-running `daemon-config set --https-enabled=true` (even though it's already logically enabled) brings the listener up immediately, live, with no reboot needed — the handler checks whether the listener is actually running, not just the persisted flag. `management-address set` needs an existing network whose subnet contains the new address, and refuses (400) otherwise. Check that you can reach the new address before relying on it: a mistake here has no remote undo, only the console (above), which always answers on `127.0.0.1`.

## Secure Boot

Also requires **UEFI firmware and a Q35 machine type** — Cix is UEFI-only (see `docs/roadmap/ROADMAP.md`'s Phase 11 architecture decisions); a legacy-BIOS/i440fx VM has no AHCI CD-ROM controller for this kernel to find and will panic trying to mount root. On Proxmox: VM → Hardware → BIOS → `OVMF (UEFI)`; VM → Options → Machine → `q35`.

The **installer media itself** always needs Secure Boot **off** for its own one-time, unsigned boot — no different from installing most non-Windows OSes from scratch (see ADR-0015 for why this can't be avoided). Concretely, on Proxmox: when adding the VM's EFI Disk, leave **"Pre-Enroll keys" unchecked** — if Secure Boot's keys are already enrolled before this first boot, it fails with `Access Denied`.

The **installed system** is Secure-Boot-capable, but getting there needs one real, in-order sequence:

1. `cix-install` signs its own boot chain with the Cix key above and, during install, stages a one-time key-enrollment request — you'll be asked to set a temporary password.
2. Before letting it reboot into the installed system, enter the firmware's own setup screen (on Proxmox/OVMF: interrupt at the Tianocore splash, usually `Esc`) → **Device Manager → Secure Boot Configuration** → enable Secure Boot / "Enroll Default Secure Boot Keys" (exact wording varies by OVMF build) → save and reset. This is the step that actually turns Secure Boot on for this machine, using the *same* EFI vars store that already has the pending key request from step 1 — don't recreate the EFI Disk to do this, that would discard the pending request.
3. On that reset, `shim` (Microsoft-signed, always trusted) detects the pending request and shows its own **MokManager** screen: **press any key** (there's a ~10s countdown — miss it and it falls straight through to a boot attempt that correctly fails with `Verification failed: (0x1A) Security Violation`, since nothing got enrolled) → from the main menu, arrow down to **"Enroll MOK"** (*not* "Continue boot" — see the warning below) → **"Continue"** (a *different* "Continue", inside the Enroll-MOK submenu, confirming you want to proceed past viewing the key) → **"Yes"** → enter the *same* password from step 1 → back at the main menu, now offering **"Reboot"** as the top entry — select it.
4. From then on, Secure Boot stays on with zero further prompts on that machine.

**⚠️ Do not select "Continue boot"** at that main MokManager menu, even by mistake — confirmed directly: picking it doesn't just skip the prompt for this boot, it **permanently discards** the pending enrollment request. Every later boot's menu will be missing the "Enroll MOK" option entirely, and there's no way to get it back short of a full reinstall (a fresh `mokutil --import` needs a fresh install run — `cix-install` has no standalone "just do enrollment" mode).

If this already happened to you, there's a working recovery that doesn't need a reinstall: **hash-enroll the two boot-chain files directly**, via the same MokManager menu's **"Enroll hash from disk"** option — do this for each of these files, rebooting only after all are done:
1. `\EFI\BOOT\grubx64.efi` (the Cix boot manager, loaded by shim under that name)
2. `\cix-bzImage-a` and `\cix-bzImage-b`, each slot's kernel

This trusts those exact files by hash rather than by the Cix signing key, so it's narrower than the cert-based path (a future kernel rebuild or reinstall changes the hashes and needs re-enrolling) but gets you unblocked immediately.

## What's next

Once booted, the box is reachable at the IP you gave it — see [`quickstart.md`](quickstart.md) for the fastest path to a first running container, [`cli-reference.md`](cli-reference.md)/[`web-dashboard.md`](web-dashboard.md) for day-to-day usage, and [`staying-updated.md`](staying-updated.md) for how to keep it current.
