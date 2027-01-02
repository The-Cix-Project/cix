# Maintaining Cix

What someone who changes Cix has to know and cannot read off the code. Rules are in `CLAUDE.md`, decisions in `docs/adr/`, and how to operate a host in `docs/guides/`. This page names the source instead of repeating it.

## Before a change

- **Look first at what exists.** Cix is infrastructure. If a program can do its job with the API as it is, the change belongs in that program. A new operation is the owner's decision, put in plain words.
- **A ticket's observation is evidence; its "cause" is a guess** until you have read the code. Several causes in old tickets were wrong.
- **The contract comes first:** `docs/api/openapi.yaml`, then `docs/api/README.md`, then the daemon. The command line is moving to generation from the contract one command family at a time. Most dashboard forms and all MCP tools are generated from it; never write a new one by hand.
- Cix's own code is compiled with TCC only, with `-Wall -Werror`. `CLAUDE.md`, "Environment notes", lists what TCC does differently.

## Traps in the daemon

- **One event loop serves everything.** Nothing on it may wait: no long read, no child waited for, no tree deleted. Slow work runs in a helper child, and a request that needs it is parked (ADR-0340). `test_blocking_waits` counts the exceptions.
- **The daemon replaces itself while containers run** (ADR-0375). State held only in memory is lost unless the handover record carries it. A helper that waits for something outside delays every release.
- **State is changed through the setter that announces it** (ADR-0339), or dashboards go stale. `test_assert_no_drift()` finds it.
- **A descriptor or process that cannot be had is an ordinary case** (ADR-0427): refuse, say so once, do not retry in a loop.
- **stderr is not the log.** Only `logstore_write()` reaches `cixctl logs`.

## How to prove a change

- **`cix-gate`**, in the source folder, runs every test as root in a sealed guest with its own kernel. It needs `/dev/kvm`, 4 GB of memory and up to 15 GB on a real disk. Its last line says `passed`, `failed` or `not run`; `not run` is never a pass. A whole run takes about half an hour with the default two lanes. `cix-gate 1` runs one test at a time. Either way, the guest has four virtual processors.
- **A new test** goes into the `Makefile`'s `SELFTESTS`. The gate runs it from then on by itself. A test in no list runs nowhere.
- **Show that a test can fail:** run it on the code without the fix.
- **A test that depends on speed is a faulty test.** Wait for a condition, with a generous limit. When one fails on a slow box, read whether it compared something too late before blaming the change.
- **A daemon test uses its own data folder** (`test_data_dir_create()`), never the default one.
- **Never reproduce a fault on a live host.**

## How a release happens

A release is a tag and one new file; publishing it deploys it (ADR-0380).

1. The whole gate passed on exactly the commit that gets the tag. If main moved after the test, the test is run again.
2. The host is healthy: no drift, the containers that should run do.
3. Tag `<version>-<release>`. Only `<release>` counts up; `<version>` is the owner's.
4. In cix-recipes, copy the newest `recipes/package/cix@...cbs` to the next release. Change five things: `release`, the url of source `cix` (the public archive of the tag), its `sha256`, the `changelog`, and the folder name in the `move` line. Remove every `artifact_sha256` line: an approval belongs to one build, and Cix refuses a copied one.
5. Once that file is on cix-recipes' main, hosts that follow it build it and switch in place. No container restarts; the API is away for some seconds, so a caller must try again.
6. Afterwards: `GET /v1/system/boot` names the new release in `build_version`, and the same containers run.

**What the host catches itself:** a failed build changes nothing. A daemon that does not start, or refuses the handover, costs one reboot back into the old release, which is then marked bad.
**What it does not catch:** a release that starts and is wrong in some other way. That is why step 6 is not optional.
**Going back:** `cixctl boot` shows the slot, `cixctl boot next <the other one>`, then `cixctl reboot`. Only one step back is kept, and the host restarts with everything on it.

## The kernel

`docs/guides/kernel-build-and-ab-updates.md` has the details.

1. Change `image/kernel/qemu-part1.config` and land it. The build starts with `allnoconfig`, merges that file and runs `olddefconfig`. Newly visible options take their defaults, and unmet dependencies can leave a requested setting out.
2. Draft the next `kernel@...` recipe in cix-recipes with that commit's config file and its hash. Add a `require config` line for every setting you count on, so that a build without it fails.
3. Try it first under another name (`probe-kernel-next`, its output renamed as well, no `upstream` block), so that no host takes it. Make a `cix-guest` with that kernel, and run the whole gate in it.
4. Publish the real recipe. Nothing happens until the nightly window; then the host builds it and restarts. A restart is the owner's to know about beforehand.

A kernel build takes about half an hour on four processors and goes before every low-priority container.

## The test guest (`cix-guest`)

Its recipe holds everything the gate needs except the code under test: build tools, packages the tests install, two copies of the kernel (one for the guest, one for the boot tests inside it), and `test/guest` from one commit of cix.

- It needs a new revision when a test is **removed**, or when `test/guest`, a build tool, the kernel or a pinned package changes. Not for an ordinary change, and not for an added test.
- Use the same kernel for both copies, with its `kernel-modules`.
- After a new revision, the box that runs the gate must be made new from its image.

## Recipes (cix-recipes)

- **What lands on main is deployed,** within minutes, on every host that follows it. There is no step in between.
- **A published file is never changed.** A mistake is corrected by the next revision. One that cannot build is withdrawn from git and from the host.
- **Cix itself commits there:** new upstream versions, and approvals after each build. Pull before you push.
- Package recipes: `docs/guides/writing-recipes.md`. What follows its upstream, and how: `docs/guides/rolling.md`.
- Nothing that names a site goes into a public repository: no address, host name, domain, account or container name.

## Where to look when something is wrong

| Question | Where |
|---|---|
| What runs | `cixctl boot`, `cixctl container ls`, `cixctl container drift` |
| What the daemon did | `cixctl logs --source=cixd --since=... --regex=...` |
| Why a build failed | `cixctl pkg build log ls`, then `cixctl pkg build log show FILE`; search for `FAIL:` or `error:` |
| Why a package does not follow its upstream | `cixctl pkg source catalogue` |
| Why the host restarted | the log after the start, `the previous cixd rebooted the host` |
| What held the daemon up | `cixctl stalls` |
| Why a release has not arrived | `cixctl schedule show host-roll` |
