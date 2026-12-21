# Building and rolling out a kernel update

How a new kernel reaches a running install: the `kernel` recipe, the nightly host roll that builds it and boots it through the A/B slot mechanism, and how to confirm it stuck. [`docs/api/README.md`](../api/README.md#host--package-updates) documents the `/system/update` endpoint itself, and ADR-0014/ADR-0031/ADR-0032 document the *why* behind A/B slots and per-slot kernels; [ADR-0327](../adr/0327-the-host-follows-its-rolling-packages-in-a-nightly-window.md) documents the roll.

## Background: how A/B kernel updates work here

Cix boots from one of two symmetric slots (`cix-root-a`/`cix-root-b`), each with its **own** kernel file on the ESP (`cix-bzImage-a`/`cix-bzImage-b`). An update always targets the *inactive* slot — whichever one this daemon is **not** running from. `POST /system/update` writes the new kernel there and stages a fresh loader entry for the boot manager (`cix-boot.efi`, [ADR-0215](../adr/0215-our-own-efi-boot-manager.md)) with a fresh **Automatic Boot Assessment** tries-left counter (`ROOT_UPDATE_TRIES`, 3). Nothing takes effect until you reboot into that slot — writing and booting are two separate steps ([ADR-0031](../adr/0031-host-and-package-update-mechanism.md)).

The new slot confirms itself. When the booted daemon has its listeners up, its uplink attached and its management address bound, it renames its loader entry to drop the tries-left counter (`maybe_confirm_boot()` in `daemon/src/main.c`). If the uplink or the management address is missing, an unconfirmed slot retries for 120 seconds and then reboots without confirming, spending a try so the loader falls back; a slot already confirmed on an earlier boot is kept, never rebooted over this. A slot that never reaches that point fails its tries and the boot manager falls back to the previous slot on its own. The old kernel and root are untouched throughout, so a bad update is recoverable by the nature of A/B.

## Step 0: decide which version you are moving to

Which kernel *line* this box tracks is a setting (issue #65):

```sh
cixctl kernel-policy refresh          # ask kernel.org what each channel is at
cixctl kernel-policy show
cixctl kernel-policy set --channel=longterm
```

It reports the running kernel, the version your channel currently points at, and whether you are behind it — resolved from kernel.org's own `releases.json`. It never rewrites the recipe pin: the version built is chosen by the `kernel` recipe published in the catalogue. See [`docs/api/README.md`'s "Kernel line"](../api/README.md#kernel-line-issue-65) for how `longterm` resolves when kernel.org lists several longterm lines at once.

## Step 1: the `kernel` recipe

The kernel is a [hostbuild](writing-recipes.md#the-hostbuild-variant) of the `kernel` recipe, which lives in [cix-recipes](https://github.com/The-Cix-Project/cix-recipes) as `recipes/package/kernel@<version>-<release>.cbs`. Its sources fetch both the kernel tarball and this repository's `image/kernel/qemu-part1.config`, host-side, before the build container starts — the config by a raw URL pinned to a commit, so the exact config a kernel version was built against is fixed in the recipe and reviewable in git. When the kernel's source policy is rolling, discovery publishes new kernel releases by itself ([`rolling.md`](rolling.md)); `cixctl pkg source policy set kernel --pinned=on` holds it.

The build container is composed from the recipe's own declared `tool`s ([ADR-0304](../adr/0304-a-hostbuild-composes-its-build-environment-like-every-other-build.md)) — gcc and binutils, `kmod` for the final `depmod`, the `bc`/`bison`/`flex`/`elfutils`/`perl` the kernel build reaches for, and `wireless-regdb` because `CONFIG_EXTRA_FIRMWARE` embeds the regulatory database. The kernel is built with gcc (`compiler "gcc"`, with its `toolchain "gcc"` reason), as a third-party package may be ([ADR-0226](../adr/0226-gcc-is-an-ordinary-choice-for-third-party-packages.md)).

The build runs the ordinary kernel sequence against that config — `allnoconfig`, merge `qemu-part1.config`, `olddefconfig`, `bzImage modules`, `modules_install`, `depmod` — plus any source patches the recipe carries, each asserted by the build. The `=m` drivers the config enables are a curated set of common NICs, plus drivers for particular devices such as a GPU or a wireless chipset ([ADR-0061](../adr/0061-kernel-module-loading.md)). The finished `bzImage` is at the hostbuild's `artifact_path` (`GET /pkg/hostbuild/kernel`); its module tree is the `kernel-modules` output, which goes into the `cix-root` image and so into the root.

`build-inputs/bzImage`, which the installer ISO and the boot tests take as an input, is the same kernel: take it out of the `kernel` package artifact a Cix host already published to the cache (`cbs extract kernel-<ver>-x86_64.cixpkg --into DIR`, then take the `bzImage` from DIR) rather than building one anywhere else.

**Need a driver that isn't in the curated `=m` set?** ([ADR-0159](../adr/0159-api-driven-kernel-module-management.md) Phase B) `cixctl kmod build --symbol=CONFIG_DUMMY --wait` is a `pkg hostbuild kernel` with a repeatable `--symbol=` that merges extra `CONFIG_*` symbols into the curated config, each forced to `=m`. See [`docs/api/README.md`](../api/README.md#building-an-extra-kernel-module-adr-0159-phase-b) for the design. The roll then boots the result like any built kernel (Step 2); there is no same-boot way to add a module the curated set did not build.

## Step 2: the host roll builds it and boots it

The `host-roll` schedule (`system.roll`, nightly at 03:00 with a 3-hour window) takes a kernel newer than the installed hostbuild through the whole path: it hostbuilds it, installs its `kernel-modules` into `cix-root`, assembles a root from that, writes kernel and root together to the inactive slot, and reboots into it inside the window. A kernel change always reboots; only a root with the running kernel switches in place ([ADR-0375](../adr/0375-the-control-plane-upgrades-in-place.md)). The roll starts nothing while any package job is in flight, and stages nothing if the window ends first.

To take it now rather than at 03:00:

```
cixctl schedule run host-roll
cixctl schedule show host-roll        # what the roll is doing now
cixctl logs --source=system           # each step, as "host roll: ..."
```

Before the reboot, `cixctl esp show` (`GET /system/esp`, [ADR-0202](../adr/0202-the-esp-is-reachable-over-rest.md)) reports `selected_entry`, the entry the boot manager will actually boot next; if it is not the one the roll staged, a stale `default` pattern is outranking it, and `cixctl esp set --default=PATTERN` corrects it.

## Step 3: roll back if you need to

To boot a specific slot **once** — to try a slot, or to roll back to the previous one — arm it before rebooting:

```
cixctl boot next b             # or a; `boot next clear` disarms, no argument reports
cixctl reboot
```

`boot next` reverts to normal selection after that one boot. Pinning the loader default to a slot instead is sticky and breaks the next update, which stages the other slot.

## Step 4: confirm it stuck

There is no explicit "confirm" call — the booted daemon confirms itself, per [Background](#background-how-ab-kernel-updates-work-here). To verify from the outside:

```
cixctl health
cixctl boot
```

A `200` from `health` over the management address means the daemon reached its listeners with that address bound, which is the point at which it confirms. `cixctl boot` (`GET /system/boot`) reports `build_version` (the release this `cixd` was built as, `CIX_VERSION`), `build_time`, `slot` (`"a"`/`"b"`, or `null` for a daemon started without `--slot=`) and `kernel_version` (the running `uname -r`). Check `slot` and `kernel_version`, not just `health`: a `200` alone proves only that *some* daemon answered.

If the box comes back on the *old* kernel with no intervention from you, the new slot failed its boot assessment and the loader fell back. Find out why before writing it again — a serial console, if one is attached, is the most direct way to see a boot failure.

## Staging by hand, to repair a host

The roll is the way a kernel reaches a host; a hand hostbuild, update or reboot is a second path beside it and is not how to take a kernel. The commands below are for an operator repairing a host whose roll cannot run:

```
cixctl assembly status                 # image_path, image_complete
cixctl update --image=<image_path>     # writes the inactive slot; does not reboot
cixctl reboot
```

**The root and the kernel must be one build, and `update` keeps them so (#568).** The root carries the kernel's modules, and a kernel loads only modules built for its own release. `update --image=` stages the kernel hostbuild's `bzImage` when the root's modules are for it, and says so in `cixctl logs`; when neither the running kernel nor the hostbuild matches, it refuses with `409` and names both releases. `--kernel=<bzImage>` **alone** is refused with `409` when the running root carries modules for another release, because a kernel staged alone takes a copy of the running root forward ([ADR-0095](../adr/0095-update-one-sided-footgun.md)) and would boot with no driver it can load.
