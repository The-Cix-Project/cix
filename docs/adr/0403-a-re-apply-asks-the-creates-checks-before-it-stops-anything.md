# 0403 — A re-apply asks the create's checks before it stops anything

## Status

Accepted on 2026-11-29, when the owner asked for the open cix work to continue (*"Please continue"*) with cix#775 next. It lifts the limit ADR-0392 recorded as "No validation before the switch", and changes nothing else in ADR-0392.

## Context

ADR-0392 re-applies a deployment in place. A changed definition is stored, and the running container is restarted through the rolling restart. ADR-0392 said plainly that the new definition was checked only for parsing and for naming the same container: "there is no create that does nothing". So a definition the create refuses was stored, the container stopped, and the restart refused and retried (ADR-0346) until a corrected deployment arrived.

On 2026-11-28 that is what happened to a VPN exit. A re-apply carried a service whose `ready.timeout_seconds` was 600, above the 1-300 range. The container stopped and stayed down for about three minutes, until 1.2.1 with 300 was applied (cix#775).

Reading the create showed that there can be a create that does nothing. `create_container_from_body()` already makes every refusal that depends only on the body, and the state it reads, before its first write: ADR-0346 put `body_reference_gone()` there so a refused restart writes nothing. What comes after that point is LDAP provisioning, which a running container already has.

## Decision

**A re-apply that changes a definition first runs the create's own checks, up to the create's first write. A refusal there is the request's answer, and nothing is stored or stopped.**

1. **One implementation.** The create takes a check-only flag, and `container_body_check()` calls it. There is no second validator to drift from the create. With the flag set it returns at ADR-0346's boundary, having written nothing.
2. **Only what depends on the container not existing yet is skipped:**
   - the name collision;
   - choosing an automatic address;
   - the logged `dns_servers` default.

   An explicit address held by the container itself is not a conflict, the rule device grants already follow (`devicestate.h`).
3. **The create's status is the answer:** 400 for a body the create rejects, 409 for a conflict such as an address another container holds. The message carries the create's own reason.

## Alternatives

- **A separate validator for re-apply.** Two copies of the create's rules, which is how a re-apply came to accept what the create refused. Rejected.
- **Validate after stopping, and roll back to the old definition.** Still an outage for every bad apply, only shorter. Rejected.

## Consequences

- A re-apply costs one more parse of the body and the create's pre-write checks. Neither forks nor waits.
- What the check cannot see still leaves the container down and retried (ADR-0346): a volume or group deleted between the apply and the restart, and the provisioning refusals after the first write.

## Live checks

- Re-apply a running deployment with `ready.timeout_seconds: 600`. The answer is 400 naming the field, and the container keeps its pid.
