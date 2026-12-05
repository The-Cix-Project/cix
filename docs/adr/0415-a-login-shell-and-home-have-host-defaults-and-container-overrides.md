# 0415 — A login shell and home have host defaults and container overrides

## Status

Accepted on 2026-12-05 by the owner, as the second release of the direction recorded in [ADR-0414](0414-who-may-log-in-has-host-defaults-and-container-overrides.md) (*"settable defaults with overrides"*). The owner set the order directly: *"The standard is a set of defaults, and a host values if any over-ride ... if default is /bin/bash, user has set theirs as /bin/hibr, a server has put in /bin/zsh, then /bin/zsh overrides, if that does not exist, then the user's, if not, the default"*.

## Context

A directory user's shell and home come from the user's own record, one value for every host. A user with none recorded gets glauth's own answer: `loginShell: /bin/bash` and `homeDirectory: /home/<name>`. That is `v2/pkg/handler/config.go:214-223` at v2.4.0, read on the box by `probe-glauthshell@3-1`. A Cix image carries no `/bin/bash`; bash is `/usr/bin/bash`. So such a user is refused by sshd with a bare "Permission denied". Because glauth never returns an empty shell or home, nothing downstream can tell "the user has none" from "the user chose this".

nslcd 0.9.13, the version Cix ships, reads `map passwd loginShell "EXPR"` and `map passwd homeDirectory "EXPR"` and replaces `$uid` in an expression with the user's name. Its config lines may be up to 4096 bytes. Both were read from its source on the box by `probe-nslcdmap@1-1` and `@3-1`.

## Decision

**A user's shell and home are, from highest to lowest: the container's own value, the user's own record, the directory's default.** "Does not exist" in the owner's words is read as "is not set".

- **The directory default (lowest)** is `login_shell` and `login_home` in `PUT /v1/ldap/config`.
  - cixd writes it into every registered glauth server's config for a user whose record has none, in place of glauth's `/bin/bash` and `/home/<name>`. A home template's `$uid` is replaced with the name there.
  - It is directory-wide, so it reaches owner-only containers too.
  - It never changes a user's record.
  - `""` means none, which leaves the rendered config byte-identical to before.
  - It is applied to the servers at once (`ldap_record_sync_all()`).
- **The user's own record** is unchanged and beats the default.
- **The container's own value (highest):** `ldap_login_shell` and `ldap_login_home` on an `ldap_client` container, rendered as constant `map passwd` lines that replace every user's value there. A home may hold `$uid`.
- **Values cannot change nslcd's expression.** A value is an absolute path of `[A-Za-z0-9._/-]`, and a home may also hold `$uid`. Anything else is refused at set, or at create before anything is written.
- **The read and the dashboard show it.** `ldap_login` carries the container's own `shell` and `home`, null when it declares none, and `applied` compares its login lines with the running container's `nslcd.conf`. The dashboard's container page shows the login rules, shell, home and whether they are in force.
- **Applied at a container's start**, as ADR-0414 decided and for its reasons. The directory default reaches every host at once, because it lives in the directory.

## Consequences

- Setting the default to `/usr/bin/bash` and `/home/$uid` gives every user with none recorded a shell that exists on Cix and a home, without touching a record.
- **The gap:** the chain picks by what is set. Nothing checks that the winning shell exists on that host, so a user's own shell missing there is still refused with a bare "Permission denied". The container's own value is the remedy on such a host.
- A directory Cix does not render (a `client_uri` naming another server) does not take the default.

## Alternatives

- **Fill in per host with `"${attr:-value}"`.** Built first, then removed: glauth never returns an empty value, so it would never have fired.
- **Check the shell's existence on each host.** Not built: the user's shell is decided per login, where nslcd has no file test. Left until the owner asks.
- **A force switch per value.** Removed with the fill-in: a container's own value always replaces.
