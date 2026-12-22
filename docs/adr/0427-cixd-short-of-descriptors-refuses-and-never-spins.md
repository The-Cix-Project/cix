# 0427 — cixd short of descriptors refuses, and never spins

## Status

Accepted on 2026-12-22, when the owner approved the fix for #810 (*"yep!"*) with these parts listed.

## Context

On 2026-12-18 no process on the site box could start for over half an hour, in any container, and the host had to be rebooted. It was not short of memory.

What was measured, in a test daemon (`probe-exhaustion@1-3`, `@1-4`) and in the site's own history:

- pid 1 starts with 1024 descriptors of a possible 4096, and cixd never asked for more. A container costs at least 7. The box ran 53.
- A client that connected and sent nothing kept its descriptor for ever.
- With none left and one client waiting, cixd used 998 of 1000 ticks. `accept4()` failed and the listener stayed readable, so the event loop never slept.
- A helper child that could not be watched was killed and left a zombie for good. ADR-0278 took that as one process slot, once.
- The site's figures: cixd could not read `/proc` from 22:31, no process could fork from 22:37:40, and container threads and host memory were flat throughout.

Two jobs, the firmware scan and re-probe, ran on every pass and stayed wanted when their helper could not start. With one descriptor free, each pass of the spinning loop forked a child it could not watch, and said nothing. That is read from the code: those jobs run only in init mode, so no test daemon shows it. What used the last descriptors at 22:31 is not established.

## Decision

1. **cixd takes the descriptors it needs.** It raises its limit to 65536 at start, or to its hard limit where it may not raise that. A container and a console session start with 1024 of 4096, as before: `container_default_limits()` sets it in the child, whatever cixd's own is.
2. **No helper is created that cannot be watched.** `fork_watched()` reserves the descriptor before it forks. With none free there is no child, and the caller gets `EMFILE`.
3. **A client that cannot be served is refused.** One descriptor is kept to accept such a client with and close it, so the listener goes quiet. More than 2048 connected clients are refused the same way. The log says so at most once a minute.
4. **A client that goes quiet is let go.** A connection whose request is not whole, and that has sent nothing for 60 s, is closed. A slow upload is not affected, since every byte resets the clock, and neither is a request being worked on.
5. **A job that stays wanted waits before it tries again**, and says why once.
6. **The room left is a reading.** `GET /v1/system/stats` carries `headroom`, and cixd logs an error at 80% of either limit.

## Alternatives

- **A smaller install queue.** The burst of installs came first, but the queue was already bounded at 64 and is not what ran out.
- **`clone3()` with `CLONE_PIDFD`** gives the child and its watch in one call. A helper runs libc and libcrypto for as long as its work takes, and `fork()` is what keeps their state right in the child. Reserving the descriptor gives the same guarantee.
- **A cixd that restarts itself when it is short.** It hides a leak, and on a host where nothing can fork the restart may not finish.
- **A process limit on every container.** Worth having, since one container can still take all of `kernel.pid_max`, but no container did here. It changes what workloads may do, so it is its own decision.

## Consequences

- A program holding a connection open to cixd without completing a request for over a minute is disconnected. HTTP clients reconnect; none in this repository does it.
- A new per-pass job must pace its own retry. The rule is in `CLAUDE.md`.
- `test_headroom` holds decisions 1 to 4 and 6 on a daemon whose limit it moves. Decision 5 has no test, for the reason above.

## Addition, 2026-12-22: what used the descriptors

`headroom` found it within three hours of going live. cixd went from 377 to 547 with the same 40 containers, and the site's own series showed the steps falling on package installs. A cached install left its build log and the read end of its output pipe open, two descriptors each, for as long as that cixd ran. So the count grew with every cached install since the last start or switch, and the burst of 2026-12-18 used up the rest. The Context's last sentence is answered by this.

## Addition, 2026-12-22 (#826)

The owner was asked whether to raise the host's process limit rather than put one on each container, and answered *"I think so?"*.

7. **cixd raises `kernel.pid_max`** from the kernel's default of 32768 to 4194304, the most a 64-bit kernel takes. That one number is shared by the host and every container. It does so at every start of a real host, only while the value is still the default, and never when a persisted sysctl names the key.

The limit after it is `kernel.threads-max`, which the kernel sizes by memory: 232323 on the site box. So the gain there is about seven times. `headroom.tasks_limit` is the lower of the two. A container can still run away with processes; it now has to get much further, past the 80% warning, before others cannot start. Its own `pids_max` remains the way to stop it sooner.
