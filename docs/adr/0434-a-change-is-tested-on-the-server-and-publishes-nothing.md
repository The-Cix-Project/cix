# 0434 — A change is tested on the server, and publishes nothing

## Status

Proposed on 2026-12-27. The owner wants Cix worked on through tickets instead of in a terminal (2026-12-26), and asked for that move. Nothing here is built. It becomes Accepted when the owner says so.

## Context

A change to Cix can be tested only on a Cix host. Today that is done by publishing a probe recipe and installing it, which needs `packages:write`. That permission also publishes Cix's own recipe, and publishing it changes the running host ([ADR-0380](0380-cix-is-followed-in-cix-root-and-a-release-is-a-publish.md)). So nobody can be given "may test" without "may change the host".

Whoever runs the tests from a ticket needs more than a commit. A change that has not landed is kept off the forge, because the repository is public. It exists only as a commit plus the files it changes.

Measured on the site box, 2026-12-26:

- A full test takes 34 to 55 minutes. On a busy host it failed five times without a fault in the change. Four of those were tests that waited wrongly, corrected since; the log of the fifth was lost.
- It runs as root in a build container with `CAP_SYS_ADMIN`, because the tests make containers, networks and btrfs snapshots. A build container is not in a user namespace.
- An in-place switch waits for every package job ([ADR-0375](0375-the-control-plane-upgrades-in-place.md)). A test that is a package job holds a release back for as long as it runs. That happened the same night with an ordinary build.

## Decision

1. **A test run is one operation with its own permission.** `tests:run` starts, reads and stops runs and grants nothing else. A login holding only that cannot publish, install, or read anything but runs. Several principals may hold it.

2. **A run is a package's own recipe, built from another source.** The request names a package, a commit of the repository its main source comes from, and files to lay over it. cixd takes the package's newest recipe, puts the commit's archive in place of the main source, and runs `cbs build` in a composed build environment, as an install does. The recipe already says which tools the tests need and which command runs them, so there is no second description of how Cix is tested. With no files it is the test a release needs. It is not special to Cix.

3. **Laying the files over the tree is done on the archive.** In a helper child cixd reads the commit's archive and writes a new one with the named files replaced, added or left out. A path is refused, and the run with it, when it is absolute, holds `..`, an empty or a `.` component, passes through a symbolic link of the archive, or names something other than a regular file. The files have a limit in number and in size. What is built is therefore one archive with one checksum, which the result names.

4. **A run is named by what it tests**: the sha256 of the package, its recipe's version, the commit and the files. Asking again for the same finds the run, or its result. Asking to run it again is explicit, because a busy host can fail a good change.

5. **Four results: passed, failed, stopped, could-not-run.** Could-not-run is everything that is not the tests' own verdict: a commit that cannot be fetched, a tool that is missing, a host that restarted, no memory. It says why and never counts against the change. A failure names the phase, the command and the last 20,000 characters, and the whole log is kept with the result.

6. **Nothing it builds is offered to anyone.** The artifact is discarded with the build tree. It never enters the artifact cache, the package store, an image or a repository, and no approval is written.

7. **It is not a package job.** It has its own place, one at a time with a queue, and holds none of the build slots. An in-place switch does not wait for it: the run is carried over like a container. If that cannot be done for its output, the switch stops the run, reports it as could-not-run and starts it again.

8. **It has its own share of the host.** A setting gives test runs their own cgroup beside the builds, with a guaranteed weight and an upper limit for processors and memory. A run then neither starves the host's containers nor is starved by builds.

9. **Unreviewed code does not run.** As long as decision 10 is not built, whoever starts a run answers for the code having been read by somebody other than its writer. cixd cannot check that; it records who started each run, in the audit log and in the result.

10. **The wall comes second.** The tests need root over namespaces, mounts and btrfs, so a container is not a wall for them. A virtual machine with its own kernel, no network and one disk image is. Whether the tests run in one at a bearable speed has to be measured on this hardware first. When it holds, decision 9 can be lifted, by the owner.

## Order

1. Decisions 1 to 6, with decision 7's own place. Proven by testing a release with it instead of a probe recipe.
2. The switch that does not wait, and the share of the host.
3. The measurement for the virtual machine, and a decision on it.

## Alternatives

- **Give the ticket system `packages:write`, kept away from its workers.** It works today and needs nothing built. One mistake in the ticket system then changes the host it runs on.
- **A right to publish and install only probe packages.** The probe recipe is text from the caller: it can name any source, tool and capability. The operation above lets the caller choose a commit and files, and nothing else.
- **Run the tests in the ticket system's own container.** 93 of the 185 test programs pass without cixd in 86 seconds and are a good first check there. The rest need what decision 10 is about.
- **A second machine.** It is the strongest wall, and it takes the load off the host too. It is the owner's to buy, and this operation works the same there.

## Consequences

- The first use replaces the probe recipes for Cix's own releases, so releases and tickets are tested the same way.
- A change to Cix's own recipe cannot be tested by this, because the recipe is the one that is published. It is still tested by a probe.
- A test that only passes on a quiet host is a fault in the test. It is corrected, not repeated until it passes.
