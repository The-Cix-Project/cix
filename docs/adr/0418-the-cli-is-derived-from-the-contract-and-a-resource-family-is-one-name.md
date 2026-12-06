# 0418 — The CLI is derived from the contract, and a resource family is one name

## Status

Accepted by the owner on 2026-12-06. He decided the scope: *"every family + REST paths"*, plus completion *"regardless of number of arguments ... covers names and variables like a container name, or a user id"*. He chose the remaining questions the same day: the CLI is **generated** from the contract (decision 1), completion runs **in the cixctl shell only** (decision 6), and a nested name that would collide with a `{name}` collection is a **reserved word** (decision 4). Decision 3 (operation names stay) went unchallenged.

## Context

**One source of truth holds for the API, the dashboard's forms and the MCP tools. It does not hold for the CLI.**
- `apigen` generates the dashboard's request shapes (`web/api.js`) and the MCP tool table from `openapi.yaml`.
- The CLI gets only path and method defines from it. Its command tree (`cli/src/cmdtree.h`), its parsers and its usage text in `cli/src/main.c` are written by hand, and `test_clitree` checks only that the two hand copies agree.
- Measured the same day (#760): a new optional field reached the dashboard's generated form by itself. The CLI needed two parsers, two tree entries and three usage strings, and still failed a compile probe for a flag literal.

**The names grew one feature at a time.** About 30 top-level commands, and about 60 of 249 API paths, carry a hyphenated name copied from the path segment beside them:
- `hostauth-config`, `hostauth-sessions`, `hostauth-permissions`;
- `kmod-build`, `kmod-config`, `kmod-policy`, `kmod-scan`;
- `boot-console`, `boot-manager`, `boot-next`;
- `pkg-build-config`, `storage-role`, `release-key`, `signing-keys`, `catalogue-key`, `trust-anchors`.

ADR-0152 named `hostauth-sessions` flat *"since there's no other `hostauth` noun with subcommands to group alongside"*. That was true then; it is not now. The API mixes the two forms itself: `/system/hostauth-config` sits beside `/system/hostauth/sessions` and `/system/hostauth/permissions`. A single hyphenated resource (`factory-reset`, `tls-throttle`, `management-address`) is not the defect. One family split across several names is.

**Completion stops after the leading words.**
- `cli_complete_candidates()` walks the tree word by word and returns nothing at the first word that is not a subcommand: a flag, or a positional such as a container name.
- By design it completes no value, because asking the daemon on every Tab could hang the terminal. Its comment leaves that to *"a later pass that can cache"*.

## Decision

1. **The CLI's command tree is generated from the contract** (the owner's choice). The tree, its flags and its value kinds come from `apigen`, the same way the dashboard's shapes do:
   - Each operation gets a noun path and a verb (`x-cix-cli: {path, verb}` where the default does not fit).
   - Its parameters and request body become flags, with a value kind.
   - Generated: `cmdtree.h`, the usage text, the flag parsing and the JSON body.
   - Hand-written: only presentation (the line formatters) and the few commands that are not one operation (`console`, `login`, `deployment commit --wait`).
   - Staged: first the tree and its metadata are generated and the hand dispatch is gated against them; then the parsers are replaced family by family.

2. **A resource family is one name, in the API and the CLI alike.** The rule a gate can decide:
   - Where two or more resources share a leading word, or the word is itself a resource, they nest under it: `/system/hostauth/config`, `cixctl hostauth config show`.
   - A single resource keeps its hyphenated name.
   - A nested literal may never sit where the parent already takes a `{name}`: `/storage/{name}` already exists, so storage roles cannot become `/storage/roles`. Such a family takes its own plural noun instead (`/storage-roles` stays, `/schedule-actions` stays).
   - `test_clitree` and `test_apigen` refuse a new split family.

3. **Operation names stay as they are** (owner to accept). They are the MCP tool names the site's agents call, and the host-auth guards match on one (`putHostauthConfig`, ADR-0411/0412). So the move changes paths and commands, not tool names.

4. **The table** (draft, accepted with this ADR, then nothing moves without it):

   | Today | Becomes |
   |---|---|
   | `/system/hostauth-config` | `/system/hostauth/config` |
   | `/system/kmod-build`, `-config`, `-config/{name}`, `-policy`, `-scan` | `/system/kmod/build`, `/config`, `/config/{name}`, `/policy`, `/scan` |
   | `/system/boot-console`, `-manager`, `-next` | `/system/boot/console`, `/manager`, `/next` |
   | `/system/data-storage`, `log-storage`, `rebuildable-storage` (each with `/migrate`) | `/system/storage/data`, `/log`, `/rebuildable` (each with `/migrate`) |
   | `/system/release-key`, `catalogue-key`, `signing-keys` | `/system/keys/release`, `/catalogue`, `/signing` |
   | `/system/kernel-policy`, `/refresh` | `/system/kernel/policy`, `/refresh` |
   | `/system/backup-config`, `/status`, `/snapshot-now` | `/system/backup/config`, `/status`, `/snapshot-now` (beside `/system/backup`) |
   | `/pkg/source-catalogue`, `source-ownership`, `source-policy` | `/pkg/sources/catalogue`, `/ownership`, `/policy`, beside `/pkg/sources` (whose names are `{name}`, so these must not collide; resolved by a reserved-name check) |
   | `/pkg/recipe-commit`, `recipe-revise` | `/pkg/recipes/commit`, `/revise` (same check) |
   | CLI `hostauth-*`, `kmod-*`, `boot-*`, `storage-role`, `*-key`, `pkg-build-config`, … | `cixctl <family> <member> <verb>`, generated from the table above |

   The rows marked "same check" nest, by the owner's choice: `catalogue`, `ownership`, `policy`, `commit` and `revise` become reserved names, so a source or recipe with one of those names is refused at creation, and `apigen` refuses a nested literal that a sibling `{name}` path could also match unless the word is in that collection's reserved list.

5. **Completion works at every position.**
   - Already-typed words are consumed by the same generated grammar the parser uses, never stopped at.
   - Subcommands, flags and flag values complete. A value of a known kind (container, image, network, user, group, package, deployment, schedule, disk) completes from a short-lived cache, filled by one read with a short timeout, reusing the saved session and never logging in.
   - A value of a secret kind never completes.
   - Unreachable or slow means no candidates, never a hang.

6. **Completion runs in the interactive `cixctl` shell** (the owner's choice). No bash or zsh script is shipped.

7. **No aliases, one release.** Old paths answer 404 with the new path named. Old commands print the new command and exit 2.
   - An open dashboard tab does not reload itself: it records the version it loaded (`loadedVersion` in `web/app.js`) and shows the running one in a status-bar button that reloads on click. A tab left open across the release calls the old paths until reloaded, so the release makes a version mismatch reload the tab on its own, or say so plainly in the status bar.
   - The site's tools call operations through the gateway, so they are unaffected; the one runbook line naming a command is the site's to update.
   - The table goes to the site's engineer before the release.

## Consequences

- One contract edit adds a command, its flags, its usage, its completion, its form and its tool. The #760 shape cannot recur.
- **Cost:** the generator, the regroup, and every test and document that spells a path. Several hundred lines across tests and guides, and three to five compile-probe cycles. Staged over a few releases: decision 1 first, then decision 4 as contract edits.

## Alternatives considered

- **Regroup the hand-written CLI and keep it hand-kept.** It leaves the second source of truth, and the next field repeats #760.
- **Keep both names for a release.** Ruled out by the owner's no-backward-compatibility direction; aliases are how a split survives.
- **Rename the operations too.** It would change every MCP tool name the site's agents use, for no gain the paths do not already give.
