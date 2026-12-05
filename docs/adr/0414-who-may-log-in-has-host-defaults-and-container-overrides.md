# 0414 — Who may log in has host defaults and container overrides

## Status

Accepted on 2026-12-05 by the owner, answering directly in the platform session (*"I want full control to be in place, right? And there are settable defaults with overrides if they exist?"*, then *"Let's continue!"*). It extends issue #76 (ADR-0191), which gave a container an allow list and nothing else. Home directory and shell defaults and overrides are a second release, recorded separately.

## Context

An `ldap_client` container has cixd render its `/etc/nslcd.conf`. Under #76 a container could also name `ldap_allow_groups`: nslcd then runs a `pam_authz_search` after authenticating and refuses a login it does not match. There was no deny list and no host-wide default. So every container had to restate its own list, and one that stated none let any directory account in.

A site keeping a class of accounts (for example automated agents' accounts) off its login hosts could only do it host by host. The measured case did it in each image's `sshd_config`, outside anything the platform enforces or shows, and for SSH only.

## Decision

**Who may log in to an `ldap_client` container is decided by one function, `ldap_login_authz_line()`, from the host's defaults and the container's own lists.**

- **Host defaults:** `login_allow_groups` and `login_deny_groups` in `PUT /v1/ldap/config`, each an existing group, whose filter must fit 1024 bytes (`LDAP_LOGIN_AUTHZ_MAX`, a conservative bound chosen here, not nslcd's measured limit). That operation needs `identity:write`, which ADR-0411 never lets an app password use for it.
- **Container overrides:** `ldap_allow_groups` (#76) and the new `ldap_deny_groups`.
  - An absent list takes the host default.
  - A present list replaces the default, an empty list included, so a container can opt out of a default.
- **Owner-only containers take no host default.** Their login rules come only from their own definition, which ADR-0412 keeps the owner's. Otherwise any `identity:write` session could change who logs in to them.
- **The rule itself.** A user must be in an allowed group, when there are any, and in no denied group: deny wins.
  - Membership is `memberOf`, which glauth gives for primary and secondary groups alike (#76, measured on the box).
  - The filter is `(&(objectClass=posixAccount)(uid=$username)(|allow...)(!(|deny...)))`.
  - nslcd applies it in the PAM account stage, which sshd runs for SSH-key logins too.
- **With nothing set anywhere the file carries no `pam_authz_search`**, byte for byte as before, and an allow-only list renders exactly as #76 did.
- **A default reaches a container when it next starts.** `nslcd.conf` is rendered at every start (`ldap_client_nslcd_render()`), never written into a running container.
  - Restarting nslcd in place was rejected after measuring a deployment that hard-links nslcd's socket into sshd's chroot from a oneshot that runs once: a restarted nslcd would leave that link pointing at a dead socket.
  - The container read's `ldap_login` carries the effective `allow` and `deny`, each with `*_from` (`container`, `host` or `owner_only`).
  - It also carries `applied`: whether the running container's `nslcd.conf` holds exactly the line those lists render. After a default changes, a running container reads false until it restarts.
- **A group a login list names cannot be renamed or deleted** (409). That covers a host default and any container's list. `memberOf` follows the group, so either change would silently lift a deny or empty an allow.

## Consequences

- One host setting keeps a class of accounts off every directory-login container, from each container's next start; a container that needs them in says so in its own list.
- An operator sees per container whether the rule is in force (`applied`) and decides when to restart.
- **A deny is only as strong as control of the group it names.** A user who can put accounts into or out of that group decides who it holds. Where that matters, an allow list naming a group that ADR-0413 protects is the enforceable form.
- **Measured live on 2026-12-05: glauth evaluates the `(!...)` clause.** The deny filter returned no entry for an account denied through its primary group and one denied through a secondary group, and returned the account in neither; the same filter without the clause returned all three. Run by the lab agent on throwaway accounts with the owner's go, then undone.

## Alternatives

- **Deny lists in each image's `sshd_config`.** Rejected: outside the platform, invisible to its reads, and SSH-only.
- **Rewrite `nslcd.conf` and restart nslcd in running containers on a default change.** Built first, then removed: it breaks the measured socket-link deployment, and it would change an owner-only container without the owner.
- **Restart affected containers on a default change.** Rejected: it drops every session on every login host for a setting change.
