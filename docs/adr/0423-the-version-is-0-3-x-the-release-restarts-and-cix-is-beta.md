# 0423 — The version is 0.3.x, the release restarts, and Cix is beta

## Status

Accepted on 2026-12-13 by the owner: *"next release will be 0.3.0-1"*, then, after the reasons were set out, *"yes, go ahead with 0.3.0-1 and beta"*. It amends [ADR-0312](0312-the-version-is-0-2-x-and-the-release-is-the-counter.md) in two places: the version line, and what the release counts. The rest of ADR-0312 stands. The release is still the CPDL `release` field, one string is still spelled the same everywhere, and there is still no `v` prefix.

## Context

ADR-0312 fixed the version at `0.2.57` and made the release a counter. It ran from `0.2.57-358` to `0.2.57-777`. The version never moved, so the release was the only thing that told two builds apart, and it climbed for every release.

Every other recipe in the catalogue uses `release` the other way: as the revision of one version, reset when the version moves (`worca@0.2.46-1`, then `worca@0.2.47-1`). cix was the exception only because its version never moved.

Cix's state has also changed. It is no longer a system that has only run on a development VM:

- It runs a real site on bare metal: 41 containers on one host, its routers, DNS, DHCP and the owner's own services among them.
- A release is a publish. The root switches in place with every container still running ([ADR-0375](0375-the-control-plane-upgrades-in-place.md), [ADR-0380](0380-cix-is-followed-in-cix-root-and-a-release-is-a-publish.md)), and a failed root rolls back by the boot counter.
- It builds itself from source with its own toolchain, kernel and compiler included.

What it does not have is a stable interface. Commands, flags and REST paths are still being cut with no alias ([ADR-0418](0418-the-cli-is-derived-from-the-contract-and-a-resource-family-is-one-name.md), [ADR-0422](0422-a-cli-flag-is-a-field-name-and-a-command-is-the-default-rule.md)), and more such cuts are planned.

## Decision

1. **The version is `0.3.0`, and the first release of it is `0.3.0-1`.** The git tag, `CIX_VERSION`, the recipe (`version "0.3.0"`, `release 1`) and the artifact name are spelled `0.3.0-1`.

2. **The release counts within a version, and restarts when the version moves.** The next releases are `0.3.0-2`, `0.3.0-3`, and so on. This is how every other package's `release` already works, so cix becomes an ordinary package in this respect too. A release is the whole string. `pkg_version_compare()` decides `0.3.0-1` above `0.2.57-777` on `3` against `2`, before it reads the release, so rolling, the cache, bad-version marks and cix-root's rolling entries order it correctly. The count of releases in a line is what `git tag` and the CHANGELOG already record.

3. **Moving the version is the owner's deliberate act, never routine.** The line stays `0.3.0` until the owner moves it. Every release changes the release number only.

4. **Cix is beta.** Beta means:
   - feature-complete for its charter's core (host, containers, networking, storage, hardware assignment, packages, PKI, DNS, DHCP, the REST control layer and its clients);
   - running in production on real hardware;
   - **its contract may still break at a release.** Every break is named in the CHANGELOG entry of the release that makes it, and nothing aliases the old spelling.

   1.0 is the point where the contract stops breaking. That stays the owner's decision. Until then the leading `0` stays, as ADR-0312 says.

## Consequences

- `test_versioning` already accepts any `0.N.N-N`, so `0.3.0-1` passes it unchanged. Its messages, and the versioning text in CLAUDE.md, the README and the Makefile, now describe the line rule rather than `0.2.57`.
- The compile probe is derived from the release recipe, so it moves to `probe-cix-compile@0.3.0-N`. That is a different package, and `0.3.0-1` sorts above its last `0.2.57-917`.
- A text that names a `0.2.57-N` release stays as written. It names a real build, and the tags keep it findable.

## Alternatives considered

- **`0.3.0-778`, the counter continuing across the version move.** This was first proposed here. It keeps one number that counts every release. The owner chose the restart, and the reasons favour it. The release would keep a meaning that no other package's release has, and that meaning existed only because the version had been frozen. Nothing in the platform reads the release on its own.
- **Moving the version at every release (`0.3.1`, `0.3.2`, ...).** This would turn the version back into a counter, which is the drift ADR-0312 removed.
- **Staying alpha.** That would understate a system that runs a site and upgrades itself in place. The one property beta withholds, a stable contract, is stated in decision 4.
