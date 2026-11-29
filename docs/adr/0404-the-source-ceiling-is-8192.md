# 0404 — The source ceiling is 8192

## Status

Accepted on 2026-11-29. It is ADR-0400's ceiling raised, under the owner's standing answer on that cap (*"yes lift the cap (I'm not sure why there is a cap)"*, 2026-11-28), for Grafana (cix#777, approved the same day). ADR-0400's decisions are otherwise unchanged.

## Context

ADR-0400 made every crate a declared source and set the ceiling at 4096 sources per recipe. That was sized for the Rust applications measured then (the largest declared 638 crates) "with room", and it is a refusal at publish, not an allocation.

Grafana v13.3.2 is the first recipe past it. Its Go server is a workspace of 38 modules. Built offline from a local module proxy, Go needs each module's zip and the `go.mod` of every module in the requirement graph: 1,565 zips and 4,351 `go.mod` files across every `go.sum` and `go.work.sum`, measured on 2026-11-29. That is 5,916 sources plus Grafana's own tarball, in one build. Its front end, 2,611 npm packages, is a separate package and fits either way.

`cbs explain` writes about 250 bytes per source, measured on vaultwarden, into a buffer of 4 MiB. A recipe also places each source with one operation, which appears in the same document.

## Decision

**The ceiling is 8192 sources, and the explain buffer is 16 MiB.**

- 8192 holds Grafana's Go server with room, as 4096 held the Rust applications.
- 8192 sources and one placing operation each come to about 3.3 MB of explain output. 16 MiB leaves room, and the buffer is still allocated per explain and freed after it.
- Nothing else changes. A recipe over the ceiling is refused at publish, before git, as before.

## Alternatives

- **Pruning Grafana's module list to what Go requests.** Go needs every `go.mod` in the requirement graph, which is most of the 4,351. Finding the exact set needs a build that has them all, so the full set has to be declared first anyway.
- **A lockfile source kind** (ADR-0400's rejected alternative). It is still a CBS-side decision and does not change this.

## Consequences

- Grafana's Go server can be one recipe in the site repository.
- A 6,000-source fetch is one package job of small downloads, and the source cache (ADR-0382) keeps every file, so a rebuild fetches nothing.
