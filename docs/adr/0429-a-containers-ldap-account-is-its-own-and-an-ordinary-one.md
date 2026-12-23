# 0429 — A container's LDAP account is its own, and an ordinary one

## Status

Accepted on 2026-12-23. It closes a way around [ADR-0411](0411-an-app-password-never-writes-an-identity-that-can-write-identities.md), found on a live box the same day (#835).

## Context

`ldap_provision` ([ADR-0389](0389-a-containers-ldap-account-is-staged-before-it-starts.md)) gives a container a directory account with a new password at every start, staged where the container can read it. Two things about which account were never checked:

- **An account that already existed was taken over by name.** The create meant "this container's own, from an earlier start", and did not look at who owned it. A container that happened to share the name of a hand-made account replaced that account's password.
- **Any existing group was accepted,** an administrators' group included.

So whoever may define a container could name an administrator's account as `ldap_user`, or an administrators' group as `ldap_group`, and read a working administrator's password inside the container. An app password may define containers, and ADR-0411 says an app password never makes or changes an identity that can change who may do what.

## Decision

`ldap_provision` is refused, with a 409 and before anything is written, when:

1. the account exists and its owner is not this container;
2. the group is a protected one: it grants `identity:write`, `system:write` or `config:write`, or is in `protected_groups` ([ADR-0413](0413-an-owner-listed-group-is-protected-like-an-identity-writing-one.md));
3. the account is this container's own, and has since become a protected user.

`ldap_provision_refuses()` is that decision, and it asks `group_is_protected()` and `user_is_protected()`, the tests ADR-0411 already has. It applies to every caller and at every start, a login session included, because the password ends up inside a container, and a restart has no caller to ask about.

## Consequences

- A container whose account was made by hand first is refused at its next start, and says so. The remedy is a free name in `ldap_user`, or removing the hand-made account.
- A service that needs an administrator's rights cannot get them this way. It is given an app password by a person.

## Alternatives

- **Check only the caller's rights, as ADR-0411 does.** Rejected: a stored definition is replayed at every restart, with no caller, and an administrator's session would still put an administrator's password into a container.
- **Adopt the hand-made account.** Rejected: the person or service using it would find its password changed at the container's every start, which is how this was found.
