# 0418 — The CLI is derived from the contract, and a resource family is one name

## Status

Accepted by the owner on 2026-12-06, the table in decision 4 included, after the site's engineer found no site tool calling a moving path directly (only MCP tool names, which do not change). He decided the scope: *"every family + REST paths"*, plus completion *"regardless of number of arguments ... covers names and variables like a container name, or a user id"*. He chose the remaining questions the same day: the CLI is **generated** from the contract (decision 1), completion runs **in the cixctl shell only** (decision 6), and a nested name that would collide with a `{name}` collection is a **reserved word** (decision 4). Decision 3 (operation names stay) went unchallenged.

[ADR-0422](0422-a-cli-flag-is-a-field-name-and-a-command-is-the-default-rule.md) completes decision 1 (how a flag is spelled) and, by the owner's choice of 2026-12-07, drops the table of old CLI spellings: an old command is simply unknown, and `CLI_RENAMED` was removed in 0.2.57-773.

## Context

**One source of truth holds for the API, the dashboard's forms and the MCP tools. It does not hold for the CLI.**
- `apigen` generates the dashboard's request shapes (`web/api.js`) and the MCP tool table from `openapi.yaml`.
- The CLI gets only path and method defines from it. Its command tree (`cli/src/cmdtree.h`), its parsers and its usage text in `cli/src/main.c` are written by hand, and `test_clitree` checks only that the two hand copies agree.
- Measured the same day (#760): a new optional field reached the dashboard's generated form by itself. The CLI needed two parsers, two tree entries and three usage strings, and still failed a compile probe for a flag literal.

**The names grew one feature at a time.** About 30 top-level commands, and 65 of 249 API paths, carry a hyphenated name copied from the path segment beside them:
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
   - Hand-written: presentation (the line formatters) and commands that are not one operation (`console`, `login`, `deployment commit --wait`). Counted on 2026-12-06 by a text scan of `cli/src/main.c`: 50 of 332 `cmd_` functions make more than one request (dispatchers included, so an upper bound), 8 flags are `--wait` and 11 are `--file=`. Each is a hand-written body behind a generated parser, so its flags still come from the contract.
   - Staged: first the tree and its metadata are generated and the hand dispatch is gated against them; then the parsers are replaced family by family.

2. **A resource family is one name, in the API and the CLI alike.** The rule is mechanical, so a gate can apply it:
   - Take a path's first hyphenated literal segment, and its leading word `w` (`hostauth` in `hostauth-config`).
   - If at least two siblings under the same parent are `w`, `w` + `s`, or start with `w-`, the segment nests: `w-rest` becomes `<w or its sibling collection>/rest`. So `/system/hostauth-config` becomes `/system/hostauth/config`, and `/pkg/source-policy` becomes `/pkg/sources/policy`.
   - Otherwise the hyphenated name stays (`/system/factory-reset`, `/system/release-key`).
   - Grouping is by the leading word only. A trailing word (`*-storage`, `*-key`) never groups, because the rule must reproduce the table with no judgement.
   - Where the parent also takes a `{name}`, the nested word becomes a **reserved name** of that collection, refused at creation (the owner's choice).
   - `test_apigen` applies the rule to the whole contract and refuses a path it would move, so no new split family can be added. `test_clitree` does the same for the generated CLI.

3. **Operation names stay as they are** (the owner did not object; confirmed with the site's engineer before the release). They are the MCP tool names the site's agents call, and the host-auth guards match on one (`putHostauthConfig`, ADR-0411/0412). So the move changes paths and commands, not tool names.

4. **The table.** Produced by applying rule 2 to the 249 paths in the contract on 2026-12-06: 65 paths have a hyphenated segment, 31 move and 34 stay. It is checked against the contract again at implementation, and nothing moves that the rule does not move.

   **Moves:**

   | Today | Becomes | Reserved name |
   |---|---|---|
   | `/pkg/build-logs` | `/pkg/build/logs` | |
   | `/pkg/build-logs/{file}` | `/pkg/build/logs/{file}` | |
   | `/pkg/cache-config` | `/pkg/cache/config` | |
   | `/pkg/install-queue` | `/pkg/install/queue` | |
   | `/pkg/install-queue/{image}/{name}` | `/pkg/install/queue/{image}/{name}` | |
   | `/pkg/recipe-commit` | `/pkg/recipes/commit` | commit |
   | `/pkg/recipe-revise` | `/pkg/recipes/revise` | revise |
   | `/pkg/source-catalogue` | `/pkg/sources/catalogue` | catalogue |
   | `/pkg/source-ownership` | `/pkg/sources/ownership` | ownership |
   | `/pkg/source-policy` | `/pkg/sources/policy` | policy |
   | `/schedule-actions` | `/schedules/actions` | actions |
   | `/storage-roles` | `/storage/roles` | roles |
   | `/storage-roles/{name}` | `/storage/roles/{name}` | roles |
   | `/storage/{name}/partition-table` | `/storage/{name}/partitions/table` | table |
   | `/system/backup-config` | `/system/backup/config` | |
   | `/system/backup-config/snapshot-now` | `/system/backup/config/snapshot-now` | |
   | `/system/backup-config/status` | `/system/backup/config/status` | |
   | `/system/boot-console` | `/system/boot/console` | |
   | `/system/boot-manager` | `/system/boot/manager` | |
   | `/system/boot-next` | `/system/boot/next` | |
   | `/system/data-dir` | `/system/data/dir` | |
   | `/system/data-storage` | `/system/data/storage` | |
   | `/system/data-storage/migrate` | `/system/data/storage/migrate` | |
   | `/system/hostauth-config` | `/system/hostauth/config` | |
   | `/system/kmod-build` | `/system/kmod/build` | build |
   | `/system/kmod-config` | `/system/kmod/config` | config |
   | `/system/kmod-config/{name}` | `/system/kmod/config/{name}` | config |
   | `/system/kmod-policy` | `/system/kmod/policy` | policy |
   | `/system/kmod-scan` | `/system/kmod/scan` | scan |
   | `/system/log-storage` | `/system/logs/storage` | |
   | `/system/log-storage/migrate` | `/system/logs/storage/migrate` | |

   Reserved names, checked on the box the same day and used by nothing: `commit` and `revise` (recipes), `catalogue`, `ownership` and `policy` (sources), `actions` (schedules), `roles` (disks, which are kernel names anyway), and `build`, `config`, `policy` and `scan` (kernel modules). `table` is reserved beside `/storage/{name}/partitions/{partition_name}`, whose names are kernel partition names (`sda1`), so no partition can be called that.

   **Stay** (no sibling shares the leading word): `/images/{name}/apply-recipe`, `/ldap/users/{name}/app-passwords` (and `/{app}`), `/pkg/bad-versions` (and its child), `/pkg/trusted-origins`, `/pkg/update-all`, `/pkg/{name}/source-policy`, `/pkg/{name}/upstream-keys` (and `/{fingerprint}`), `/storage/{name}/free-space`, `/system/catalogue-key`, `/system/control-plane-reservation`, `/system/daemon-config`, `/system/factory-reset`, `/system/kernel-policy` (and `/refresh`), `/system/management-address`, `/system/pipeline-config`, `/system/pkg-build-config`, `/system/rebuildable-storage` (and `/migrate`), `/system/release-key`, `/system/rolling-config`, `/system/server-health` (and its child), `/system/signing-keys`, `/system/tls-throttle` (and `/status`), `/system/trust-anchors` (and `/{fingerprint}`), `/system/volume-backup-config`, `/whoami/app-passwords` (and `/{app}`).

   The CLI follows the same table: `cixctl hostauth config`, `cixctl kmod build`, `cixctl boot next`, `cixctl schedules actions`, and so on, generated from it.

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
