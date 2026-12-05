# 0412 — An owner-only deployment changes only from an owner's session

## Status

Accepted on 2026-12-05 by the owner, answering directly in the platform session: owners are named users and only their login sessions count (*"Named owners, login session"*), marked services keep following rolling packages (*"Keep rolling"*), and build it now. The lab agent requested it the same day.

## Context

The site's agents are to count the owner's replies in a chat room as approvals. That holds only if nobody but the owner can change what carries and reads those replies: the chat service, the forge, and the verifier that reads the room. Today an agent group with `containers:write`, `volumes:write` or `containers:console` can apply, delete, stop and enter any of them, and read their files and data. So an agent could post as the owner, or change what reads his answers.

[ADR-0411](0411-an-app-password-never-writes-an-identity-that-can-write-identities.md) closed the directory route to the owner's account. This closes the route through the services themselves.

"Any admin" does not identify the owner. Other sessions hold admin credentials, and on the owner's workstation one such password is readable by every session there. An app password identifies a credential, not a person at a keyboard.

## Decision

**A deployment named in `owner_only` changes only from a login session of a user named in `owner_users`. For everyone else, every operation on that deployment, its container or a volume the container mounts is refused with 403, except its status reads.**

- **Both lists are host-auth configuration** (`PUT /v1/system/hostauth-config`), optional and unchanged when absent, at most 8 names each. Once `owner_users` names anyone, only an owner's login session changes either list. While it is empty, a session that may write the host-auth configuration sets it.
- **A deployment's name is its container's name** (ADR-0151), so one name covers the deployment, its container, and every volume that container's definition mounts.
- **Status reads stay open**: `getDeployment`, `getContainer`, `getContainerStats`, `getVolume`, `getVolumeUsage` and `getVolumeBackups`. Every other operation addressing a marked name is refused, reading files and opening a console included. So an operation added later is refused until it is named as a status read.
- **Requests that name one in their body are refused too**: creating a container or deployment by a marked name, and mounting a marked volume into another container, at create or by attach.
- **One decision, `owner_only_refuses()`**, asked with ADR-0411's guard by `caller_guards_refuse()`. That runs wherever an operation runs for a caller: `dispatch()`, `authorize_upgrade_route()` (the console), and `api_run()` (MCP tools). A refusal is audited.
- **Explicit requests only.** By the owner's choice, a marked container keeps following rolling packages and image recipes, and the daemon's own restarts and rolls are not requests.

## Consequences

- An agent sees whether the chat service, the forge and the verifier are up, and can change nothing about them.
- **A marked service runs what its image rolls onto.** Anyone who can publish a package or image recipe that a marked container follows still reaches it. The owner chose that, and the supply path needs its own lock if approvals depend on it.
- The owner's own app passwords are refused like anyone's; administering a marked service takes his login.

## Alternatives

- **Any admin's session.** Rejected by the owner: an admin credential readable by other sessions would count as the owner.
- **Hold automatic rolls for marked containers until an owner applies them.** Offered; the owner chose to keep rolling.
- **A mark in the deployment's own JSON.** Rejected: the deployment comes from a repository others can write, so a commit could remove the mark.
