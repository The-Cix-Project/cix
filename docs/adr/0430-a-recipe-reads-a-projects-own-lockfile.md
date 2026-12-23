# 0430 — A recipe reads a project's own lockfile

## Status

Proposed on 2026-12-23, for the owner. It would replace decision 1 of [ADR-0400](0400-a-crate-is-a-declared-source.md) for the crates a lockfile pins. ADR-0400 chose declared sources over this and left it open: *"It may still come, as a CBS ticket."*

## Context

ADR-0400 has a Rust application's recipe declare every crate of its `Cargo.lock`. That got Vaultwarden, Tuwunel, granian and pydantic-core built. [ADR-0428](0428-packages-follow-upstream-on-their-own-release-line.md) then had packages follow their releases by themselves, and the two do not fit together.

Measured on 2026-12-23:

- **The list is a copy, four times over.** Each crate's name, version and checksum are in the project's `Cargo.lock`, inside the archive the recipe already verifies. The recipe repeats them in a source url, its sha256, the directory it is unpacked to, and the checksum file cargo reads. Tuwunel's recipe is 286,530 bytes and Vaultwarden's 314,222.
- **The copy goes stale with every release.** From Tuwunel 2.1.0 to 2.1.1, 220 lines of the lock's package list differ, and three of its twelve git dependencies are on new commits.
- **cixd cannot write the next recipe.** It changes the main archive's url and checksum and nothing else. For Tuwunel 2.1.1 it stopped because the revised text is over 256 KiB. With more room it would have published a recipe with the old crates, which cannot build under `--locked`.

So a Rust application cannot follow its releases, and raising the limit would only have moved the failure.

## Decision

1. **The recipe names the lockfile, not its contents.** Something of this shape, whose grammar is cbs's to settle:

   ```
   sources {
       main "tuwunel" { ... }
       lock "cargo" {
           file "Cargo.lock"
           into "${build}/vendor"
       }
   }
   ```

2. **The lockfile inside the verified archive is the one list of crates.** cixd fetches and verifies the main archive, reads the lock out of it, and fetches each registry crate with the checksum the lock gives. Nothing is trusted that was not before: the archive's own checksum covers the lock, and the lock's checksums cover the crates. A crate goes through the same fetch, mirrors and source cache ([ADR-0382](0382-a-verified-source-is-kept-by-its-checksum.md)) as any source, and the build stays sealed, offline and `--locked`.

3. **cbs lays out the vendor directory** and cargo's configuration from the lock, once, instead of every recipe spelling it out.

4. **A git dependency stays declared.** A lock pins it by commit and gives no checksum, so the recipe records the sha256 of the forge's archive of that commit. That is a fact the lock does not hold, not a copy of one. The same goes for a git dependency's submodules, which no lock names.

5. **The author stage writes those.** When a new release's lock names a commit the recipe does not declare, cixd fetches that archive, records its checksum, and writes it into the new revision, by origin trust and only from an origin the operator trusts. A recorded checksum is never replaced. A git dependency it cannot resolve stops the package with that dependency's name.

6. **A lock kind is a named format, starting with cargo.** Go's `go.sum` holds a different hash, and npm's and yarn's locks have their own; each is its own decision.

## Consequences

- Tuwunel's and Vaultwarden's recipes become about as long as any other, and a release changes a few lines of them.
- A Rust application that names only registry crates follows its releases with nothing further. One with git dependencies follows them by rule 5.
- cixd learns to read one more file format, from an archive it has already verified. A lock it cannot read stops the build before anything is fetched.
- What a build used is no longer all in the recipe's text. The build's record names each crate and checksum, so it can still be answered from the box.
- Vaultwarden's releases still wait for the owner, whatever its recipe looks like.

## Alternatives

- **Raise the limit on a revised recipe.** It would publish recipes that cannot build.
- **Have the author stage rewrite the declared list from the new lock.** The list would be right, and still be a copy: 300 KB of recipe per release, and cixd rewriting text whose grammar is cbs's. Every other reader of a recipe would still carry it.
- **Update these recipes by hand, or with a generator, at each release.** The owner ruled that out on 2026-12-23: *"no manual stuff, let's fix the mechanics please."*
