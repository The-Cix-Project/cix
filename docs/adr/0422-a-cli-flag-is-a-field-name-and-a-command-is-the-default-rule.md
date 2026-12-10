# 0422 — A CLI flag is a field name, and a command is the default rule's name

## Status

Accepted on 2026-12-07 by the owner. Asked how a generated flag should be spelled, the owner chose **field names only** over mechanical idioms (`--x`/`--no-x`, repeated singular flags) and over keeping today's spellings through per-field hints. Asked which name wins where the contract's default command name differs from today's, the owner chose **adopt the contract's default**.

Decisions 3 and 4 below (where a value can come from, and how a secret is given) follow from the first answer. They were stated to the owner the same day, not chosen by them. This ADR completes [ADR-0418](0418-the-cli-is-derived-from-the-contract-and-a-resource-family-is-one-name.md) decision 1, which said the CLI's flags come from the contract but not how they are spelled.

## Context

ADR-0418's first stage generated each operation's command words and path-parameter kinds (`build/generated/cli_ops.h`), and its move release (0.2.57-768) made every family one name. The CLI's tree, flags, parsers and usage text are still hand-written. Measured on 2026-12-07 against 0.2.57-771's cixctl, with `cixctl __complete` walking the tree and the generated `web/api.js` request schemas:

- **Command names.** 110 of the 355 operations the CLI exposes are not a command under their generated words. Examples: the contract's default gives `health show` where cixctl has `health`, and `container add` where it has `container run`.
- **Missing flags.** 50 existing commands have 172 request fields or query parameters with no flag of that name. Some are positionals or `--file=` bodies. Some are real gaps: `hostauth config set` cannot set `owner_users` or `protected_groups`, and `daemon-config set` cannot set `userns_default`.
- **Unmatched flags.** 51 existing commands have 141 flags that name no field:
  - idioms, such as `--enable-http`/`--disable-http` for `http_enabled`, or a repeated `--nameserver=` for `nameservers`;
  - client behaviour, such as `--wait` and `--file=`.

A hand-kept spelling is the second source of truth ADR-0418 exists to remove. The 172 unreachable fields show the cost: a field the CLI does not spell is a field an operator cannot set from it.

## Decision

1. **A flag is a field name.** Each query parameter and each top-level request-body property of an operation is a flag, spelled `--` plus the name with `_` written as `-` (`http_enabled` is `--http-enabled=VALUE`). There are no other spellings: no negated form, no singular form, no per-field hint. A path parameter is a positional, in path order.

2. **A value is written by its schema type:**
   - a string, integer or number as it is;
   - a boolean as `true` or `false`;
   - an array of scalars comma-separated;
   - an object, or an array of objects, as JSON.

   cixctl checks the type, the enum and a required field before it sends anything, and a usage error names the field.

3. **Any value may come from a file or stdin.** `@PATH` reads the value from the file at PATH, and `-` reads it from stdin, once per command. This is how a recipe's `content` or a container's `services` is given. It replaces `--file=` as a flag, because `--file=` named no field.

4. **A secret is never typed on the command line.** A field the contract marks as a secret takes `@PATH` or `-` only, and a literal value is a usage error. A command line is kept in shell history and is readable in `/proc` by anyone on the host. A secret string is marked `format: password`. A structured secret, which no string format can mark, is marked `x-cix-secret: true`: deployment apply's `secrets` map and a restore's `deployment_secrets` file. `apigen` fails the build on a request field whose name ends in a secret word (`password`, `passphrase`, `token`, `secret`, `secrets`, `private_key`, `key_pem`) unless it is marked. On 2026-12-07 that rule found the two structured secrets, and 12 fields are marked.

5. **A command is the default rule's words.** The words come from ADR-0418's rule in `apigen`. `x-cix-cli` stays only where the rule gives no usable name and an override is already in the contract. A new override needs a reason the rule cannot express, and it is reviewed like any contract change.

6. **The old spelling stops.** There are no aliases and no table of old spellings: an old command or flag is an unknown command or flag (exit 2), and `cixctl help` shows the tree that exists. The owner on 2026-12-07: *"No need for us to provide compatibility with wrong names and commands, right? Cut and move on..."*. This also removed ADR-0418's `CLI_RENAMED` table from cixctl, and the practice of handing the site's engineer a table before a release.

7. **One executor; presentation stays by hand.**
   - Each generated row carries the operation's words, method, path, positionals and typed flags. One function parses argv against the row, builds the query and body, and sends the request.
   - The output is printed by a formatter chosen by operation id, which is today's line formatting. With no formatter, the JSON is printed.
   - A command that is more than one request keeps a hand-written body behind the generated parser: `console`, `login`, and waiting for a job. Client options are not fields and keep their names: `--host=`, `--port=`, `--json`, `--wait`.

8. **A flag's value completes when the contract says what it names.** A field whose values name members of a collection declares the operation that lists them (`x-cix-kind`), the same kind a path parameter already has. A secret never completes.

