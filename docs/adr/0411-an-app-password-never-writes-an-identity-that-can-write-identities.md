# 0411 — An app password never writes an identity that can write identities

## Status

Accepted on 2026-12-05 by the owner, answering directly in the platform session (*"Build the guard, no suspension"*), over suspending ADR-0410 until it ships and over revoking ADR-0410. It narrows [ADR-0410](0410-a-named-users-app-passwords-may-write-identities.md), which stays in force for every other identity write. Widened on 2026-12-05 by [ADR-0413](0413-an-owner-listed-group-is-protected-like-an-identity-writing-one.md): a group the owner lists in `protected_groups` is protected too.

## Context

ADR-0410 lets a named user's app passwords write identities, so the lab agent manages the site's accounts. Its Consequences already said what that reaches: users, groups and permissions, including the user's own groups and the list itself.

On 2026-12-05 the owner decided that chat messages from his own account count as approvals. The lab session pointed out what that changes: an agent that can rewrite his directory entry (an SSH key, an app password) can log in as him and approve its own request. Every other route goes to the same place: adding itself to an admin group, changing what a group grants, renaming a group onto an admin group's permission entry (ADR-0147 moves the entry with a rename), or editing the list that gave it the power. So "an agent cannot act as the owner" held only while no agent could write identities, which ADR-0410 had ended.

## Decision

**An app password may write only ordinary identities. It never changes a protected account, a protected group, or a membership of a protected group, and it never changes permissions, the host-auth configuration or anything else under `identity:write` but accounts and groups.** A login session is not limited.

- **Protected means holding `identity:write`, `system:write` or `config:write`.** Each can change who may do what: `identity:write` directly, a restore (`system:write`) by bringing identities and permissions back from a bundle, and config apply (`config:write`) by carrying them. Every admin group grants every permission (ADR-0369), so every admin and admin group is protected. So is an agent group given one of the words, and lab's own account: the guard does not let any holder of the power change another holder's account.
- **What it refuses, by operation:**
  - a user's update, delete or app passwords, when that user is protected;
  - a group's update or delete, when that group is protected;
  - a user create or update whose `primarygroup` or `secondary_groups` names a protected group;
  - a group create or update whose `name` or `gidnumber` is a protected group's;
  - every other `identity:write` operation: permissions, the host-auth configuration, LDAP servers, sessions.
- **One decision, `identity_app_password_refuses()`**, asked where an operation runs for a caller: `dispatch()` after `authorize_route()`, and `api_run()` for an MCP tool call. It is not a check in a handler. A refusal is a 403 naming the protected identity, and is audited.
- **It reads the request's own proposal**, the body's groups, name and gid, since the stored record cannot say what the change makes.

## Consequences

- An admin's account, keys and app passwords change only from a login session. Whether a chat message from the owner's account can be sent by anyone else is a property of the chat service, which this guard does not decide.
- Lab still creates, changes and removes ordinary site accounts and their app passwords, and manages ordinary groups.
- An agent with ADR-0410's exemption cannot make a new holder of any of the three words, so the set of holders changes only from a session.

## Alternatives

- **Suspend ADR-0410 until the guard ships.** Offered; the owner chose to keep lab working meanwhile.
- **Revoke ADR-0410.** Declined: site accounts stay lab's work.
- **Protect only the admin groups' members.** Rejected: a group granting `identity:write` outside `admin_groups` would be a way around it, and so would lab's own group.
