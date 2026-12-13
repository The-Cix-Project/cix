# 0424 — A btrfs scrub pauses for a switch and resumes after it

## Status

Accepted on 2026-12-13. The owner asked for it (*"build #797 scrub"*, #797) and chose how a scrub meets an in-place switch: *"Pause and resume"*, over holding the switch until the scrub ends and over a scrub that outlives the process that started it.

## Context

A scrub reads every block of a btrfs device and checks it against its checksum. It is the only way to learn about data that has not been read since it was written. Without one, the error counters on a storage record (0.3.0-2, #797) only count what something happened to read. After a disk is unplugged and plugged back in, or before trusting a disk with more data, the operator wants to know that what is on it is still good. Cix had no way to start one, and the control-plane root carries no `btrfs` CLI for an operator to run.


Five properties of the kernel's scrub decide the design. All five were read in 7.3.5's own source (`fs/btrfs/ioctl.c`, `fs/btrfs/scrub.c`, `include/uapi/linux/btrfs.h`, `probe-scrubsrc@1-1`, 2026-12-13), the kernel the site box runs:

- **`BTRFS_IOC_SCRUB` blocks its caller until the scrub of that device ends**, which takes hours for a large disk. So a scrub is a process that waits for something outside itself, which cixd's helpers must never be (#689): `handover_quiescent()` waits for every helper, so a helper held for hours would hold every in-place switch for hours.
- **Nothing but a cancel stops it.** `scrub.c` has no `fatal_signal_pending()` check, so a signal to the calling process does not end the scrub. The process ends only when the call returns.
- **`BTRFS_IOC_SCRUB_CANCEL` cancels every scrub on the filesystem**, not one device (`btrfs_scrub_cancel()`; the per-device `btrfs_scrub_cancel_dev()` is used only by device replace). It returns `ENOTCONN` when no scrub runs, and it waits for the scrubs to stop.
- **A cancelled call returns `ECANCELED` and still copies its progress back**, including `last_physical`, the position it reached. The source says this is so that user space can resume: calling `BTRFS_IOC_SCRUB` again with `start` set to that position continues from there.
- **Each call's counts start at zero.** A call gets a new scrub context with `last_physical` set to `start`. A scrub resumed twice is three calls, and its totals are the sum of the three.

A second scrub of a device that is already being scrubbed is `EINPROGRESS`. A repairing scrub of a filesystem mounted read-only is `EROFS`. `BTRFS_IOC_SCRUB_PROGRESS` returns a copy of the running context's counts under the device list mutex, or `ENOTCONN` when none runs.

The process that makes the call runs cixd's binary. After an in-place switch nothing may keep running from the old root (#674, ADR-0375), and a scrub process started by the old cixd would.

## Decision

1. **`POST /v1/storage/{name}/scrub` scrubs that device's part of its mounted btrfs filesystem**, the same device the error counters describe. `POST /v1/storage/{name}/scrub/cancel` stops it. The scrub's state is a `scrub` object on the device's storage record, which is already a read the daemon samples and announces. No second read is added. A device that is not a mounted btrfs filesystem, or whose identity is not known yet, is a 409. So is a device already being scrubbed. A `paused` or `interrupted` scrub continues from the position it reached, in its own mode unless the request names one, so continuing never turns a read-only scrub into a repairing one. Any other scrub starts from the beginning.

2. **A scrub is a scrub worker, never a helper.**
   - **The worker:** cixd forks one worker per scrub through `helper_run_long()`. It is forked, watched by its pidfd and reaped exactly as a helper is, but it is not counted in `g_helpers_live`. The worker makes the one blocking `BTRFS_IOC_SCRUB` call, writes the call's result (return, errno, position reached, counts) into a memfd, and exits. It writes no file.
   - **Progress:** a running scrub's progress is read by the disk snapshot's probe, the helper child that already reads the device's btrfs error counters (ADR-0377). Every 30 s it calls `BTRFS_IOC_SCRUB_PROGRESS` for each mounted btrfs device. So cixd never makes a scrub ioctl from its loop, and no second process watches the worker.
   - **Cancel:** a pause or a cancel is `BTRFS_IOC_SCRUB_CANCEL`, made by an ordinary helper, since the call returns once the kernel has stopped the scrubs, in seconds.
   - **Its fds:** the worker never execs and lives for hours, so it closes every fd it inherited except stdio and its memfd (`close_range(2)`). Otherwise it would hold a copy of every client socket cixd had open at the fork, which then never closes for its peer.

3. **cixd is the one writer of the scrub state.** The state is kept per filesystem UUID and btrfs device id in `STATE_DIR/scrub.json`, never per kernel name, because a re-plugged disk can come back under another name (ADR-0409). The disk snapshot's probe reads the device id when it reads the counters, so cixd never needs an ioctl to find it.
   - **What it holds:** where the current call started, the totals of the calls that have ended, the current call's position and counts as last seen, when the scrub started and ended, whether it is read-only, and one of these states: `running`, `pausing`, `paused`, `cancelling`, `finished`, `cancelled`, `interrupted` or `failed`.
   - **When it is written:** at every change of state. While a scrub runs, cixd also writes the current call's position from the snapshot once a minute, so a reboot loses at most that much scrubbing.

4. **What a cancel means is recorded before it is sent.** A pause and a cancel end the call the same way, with `ECANCELED`. So cixd sets the entry to `pausing` or `cancelling` first, then sends the cancel from a helper. When the call returns, `pausing` becomes `paused` and `cancelling` becomes `cancelled`. Because one cancel stops every scrub on the filesystem, a cancel of one device sets every running scrub of that filesystem to `cancelling` first.
   - **A cancel is sent again until the call returns.** A cancel that reaches the kernel before the worker has made its call answers `ENOTCONN` and cancels nothing, and the call that then starts would run for hours under a `pausing` entry. So while an entry has an intent and a worker, the daemon's tick sends the cancel again every 2 s (#689's shape: the timer waits, never a helper). Asking to cancel a scrub that is already `cancelling` answers 202 again.
   - **A cancel cixd did not send reads `cancelled`.** An `ECANCELED` under a `running` entry came from outside cixd, and it is not resumed.
   - **A scrub left running by a cixd that died** answers the next call `EINPROGRESS`. The worker then cancels and calls again once. That cancel is filesystem-wide too, so on a filesystem spanning several devices a sibling's scrub reads `cancelled`.

5. **A switch pauses every scrub, and the next process resumes it.**
   - On every pass while a switch waits, `hostroll_switch_tick()` asks every running scrub to pause, so one started during the wait pauses too.
   - `handover_quiescent_why()` holds while any scrub worker is alive and names it. A paused scrub has no process, so the switch waits seconds, not hours.
   - A refused switch, or one deferred because work stayed in flight, leaves this cixd serving, so it resumes its paused scrubs itself. `scrub_tick()` also resumes them whenever no switch is waiting, so no way out of the switch step can leave one paused.
   - The new cixd resumes every `paused` scrub once its loop serves, and so does a cixd started by a boot.
   - A scrub found `running` or `pausing` at start was cut off by a reboot, so it resumes from the last position written.
   - The handover record carries nothing for a scrub: the state file is enough.

6. **A filesystem that holds an adopted volume is scrubbed read-only, always.** ADR-0390 says Cix never changes an adopted volume's data, and a repairing scrub that finds a bad copy rewrites it from a good one. `scrub_mode_verdict()` is the one decision:
   - A request may ask for read-only. Otherwise the scrub repairs what it can, which is btrfs's default.
   - On a filesystem holding an adopted volume, read-only is the default.
   - On such a filesystem, a request that asks for repair is a 409 naming the volume.

7. **A scrub holds its mount, so the operations that would remove it are refused while it runs.** Unmount, format and the removal of a role answer 409 naming the scrub, and the operator cancels it first. `scrub_refuses()` is the one test, asked by each of them. Deleting a partition and writing a partition table already refuse a mounted device. Growing a mounted btrfs partition is allowed, and btrfs runs it alongside the scrub. A disk that leaves while it is scrubbed ends the call with an error. The scrub then reads `interrupted`, keeps its position, and does not resume by itself when the disk returns. An operator starts it again, and it continues from the position.

8. **Every change of state is announced**, as a change to `listStorage`, by `scrub_changed()`, which also writes the state file. Every state change goes through it. The progress between changes reaches readers through the storage read's 30 s sample.

## Consequences

- A long scrub costs an in-place switch a few seconds, never hours. A switch never waits for a scrub to end.
- A scrub reads the whole device. On a busy disk that competes with what the containers on it are doing. Starting one is the operator's act, and nothing starts one by itself.
- A scrub that repairs writes to the disk. Unless asked for read-only, it rewrites a block that fails its checksum from a good copy, where the filesystem has one (metadata is usually duplicated; data on a single disk is not).
- A volume created with `nocow` (ADR-0405) has no data checksums, so a scrub checks its metadata only.
- The worker is the first long-lived child of cixd that is neither a helper nor a container. Anything else of that shape must also be paused before a handover's exec and must keep its state in a file, not in the handover record.

## Alternatives

- **Hold the switch until the scrub ends.** It is simple, but a 545 GiB scrub would hold every release for hours. The owner chose against it.
- **Let the scrub outlive the process that started it.** The old process's scrubbing child would keep running the old root's binary after the switch, which #674 forbids.
- **Stop a scrub by killing its process.** The scrub does not check for signals, so the kill would wait for the scrub to end.
- **A read of its own for the scrub's state.** The storage record is already the read for this device, and is already sampled and announced. A second read would be a second place to look.
- **Run the `btrfs` CLI.** The root carries none, and cixd would have to parse its output. The kernel's ioctls give the same answer as numbers.
