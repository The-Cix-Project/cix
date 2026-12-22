# 0401 — A roll group rolls in declared order, and its first member is the canary

## Status

Accepted on 2026-11-29, when the owner asked for this work (*"yes"*, to doing cix#776 with cix#774). The canary rule (decision 2) and the withdrawal of a blocked roll (decision 4) were decided in the work and reported to the owner with the release. It refines ADR-0385 and does not supersede it.

## Context

ADR-0385 keeps two members of a roll group from going down together. It says nothing about which one goes first: every follower of an image gets its own rolling-restart timer with a random delay (`rolling_jitter_seconds()`), so the order is chance.

For the site's core routers that matters. One is the VRRP backup and one the master. Restarting the master first moves the gateway address and puts keepalived through exactly the failover it crashed in on 2026-11-26. The border routers have the same shape: a primary uplink and standbys. So the cores were held on hibr 0.99.559 while every other image moved to 0.99.560 (cix#776).

Reading the code for this found two more faults, both in what ADR-0385 already promised:

1. **A failed first member did not protect the second.** ADR-0385 decision 3 says the version a member failed on is marked bad, "so the next member is not rolled onto it". Nothing enforced that. `apply_rolling_container_restarts()` patches every follower's pinned `image_version` and arms its timer in one pass. When the first member failed and went back, the second member's timer was already armed with the new pin, so it waited for the first to be ready again and then restarted onto the version just marked bad. The mark only stopped later passes from patching the pin again.
2. **A roll still waiting at an in-place switch was confirmed without happening.** A pending roll is recorded on the definition: `roll_to` is set, and `roll_deadline` is 0 until the rolled incarnation starts. After a reboot every container starts from its patched pin, so `rearm_roll_watches()` starting the probation window there is right. After an ADR-0375 handover the container keeps running on the version it had. The watch then found it running and ready and logged the roll as confirmed, leaving the pin on the new version and the process on the old one. The longer a group holds a roll, the likelier a switch arrives in the middle of it.

## Decision

**A member of a roll group may declare `roll_order`. When several members have an image roll pending, a member waits while any member with a lower order still has its roll unconfirmed. Before any member is taken down for an image roll, the version it would roll to is checked against the bad marks, and a blocked roll is withdrawn instead.**

1. **Declared, an integer 0 to 999, lower first.** `roll_order` is a container definition field read from the stored body when a restart is due, like `roll_group`. So it changes with a re-apply and no restart (ADR-0399's list of live fields). A member without it, and members with equal values, are not ordered against each other: today's behaviour.
2. **"Unconfirmed" is the roll ADR-0323 already records.** A member's image roll is unconfirmed from the moment its pin is patched (`roll_to` set) until its probation ends: confirmed, or rolled back. So the first member is a canary, and the second does not move until the first has run the new version for the whole rollback window and stayed ready. A member that is stopped by an operator, or has restart `no` and is not running, does not hold the group: the same exemption as ADR-0385 decision 4.
3. **Order applies to image rolls only.** A DHCP-driven restart (ADR-0386) changes no image version and records no roll, so it is gated by ADR-0385 alone. The pairs that need an order are ones whose software changes.
4. **A blocked roll is withdrawn, not delayed.** In the rolling-restart gate, before a member is restarted for an image roll, `image_version_blocked()` is asked about the version it would roll to. If that version carries a package marked bad, the roll record is cleared and the member is re-pinned: a running member to the version it runs, and nothing restarts; a member that is down to the version it ran before the roll, which it is brought back on. This is the one place every daemon-chosen restart passes (ADR-0385 decision 2), so it holds for an ordered group, an unordered one, and a single follower alike.
5. **A held roll is state, not a log line.** A container read carries `roll_held`: why the daemon is holding this container's restart, or `""`. It is set through an announcing setter (ADR-0339) and replaces the in-memory list that only made the log say it once. cixctl and the dashboard read it.
6. **After a handover, a roll that has not happened is re-armed, never confirmed.** `rearm_roll_watches()` starts a probation window only for a container running the version it was rolled to. One still running another version gets its rolling restart armed again, and goes through the gate like any other.

## Alternatives

- **An order on every follower of an image.** Orders containers that are not redundant with each other, and still needs a per-container number. Rejected for the same reason ADR-0385 rejected serialising every follower.
- **Order without the canary.** Rolling the second member as soon as the first is ready only decides which router breaks first when the new version is bad. Waiting for the first member's probation costs one rollback window per member and is what makes the order worth having.
- **A queue of pending restarts.** Rejected in ADR-0385, and still not needed: whether a peer's roll is unconfirmed is already on its definition, persisted and carried across a restart.

## Consequences

- An ordered group of two rolls in at least one rollback window (default 300 s) plus two restarts. A first member that never becomes ready holds the rest until it is rolled back, and then their roll is withdrawn.
- Readiness decides when the first member's roll counts as good, so the order is only as meaningful as each member's ready probe. A member with no probe is ready as soon as its services start. cix#774 adds a probe that must pass before the member counts as ready.
- `roll_order` is refused by an older cixd (unknown key), so deployments name it only after the release that adds it.

## Live checks

- In an ordered pair, roll an image whose new version crash-loops. The lower-ordered member rolls, fails and goes back. The other member never restarts, its roll is withdrawn, and its read shows why it was held meanwhile.
- Roll a healthy version: the second member restarts only after the first member's rollback window has passed.

## Correction, 2026-12-22 (#798)

Decision 4 said the rolling-restart gate is the one place every daemon-chosen restart passes. It is the one place a *running* container is taken down, but two starts did not go through it, and one roll was never recorded:

- A crash restart and boot autostart replayed the patched pin without asking the bad marks. Both now withdraw a blocked roll first, as the rolling restart's replay does.
- The rolling pass, finding a follower down between crash restarts, moved its pin and recorded no roll. A version that then failed was neither gone back from nor marked. It is now recorded as a roll, and its rollback window starts when the crash restart brings it up. A follower that was already failing on the version it had is moved with no window and a log line, since its next failure is not evidence against the new version and would mark good packages bad for every follower of the image.

`test_rolling_restart` covers the crash restart and the down follower; the autostart case has no test.
