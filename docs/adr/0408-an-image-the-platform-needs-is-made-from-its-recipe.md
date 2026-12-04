# 0408 — An image the platform needs is made from its recipe

## Status

Accepted on 2026-12-04 by the owner (*"continue, all the tickets? yes"*, to #780 as proposed; the owner's ask, 2026-11-30: *"Shouldn't it be able to build it, so that if it does not have it, it downloads the recipe, and continues?"*).

## Context

Build ISO failed on the box with `no iso-builder image with a current version`, though the catalogue's `iso-builder` recipe had been synced (2026-11-30, #780). The image holds the ISO toolchain (ADR-0358). The operator had to create it, set its policy to follow its recipe and converge, and apply the recipe, by hand, then ask again. Nothing about that needed a person: every step was a fixed API call, and the recipe was already on the box.

One image a request depends on, refusing because it was never made, is a pattern rather than one bug: any image the platform itself uses is in the same position on a fresh host.

## Decision

**When a request needs an image the platform itself uses and the image is missing, the daemon makes it from its recipe and carries on once it has settled.** `platform_image_ensure()` is that one rule:

- **Missing image:** created with `recipe: follow`, `apply: converge`, its recipe applied, and queued to converge.
- **Existing image with no current version:** its recipe is applied and it is queued. An image an operator made keeps the policy they gave it.
- **Ready:** an image with a current version that has settled (ADR-0374: no package job for it, not queued).
- **Refused:** only when no recipe source offers the image's recipe, or a step fails, naming which.

`POST /v1/system/iso` is the first caller. While its image is prepared, the build is in a new state, `preparing`. It holds the request as posted and starts the build by itself, from a check the event loop makes on each pass, once the image has settled. If the image settles without the toolchain (an entry that would not install), the build fails, saying what is missing.

- **The switch waits for it.** A `preparing` build holds an in-place switch (ADR-0375) as a `building` one does: the state is in memory, and a handover would otherwise drop it.
- **The dashboard and cixctl wait for it.** The dashboard shows `preparing` and keeps Build ISO disabled. `cixctl system iso --wait` waits through it.

## Consequences

- A fresh host builds an ISO from one request, its first one taking as long as installing the toolchain.
- The images this applies to are named by their callers. A new caller that depends on an image calls `platform_image_ensure()` rather than refusing.

## Alternatives

- **Create every platform image at start.** It would install toolchains a host may never use, at every first boot.
- **Refuse with instructions, as before.** The instructions were a fixed sequence of API calls the daemon can make itself.
