# 0419 — The host configuration round-trips, and a site declares it in git

## Status

Accepted by the owner on 2026-12-06, who said of the Cisco-style configuration *"it's not coherent, and not usable that way, we either remove it, park it, or fix it"* and chose **fix** over removing or parking apply. It supersedes [ADR-0292](0292-configuration-applies-section-by-section.md) and amends [ADR-0206](0206-configuration-as-a-first-class-document.md), whose text was "deliberately not a contract". It is decided beside [ADR-0418](0418-the-cli-is-derived-from-the-contract-and-a-resource-family-is-one-name.md), because both shape one surface across the API, the CLI, the dashboard and the MCP tools.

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

## Decision

1. **Every section round-trips.** For every section of the document, `export → apply` into a fresh daemon followed by `export` again gives the same document. A section is one of:
   - **declared**: applied, replace or reconcile;
   - **state**: reported and never applied, marked as such in the schema and named in the rendering, so a reader knows it is not configuration (packages, images, PKI certificates, a container's runtime fields).

   The 11 sections reported today but not applied (volumes, routes, networks, dhcp, pki, ldap_users, packages, images, image_recipes, container_recipes, containers) are each decided one way or the other, with its reason, in the schema. Nothing is "manual".

2. **The text is an input.** `show running-config` renders a grammar `config apply` parses back, so a pasted rendering applies. The grammar is generated from the same schema as the document (ADR-0206's vocabulary), so a new field needs no hand edit to render or to parse. JSON stays the machine form, and both forms carry the same content.

3. **One source: the site repository holds the document.** A site declares its host configuration as this document in its own repository (ADR-0396), git-first, like a deployment. Applying the committed version is how the box changes. A change made on the box writes back, the same way `deployment commit` does. That makes this document the carrier #758 asks for (DHCP and DNS declared in git), not a third route beside it. Drift between the committed document and the box is reported (#749).

4. **Every section is tested.** A `test_config_roundtrip` gate:
   - populates a test daemon through the ordinary endpoints;
   - exports in both forms;
   - applies each into a fresh daemon;
   - compares;
   - fails for a declared section that does not round-trip, or a section with no declared kind.

   `apigen` refuses a config section without its kind.

5. **One name.** Following ADR-0418: `cixctl config show|diff|apply` (the `show running-config` spelling goes, with no alias), the dashboard page "Configuration", and the existing operation names.

## Consequences

- An operator can read the whole host, paste it, keep it in git, and apply it, with one meaning everywhere.
- A site rebuilt from its repository needs no hand steps for anything the document declares.
- **Cost, priced before starting (owner to accept the order):** the grammar and parser, the decision and applier for each of the 11 sections, the write-back, and the gate. Several releases, staged as:
  1. the round-trip gate over today's 26 applied sections, fixing what it finds;
  2. the kinds in the schema;
  3. the text grammar;
  4. the new appliers;
  5. the site-repository source.

## Alternatives considered

- **Remove apply and keep a read-only view.** Recommended in the first draft; the owner chose to fix apply.
- **Park it.** Code kept but unreachable is a placeholder with no end date.
- **Fix apply without moving it into git.** That would leave the document as a second declarative system beside the site repository, which *One Source of Truth* rules out. Decision 3 is what makes "fix" consistent with the maxims.
