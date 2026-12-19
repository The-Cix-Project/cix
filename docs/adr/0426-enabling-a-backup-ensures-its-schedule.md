# 0426 — enabling a backup ensures its schedule

## Status

Accepted. Decided by the architect for #811, 2026-12-19, after the site's box was measured: backups were enabled, the disk was configured, and `listSchedules` held three schedules (`recipe-sync`, `host-roll`, `discover`) and none for backups, so no nightly backup had ever run.

## Context

Since [ADR-0257](0257-one-scheduler-structured-schedules.md) when a backup runs is a schedule, and `enabled` in `backup-config` and `volume-backup-config` says only whether it is on. [ADR-0316](0316-a-fresh-host-syncs-recipes-on-a-schedule.md) seeds default schedules only on a host that never saved a schedule file. A host with a saved file, or one that turned backups on after that, reads "backups on" and runs nothing. Nothing said so: the status answered `never`.

## Decision

**`enabled: true` with no schedule for its action is a state the platform does not reach.**

- One helper, `scheduler_ensure_default(action)`, makes sure some schedule runs `system.backup` or `volume.backup`. If any schedule with that action exists, enabled or not, under any name, it changes nothing: never the interval, the name or the count. If none exists it creates `system-backup` or `volume-backup`, every 24 hours.
- Two callers: the PUT of `backup-config` and of `volume-backup-config` when the saved result is `enabled: true`, and daemon start after the schedules and both settings are loaded. The start repairs a host with a saved schedule file without a hand-made `schedule set`. It is the rule applied at load, not a migration.
- **Disabling deletes nothing.** The operator may have tuned the cadence. The action with backups off does nothing and says so.
- **The cadence lives only in the schedule.** No interval returns to either config (ADR-0257).
- An operator who deletes the schedule is respected until the next enable or restart. The backup status says `enabled: true, scheduled: false` for that case.

**The daemon states facts; the threshold is the site's.** The backup status carries `last_success_unixtime`, `last_attempt_unixtime` with its error, `scheduled` and `next_due_unixtime` (null with no schedule). There is no "overdue" field and no notification path in the daemon. An alert that fires after 26 hours is a rule in the site's own repository, reading these and each volume's `backup_last_at`.

### Consequences

- A host that enabled backups with no schedule gains a nightly one at its next start, and the first run is due at once (an every-N job that has never run is due at once, ADR-0316).
- `last_success_unixtime` is held in memory and starts empty after a restart. A volume's `backup_last_at` is the persisted record.
- The volume-backup config has no status resource, so "enabled, no schedule" is reported only for system backups. A volume's last run is its own `backup_last_at`.

## Alternatives

- **Only report "enabled, no schedule".** Rejected: the state still exists and does nothing.
- **An interval field in the config.** Rejected: ADR-0257 removed the second cadence.
- **An overdue flag with 26 hours in the daemon.** Rejected: a threshold is site policy and cix is public.
