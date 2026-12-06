# 0419 — The running configuration is a view, and a site's intent lives in git

## Status

Proposed on 2026-12-06, for the owner, who said of the Cisco-style configuration: *"it's not coherent, and not usable that way, we either remove it, park it, or fix it"*. It would supersede the write half of [ADR-0206](0206-configuration-as-a-first-class-document.md) and all of [ADR-0292](0292-configuration-applies-section-by-section.md). It is written beside [ADR-0418](0418-the-cli-is-derived-from-the-contract-and-a-resource-family-is-one-name.md), because both decide one surface across the API, the CLI, the dashboard and the MCP tools.

## Context

**What exists, measured on 2026-12-06 from the tree.**
- `GET /v1/config` returns one document of 37 sections (`build/generated/config_sections.h`).
- `cixctl show running-config` and the dashboard's Running Config page render it as indented text that looks like a router's.
- `POST /v1/config` (apply) and `/config/diff` take the document back:
  - 11 sections replace (site, daemon, resolver, time, zswap, wireless, storage_quota, swap, backup, dns_forwarders, ldap);
  - 15 reconcile element by element (trust_anchors, ntp_servers, sysctl, kernel_modules, disk_roles, dhcp_servers, dhcp_relays, dns_servers, dns_records, ldap_servers, ldap_groups, syslog_targets, package_sources, package_repositories, package_policies);
  - 11 are manual and only reported (volumes, routes, networks, dhcp, pki, ldap_users, packages, images, image_recipes, container_recipes, containers).

**Who uses it.**
- The dashboard reads `getConfig` once, to draw the text. It never calls diff or apply.
- All three are MCP tools.
- The only tests are two reads in `test_daemon` that check one field each. No test applies a document.
- On #760 the same day, config apply dereferenced a NULL the DNS record path passed. Nothing had exercised that apply path.

**Why it is incoherent.**
1. **The costume.** The text looks like a configuration a router would take back. It cannot be pasted back: `show running-config` is not an input anywhere, and its format is "deliberately not a contract".
2. **Three ways to declare one thing.**
   - The site's deployments, which ADR-0396 put in the site's own repository, git-first.
   - #758, open, which asks that a site's DHCP and DNS be declared there as well.
   - This document's apply, which declares DHCP and DNS too, from a JSON file with no history.

   Under *One Source of Truth* and *No Parallel Implementations*, the third is the parallel.
3. **A partial round trip.** A document exported and applied back changes 26 sections and silently reports the other 11. An operator cannot tell from the document which kind a section is.

## Decision (proposed; the owner chooses)

1. **Keep the read, and make it honest.** `GET /v1/config` stays: one document describing the host, which backup, support and agents use. Its renderings stop pretending to be an input:
   - the CLI's becomes `cixctl config show`;
   - the dashboard's page becomes "Configuration";
   - each section says where it is changed: the endpoint that owns it, or the site repository.
2. **Remove apply and diff** (`POST /v1/config`, `/config/diff`, `cixctl config diff|apply`, their MCP tools, the reconcilers and appliers in `api_config.c`). Each section keeps its own endpoints, which are what the CLI, the dashboard and agents already use.
3. **A site's declared intent lives in its own repository**, and only there: deployments today, DHCP and DNS next (#758), drift reported by the box (#749). A section that should be declared moves there with its own design, one at a time, never as a replay of this document.

## Options the owner is choosing between

| | Remove apply (recommended) | Park apply | Fix apply |
|---|---|---|---|
| What happens | Delete apply and diff; keep and rename the read | Withdraw apply and diff from the CLI, the dashboard and MCP; leave the code | Make every section round-trip, test it, make the text an input |
| Parallel declaration | Gone | Still in the tree, unreachable | Kept, beside the site repository |
| Cost | One release, mostly deletion | One release, small | Large: 11 manual sections, a parser for the text, tests for 26 appliers |
| Fits the maxims | Yes | A stop-gap ("park" is a placeholder) | Contradicts One Source of Truth, unless the site repository is dropped instead |

## Consequences

- An operator sees the whole host in one place and changes it where the change belongs.
- Backup and restore are unaffected: no backup code reads `/v1/config` (checked in `daemon/src/main.c` and `backup*.c`).
- The site loses nothing in use: nothing on the site calls config apply.
- Most of `api_config.c` (2,183 lines, which also builds the read) is apply code that no test exercises; removing it removes the class of #760's NULL dereference.

## Alternatives considered

- **Fix apply, and make the text round-trippable.** It makes the document a second declarative system beside the site repository. The text format would also become a contract, which ADR-0206 deliberately avoided.
- **Park it.** Code kept but unreachable is a placeholder with an unbounded end date: the stop-gap the maxims rule out.
