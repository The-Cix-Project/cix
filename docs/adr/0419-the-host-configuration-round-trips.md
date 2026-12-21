# 0419 — The host configuration round-trips

## Status

Accepted by the owner on 2026-12-06 for decisions 1, 2, 4 and 5; decision 3 is open. The owner said of the Cisco-style configuration *"it's not coherent, and not usable that way, we either remove it, park it, or fix it"* and chose **fix** over removing or parking apply. It supersedes [ADR-0292](0292-configuration-applies-section-by-section.md) and amends [ADR-0206](0206-configuration-as-a-first-class-document.md), whose text was "deliberately not a contract". It is decided beside [ADR-0418](0418-the-cli-is-derived-from-the-contract-and-a-resource-family-is-one-name.md), because both shape one surface across the API, the CLI, the dashboard and the MCP tools.

**The six sections decided one at a time, decided by the owner on 2026-12-21** (asked with a recommendation for each, and validated against the maxims before any code): `volumes` and `pki` are **state**; `routes`, `networks`, `dhcp` and `ldap_users` are **declared**. Stage 2 shipped the same day: `manual` is gone from the vocabulary and the eleven are `state`, each with its reason in its schema description, and the three secret fields are marked. The four declared sections stay `state` until the release that brings each one's applier, because a section marked declared with nothing to apply it would be a placeholder. They move in that order: routes, networks, dhcp, users. See "Stage 2 and the four declared sections" below.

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

   The 11 sections reported today but not applied are each decided, with the reason recorded in the schema, so nothing is "manual":
   - **State by rule:** packages, images, image_recipes, container_recipes and containers. Each already has its own git-first declaration (recipes in a source, deployments in the site repository, ADR-0396), and declaring them here would be the parallel.
   - **Decided one at a time:** volumes, routes, networks, dhcp, pki and ldap_users.

   **A secret is never in the document.** Source tokens, bind passwords and password hashes are already omitted by every read. A secret field is exported as absent, and an apply that leaves it absent leaves the stored secret unchanged. The round trip is therefore defined over everything except secret fields, and the schema marks which fields are secret.

   **Apply runs each change as the section's own operation.** Every created, changed or removed element is the request its section's endpoint would take, run through `api_run()` under `request_authz()` and `caller_guards_refuse()`, the same route the MCP gateway takes. No applier calls a setter directly. Measured the same day: the `ldap_groups` reconciler calls `ldap_group_delete()` directly, skipping the last-grantor refusal and ADR-0370/0411/0413 (#783). Stage 1 fixes that.

2. **The text is an input.** `show running-config` renders a grammar `config apply` parses back, so a pasted rendering applies. The grammar is generated from the same schema as the document (ADR-0206's vocabulary), so a new field needs no hand edit to render or to parse. JSON stays the machine form, and both forms carry the same content.

3. **Open, for the owner and the site's engineer: does the site repository hold the document?** The option the owner chose was described as keeping a second declarative system beside the site repository. Putting the document into the site repository instead, git-first with write-back like `deployment commit`, would make it the carrier #758 asks for (DHCP and DNS in git) rather than a third route. That is a further decision, and it changes the site's own repository, so it is not taken here. Stages 1 to 4 do not depend on it.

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
  1. apply through each section's own operation (#783), and the round-trip gate over today's 26 applied sections, fixing what it finds (no test applies a document today: nothing in `test/` names `applyConfig`, `diffConfig` or their paths);
  2. the kinds and secret fields in the schema;
  3. the text grammar;
  4. the appliers for the sections decided declared;
  5. the site-repository source, if decision 3 is taken.

## Alternatives considered

- **Remove apply and keep a read-only view.** Recommended in the first draft; the owner chose to fix apply.
- **Park it.** Code kept but unreachable is a placeholder with no end date.
- **Fix apply without moving it into git.** That would leave the document as a second declarative system beside the site repository, which *One Source of Truth* rules out. Decision 3 is what makes "fix" consistent with the maxims.

## Stage 2 and the four declared sections

Recorded on 2026-12-21, with the owner's answers to decision 1's six open sections.

- **The vocabulary is `replace | reconcile | state`.** `apigen` refuses `manual`. A state section's differences are shown, counted in the plan's `state_differs`, and never refuse the rest of the document, so a whole document from one host applies to another.
- **A secret field is named in the schema** (`x-cix-config-secret`): `token` on `package_sources` and `package_repositories`, `bind_password` on `ldap`. The document reports each only as `<field>_set`, which is an observed field, and `apigen` refuses a secret without that marker in `x-cix-config-state`. A document that carries a secret field is refused, naming it. An apply leaves a stored secret as it is. This replaces ADR-0292's refusal of a changed marker: the marker is an observation now, and the mark says what it observes.
- **`test_config_roundtrip` takes every section from the generated table** and applies the whole export, so a section is covered by being in the contract.
- **`volumes` is state.** A volume holds data the document cannot describe; a document that left one out must never remove it, which ADR-0390 already forbids for an adopted one.
- **`pki` is state.** A certificate is issued with a private key the document never holds.
- **`routes` will be declared as the routes an operator keeps** (ADR-0387's `saved`), never the kernel's table. Mixing what was told with what was observed in one list would be two truths in it. Both questions this left open were answered before its applier:
  - **A destination can have a route per gateway, and #823's premise was false.** #823 said the add was `NLM_F_EXCL` and that the kernel answers EEXIST for a destination and prefix whatever the gateway, so a kept route by another gateway would read `applied` while the kernel used another. The add is plain `NLM_F_CREATE` (`rtnl_route_add_ipv4()`). Measured on a Cix host on 2026-12-21 with a documentation-range destination: adds by two gateways both answered 204, and the table then held both routes. So no `conflict` state exists: a second gateway is added beside the first and both are kept. A `conflict` state, a 202 and a "goes in when the other is removed" were committed on this premise (15a3469a, 93cc2498) and removed before any release carried them. What remained of #823 was narrower and became #824: two kept routes to one destination both read `applied`, and which carries traffic was not shown. A kept route now reports `in_use`, the kernel's own answer to a route lookup (`RTM_GETROUTE` with `RTM_F_FIB_MATCH`) of an address inside the destination; it is observed, never compared, in this section.
  - **A removal that would cut off the request asking for it is refused** (the owner's choice, 2026-12-21: *"Guard the delete"*). `DELETE /v1/system/routes` answers 409 when it would remove the destination the kernel's longest-prefix match picks for the caller's address and leave no route to it (`route_removal_cuts_peer()`, `include/route_verdict.h`), unless the body says `"force": true`. One check, in the operation, so the endpoint, cixctl, the dashboard, an MCP call and the routes applier all meet it. It guards any route the removal would take from the kernel, kept or not, since the connection is lost the same way either way. A removal that leaves another route to the destination is never refused, so a gateway changed by add-then-remove needs no force; nor is a removal of a less specific route than the one carrying the caller, and the daemon's own calls, which have no peer, are not guarded. A removal naming no gateway removes every route to the destination, in the kernel and kept alike, so the guard, the kernel and the kept list judge the same set.
  - **The routes applier** (the release after 0.3.0-9) makes `routes` a `reconcile` section keyed by `dest,prefix,gateway`, with `state` observed. It renders ADR-0387's kept routes and runs POST and DELETE /v1/system/routes as the caller. A changed gateway is two elements, and `reconcile_list()` adds before it removes, so the new route is in the kernel beside the old one before the old one leaves. The section follows `networks`, whose addresses its gateways are reached through. **An apply is forced only by `POST /v1/config?force=true`** (`cixctl config apply --force=true`), the owner's choice of 2026-12-21 over reporting the refused removal and leaving it to `routes rm --force=true`. Only the literal `true` forces. Without it, a removal that would cut off the apply's own connection stops the apply there, as any refused operation does.
- **`networks` and `dhcp` will be declared.** A network's address and interfaces become declared fields, or a network recreated from the document comes back without its uplink. `dhcp` splits into keyed lists (ranges by network, reservations by MAC) so the one reconcile walk applies it, and it moves below `dhcp_servers` and `dhcp_relays`, which its ranges name. Decision 3 is not settled by this: the document stays an input, never a second stored copy.
  - **The networks applier** (the release after 0.3.0-10) makes `networks` a `reconcile` section keyed by name, with `has_address` and `management` observed and the address and interfaces declared. A network's subnet, prefix and address are what its bridge and its containers' addresses are built on and no operation changes them, so a document that changes one is refused at plan time naming the field; removing and recreating the network to apply it was rejected, since a network a container uses cannot be removed and the management network must not be. Create and update share one converge: the allocation window through `PUT /v1/networks/{name}` (the document carries host parts, the operation addresses, and one conversion from the element's own subnet joins them), then interfaces, detaches before attaches. A removal is decided at plan time by `network_delete_verdict()`, the delete's own check, so a document from another host that omits this host's management network is blocked before anything runs. An interface moving between two networks in one document is refused by the second network's attach while the first still holds it, so it moves in two applies. Only empty interface lists are gated: a build container has only virtual interfaces, which the attach refuses by design (ADR-0038).
  - **The DHCP applier** (the release after 0.3.0-12) replaces `dhcp` with `dhcp_ranges`, keyed by network, and `dhcp_reservations`, keyed by MAC, both after `dhcp_servers` and `dhcp_relays`. GET /v1/dhcp and the two sections render from the same two functions (`dhcp_ranges_write_json()`, `dhcp_reservations_write_json()`). A range is created and updated by `PUT /v1/dhcp/networks/{network}` with every field the document holds, so its restart of the servers it changes, one pair member at a time, is the operation's own. A document says an unset address with null, so the PUT now takes null as "clear" for the range's start, end and router, and answers 400 for an address that does not parse; before, it ignored one and kept the old value under a 200. A range whose network the document also removes went with the network (`dhcp_forget_network()`), so its removal finds nothing left. A reservation has no update operation, so a changed one is removed and added again. The plan checks each element's shape, not what the PUT decides when it runs (a range outside its subnet, a server that cannot hear the network); a refused PUT stops the apply, naming its cause. A pool grown over a reservation the same document drops is refused at the range, since ranges apply first: the reservation is removed by its own operation first.
- **`ldap_users` will be declared, last,** with the password a secret field. Its applier needs an in-place update, since removing and recreating a user would lose the password and every app password, and an apply with a short user list must not remove the last holder of `identity:write`. Any gap there is ticketed and fixed first.
  - **The users applier** (the release after 0.3.0-13) found no gap to ticket. `PUT /v1/ldap/users/{name}` already updates in place and keeps the password when none is sent; `PUT` and `DELETE` already refuse to leave nobody holding `identity:write` (#370, #541), and a user with no password holds nothing (#720), so users an apply creates, which have no password, cannot let the last real holder go. The section follows `ldap_groups`, is keyed by name, observes `owner` and `password_set`, and declares `password` its secret. apigen requires a secret's marker to be `<field>_set`, so the read's `has_password` became `password_set` in every read, a break named in the CHANGELOG, rather than a second marker convention. The plan asks `hostauth_user_change_keeps_grantor()`, the operations' own check, for each update and removal against the record it proposes, so a document that would remove, disable or regroup the last holder is blocked before anything runs; the operation asks again when it runs. Several removals that together take every holder pass the plan one by one and are refused by the operation mid-apply, naming the user. An account a container owns (ADR-0389) is made and removed with that container, which no operation can do for it, so the plan refuses to create, change or remove one.
