# 0413 — An owner-listed group is protected like an identity-writing one

## Status

Accepted on 2026-12-05 by the owner, answering directly in the platform session (*"Owner-set protected list"*), over protecting every group that grants any write permission and over leaving it. It widens [ADR-0411](0411-an-app-password-never-writes-an-identity-that-can-write-identities.md).

## Context

ADR-0411 lets an app password, even one named under ADR-0410, write only ordinary identities. It counts a group as protected only when the group grants `identity:write`, `system:write` or `config:write`, because those words change who may do what.

The lab agent is about to create AI staff accounts, and asked what else its app password could reach. `agents-full` grants `packages:write`, `containers:write`, `images:write` and most other writes, but none of the three words. So lab's app password could put any account it creates into `agents-full`, and likewise into `cix-operators` or `cix-agents`, the agent group for MCP. That is not a takeover of the owner, but it hands an account the power of the platform's strongest agent.

## Decision

**`protected_groups` in the host-auth configuration names further groups ADR-0411 protects. A group on the list is protected, and so is every account that is a member of one.**

- **Same refusals as ADR-0411**, through the same decision (`group_is_protected()` and `user_is_protected()`, asked by `identity_app_password_refuses()`). An app password cannot:
  - put a user into a listed group;
  - change, delete or rename a listed group, or take its name or gid;
  - change a member's account, keys or app passwords.
- **The owner sets it.** It is part of the host-auth configuration, which only an owner's login session changes once `owner_users` names anyone (ADR-0412). At most 8 groups.
- **Listed explicitly, not derived.** The owner chose a list over protecting every group that grants a write: a group with a write the owner is content to delegate stays delegable.

## Consequences

- With `agents-full` listed, no app password can add an account to it, and its member `cix-agent-full` cannot be changed by one.
- **A new privileged group is open until it is listed.** Granting a group a write it should not delegate means listing it too. The protection derived from the three words in ADR-0411 still applies without a list.

## Alternatives

- **Protect every group that grants any write permission.** Offered as the default; the owner chose an explicit list.
- **Leave it to the agent's discipline.** Declined.
