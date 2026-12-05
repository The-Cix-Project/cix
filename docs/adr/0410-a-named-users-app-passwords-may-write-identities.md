# 0410 — A named user's app passwords may write identities

## Status

Accepted on 2026-12-04 by the owner, answering directly in the platform session (*"Lift the rule for lab"*), over keeping ADR-0370's rule unchanged and over a narrower agent-only permission. It amends [ADR-0370](0370-an-app-password-never-writes-identities.md): the rule stands for every other user. Narrowed on 2026-12-05 by [ADR-0411](0411-an-app-password-never-writes-an-identity-that-can-write-identities.md): even for a named user, an app password writes only ordinary identities.

## Context

ADR-0370 (the owner, 2026-11-02: *"agent should never be able to add users right? ... this is not ok, and compromises many ideas"*) made `identity:write` unreachable by any app password, even its user's. Managing users, groups, permissions or app passwords takes a login session, so an agent cannot widen its own reach or mint credentials that outlive its revocation.

On 2026-12-04 the owner made site accounts the lab agent's work: creating users (an alerts identity for the chat server, the workers' chat identity), changing their groups, creating and revoking their app passwords, and offboarding them. Lab works through the MCP gateway with an app password, which ADR-0370 refuses for exactly these operations. Asked directly whether to keep the rule, build a narrower agent permission, or lift the rule for lab, the owner chose to lift it for lab.

## Decision

**`app_password_identity_writers` in the host-auth configuration names the users whose app passwords may write identities. For a user on the list, `identity:write` is decided by its groups like every other permission, app passwords included.** Everyone else keeps ADR-0370.

- **Per user, not per group.** A group-level exception would reach admin groups, which hold every permission word (ADR-0369), and would give every admin's app passwords identity writes. Naming a user reaches only that user.
- **The permission still comes from the user's groups.** Being on the list removes the app-password refusal; it grants nothing.
- **Set through `PUT /v1/system/hostauth-config`, optional and unchanged when absent**, so a client written before it never clears it. That operation needs `identity:write`, so a user not on the list can never add itself through an app password.
- **Empty by default**, which is ADR-0370 exactly.

## Consequences

- A user on the list whose group holds `identity:write` can, through an app password, create and change users, groups and permissions, including its own groups and this list. The owner chose that knowing it; the narrower alternative remains available if the need changes.
- Every change to the list is written to the audit log.

## Alternatives

- **Keep ADR-0370 unchanged**, with a person creating accounts for lab. Declined: site accounts are lab's work.
- **A narrower agent permission**, confined to groups it is given and never admin or agent groups. Declined for now; it is the step back if this grant proves too wide.
- **A per-group exception.** Rejected: it would reach every admin's app passwords (ADR-0369).
