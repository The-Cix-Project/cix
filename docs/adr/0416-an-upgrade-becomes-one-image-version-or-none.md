# 0416 — An upgrade becomes one image version, or none

## Status

Accepted on 2026-12-05 by the owner, for #752. The owner chose "one version per upgrade" first. Once it was measured that the motivating package also builds against the dependencies it adds, the owner chose *"Build from pending deps"*: builds may use dependencies built earlier in the same upgrade but not yet installed, with one image version at the end.

## Context

An install or upgrade runs as one chain (`resolve_chain()`): the dependencies the image lacks, then the package. Each member is fetched, built and then produced into the image on its own, so a chain of N members makes N image versions.

Measured on the site box on 2026-11-26 (#752):
- Publishing dnsmasq@2.90-5, which added `runtime { package "nftables" }`, queued the rolling `router` and `dns` images.
- Each chain installed the missing dependencies first (router: gmp, nftables; dns: libmnl, libnftnl, gmp, nftables). Each made a new image version.
- Then dnsmasq@2.90-5's own build failed at its install gate.
- The chain ended, so by ADR-0374 the images had settled. Their followers rolled onto a version holding the new dependencies and the old dnsmasq: cr-1, cr-2 and dns-1 restarted for an upgrade that never happened, and again a minute later for 2.90-6.

ADR-0323 promises that a failed build moves nothing. For a chain of more than one member it moved the image as far as the last member that built.

A member cannot simply be built before its predecessors are installed, because a build environment is composed only from installed packages (`buildenv_newest_installed()`, ADR-0199). dnsmasq@2.90-6 declares `nftables`, `libnftnl`, `libmnl` and `gmp` as build tools as well as runtime dependencies. So building everything first is not enough on its own: a build must be able to use a predecessor that has been built and not installed.

## Decision

**A chain produces its image once, after every member has built. Until then, a member that has built is pending, and a later member of the same chain may build against it.**

- **Pending members.**
  - A member that builds (or is a cache hit) is set aside whole: its build tree, the btrfs snapshot its build container ran in, is renamed beside the slot's in one step, so its install tree (the extracted artifact the install would merge) travels with it. The slot's next reset finds nothing to discard and takes a fresh snapshot.
  - Its row stays in flight, at the install stage, and the log says it waits for the rest of its install. It is not INSTALLED and the image is not touched.
  - The build container is then reset for the next member, as today.
  - Its artifact goes into the local cache when it is set aside, so a member built from source is a cache hit for the next attempt even when the chain fails; it is published only when the production installs it. The same build's other outputs (ADR-0367) are cached and queued for publishing at set-aside, as an installed member's are, so a later member of the chain that is one of them is a cache hit (measured missing on the site box in 0.2.57-761, where cixd rebuilt the cix recipe its set-aside sibling cixctl had just built).
- **A build may compose from its own chain's pending set.**
  - Resolving a declared tool or a tool's runtime dependency asks the installed set first, as today. Only a member of the same chain's pending set at the resolved version also counts.
  - Its files are copied from its pending tree instead of from an image.
  - The environment's identity stays the sorted name@version set. The pending tree holds the bytes the installed package would, so an environment composed from it is the same environment.
  - ADR-0372 holds for a pending tool: its recipe's outputs come with it, from the same build's artifacts, or the composition is refused naming the output.
  - Another chain never sees a pending member.
- **One production.**
  - When the last member has built, one helper child produces one image version: the snapshot, then every pending tree merged in chain order.
  - The link and path-owner gates (#389, #553, #682) judge each member against the installed set and the members merged before it, `replaces` included.
  - The daemon records the version and marks every member INSTALLED at that one commit, through the announcing setters. ADR-0356's rule, that INSTALLED means the image has it, is unchanged.
- **Failure moves nothing.**
  - A member's failed build, a refused gate, or a failed production ends the chain. Every pending tree leaves through ADR-0341's discard queue.
  - The image keeps the version it had. Each member's row reports the failure, a pending member's naming the member that failed.
  - So no follower can roll onto part of an upgrade.
- **Kept builds.** With `--keep-on-failure`, the pending set stays with the kept build container, on its slot. A resume rebuilds the failed member and then produces once with the pending set (ADR-0177). Once the kept container is deleted, the set is discarded when its slot is next handed out, which #770 allows only then; an uninstall never takes such a slot. Each member is checked at use to still be the package it was, and a set with a member deleted or reinstalled since is discarded. A pending set lives only in the daemon, so a resume whose package needs a dependency that is neither installed in the image nor pending is refused (409), naming it, and the package is installed again from the start.
- **A restart discards.** A daemon start finds no chain in flight, so it discards every pending set left on disk, a kept one included. A switch in place waits for every package job (ADR-0375), so no chain spans one.

## Consequences

- **ADR-0374 still applies** to jobs that are separate chains: two rolling entries, or ADR-0378's dependency follow-ups. A follower still rolls once its image settles. The change is that a settled image never holds a part-chain.
- **CLAUDE.md's "one install is one image version" now holds for a whole chain.** A chain of N members makes one version, not N. The image's history is shorter, and every version in it is one that installed whole.
- **A single-member chain is unchanged** in outcome: one build, one production.
- **Hostbuilds are unchanged.** A hostbuild's last member is harvested into a root, not produced into an image, so its chain keeps producing each dependency as before.
- **Disk:** a pending set holds each built member's whole build tree, sources and objects included, until production: at most one chain's worth per build slot. A btrfs rename moves it, so setting it aside costs no copy.
- **Test**, in `test_pkg`, reintroducing the defect to prove it is caught:
  - A package gains a runtime and build dependency the image lacks, and its own build fails. The image's current version is unchanged, and the dependency is not installed there.
  - The same with a build that succeeds yields exactly one new version holding both, and the package's build composed the dependency from the pending set.

## Alternatives considered

- **Build everything, then install once, composing only from installed packages.** The owner's first choice. It cannot build dnsmasq@2.90-6, which builds against the dependencies it adds.
- **Undo the image on failure.** Keep producing per member and, when a later member fails, point the image back at its version from before the chain, removing the members from it. The image still moves during the chain, and anything reading it meanwhile, a follower included, sees the part-upgrade.
- **Hold the followers.** Leave the image holding the new dependencies, and stop followers rolling onto a version a failed chain left. The image itself would still contradict ADR-0323.
