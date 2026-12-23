# 0428 — Packages follow upstream on their own release line

## Status

Accepted on 2026-12-23. The owner asked for the mechanics rather than a round of hand updates (*"no manual stuff, let's fix the mechanics please"*) and agreed both choices below (*"sure!"*). It is phase two of [ADR-0323](0323-every-package-can-roll-discovery-authentication-and-a-green-build.md), tracked as #828.

## Context

Measured on 2026-12-23:

- Of the 183 installed packages that have a recipe in the catalogue, 3 follow upstream. The other 180 declare no upstream, because cixd can only discover releases on kernel.org and on a Gitea forge.
- That left OpenSSL at 3.0.20 when 3.0.22 was out, on a line whose support ended on 2026-09-07, and several exposed packages behind by one to three releases.
- 96 of 161 public sources publish a signature beside the archive. Of 87 read, 70 are RSA, 9 are Ed25519, 6 are DSA over SHA-1, and 2 were not parsed.
- cixd verifies RSA, over clearsigned documents only.
- kernel.org publishes a signed `sha256sums.asc` in the directories of git, util-linux, iproute2, kmod, iw, libcap, e2fsprogs, btrfs-progs and wireless-regdb too. The method the kernel uses already verifies those.

## Decision

### A package stays on its release line

A package that follows upstream takes every release of the line it is on, and never crosses to another by itself. The recipe says what a line is, because projects number differently: `line "3.13"` for Python, `line "3.0"` for OpenSSL. Without one, the line is the first number of the newest recipe's version, so curl 8.21 takes 8.24 and not 9.0. A version that is one number, a date or a count, is on `line "any"` by itself, since as its own line it would never move. `line "any"` is also for any other project whose first number means nothing about compatibility.

Crossing is a commit that changes `line`. The catalogue names a newer line when upstream has one, so standing still is visible.

A kind with channels is not affected: kernel.org's `stable` is already the choice of stream.

### An unsigned upstream needs the owner's approval, package by package

ADR-0323's answer 1 stands. Origin trust for an external project is the owner's decision for each package, taken from one list. A package not approved stays pinned and shows how far behind it is.

### Unsigned upstreams the owner approved

On 2026-12-23 the owner approved origin trust for these, each from its project's own site (*"yes to both"*): postgresql, sqlite, tuwunel, victoriametrics, victorialogs, radicale with granian and pydantic-core, bird, keepalived, ipset, mtr, iperf3, htop, btop, fastfetch, byobu, net-tools, sysklogd, squashfs-tools, perl, libffi, liburing, glib, libxml2, libxslt, ninja, pkgconf, efivar, gnu-efi, mokutil, curl-impersonate and usb-modeswitch-data.

Not vaultwarden, whose releases wait for the owner because it holds passwords, and not vim, which tags several releases a day.

### A key is pinned by the fingerprint of the key that signs

A project often signs with a subkey. The recipe and the catalogue pin that subkey's own fingerprint, and the verifier looks for exactly that key in the key block. It does not follow a primary key to whatever subkeys come with it. So no binding signature has to be trusted, and a rotated subkey stops the package, visibly, until someone pins the new one.

SHA-1 signatures are refused whatever the key.

### Detached signatures, and two new kinds

- `verify signature "openpgp-detached"`: the archive and its signature are fetched, and the sha256 recorded is that of the bytes that verified.
- `http-index`: the releases are the names in a directory listing that match the last path element of `source`.
- `github-tags`: a repository's tags, read from git's own ref listing rather than the REST API, which allows 60 requests an hour.

### Opting in rebuilds nothing

The `upstream` block says where releases come from, not how this one is built. So adding it to a recipe already published is a refresh of that recipe's text (ADR-0324), not a new revision, and so is writing `${version}` where the recipe spelled the version out, which it must before it can roll. A revision would have rebuilt the package and restarted every container of every image that holds it, once per package, for the same bytes.

## Alternatives rejected

- **Updating the exposed packages by hand first.** The owner declined it, and it leaves the cause.
- **Rolling to the newest release whatever its line.** A database that cannot read its old data directory and an interpreter without its modules are not updates.
- **Verifying a subkey through its primary key.** It would survive a rotation, at the price of trusting binding signatures, key flags, expiry and revocation, each parsed here.
- **Decompressing kernel.org archives to check their `.tar.sign`.** The signed checksum lists beside them say the same thing.

## Consequences

- A recipe must opt in, with its line, its source template and its key. That is one commit per package, once.
- `pkg.discover` writes one revision per run, so many packages becoming current at once arrive one by one.
- A key rotation upstream stops a package until its key is updated in the catalogue.
