# 0420 — A partial edit is a PATCH, and PUT replaces

## Status

Accepted on 2026-12-06 by the owner, choosing "Add PATCH" for #782 over making PUT merge and over a read-merge-write in cixctl.

## Context

`PUT /v1/ldap/users/{name}` replaces the whole record. That is this API's stated convention for every PUT (`docs/api/README.md`: *"matching every other PUT resource's full-replacement semantics"*). cixctl offers the same operation as `ldap user update --name=NAME [--mail=S] ...`, where every flag is optional, so the command reads as "change these fields". It sends only the flags given, and the server blanks every field left out: given name, surname, mail, login shell, home directory, secondary groups and SSH key. On 2026-12-06 a one-field update blanked the site engineer's account (#782), and the fields were restored by hand.

Three fixes were weighed:

- **Make PUT merge** for these resources, as `PUT /v1/ldap/config` already does. That breaks the stated convention, and PUT would then mean two different things.
- **Merge in cixctl**: read the record, apply the flags, PUT it back. The merge would live in one client and race with other writers, and every other client (MCP, scripts, the dashboard's future partial forms) would keep the trap.
- **Add PATCH** with merge semantics, next to a PUT that keeps replacing.

## Decision

**A partial edit is `PATCH` with a JSON merge patch (RFC 7396). `PUT` keeps meaning full replacement.**

- **The merge rule** is RFC 7396's, applied to the resource's own fields: a key that is absent keeps the stored value, a key that is present sets it, and `null` clears it (an empty string, an empty list, or false). A password is never cleared by `null`; it is set or left unchanged, as with PUT.
- **One implementation.** PATCH lays the request over the stored record and then runs exactly what PUT runs: the same validation, the same identity guards (#370, ADR-0411 to ADR-0413), the same password hashing off the loop (ADR-0340), and the same announcement. Never write a second update path for a PATCH.
- **Every guard that matches an operation by name names the PATCH too.** `identity_app_password_refuses()` refuses an `identity:write` operation it does not list, so a missing name fails closed there. The ADR-0412 owner-name check and the group and gid checks would fail open, and `test_hostauth` holds them.
- **Resources gain a PATCH when they need partial edits**, starting with LDAP users and groups (#782). A resource is never given a PATCH whose PUT already merges. `PUT /v1/ldap/config` is noted as that exception, and becomes a PATCH if it is ever revisited.
- **cixctl `update` sends PATCH.** When ADR-0418's generator lands it maps PATCH to `update` and a full-replacement PUT to `replace`. A boolean flag takes `=on|off`, so a merge can also turn it off.

## Consequences

- `cixctl ldap user update --name=X --mail=Y` changes only the mail. A PUT client is unaffected.
- The API has two write methods on these resources, with distinct, documented meanings, and one code path between them.
- Each future partial-edit need is a PATCH on that resource, not a merging PUT.
