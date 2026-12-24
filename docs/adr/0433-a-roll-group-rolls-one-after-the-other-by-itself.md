# 0433 — A roll group rolls one after the other by itself

## Status

Accepted on 2026-12-24. The owner had taken this to be what a group does (*"I thought we had groups and there is a mechanism of one after the other built in?"*), and it is what a group is for; the change was reported to the owner with the release. It changes decision 1 of [ADR-0401](0401-a-roll-group-rolls-in-declared-order-and-its-first-member-is-the-canary.md): members without a `roll_order` are now ordered too.

## Context

A `roll_group` alone only kept its members from being down at the same moment (ADR-0385). That the second waits until the first's roll is confirmed needed a second setting, `roll_order` (ADR-0401). On the site box six of seven pairs had the first and not the second. On 2026-12-24 the two VPN exits rolled two seconds apart: neither declares a ready probe, so the first counted as ready when its process had started. A version that does not run would have taken both down before anything had noticed it on the first.

## Decision

**In a roll group, a member's image roll waits until the roll of every member before it is confirmed. Every group has an order: members that declare `roll_order` first, lower values first, and the rest by name.**

1. **Nothing to declare but the group.** `roll_order` stays for choosing who is the canary, when the first by name is not the one it should be.
2. **Everything else in ADR-0401 stands**: what counts as unconfirmed, that a blocked roll is withdrawn before anyone restarts onto it, that only image rolls are ordered, and that a stopped member holds nobody.

## Alternatives

- **Tell people to set `roll_order` too.** Six of seven pairs show how that goes. A safe default that has to be remembered is not one.
- **Hold for a shorter time when no order is declared.** The rollback window is how long a version has to show that it runs. A shorter wait would let the second go before the first has shown it.

## Consequences

- An update reaches the last member of a pair one rollback window later, five minutes by default, and of a group of three ten minutes later. That holds for a security fix too: the first member has it at once.
- **A version that runs and serves nothing is still not caught without a ready probe** (`required: true`, ADR-0402). After its window the first member's roll is confirmed, and the second follows.

## Live checks

- `test_rolling_restart`: a pair with a group and no order, whose new version crashes, loses only its first member to it. The second's restart is held, then withdrawn, and its process never changes.
