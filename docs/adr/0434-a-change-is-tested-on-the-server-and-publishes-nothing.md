# 0434 — A change is tested on the server, and publishes nothing

## Status

Proposed on 2026-12-27, and changed the same day after the ticket system's architect had read it (decisions 2, 4, 5 and 6). The owner wants Cix worked on through tickets instead of in a terminal (2026-12-26), and asked for that move. Nothing here is built. It becomes Accepted when the owner says so.

**Not accepted as it stands.** The owner's answer on 2026-12-27, by way of the site's operator: *"I'm unsure, did we raise the bar sufficiently? Raise that bar!"* The weak point is that the wall, decision 10, comes last. It moves to the front: code that has not landed runs only in a virtual machine with its own kernel, no network and a disk that is thrown away. This text is rewritten once that has been measured on the site's hardware. [ADR-0435](0435-a-container-can-be-given-the-hosts-virtualisation.md) is what the measurement needs first.

## Context

A change to Cix can be tested only on a Cix host. Today that is done by publishing a probe recipe and installing it, which needs `packages:write`. That permission also publishes Cix's own recipe, and publishing it changes the running host ([ADR-0380](0380-cix-is-followed-in-cix-root-and-a-release-is-a-publish.md)). So nobody can be given "may test" without "may change the host".

Whoever runs the tests from a ticket needs more than a commit. A change that has not landed is kept off the forge, because the repository is public. It exists only as a commit plus the files it changes.

Measured on the site box, 2026-12-26:

- A full test takes 34 to 55 minutes. On a busy host it failed five times without a fault in the change. Four of those were tests that waited wrongly, corrected since; the log of the fifth was lost.
- It runs as root in a build container with `CAP_SYS_ADMIN`, because the tests make containers, networks and btrfs snapshots. A build container is not in a user namespace.
- An in-place switch waits for every package job ([ADR-0375](0375-the-control-plane-upgrades-in-place.md)). A test that is a package job holds a release back for as long as it runs. That happened the same night with an ordinary build.

## Decision

1. **A test run is one operation with its own permission.** `tests:run` starts, reads and stops runs and grants nothing else. A login holding only that cannot publish, install, or read anything but runs. Who holds it is the owner's choice.

2. **A run is a package's own recipe, built from another source.** The request names a package, a commit of the repository its main source comes from, and files to lay over it. cixd takes the package's newest published recipe, puts the commit's archive in place of the main source, and runs `cbs build` in a composed build environment, as an install does. The recipe already says which tools the tests need and which command runs them, so there is no second description of how Cix is tested, and the caller names no command. With no files it is the test a release needs. It is not special to Cix.

   **The commit is on the main branch of that repository**, any commit of its history and not only the newest. cixd asks the forge that serves the source, and refuses the run when the commit is not there or the forge cannot say. It is the one thing about having been read that cixd can check itself: what lies under the files landed once.

3. **Laying the files over the tree is done on the archive.** In a helper child cixd reads the commit's archive and writes a new one with the named files replaced, added or left out. A path is refused, and the run with it, when it is absolute, holds `..`, an empty or a `.` component, passes through a symbolic link of the archive, or names something other than a regular file. A replaced file keeps its mode, and a new one gets 0644. At most 500 files and 16 MiB in all, as a setting: files are sent whole, and four of Cix's largest come to 7 MiB. More is refused and names the limit, never cut. What is built is therefore one archive with one checksum, which the result names.

4. **A run is named by what it tests**: the package, its recipe's version, the commit, the files, and a word of the caller's, such as a ticket and its version. Asking with the same word finds the run or its result and starts nothing, however often an answer is lost. Another word is another run, because a busy host can fail a good change. The word is kept with the run.

5. **Four results: passed, failed, stopped, could-not-run.**
   - **Failed begins with what failed**: each test that failed, with what it printed. The build writes that to `${build}/test-report.txt`, and a package's suite that wants to be read fills it; Cix's does. Then come the phase, the command, and the last 20,000 characters of the log.
   - **Could-not-run is everything that is not the tests' own verdict**: a commit that cannot be fetched, a tool that is missing, a host that restarted, a build ended for memory, or the time limit reached while the host was short of processors. It says why, and never counts against the change.
   - **A run has an upper time**, a setting, three hours at first. Past it the run is ended.
   - A request that is refused starts nothing. It is an answer to the caller and not one of the four.
   - **While it is not over, a read says where it stands**: behind how many, running since when, in which phase. A result once final never changes.

6. **Nothing it builds is offered to anyone, and nothing it made stays.** The artifact is discarded with the build tree. It never enters the artifact cache, the package store, an image or a repository, and no approval is written. After every run cixd removes what the tests made on the host: processes, cgroups, networks, mounts and snapshots under the run's own tree. A run says so when something could not be removed, and the next one does not start until it is.

7. **It is not a package job.** It has its own place, one at a time with a queue, and holds none of the build slots. An in-place switch does not wait for it: the run is carried over like a container. If that cannot be done for its output, the switch stops the run and starts it again, and a read says it is running.

8. **It has its own share of the host.** A setting gives test runs their own cgroup beside the builds, with a guaranteed weight and an upper limit for processors and memory. A run then neither starves the host's containers nor is starved by builds.

9. **Unreviewed code does not run.** As long as decision 10 is not built, whoever starts a run answers for the code having been read by somebody other than its writer. cixd cannot check that beyond decision 2. It records who started each run and with which word, in the audit log and in the result.

10. **The wall comes second.** The tests need root over namespaces, mounts and btrfs, so a container is not a wall for them. A virtual machine with its own kernel, no network and one disk image is. Whether the tests run in one at a bearable speed has to be measured on this hardware first. When it holds, decision 9 can be lifted, by the owner.

## What a run reaches, and what is kept

- **No network.** A build container has no route out. The run sees the commit with its files, the recipe's other declared sources, each at the checksum the published recipe gives, and the tools the recipe names.
- **A change that needs a new tool or source** cannot pass until the package's recipe says so. The recipe is published first, by whoever may publish it, and the change is tested after that.
- **Results and logs are kept for the newest 50 runs**, a setting. The whole log can be read in pieces with the same permission.
- **One way for each product.** A package that can be tested without a Cix host is better tested where its tickets are. This is for those that cannot.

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
- A change to a recipe itself cannot be tested by this, because the published one is used. It is still tested by a probe.
- A test that only passes on a quiet host is a fault in the test. It is corrected, not repeated until it passes.
