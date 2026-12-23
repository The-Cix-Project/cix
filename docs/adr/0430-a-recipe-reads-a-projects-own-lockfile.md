# 0430 — A recipe reads a project's own lockfile

## Status

Accepted on 2026-12-23 by the owner, for stage 1 (*"yes, go ahead with stage 1"*), after an independent review whose corrections are in it. Stage 2 is designed here and not started. It replaces decision 1 of [ADR-0400](0400-a-crate-is-a-declared-source.md) for the crates a lockfile pins. ADR-0400 chose declared sources over this and left it open: *"It may still come, as a CBS ticket."*

## Context

ADR-0400 has a Rust application's recipe declare every crate of its `Cargo.lock`. That got Vaultwarden, Tuwunel, granian and pydantic-core built. [ADR-0428](0428-packages-follow-upstream-on-their-own-release-line.md) then had packages follow their releases by themselves, and the two do not fit together.

Measured on 2026-12-23:

- **The list is a copy, four times over.** Each crate's name, version and checksum are in the project's `Cargo.lock`, inside the archive the recipe already verifies. The recipe repeats them in a source url, its sha256, the directory it is unpacked to, and the checksum file cargo reads. Tuwunel's recipe is 286,530 bytes and Vaultwarden's 314,222.
- **The copy goes stale with every release.** From Tuwunel 2.1.0 to 2.1.1, 220 lines of the lock's package list differ, and three of its twelve git dependencies are on new commits.
- **cixd cannot write the next recipe.** The author stage changes the main archive's url and checksum and nothing else. For Tuwunel 2.1.1 it stopped because the revised text is over 256 KiB. With more room it would still have stopped, because a crate that happens to be at 2.1.0 too reads as a leftover of the old release. Past that, the recipe would have carried the old crates, which cannot build under `--locked`.

So a Rust application cannot follow its releases, and raising the limit would only move the failure.

What each of the four needs:

| Package | Crates from the registry | Git dependencies | Follows its releases once this exists |
|---|---|---|---|
| Vaultwarden | 654 | none | After stage 1. Each release still waits for the owner |
| Tuwunel | 566 | 12, and 2 submodules | After stage 2 |
| granian | 185 | 3 | No. Its archive's url holds a hash, and SearXNG pins its version |
| pydantic-core | 101 | none | No, for the same url reason |

The last two still gain a short recipe that is right by construction.

## Decision

1. **The recipe names the lockfile, not its contents.** The grammar is cbs's to settle.

2. **One reader of a lockfile, in cbs.** A cbs command takes the recipe and the verified archive and answers with the resolved list: each source's url, checksum and place. cixd fetches that list as it fetches any source. cbs lays the same list out inside the build. cixd never learns a lockfile's format, and Go or npm could be added in cbs alone. Each checksum says what kind it is, because the formats differ: cargo's is the sha256 of the file, npm's a sha512, Go's a hash of the unpacked contents, and yarn's covers its own repackaged copy, which a download cannot be checked against. Stage 1 accepts sha256 and refuses any other by name.

3. **What a lock may name.** Crates from crates.io only, each with a checksum. A name or version outside cargo's own character set, two crates for one directory, a lock path outside the archive, a list over the source ceiling, or anything else from another registry is refused by name. This adds no trust: the archive's checksum covers the lock, and the lock's checksums cover the crates.

4. **Order.** The main archive is fetched and verified before its lock is read. The author stage resolves the list in a helper child and checks it before the recipe is committed, so a release that cannot be resolved is never published.

5. **The artifact's manifest names every resolved crate and its checksum**, as it names declared sources today. What a build used stays answerable from the artifact.

6. **Stage 1 is registry crates.** Stage 2 is git dependencies, which a lock pins by commit without a checksum. They stay declared in the recipe, which records the sha256 of the forge's archive of that commit.
   - The author stage may move one only when the recipe already names that repository and the lock names a new commit of it. A new repository, or one that moved, stops the package for a person. The list of trusted origins is not enough here: it holds `https://github.com`, which is every repository there.
   - A submodule's commit is in no lock. When its parent moves, the author stage reads the submodule's pin at the parent's new commit, and stops if it cannot.
   - Where a git dependency's files go, a workspace kept whole or a crate copied out, is part of stage 2's grammar.

## Consequences

- The four recipes become about as long as any other, and a release changes a few lines of them.
- The fetch, mirrors, source cache ([ADR-0382](0382-a-verified-source-is-kept-by-its-checksum.md)) and the sealed, offline, `--locked` build stay as they are.
- A recipe's text no longer names every byte of its build; the artifact's manifest does. An old revision can still be rebuilt while its archive and crates can be fetched, as today.
- Until stage 2, Tuwunel stays where it is.

## Alternatives

- **Raise the limit on a revised recipe.** It moves the failure and fixes nothing.
- **Have the author stage rewrite the declared list from the new lock.** The list would be right and still be a copy: 300 KB of recipe per release, in a grammar that is cbs's.
- **cixd reads the lock to fetch, and cbs reads it to lay out.** This proposal's first version. Two readers of one format, and a disagreement between them shows only as a failed build.
- **Update these recipes by hand, or with a generator, at each release.** The owner ruled that out on 2026-12-23: *"no manual stuff, let's fix the mechanics please."*
- **Do nothing.** Vaultwarden and Tuwunel then stay on their versions until somebody rewrites their recipes, security fixes included.