9. **The end state is gated.**
   - `cmdtree.h` is generated.
   - `test_clitree` checks that every generated command is dispatched and that no hand-written family list remains.
   - `test_apigen` refuses an operation the CLI exposes whose fields cannot be written by decision 2.

## Consequences

- **Every field an operator can send through the API can be sent from cixctl,** and a new field reaches cixctl with no hand edit. That is the failure ADR-0418 opened with (#760).
- **Many commands and flags change spelling,** and scripts and runbooks change with them. An old spelling fails with exit 2 as unknown, so the change is visible, never silent.
- **Flags get longer and less idiomatic** (`--http-enabled=false` instead of `--disable-http`). The owner chose uniformity over idiom.
- **Staged:**
  1. apigen emits the full rows, and the executor runs alongside the hand tree. Nothing user-visible changes.
  2. Families move to the executor, a few per release.
  3. Value kinds and completion.

  Each stage is a compile probe and a release.

## Alternatives considered

- **Mechanical idioms** (`--x`/`--no-x`, a repeated singular flag for an array, `--file=` for `content`). Closer to today's CLI, but every idiom is a second spelling a reader has to know. Not chosen.
- **Keep today's spellings through per-field hints.** No user-visible change, but about 140 hints would keep a hand-written vocabulary inside the contract. Not chosen.
- **Secrets as literal flags.** Uniform with decision 1, but a password in shell history and `/proc` is not acceptable for any spelling rule.

## Implementation note (2026-12-07, stage 1)

Stage 1 (0.2.57-773) emits the typed flags and the executor, and nothing runs through it yet. Two findings from the generated rows:

- **Six operations have a body that is not a set of typed fields:** an open map (`sysctl set`, `container sysctls`, `container update`), a `oneOf` (`container network add`), or the section document (`config apply`, `config diff`). `apigen` marks them `body_by_hand`, and they keep a hand-written body under decision 7. The executor refuses them rather than sending `{}`.
- **A secret can sit inside an object flag.** A flag whose JSON value is a schema holding a secret field is marked secret too. None exists today beyond `secrets` itself, and the rule keeps one from arriving as literal JSON.

An array flag also takes JSON (`[...]`), for an item a comma list cannot carry. A value read from a file keeps its bytes, except that a secret, an integer, a number or a boolean drops one trailing newline.

## Amendment (2026-12-07): no rename table

Decision 6 first read: *"An old command or flag exits 2 and names the new one, from one table generated by comparing the two trees at the release that changes them. The site's engineer gets that table before the release."* The owner reversed it the same day, before any family had moved: *"No need for us to provide compatibility with wrong names and commands, right? Cut and move on..."*. Decision 6 now says an old spelling is simply unknown. 0.2.57-773 removed ADR-0418's `CLI_RENAMED` table with it.

## Implementation note (2026-12-07, stage 2 begins)

The first families moved in 0.2.57-774: `control-plane-reservation`, `kernel-policy`, `ksm`, `mcp`, `modeswitch` (was `modeswitch-policy`), `tls-throttle`, `wireless` and `zswap`. `cli/src/genfamilies.h` is the one predicate dispatch, help and completion ask, and it shrinks to nothing as the rest move. A moved family's completion is `CLI_GEN_TREE`, which `apigen` emits in `cmdtree.h`'s node shape so the one walker reads both; its help is the rows' synopses and summaries.

Moving them found two rule gaps, both fixed in `apigen`:
- **Two operations had the same words.** GET and PUT on an action-shaped path (`/images/{name}/policy`, `/containers/{name}/files`) both dropped their verb. An action word after a parameter is now the verb only when no other method shares the path. Three overrides made the same collision (`pkg source own`, `pkg recipe commit`, `pkg build logs`) and were removed for the default words.
- **`apigen` refuses two operations with the same words.** A positional where another command has a literal word (`storage format NAME` beside `storage format status`) is not refused: the longest run of literal words wins, as the hand tree resolved it.

## Implementation note (2026-12-07, stage 2 second batch)

0.2.57-775 moves `daemon-config`, `management-address`, `pkg-build-config`, `process`, `resolv`, `rolling-config` and `time`. Auditing the candidates found one more rule gap: the default rule gives a POST a verb only on a collection or an item, so a POST on a singleton path is named by the path alone (`swap`, `routes`, `iso`, `pki ca`). Where the final word is an action (`reboot`, `sync`) that is right; where it is a noun, the family's own name would run the POST. `swap` and `routes` stay hand-written until the rule tells the two apart (#790).

## Implementation note (2026-12-07, stage 2 third batch)

0.2.57-776 tightens the gates before more families move: `test_clitree` refuses a generated family's row in the CLI reference (9a) and holds `CLI_OP_PRESENT` to the generated operations both ways (9b). The same release moves `ntp` and `syslog`. Reading their help found that apigen held a summary in 256 bytes and cut 37 of them, in `cixctl help` and in every MCP tool description; a summary is now refused when too long, never cut.
