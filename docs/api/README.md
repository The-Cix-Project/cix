# Cix Host API

[`openapi.yaml`](openapi.yaml) (OpenAPI 3.0) is the **authoritative** contract — every field, schema, and status code is defined there, not here. This page is a human-friendly index into it, per the project's API-First Mandate: the REST daemon (`daemon/`, binary `cixd`) is the only process with direct access to the container runtime, and everything else (CLI, web dashboard) is built by reading this contract, never the daemon's source.

Default base URL: `http://127.0.0.1/v1` (port 80, loopback-only by default; see `daemon/src/main.c`'s `--bind`/`--port` flags).

## Endpoints at a glance

| Method | Path | Purpose |
|---|---|---|
| GET | `/health` | Liveness check -- minimal, low-latency, no build/slot identity; carries `auth_gating_active` (#370) |
| GET | `/config` | The whole running configuration as one ordered, redacted document (ADR-0206) |
| POST | `/config` | Apply a configuration document to this host (ADR-0292) |
| POST | `/config/diff` | What a configuration document would change, changing nothing |
| POST | `/login` | Authenticate, get a session token (ADR-0144) -- `public`, needs no session |
| POST | `/logout` | Invalidate the current session (idempotent, `public`) |
| GET | `/events` | The box's announcements, live, as a WebSocket: which reads changed, never their content, filtered to what the session may read (ADR-0339) -- `authenticated`, the session rides as the `cix.bearer.<token>` subprotocol |
| GET | `/events/status` | The box's boot epoch and the generation of every read it announces when it changes (ADR-0339) -- `authenticated`, `derived` because it changes on every announcement |
| POST | `/events/verify` | Check every announcement now: re-run each parameterless announced read in a helper child (ADR-0376) and list any whose answer changed while its generation did not -- drift, a change nothing announced (ADR-0339) -- `system:write` |
| GET | `/whoami` | Is the caller's own bearer token currently authenticated, and its permissions -- `public`, never consumes a single-use session (ADR-0164) |
| GET, POST | `/whoami/app-passwords` | The same, for the session's own user -- needs a login session, not an app password (#543) |
| DELETE | `/whoami/app-passwords/{app}` | Revoke one of your own |
| GET | `/system/hostauth/config` | Current admin-group list, session idle timeout, live-LDAP backend config |
| PUT | `/system/hostauth/config` | Replace host-auth config (full replacement of admin_groups/idle_timeout_seconds; ldap_* fields optional, including `ldap_tls` for the daemon's own bind) |
| GET | `/system/hostauth/sessions` | Every active session (username, expires-in, login time, source address) -- never a raw token, before or after issuance (ADR-0152) |
| DELETE | `/system/hostauth/sessions/{username}` | Revoke every active session for that user -- "log out everywhere" |
| GET | `/system/hostauth/permissions` | The permission vocabulary, and which permissions each group holds (ADR-0317) |
| PUT | `/system/hostauth/permissions/{group}` | Replace one group's permissions; `[]` removes its entry. Refused (409) if it would leave nobody holding `identity:write` |
| DELETE | `/system/hostauth/permissions/{group}` | Remove one group's entry, under the same refusal |
| GET | `/system/boot` | Build version/time, A/B slot, kernel version (`uname`), which device backs each of the platform's five partitions this boot, and the `cix-root` version the running root was sealed from with any version that failed to deploy (ADR-0379) |
| GET | `/system/stalls` | Times the control plane stopped going round its own loop, recorded by a watchdog process (issue #100) — each record names the daemon's own child processes and what each was doing, so a `wchan` of `do_wait` says *which* wait (issue #399) |
| GET | `/system/data/dir` | What lives in the daemon's data directory and who owns it (#249): one entry per name, its allocated bytes, the placement that owns it, and whether that owner still lives there (`in_use`) or moved to `live_path` and left the tree behind. Separately mounted subtrees are not walked. `?entry=NAME` lists one level down: a child of `containers` says whether that container is still defined, and `.discard` is the delete queue's trash. Made in a helper child while the request waits |
| GET | `/system/kernel-policy` | Which kernel line this box tracks, what that channel currently points at, and how far behind the running kernel is (issue #65) |
| PUT | `/system/kernel-policy` | Set the channel — `pinned` / `longterm` / `stable` / `mainline` |
| POST | `/system/kernel-policy/refresh` | Re-ask kernel.org what each channel is at (202; the fetch is async) |
| GET | `/system/boot/console` | The installed system's own boot console parameters, and what each loader entry currently carries (issue #24) |
| PUT | `/system/boot/console` | Set them — rewrites the loader entries on the ESP, effective next boot |
| GET | `/system/esp` | The ESP's boot configuration — `loader.conf`'s default **pattern**, every loader entry, and `selected_entry`: which one the firmware will actually boot next (issue #128) |
| PUT | `/system/esp` | Set the default pattern and/or timeout. A default matching no entry is refused, not warned about |
| DELETE | `/system/esp/entries/{name}` | Remove one stale loader entry; refuses the last remaining entry for the running slot |
| GET | `/system/control-plane-reservation` | How much of the machine is held back for the daemon itself (issue #86) |
| PUT | `/system/control-plane-reservation` | Set it — applied to the live workload cgroup immediately |
| POST | `/system/factory-reset` | Return the box to its just-installed state and reboot — destroys everything including volumes (issue #63) |
| POST | `/system/shutdown` | Stop `cixd`; powers off the host too when running as real PID 1 |
| POST | `/system/reboot` | Stop `cixd`; restarts the host too when running as real PID 1 |
| POST | `/system/update` | Write a fresh control-plane squashfs and/or a fresh kernel onto this daemon's own inactive A/B slot |
| GET | `/system/assembly` | What control-plane assembly is doing right now (issue #182, ADR-0230): `waiting_for` names what an asked-for assembly waits on in the cix-root image, `refused` why it will not start, and `root_image_version` the cix-root version the last one sealed (ADR-0371 phase 3a) |
| POST | `/system/assembly` | Assemble a control-plane root now — the same assembly the host roll asks for (issue #308). The root is the cix-root image's current version, sealed by its own `usr/libexec/cix/mkbootroot`, so this may first install the kernel hostbuild's `kernel-modules` into cix-root; `409` when cix-root or that mkbootroot is missing (ADR-0371, ADR-0380) |
| GET | `/system/boot/next` | What is armed to boot next, if anything |
| POST | `/system/boot/next` | Boot a slot **once**, then revert to normal selection (#154) |
| — | container `userns` field | User namespaces by default; opt-out per container or platform-wide (ADR-0207) |
| DELETE | `/system/boot/next` | Disarm |
| GET | `/system/boot/manager` | The ESP's installed boot manager binary -- size, sha256, whether a backup exists (#469) |
| POST | `/system/boot/manager` | Replace it -- the one file both A/B slots share, with no per-slot fallback |
| GET | `/system/backup` | Bundle platform configuration state (container defs, networks, DNS, package state, site config) |
| POST | `/system/restore` | Write a previously-backed-up bundle back to its real state files |
| GET | `/system/backup/config` | Which disk (if any) automatic backup snapshots write to and whether enabled; when is the `system.backup` schedule (ADR-0257) |
| PUT | `/system/backup/config` | Update backup-snapshot config (only the fields given are changed) |
| GET | `/system/backup/config/status` | Outcome of the most recent backup-snapshot attempt, its last success, and whether and when the `system.backup` schedule runs (ADR-0426); enabling a backup creates that schedule when none exists |
| POST | `/system/backup/config/snapshot-now` | Write a backup snapshot to the configured disk right now |
| GET | `/system/site` | This install's declared identity (`instance_name`/`site_name`/`domain_suffix`) |
| PUT | `/system/site` | Set this install's site identity |
| GET | `/system/daemon-config` | cixd's own listen port and HTTP/HTTPS exposure |
| PUT | `/system/daemon-config` | Live-reconfigure the listen port or HTTP/HTTPS listeners -- no restart |
| GET | `/system/management-address` | The single off-box address cixd answers on -- configured intent and bound reality |
| PUT | `/system/management-address` | Set the off-box address (network derived from it) -- live, and across reboots |
| DELETE | `/system/management-address` | Reset to loopback-only -- unbind the off-box address |
| POST | `/system/interfaces/{name}/flap` | Flap a host NIC (down then up) to recover a stuck link -- flap-only, so an interface can never be left down |
| GET | `/system/iso` | Status of the most recent server-side installer ISO build, including `iso_bytes` — the size was absent, which is how an installer grew from 71.7 MiB to 217.9 MiB with nobody counting |
| POST | `/system/iso` | Assemble a fresh installer ISO server-side, non-blocking — the media carries a package seed so a fresh box can bootstrap without a network ([ADR-0229](../adr/0229-installer-media-carries-a-package-seed.md)) |
| GET | `/system/signing-keys` | Whether this host holds a Secure Boot signing key pair, and which identity |
| PUT | `/system/signing-keys` | Install an operator-supplied signing key pair (two PEM blocks) |
| DELETE | `/system/signing-keys` | Remove this host's signing key pair |
| GET | `/system/trust-anchors` | The CAs the operator registered for this host's HTTPS fetches, beside the public roots ([ADR-0350](../adr/0350-a-host-trusts-its-operators-ca-by-registration.md)) |
| POST | `/system/trust-anchors` | Register one CA certificate (PEM); takes effect for the next fetch |
| DELETE | `/system/trust-anchors/{fingerprint}` | Remove a registered CA |
| GET | `/system/release-key` | Whether this host holds an Ed25519 release-signing key, and its publishable public half |
| PUT | `/system/release-key` | Install the operator's Ed25519 release key (one PEM block) |
| DELETE | `/system/release-key` | Remove this host's release key |
| GET | `/system/catalogue-key` | Whether this host holds an Ed25519 catalogue-signing key (ADR-0324 step C), and its public half |
| PUT | `/system/catalogue-key` | Install it: this host then signs the recipe index of every source it may write |
| DELETE | `/system/catalogue-key` | Remove it; indexes already signed stay valid |
| POST | `/system/iso/publish` | Publish the finished installer ISO and its signature to the artifact cache |
| GET | `/system/iso/published` | Installer ISOs this host has published, newest first — a log of what left the box, separate from `/system/iso`'s snapshot of what is on it ([ADR-0272](../adr/0272-a-pipeline-run-is-a-log-entry-not-join-state.md)'s split, same as `/pipeline` vs `/pipeline/runs`). One entry per (ISO, repository), written when that repository has taken both the signature and the image |
| GET | `/system/routes` | The box's own real kernel IPv4 routing table, and the routes it keeps (`saved`, ADR-0387) |
| POST | `/system/routes` | Add a real kernel route; it is kept and put back at every start, retried until its gateway is reachable (ADR-0387) |
| DELETE | `/system/routes` | Remove a real kernel route, and forget it |
| GET | `/system/swap` | Whether a host swap file is currently enabled, and its size |
| POST | `/system/swap` | Enable a host swap file at a given size |
| DELETE | `/system/swap` | Disable and remove the host swap file |
| GET | `/system/ksm` | Samepage merging: configured intent, what the kernel reports, and how many pages it actually saved (issue #50) |
| PUT | `/system/ksm` | Turn the scanner on or off and set how hard it scans -- partial update, applied and persisted |
| GET | `/system/zswap` | The compressed swap cache: configured intent, what the kernel actually has, and which compressors it was built with (issue #51) |
| PUT | `/system/zswap` | Configure it -- partial update, applied to the running kernel and persisted |
| GET | `/system/wireless` | The host's wireless regulatory domain: the configured country, the domain the kernel has, and each radio's own (ADR-0354) |
| PUT | `/system/wireless` | Set the country, or `null` to return to the world domain -- persisted, and sent to the kernel now and at every start |
| GET | `/system/mcp` | Whether cixd serves its API to MCP clients as tools ([ADR-0368](../adr/0368-cixd-serves-the-api-as-mcp-tools.md)); off until an operator turns it on |
| PUT | `/system/mcp` | Turn the MCP service on or off, `{"enabled": bool}` -- persisted, and in force at once |
| POST | `/mcp` | The MCP gateway: one JSON-RPC 2.0 message, answered with the operations marked `x-cix-mcp: tool` as tools, under the caller's own permissions; needs `mcp:call`, 503 while the service is off |
| GET | `/system/kmsg` | Tail the kernel ring buffer directly (`tail` filter) -- dmesg for a host with no shell |
| GET | `/system/logs` | Query the consolidated log store (`source`/`level`/`container`/`regex`/`since`/`tail` filters) |
| GET | `/system/logs/config` | The consolidated log store's size cap |
| PUT | `/system/logs/config` | Set the log store's size cap |
| GET | `/system/stats` | Host-wide load/CPU/memory/disk/network snapshot |
| GET | `/system/server-health` | Health of every registered LDAP/DNS/NTP/syslog server (issue #81) |
| PUT | `/system/server-health/{kind}/{container}` | Drain or undrain one -- the operator override, persisted |
| GET | `/system/processes` | Every real process on the box, correlated to a container if any |
| DELETE | `/system/processes/{pid}` | Kill a process -- real, immediate SIGKILL |
| GET | `/system/ping` | Poll the current/last ICMP ping job |
| POST | `/system/ping` | Start a real ICMP echo against an IPv4 address |
| GET | `/system/resolv` | The host's own outbound DNS resolver config |
| PUT | `/system/resolv` | Replace it -- takes effect immediately, no reboot |
| GET | `/system/sysctl` | Every sysctl this daemon currently persists/manages |
| GET | `/system/sysctl/{key}` | Live current value of one host-level sysctl (persisted or not) |
| PUT | `/system/sysctl/{key}` | Write one host-level sysctl, live; persists by default |
| DELETE | `/system/sysctl/{key}` | Stop reapplying at boot; never touches the live value |
| GET | `/system/kmod` | Every currently-loaded kernel module (live `/proc/modules`) |
| GET | `/system/kmod/{name}` | Real `modinfo` for a built/available module, whether loaded or not |
| POST | `/system/kmod/{name}` | Load it (real `modprobe`, in the module queue); a name may be an alias; options fall back to its own persisted default |
| DELETE | `/system/kmod/{name}` | Unload it (real `modprobe -r`) |
| GET | `/system/kmod/config` | Every module with persisted default options and/or boot autoload |
| PUT | `/system/kmod/config/{name}` | Set default options and/or autoload; only fields given are touched |
| DELETE | `/system/kmod/config/{name}` | Clear a module's persisted config; never touches whether it's loaded |
| GET | `/system/kmod/policy` | The policy every module load is decided by: autoload, blacklist, allowlist (ADR-0348) |
| PUT | `/system/kmod/policy` | Change it; each field given replaces that field. Blacklisting never unloads |
| GET | `/system/kmod/scan` | The last sweep's report: every modalias, its module, what happened |
| POST | `/system/kmod/scan` | Queue a sweep of the devices present now; `202`, the report replaces the GET when it finishes |
| POST | `/system/kmod/build` | Rebuild the kernel with extra in-tree `=m` modules; poll via `/pkg/hostbuild/kernel` |
| GET | `/system/rolling-config` | The rolling-restart jitter window (`jitter_window_seconds`) and the rollback window (`rollback_window_seconds`, ADR-0323) |
| PUT | `/system/rolling-config` | Set either or both: `jitter_window_seconds` 0-3600 (0 restarts immediately), `rollback_window_seconds` 10-3600, how long a rolled container has to be ready before it goes back to the version it ran. A 400 changes neither |
| GET | `/system/pkg-build-config` | The configured pkg install/hostbuild concurrency ceiling (`max_concurrent_jobs`), the shared build memory/CPU budget (`memory_max`/`cpu_max`, ADR-0165, one parent cgroup per #85), the most a recipe's declared `resources { memory }` may raise it to (`memory_max_ceiling`, cix#558) and what the build parent has right now (`memory_max_effective`), plus `active_jobs`/`active_job_names` showing what currently holds those slots |
| PUT | `/system/pkg-build-config` | Partial update -- only the fields given are changed; `max_concurrent_jobs` 1-10 (lowering it doesn't disrupt jobs already in flight); `memory_max`/`cpu_max` reach the build parent at the next build start, 0/null means unlimited; `memory_max_ceiling` may not be below `memory_max` and is validated with it as a pair, so raising `memory_max` past the ceiling needs both in one request. A build declaring more than the ceiling is refused before it starts, naming both numbers |
| GET | `/system/tls-throttle` | Per-source-IP throttling config for repeated failed HTTPS handshakes and failed authentication (#547) |
| PUT | `/system/tls-throttle` | Partially update it -- fields omitted are left unchanged |
| GET | `/system/tls-throttle/status` | Every source currently tracked for failed handshakes, live |
| GET | `/system/ntp` | Upstream NTP server address list used to sync the host clock |
| PUT | `/system/ntp` | Replace it |
| GET | `/system/ntp/status` | Outcome of the most recent sync attempt |
| POST | `/system/ntp/sync` | Trigger a sync attempt now, rather than waiting for the next hourly automatic one |
| GET | `/system/time` | The host's current date/time |
| PUT | `/system/time` | Manually set the host clock (`clock_settime()`, immediate, no reboot) |
| GET | `/ntp/servers` | List all registered NTP server bindings |
| POST | `/ntp/servers` | Register a running container as an available internal NTP time source |
| DELETE | `/ntp/servers/{container}` | Unregister an NTP server binding |
| GET | `/syslog/targets` | List all registered syslog forward targets |
| POST | `/syslog/targets` | Register a running container as an optional syslog forward target |
| DELETE | `/syslog/targets/{container}` | Unregister a syslog forward target |
| GET | `/containers` | List containers; the platform's own are excluded unless `?include_internal=1` |
| POST | `/containers` | Create and start a container |
| GET | `/containers/{name}` | Inspect one container |
| PATCH | `/containers/{name}` | Edit the stored definition in place — services, env, files, limits, volumes (issue #11). Applies at next start |
| DELETE | `/containers/{name}` | Stop (if running), remove it, and forget any persisted definition |
| POST | `/containers/{name}/start` | Bring a stopped or exited container back to life |
| POST | `/containers/{name}/stop` | Stop it now — SIGTERM to its cix-init, which stops the services in reverse dependency order, SIGKILL after the declared grace — always keeping its persisted definition (only `DELETE` removes a container) | The response says `survives_reboot` (#348): a stop persists across a host reboot only for `unless-stopped` (the flag is carried through boot autostart) and `no`; for `always`/`on-failure` the container is brought back up unconditionally on the next daemon start, which is documented behaviour that was previously discoverable only by rebooting and finding it running.
| POST | `/containers/{name}/services/{service}/start` | Start one declared service (lifts an operator stop) — ADR-0260 |
| POST | `/containers/{name}/services/{service}/stop` | Stop one declared service and hold it stopped until the next container start |
| POST | `/containers/{name}/services/{service}/restart` | Stop then start one service, the rest of the container untouched |
| POST | `/containers/{name}/pause` | Freeze a running container via the cgroup v2 freezer |
| POST | `/containers/{name}/unpause` | Thaw a paused container |
| GET | `/containers/{name}/stats` | Real, host-side CPU/memory/disk/network usage, a point-in-time snapshot |
| GET | `/containers/{name}/rootfs/changes` | What the container's rootfs holds that its image version does not, each path marked staged or not ([ADR-0421](#container-rootfs-ephemeral-or-persistent-and-what-it-has-written)) |
| GET | `/containers/{name}/files` | Read one file's raw bytes back out of a container's rootfs | **Read `X-Cix-Source` (#394)** — `container`, `writable` or `image`: a 200 means "some tree the daemon can reach has these bytes", and only `container` answers "what does this container see". The endpoint once returned 2 MB of valid ELF for a binary a shell inside that same container could not find, and was believed over the shell twice. `X-Cix-Mode`/`Uid`/`Gid`/`Size` carry the metadata the body cannot (#139).
| PUT | `/containers/{name}/files` | Write/overwrite one file inside an already-existing container, live, without a recreate (ADR-0153). The write lands in the container's **host-side rootfs** when it has one — the tree it pivoted onto, reached without crossing its id-mapped mount. Creating a file through `/proc/<pid>/root` is refused with `EOVERFLOW` on a running userns container, which is why this returned 500 for every container on a userns-by-default host while `GET` on the same container worked (#333). The kernel-side mechanism is **not established** — the obvious id-mapped-mount explanation is ruled out, since the rootfs that failed is not id-mapped. Omitting `owner`/`group` inherits the rootfs's own ownership, which is what makes the file read as root inside the container under either userns presentation. A path shadowed inside the container by a mount (`/run`, a volume) gets a **409 with nothing written**, rather than a 204 that would be invisible to it. |
| DELETE | `/containers/{name}/files` | Remove one file from inside an already-existing container, live, without a recreate |
| POST | `/containers/{name}/networks` | Attach a network to an already-running container, live, without a recreate (ADR-0156) |
| DELETE | `/containers/{name}/networks/{network}` | Detach a live-attached network; refuses a create-time attachment (409) |
| POST | `/containers/{name}/devices` | Attach a device to an already-running container, live, without a recreate (ADR-0161) |
| DELETE | `/containers/{name}/devices/{id}` | Detach a live-attached device; refuses a create-time attachment (409) |
| PUT | `/containers/{name}/sysctls` | Set a container's `net.*` sysctls, live when it is running (#447) |
| GET | `/containers/{name}/console` | Upgrade to a WebSocket; attach to one of the consoles the container **declares** (`?console=NAME`, default the first). A container declaring none has no console (#248). `?term=`/`?cols=`/`?rows=` give the session a real terminal type and size |
| GET | `/deployments` | List deployments (metadata only) (ADR-0151, renamed #371) |
| POST | `/deployments` | Add/replace a deployment -- content must be a real `POST /containers` body, its own `"name"` matching the deployment's. **A name a recipe source owns is refused with 409** (ADR-0396): it changes in git first, through the commit below |
| GET | `/deployments/{name}` | One deployment's full detail: its raw, unsubstituted text, the `version` this host synced or committed it at (`null` when unknown, ADR-0396) |
| POST | `/deployments/{name}/commit` | Commit a deployment to the writable source that owns it as `recipes/deployment/<name>@<version>.json`, then store it here: git first, as `POST /pkg/recipes/commit` is for a package (ADR-0396, #740). `{version, content, source?}`; the version must be above the one this host holds. 202; poll `GET /pkg/recipes/commit`, whose `kind` is `deployment`. While it runs, an apply of that deployment answers `409` with `Retry-After` (#781), since it would render the content stored before the commit |
| DELETE | `/deployments/{name}` | Remove a deployment |
| POST | `/deployments/{name}/apply` | Render `{name}`'s own stored recipe (substituting any `{{SECRET:KEY}}` tokens from the request's own `secrets` object, and `{{LDAP:URI}}`/`{{LDAP:BASE_DN}}`/`{{LDAP:BIND_DN}}`/`{{LDAP:BIND_PASSWORD}}` tokens from the daemon's own LDAP client config, issue #66 — no per-apply secret, no copied values. `{{LDAP:URI}}` resolves to the same **effective** list the daemon's own `nslcd.conf` rendering uses — the registered servers' live addresses unless an explicit `client_uri` overrides them, health-filtered either way — rather than to the raw stored field, so a deployment that never typed a copy of its own server list still renders a usable URI (#327)) and create the container from it (201). **If the image it names exists but has not been built yet, this returns `202` and waits for it rather than failing** — ADR-0270, see below |
| GET | `/devices` | List host devices, each with the state every grant is decided by (ADR-0344), and the firmware its driver declares that the host lacks (`firmware`, ADR-0381) |
| POST | `/devices/{id}/modeswitch` | Switch a multi-mode USB device (a Wi-Fi or cellular dongle posing as a disk) into its working mode; `202`, and the record's `modeswitch` follows it (ADR-0398) |
| GET | `/system/modeswitch` | Whether plugged-in multi-mode USB devices are switched by themselves: `auto` (the default for a host that never saved one) or `off` (ADR-0398) |
| PUT | `/system/modeswitch` | Change it; `auto` looks at the devices already plugged in a moment later |
| GET | `/devicemaps` | List persistent, operator-named device mappings |
| POST | `/devicemaps` | Create a persistent device mapping (name -> selector) |
| DELETE | `/devicemaps/{name}` | Remove a device mapping |
| GET | `/storage` | List real host block devices, including their partitions, for multi-disk management |
| GET | `/storage/quota` | The quota mode a new btrfs gets (`simple` by default, or `full`) and the mode each mounted btrfs really has, read from its qgroup status item (ADR-0359) |
| PUT | `/storage/quota` | Set the quota mode a btrfs cixd formats from now on gets; existing filesystems keep theirs, because simple accounting never counts what was written before it was on (ADR-0359) |
| GET | `/storage/roles` | List persisted disk role assignments |
| POST | `/storage/roles` | Assign a role (volume-storage/backup/rebuildable-storage/log-storage/swap/data-storage) to a disk or partition |
| DELETE | `/storage/roles/{name}` | Remove a disk's role assignment |
| GET | `/storage/{name}/format` | Status of the most recent (or running) format+mount job for this disk |
| POST | `/storage/{name}/format` | Destructive: mkfs (ext4 or btrfs) + mount an already role-assigned disk |
| POST | `/storage/{name}/unmount` | Detach an already-mounted, non-OS disk from the running system, without touching its content |
| POST | `/storage/{name}/scrub` | Start a btrfs scrub of the device in the background, or continue a paused or interrupted one (ADR-0424) |
| POST | `/storage/{name}/scrub/cancel` | Cancel the device's running or paused scrub, and every other scrub on the same filesystem |
| POST | `/storage/{name}/partitions/table` | Destructive: writes a fresh, empty GPT partition table to a whole disk |
| POST | `/storage/{name}/partitions` | Append one new partition to a disk's existing table |
| DELETE | `/storage/{name}/partitions/{partition_name}` | Remove one partition |
| GET | `/system/logs/storage` | Which disk (if any) is the active placement for the consolidated log store |
| GET | `/system/logs/storage/migrate` | Status of the most recent (or running) log-storage migration |
| POST | `/system/logs/storage/migrate` | Move the consolidated log store to a new disk, or back to the default |
| GET | `/system/rebuildable-storage` | Which disk (if any) is the active placement for images/packages/artifacts |
| GET | `/system/rebuildable-storage/migrate` | Status of the most recent (or running) rebuildable-storage migration |
| POST | `/system/rebuildable-storage/migrate` | Move images/packages/artifacts to a new disk, or back to the default |
| GET | `/system/data/storage` | Which disk (if any) the data directory is placed on (ADR-0364); `null` means the cix-containers partition, and `degraded` that the placed disk was absent at boot |
| POST | `/system/data/storage/migrate` | Record a move of the data directory to a `data-storage` disk, or back to cix-containers with `null`, for the next boot to make; the log store is carried, and rebuildable storage, volumes and an enabled swap file must already be on disks (409 names which). A disk changed and not yet probed is also a 409, with `Retry-After` ([ADR-0377](../adr/0377-a-block-device-is-read-only-in-a-helper-child.md)). The outcome is `last_move` on the GET |
| POST | `/containers/{name}/volumes` | Attach a volume to an existing container -- edits the definition, applies on next start (issue #92) |
| DELETE | `/containers/{name}/volumes/{volume_name}` | Detach it again; never touches the volume or its data |
| POST | `/storage/{name}/partitions/{partition_name}/resize` | Grow a partition **and** the filesystem inside it — grow only (issue #94) |
| GET | `/storage/{name}/free-space` | How much room is left in this disk's partition table, from sfdisk (issue #95) |
| GET | `/volumes` | List every persistent volume (issue #88, ADR-0183) |
| POST | `/volumes` | Create a volume -- named storage whose lifetime is independent of any container |
| GET | `/volumes/{volume_name}` | Inspect one volume |
| GET | `/volumes/{volume_name}/usage` | How much a volume actually holds (issue #365) |
| GET | `/software` | What is declared (has a recipe) against what is actually installed (issue #97) |
| GET | `/system/volume-backup-config` | Where volume content snapshots go and whether they are taken (issue #96); when is the `volume.backup` schedule (ADR-0257) |
| PUT | `/system/volume-backup-config` | Set it — target disk, on/off |
| GET | `/volumes/{volume_name}/backups` | A volume's backup policy, its snapshots, and the last attempt |
| PUT | `/volumes/{volume_name}/backups` | Opt a volume in (or out) and set its retention |
| POST | `/volumes/{volume_name}/backup` | Take one snapshot now |
| POST | `/volumes/{volume_name}/restore` | **Replace** the volume's contents with a snapshot |
| DELETE | `/volumes/{volume_name}/backups/{snapshot}` | Delete one snapshot |
| PUT | `/volumes/{volume_name}/owner` | Who owns the volume's directory — a volume is created root-owned, which a non-root workload cannot write to (issue #102) |
| PUT | `/volumes/{volume_name}/quota` | Set or clear a real, kernel-enforced size limit on a volume (issue #93) |
| POST | `/volumes/{volume_name}/migrate` | Move a volume's data to another disk or partition |
| DELETE | `/volumes/{volume_name}` | Delete a volume **and all of its data** -- refused (409) while any container definition references it |
| GET | `/networks` | List all networks this daemon knows about |
| POST | `/networks` | Create a network (a real bridge, persisted across restarts) |
| GET | `/networks/{name}` | Inspect one network |
| PUT | `/networks/{name}` | Update a network's auto-allocation window (issue #137) |
| DELETE | `/networks/{name}` | Remove a network (refused if any container is still attached, or if it carries the management address) |
| POST | `/networks/{name}/interfaces` | Attach a real host network interface to this network's bridge |
| DELETE | `/networks/{name}/ports/{ifname}` | Remove a port the list shows as `unattributed`; an uplink or a running container's port is a 409 (#803) |
| DELETE | `/networks/{name}/interfaces/{ifname}` | Detach a previously-attached interface (refused while the network carries the management address) |
| GET | `/dhcp` | Every DHCP range and reservation (ADR-0197) |
| GET | `/dhcp/servers` | Registered DHCP servers, each with its failover partner and state (ADR-0386) |
| POST | `/dhcp/servers` | Register a container as a DHCP server |
| DELETE | `/dhcp/servers/{container}` | Unregister one -- also drops it from every range that named it |
| GET | `/dhcp/relays` | Registered DHCP relays, and the service each runs its relay as (ADR-0383) |
| POST | `/dhcp/relays` | Register a container as a DHCP relay |
| DELETE | `/dhcp/relays/{container}` | Unregister one -- also drops it from every range that named it |
| GET | `/dhcp/networks/{network}` | A network's DHCP range |
| PUT | `/dhcp/networks/{network}` | Set it: enabled, range, lease time, router, which servers serve it, and the relays that reach servers not on it |
| DELETE | `/dhcp/networks/{network}` | Remove it |
| GET | `/dhcp/leases` | Current leases, read from each server's own lease file |
| POST | `/dhcp/static` | Reserve an address for a MAC (live -- no restart) |
| DELETE | `/dhcp/static/{mac}` | Remove a reservation |
| GET | `/networks/{name}/ports` | What is plugged into this network's bridge right now, per port, with each port's own counters (issue #26) |
| GET | `/images` | List every image this daemon knows about |
| POST | `/images` | Create an **empty** image: no packages, not even a C library, and since [ADR-0333](../adr/0333-an-images-content-comes-only-from-packages.md) nothing the platform seeds either — an image is exactly its packages (install `glibc` before running a container on it) |
| POST | `/images/gc` | Run a retention pass over every image now: keep referenced versions plus each policy's `keep`, set the rest aside for deletion off the loop (ADR-0343); `{"dry_run":true}` to preview |
| GET | `/images/{name}` | Inspect one image, including its manifest |
| DELETE | `/images/{name}` | Remove an image (refused for `base`, if in use, or if it still has packages) |
| POST | `/images/{name}/manifest` | Upsert one `{package, mode, version}` manifest entry (ADR-0107) |
| GET | `/images/{name}/versions/{version}/manifest` | What one specific image **version** holds — the `name@version` pairs installed into it, snapshotted when it was produced (#398). The image-level manifest is a *live* document. A container records the version it runs from and keeps running it, so "what is in this container" must be answered from the version — reading the live manifest describes what the image holds *now*, a different question with the same shape. Deliberately not the *declared* manifest: that is live intent, and a `rolling` entry's version there is a floor rather than a fact. A version produced before snapshots existed returns 404 rather than falling back, deliberately: the fallback would be a wrong answer with nothing marking it. And an installed record is still not proof the bytes reached any container (#395). |
| DELETE | `/images/{name}/manifest/{package}` | Remove one manifest entry |
| GET | `/images/recipes` | List image recipes (metadata only) (ADR-0123) |
| POST | `/images/recipes` | Add/replace an image recipe (a JSON document, ADR-0311) |
| GET | `/images/recipes/{name}` | One image recipe's full detail, including its raw text |
| DELETE | `/images/recipes/{name}` | Remove an image recipe |
| POST | `/images/{name}/apply-recipe` | Apply `{name}`'s stored recipe under the image's policy (ADR-0320): declares the manifest (200 with what it did); a pin moving backwards is a 409 listing each, unless `allow_downgrade` |
| GET, PUT | `/images/{name}/policy` | How the image's recipe, manifest and installs agree: `recipe` manual\|follow, `apply` declare\|converge, `downgrade` refuse\|allow (ADR-0320), `keep` 0-64 unreferenced versions kept (ADR-0343, default 3); under `follow` + `converge` the image holds its recipe's closure and nothing else (ADR-0330) |
| GET | `/images/{name}/recipe/export` | The live manifest as an image recipe, to commit to cix-recipes (ADR-0320) |
| POST | `/images/{name}/rename` | Rename an image, moving its package rows with it (issue #124). Refused while a container uses it |
| GET | `/dns/records` | List all DNS records this daemon knows about |
| POST | `/dns/records` | Create a DNS record (name -> IP, persisted across restarts). `ptr: true` makes the name what its address's reverse lookup answers with; one per address, a second is `409` (#760) |
| GET | `/dns/records/{name}` | Inspect one DNS record |
| PUT | `/dns/records/{name}` | Edit an existing DNS record's ip in place (task #749), and mark or unmark it as its address's PTR name with `ptr` (#760) |
| DELETE | `/dns/records/{name}` | Remove a DNS record |
| GET | `/dns/cnames` | List the DNS aliases (CNAME records): each `name` answers as its `target` (#760) |
| POST | `/dns/cnames` | Create an alias `{name, target}`, qualified like a record's name. A name that is already an alias or a record is `409`. dnsmasq reads aliases only at start, from `/etc/dnsmasq-cnames` (its config names it with `conf-file=`), so a change restarts the registered DNS servers, one member of a roll group at a time |
| DELETE | `/dns/cnames/{name}` | Remove an alias; restarts the DNS servers the same way |
| GET | `/dns/servers` | List all registered DNS server bindings |
| POST | `/dns/servers` | Register a running container as a DNS-serving target |
| DELETE | `/dns/servers/{container}` | Unregister a DNS server binding |
| POST | `/dns/provision` | Bring up the whole DNS service in one call: replicas, registration, host resolver |
| GET | `/dns/forwarders` | The upstream resolvers every registered DNS server forwards through |
| PUT | `/dns/forwarders` | Replace the forwarder list and apply it live to every registered server (#134) |
| GET | `/ldap/servers` | List all registered LDAP server bindings |
| POST | `/ldap/servers` | Register a running container as the LDAP-serving target |
| DELETE | `/ldap/servers/{container}` | Unregister an LDAP server binding |
| GET | `/ldap/groups` | List every LDAP group |
| POST | `/ldap/groups` | Create an LDAP group (`gidnumber` optional -- auto-allocated if omitted, task #748) |
| GET | `/ldap/groups/{name}` | Inspect one LDAP group |
| PUT | `/ldap/groups/{name}` | Edit an existing LDAP group's gidnumber in place (task #750); a real, different `name` in the body renames it (ADR-0147) |
| PATCH | `/ldap/groups/{name}` | Change only the `gidnumber` or `name` given (ADR-0420, #782), then exactly what PUT runs |
| DELETE | `/ldap/groups/{name}` | Delete an LDAP group |
| GET | `/ldap/users` | List every LDAP user — a profile per account, not just names |
| POST | `/ldap/users` | Create an LDAP user (`uidnumber` optional -- auto-allocated if omitted, task #748; `ssh_public_key` optional, task #731) |
| GET | `/ldap/users/{name}` | Inspect one LDAP user |
| PUT | `/ldap/users/{name}` | Update an existing LDAP user (full field replacement; `password` omitted keeps the existing credential); a real, different `name` in the body renames it (ADR-0147) |
| PATCH | `/ldap/users/{name}` | Change only the fields given (ADR-0420, #782): a JSON merge patch over the stored user, then exactly what PUT runs. Absent keeps, present sets, `null` clears; `password` is set or kept, never cleared |
| DELETE | `/ldap/users/{name}` | Delete an LDAP user |
| GET | `/ldap/users/{name}/app-passwords` | A user's app passwords: names and creation times, never a secret or hash ([#543](https://git.home.arpa/itdlabs/cix/issues/543)) |
| POST | `/ldap/users/{name}/app-passwords` | Create one: `{"name": ...}`; the `201` carries the generated secret, shown this once |
| DELETE | `/ldap/users/{name}/app-passwords/{app}` | Revoke one; the next request presenting it is refused |
| GET | `/ldap/config` | Fetch the current `start_uid`/`start_gid` auto-allocation floor (task #748) |
| PUT | `/ldap/config` | Set the `start_uid`/`start_gid` floor -- takes effect for future allocations only, does not renumber existing records |
| GET | `/pki/ca` | Inspect the root CA (never includes the private key) |
| POST | `/pki/ca/reissue` | Re-sign the root with its own key, same subject and expiry, adding the `keyUsage` extension RFC 5280 requires of a CA and Python 3.13 enforces ([ADR-0395](../adr/0395-a-root-ca-carries-key-usage-and-is-reissued-with-its-key.md)); nothing the key signed changes; `409` when the root already carries it |
| POST | `/pki/ca` | Bootstrap the root CA (once; see `/pki/reset` for regeneration) |
| GET | `/pki/intermediate` | Inspect the intermediate CA (never includes the private key) |
| POST | `/pki/intermediate` | Bootstrap a second CA tier, signed by the root |
| GET | `/pki/certs` | List all issued leaf certificates (metadata only) |
| POST | `/pki/certs` | Issue a leaf certificate signed by the root (or intermediate, if bootstrapped) |
| GET | `/pki/certs/{name}` | Inspect one issued certificate (metadata + cert, never the key) |
| DELETE | `/pki/certs/{name}` | Remove an issued certificate |
| POST | `/pki/reset` | Wipe and regenerate the entire CA chain, reissuing every currently-tracked leaf |
| POST | `/pki/export` | The whole PKI store, encrypted under an operator passphrase, to carry across a reinstall |
| POST | `/pki/import` | Restore a store from `POST /pki/export`, into an install that has no CA yet |
| GET | `/pkg/recipes` | List every published recipe version known to this daemon (metadata only) |
| POST | `/pkg/recipes` | Publish a new recipe version — immutable once published, 409 if this exact (name,version) already exists. The content is a CPDL `build.cbs` ([ADR-0305](../adr/0305-a-recipes-format-is-its-filename.md)); there is no `format` field, because shell recipes do not exist ([#569](https://git.home.arpa/itdlabs/cix/issues/569)). **400** ([#525](https://git.home.arpa/itdlabs/cix/issues/525)) if its `artifact_sha256` is one a different version of the same package already declares — an approval names one byte sequence from one build and is never carried forward, so a duplicate describes bytes this version did not produce; the remedy is to delete the line and let the build earn its own |
| GET | `/pkg/recipes/{name}` | One recipe version's full detail, including its raw recipe text and its `artifact_format` (always `cixpkg`, [ADR-0307](../adr/0307-a-packages-artifact-format-is-the-one-its-recipe-declares.md)); `?version=` selects a specific one, omitted resolves to the highest available |
| DELETE | `/pkg/recipes/{name}` | Remove recipe version(s) (does not affect anything already installed via it); `?version=` removes just that one, omitted removes every version |
| GET | `/pkg/sources` | The recipe sources this host syncs from, in order (ADR-0324): url, kind, ref, `token_set` (never the token), `write` (this host may commit recipes it writes there) and `trust_keys` (its signing keys are trusted for artifacts). A host that never saved a list has the public catalogue |
| POST | `/pkg/sources` | Add a source. Read and untrusted for keys unless `write` / `trust_keys` say otherwise; `write` needs gitea |
| PUT | `/pkg/sources/{name}` | Partial update of one source; `"token": ""` clears its token, and the name never changes |
| DELETE | `/pkg/sources/{name}` | Remove a source, what it offered, and any choice naming it. Recipes already published stay |
| GET | `/pkg/sources/ownership` | Items more than one source offers with no choice made (held: synced from none) and the operator's choices |
| PUT | `/pkg/sources/ownership` | Choose the source an item (`package:NAME`, `image:NAME` or `deployment:NAME`) comes from; `"source": ""` clears the choice |
| POST | `/pkg/recipes/commit` | Commit a CPDL recipe as `recipes/package/<name>@<version>.cbs` to the writable source that owns its package (or the `source` named, for a new package), then publish it here (ADR-0323, ADR-0324). Validated by every test a publish applies first, so nothing that would not publish reaches git. 202; one at a time |
| GET | `/pkg/recipes/commit` | The last recipe commit: state, path, commit sha, whether it was published here, and why not if it was not |
| POST | `/pkg/recipes/revise` | The author stage (ADR-0323): write the next revision of a package's newest recipe with `cbs revise` -- `version`, release 1, the main source's `url` and `sha256`, the artifact approval removed, and a changelog naming the digest and the `verification` -- keeping every other byte, then commit and publish it exactly as `/pkg/recipes/commit` does. 404 for a package with no recipe (never a first one), 409 for a version not newer than the newest revision, 400 for a revision that would still name the old release outside a comment, the main url and the changelog, naming the line to write as `${version}` (cix#567). 202; poll `GET /pkg/recipes/commit` |
| POST | `/pkg/sync` | Start an async fetch-and-merge of every configured recipe source (async — returns immediately) |
| GET | `/pkg/policies` | Per-package rolling policy — which version an omitted version resolves to (issue #64) |
| PUT | `/pkg/policies/{name}` | Set it: `highest` (default), `newest`, or `pinned` with a version |
| DELETE | `/pkg/policies/{name}` | Back to the default |
| GET | `/pipeline` | The delivery graph: where every package, image, deployment and the host stands, and what is stopping it (ADR-0256, ADR-0269) |
| GET | `/pipeline/runs` | What has *happened* to an atom, newest first — one record per run, with retention of its own (ADR-0272) |
| GET | `/pipeline/approvals` | What is held waiting for a person, and what has been approved (ADR-0273) |
| POST | `/pipeline/revoke` | Withdraw an approval that has not been used yet (#381) |
| POST | `/pipeline/approve` | Let one held change through |
| GET | `/system/pipeline-config` | Pipeline settings that are an operator's to choose |
| PUT | `/system/pipeline-config` | Change one — currently `run_retention` |
| GET | `/schedules` | Everything this host does on a clock, in one place (ADR-0257) |
| GET | `/schedules/{name}` | Inspect one |
| PUT | `/schedules/{name}` | Create or replace one |
| DELETE | `/schedules/{name}` | Remove one |
| POST | `/schedules/{name}/run` | Run one now, even if disabled |
| GET | `/schedules/actions` | The actions a schedule may run — a registry, never free text |
| GET | `/pkg/sources/catalogue` | One row per package: what its policy resolves to, and whether a recipe builds it (ADR-0255) |
| GET | `/pkg/trusted-origins` | The origins this host trusts to authenticate a release by where it comes from (ADR-0323, rung 4). A fresh host trusts none |
| PUT | `/pkg/trusted-origins` | Replace the list, `{"origins": ["https://git.home.arpa"]}`. Each entry is a canonical `scheme://host[:port]`, listed once. The only way an origin becomes trusted: an operator's call, never discovery |
| GET | `/pkg/bad-versions` | Package versions that failed at runtime after a roll (ADR-0323 answer 4): the container went back to the image version it ran before, and every package that differed is marked; when none did, the image version itself is marked as `@<image>`. Rolling skips an image version carrying a mark. A mark ends when the package has a newer recipe |
| DELETE | `/pkg/bad-versions/{name}/{version}` | Clear a mark so rolling may try that version again, and run the rolling pass at once (#756); 404 when there is no such mark |
| GET | `/pkg/{name}/upstream-keys` | The OpenPGP keys that may authenticate this package's upstream releases (ADR-0318), by fingerprint, each with its `source`: the catalogue that supplied it (ADR-0326), or null for an operator's own. A key for one package answers for no other, and none can approve a Cix artifact |
| POST | `/pkg/{name}/upstream-keys` | Install one, `{"fingerprint": "...", "key": "<armored public key>"}`. The fingerprint is the operator's out-of-band pin, and the key is refused unless it is the key's own; never discovery, never trust on first use. 201 with the package's keys |
| DELETE | `/pkg/{name}/upstream-keys/{fingerprint}` | Remove an operator's key; a release naming it is no longer authenticated. 404 when there is no such key; 409 for one a catalogue supplies, which is removed from that source's `recipes/keys` instead |
| GET | `/pkg/upstreams` | The discovery kinds a recipe may declare, and the channels each publishes (ADR-0255) |
| GET | `/pkg/sources/policy` | Which upstream *release* packages build — the default plus per-package overrides |
| PUT | `/pkg/sources/policy` | Set the platform-wide default (channel preference + depth) |
| PUT | `/pkg/{name}/source-policy` | Override it for one package, or hold it: `{"pinned": true}` keeps discovery from authoring the package and `false` lifts the hold. A body naming only `pinned` changes only the hold (#565) |
| DELETE | `/pkg/{name}/source-policy` | Back to the platform default channel and depth; a hold is kept |
| GET | `/pkg/build/logs` | Every persisted build log, newest first — the complete output of each recent build (issue #57) |
| GET | `/pkg/build/logs/{file}` | One build log as plain text, tail-first if it is larger than the response cap |
| GET | `/pkg/sync` | The most recent (or currently running) sync's status |
| GET | `/pkg/drift` | Every installed package whose recipe on disk is newer than what is installed — the aggregate `available_version` has always reported one at a time |
| GET | `/pkg/verify` | Every installed package whose own recorded files are **not present** in its image's current rootfs (#281), or whose installed headers make includes that do not resolve (#289) |
| GET | `/pkg/cache/config` | The configured local build-artifact cache size cap, and the source cache's (`source_max_bytes`, ADR-0382) |
| PUT | `/pkg/cache/config` | Set the cache's size cap, the source cache's, or both (always a real cap — no "unlimited" mode) |
| GET | `/pkg/cache` | Current local build-artifact cache occupancy, and the source cache's (`source_total_bytes`, `source_entry_count`, ADR-0382) |
| DELETE | `/pkg/cache` | Clear every cached artifact and every cached source (ADR-0382) — an explicit operator reset |
| DELETE | `/pkg/cache/sources` | Drop one source's cached or partial files without clearing the rest (#808), selected by query `recipe` with `version`, or by `sha256`: by recipe, its files in the sources directory and its source-cache entries; by sha256, one source-cache entry. Answers the files removed; 400 when nothing or both are selected, 404 when nothing matches, 409 while a job may be fetching the recipe |
| GET | `/pkg/repositories` | The package repositories this host pulls built packages from, in order -- mirrors, every copy verified (ADR-0324) |
| POST | `/pkg/repositories` | Add a repository; `push` publishes fresh builds there (#129) |
| PUT | `/pkg/repositories/{name}` | Partially update one repository (url, token, push) |
| DELETE | `/pkg/repositories/{name}` | Remove one |
| POST | `/pkg/{name}/artifact/export` | Package a hostbuild's harvested tree as a `.cixpkg` with `cbs package`, so it can leave the box that built it (issue #129, ADR-0328). Async (202) -- poll the GET. Images are not exported (ADR-0328) |
| GET | `/pkg/{name}/artifact/export` | That export's state (`none`/`building`/`ready`/`failed`), its `version`, `artifact_path`, and `artifact_name` |
| GET | `/pkg/{name}/artifact/export/download` | Bytes of a ready export, in bounded chunks (`?offset=&length=`, clamped to 8 MiB) |
| POST | `/pkg/{name}/artifact/publish` | Publish an already-built artifact to the configured artifact server without rebuilding it (issue #171) -- packages the installed tree as a `.cixpkg` first when a hostbuild's artifact doesn't exist yet. Async (202); with a name installed in several images it publishes the hostbuild entry (#520) |
| POST | `/pkg/install` | Start installing a package (async — returns immediately) | A second job for a package+image that is already building is refused `409` rather than taking another build slot to do the same work (#384); an unresolvable **dependency** answers `400` naming the dependency rather than blaming the package's own recipe (#318). An install that would leave a provider and a consumer built against another of its ABIs in one image is `409`, "held by the ABI check", naming both packages and both ABIs; it is judged on the image's target set, so a pair declared together in the image's recipe moves in either order, and follower containers roll only once the image has settled (ADR-0373, ADR-0374). An install that adds dependencies the image lacks makes one image version, after every package has built, or none if any fails; a later package may build against an earlier one before either is installed (ADR-0416).
| POST | `/pkg/update-all` | Start an upgrade for the first installed package whose recipe has drifted |
| POST | `/pkg/hostbuild` | Start a hostbuild job — build a standalone artifact instead of merging into an image. **One at a time, whatever package it names** (#362): a second one is refused `409`. Two concurrent hostbuilds put a host into a kernel-panic reboot loop — `cixd` is pid 1 and the kernel command line carries `panic=10`, so a `cixd` death is a reboot, and ADR-0165's shared-parent cgroup budget was in place and did not prevent it. A missing **build image** now answers `404` in its own words rather than the generic "no such package" (#317) |
| GET | `/pkg/hostbuild/{name}` | Inspect one hostbuild job's current state |
| POST | `/pkg/resume` | Build again in a `keep_on_failure`-preserved build container, over its kept workspace and with no fetch. `cbs build` still runs every phase, the source extraction included, so a recipe whose prepare is not repeatable cannot resume yet (#779). A staging failure names its step and errno (#763). It installs, as one image version, what the same install built before it; a runtime dependency neither installed nor kept is `409` (ADR-0416) |
| GET | `/pkg/rebuilds` | Image rebuilds this host has queued but not started — what publishing a recipe committed it to (issue #236) |
| GET | `/pkg/install/queue` | Explicit installs waiting for work in flight to end, oldest first ([ADR-0393](../adr/0393-an-install-that-must-wait-is-queued.md), #711): an install blocked only by a job for the same package and image, a shared dependency being installed (#701), or every build slot taken is queued and answered `202 {"queued": true, "position": N, "waiting_for": ...}`, kept across restarts, and started when a package job ends, before the rolling drain |
| DELETE | `/pkg/install/queue/{image}/{name}` | Remove one queued install before it starts (ADR-0393) |
| POST | `/pkg/cancel` | Stop an in-flight build **or fetch**; the entry becomes failed with kind `cancelled` |
| GET | `/pkg/build/log` | Upgrade to a WebSocket; live-tail a currently-running install/hostbuild job's own stdout/stderr |
| GET | `/pkg` | List every known package (installed or in-flight) with its state |
| GET | `/pkg/{name}` | Inspect one package's current state. While a job is in flight, `building_version` is the version it builds; `version` stays the installed one until it installs (#744) |
| DELETE | `/pkg/{name}` | Uninstall a package, or clear a permanently-failed entry (never actually merged into any image, so no new image version is produced). `409` when the package is the only install of an output whose recipe's main package is installed at that version: no build declaring the main package as a tool could compose without it (ADR-0372, #680) |
| GET | `/pkg/buildenv` | The composed build environments this host is holding (ADR-0221) |
| DELETE | `/pkg/buildenv/{name}` | Reclaim one now, rather than waiting for the drain (ADR-0221) |

**An install's or an uninstall's image version is produced off the event loop, one per image at a time** ([ADR-0356](../adr/0356-an-installs-image-version-is-produced-in-a-helper-child.md), [ADR-0357](../adr/0357-an-uninstall-is-a-package-job-produced-in-a-helper-child.md)). Once a build has succeeded, the snapshot of the image, the merge of the package's files into it, the placement of the new version and the record of its package set run in a helper child, and the daemon records the version when the child exits; the install's run closes then. The entry reads `installed` from that moment, not from the build's end, so `installed` means the image's current version holds it. `DELETE /pkg/{name}` of an installed package is the same job the other way round: the request waits while a child unlinks the package's files from a new version, and is answered `204` once the daemon has recorded it; until then the package still reads `installed`, with `uninstalling: true`. It holds a package job slot while it runs, so it shows in `active_jobs`. A second install or uninstall in the same image waits for the first one's version before producing its own.

**Seeing whether an install actually landed.** `GET /pkg` and the image can disagree, and nothing surfaced it. An image version is a hash of the installed package set (ADR-0108), so installing a `name@version` the set already holds reproduces the same hash — and the freshly built tree is discarded in favour of the existing directory (ADR-0155). When that directory really holds the content, discarding is correct. When it does not, the install reports success and the files are absent: observed on the reference host as `GET /v1/pkg` reporting `htop` installed into `jumpbox` while the container answered `bash: htop: command not found` (#281). The operator's first evidence was a missing binary, which names neither the image nor the dedup.

The install path refuses to reach that state now — it stats the package's own recorded files against the image's new current rootfs and fails the install, naming the first absent one, rather than recording success. `GET /pkg/verify` answers the same question for everything installed before that gate existed, and for a tree removed by anything outside the package system. An empty `packages` array is the healthy answer. It reports rather than acts: the repair is to bump the package revision so the hash genuinely changes, or to delete and recreate the image. It stats every file of every installed package, which held the event loop 8.58 s with 310 packages, so since #643 the report is made in a helper child while the request waits, one at a time with up to four queued; beyond that it answers `503` with `Retry-After`.

**Seeing whether a shipped header can actually be included.** A package that installs headers is shipping an interface, and an interface that cannot be included is broken whether or not anything uses it yet. `linux-pam` shipped exactly that for six revisions: it installed `security/pam_misc.h`, whose very first include is `security/pam_client.h`, and never built the `libpamc` directory that header comes from. Nothing linked `pam_misc`, so nothing noticed — until util-linux ran a compile test on it while packaging `login(1)`, concluded PAM was unusable, and refused to build. The error named PAM, not the missing header, and not `linux-pam` (#289).

This recipe set builds directory-by-directory on purpose, so any recipe installing *some* of an upstream project's headers can carry the same defect silently. The check is the cheap half of what a compiler does: for each installed header, does every **unconditional, same-project** angle-bracket include resolve to a file in this image's include tree? Angle-bracket only (a quoted include follows different rules); unconditional only (an include inside `#if`/`#ifdef` is often meant not to resolve here, with a file's own include guard deliberately not counted as one, or nothing in a guarded header would be checked at all); **same-project only** — the include must sit in the same directory under `usr/include/` as the header making it; and existence rather than compilability (whether the resolved header itself parses is the compiler's question).

That last limit was added after measuring, not before. The unrestricted form flagged 48 of 202 real installed packages, essentially all of them `<stddef.h>` and `<stdarg.h>` — **freestanding** headers the compiler provides from its own directory rather than `/usr/include`, so they never resolve there and are never a defect. Same-directory is the exact shape of the real failure (`pam_misc.h` reaching for `pam_client.h`, both under `security/`) and is what a *recipe* is answerable for, since a project's own headers are the ones its own build either installs or does not. What it gives up is a header reaching into another *package* that is not installed here — a dependency question, and an image-dependent one.

It is **reported, never fatal to an install** — a deliberate difference from the ELF undefined-symbol gate, which refuses. That check has essentially no false positives; reading C without a preprocessor cannot make the same claim, so this one says so loudly instead: in the daemon log at install time, and here afterwards.

It is deliberately its own endpoint rather than a field on `GET /pkg`: it stats every file of every installed package, and `GET /pkg` was polled every two seconds by the dashboard (before [ADR-0339](../adr/0339-the-dashboard-is-told-what-changed.md)) and was already this daemon's single largest source of event-loop stalls. The cost is measured rather than estimated — 2.66 s for 202 installed packages on the reference host, which `GET /system/stalls` attributes as that boot's worst loop pass, by name. Below the 5 s stall threshold and above the 750 ms slow-pass one: about one dashboard poll's worth of blocked control plane, which is fine for a verb an operator runs and is exactly why it is not on a polled path.

**Seeing how far behind a host is.** `GET /pkg/{name}` has always answered "is this out of date" for one package, in `available_version`. Nothing aggregated it, so the only way to learn a host had drifted was to ask about every installed package and compare — which in practice nobody did. On the reference host that reached 34 of 139 installed packages, several revisions behind in places, and was found by accident (issue #217). `GET /pkg/drift` answers it in one call.

It reports; it does not act. `POST /pkg/update-all` is the verb, and it deliberately upgrades one package at a time (ADR-0031), so `drift` is how an operator sees what is still outstanding before, during and after. The comparison is the same code all three paths use — the recipe is re-read from disk on every call, so there is no cached answer that can go stale.


Every error response is `{"error": "message"}` with an appropriate 4xx/5xx status. Every mutating endpoint that touches disk or spawns a subprocess can in principle also return `500` (a real I/O or subprocess failure, not a client mistake) — see `openapi.yaml`'s own per-path `"500"` response for exactly which internal failure each one covers; the specific set differs per endpoint and isn't repeated here.

### Why a package failed, as a field (issue #101)

`GET /v1/pkg/{name}` and the package list reported **`failure_kind`** alongside `error`, until ADR-0256 replaced it with `stage` and `status` ([below](#unpack-is-new-and-it-fixes-a-real-misdirection)):

| kind | meaning | what to do about it |
|---|---|---|
| `fetch` | the source could not be reached, or did not match its checksum | usually transient — try again |
| `build` | the build container failed to start, or the build itself failed | a real defect in the recipe or toolchain — retrying changes nothing |
| `recipe` | the recipe is missing, unreadable or unparseable | a catalogue problem — sync or fix the recipe |
| `install` | the build succeeded; merging its output into the image did not | neither of the above; look at the image |
| `null` | nothing is wrong | — |

`failed` on its own could not be acted on: a package that could not be *reached* and one that failed to *build* read identically, and every caller had to pattern-match an error string to tell them apart. `cixctl pkg ls` shows the stage and status as `failed:build/failed`; the dashboard shows them next to the state with the message on hover.

The stage is set in the one function that records a failure, `pkg_fail()`, and it is a required parameter of that function — a failure cannot be recorded without saying where it happened.

## Paths moved in 0.2.57-768 (ADR-0418)

A family of resources is one name ([ADR-0418](../adr/0418-the-cli-is-derived-from-the-contract-and-a-resource-family-is-one-name.md) rule 2). In 0.2.57-768 the 31 paths that split a family moved under its word, with no alias: an old path is a 404. Operation names did not change, so MCP tool names and every generated client are unaffected; a hand-written client changes its paths.

| Before | Now |
|---|---|
| `/pkg/build-logs`, `/pkg/build-logs/{file}` | `/pkg/build/logs`, `/pkg/build/logs/{file}` |
| `/pkg/cache-config` | `/pkg/cache/config` |
| `/pkg/install-queue`, `/pkg/install-queue/{image}/{name}` | `/pkg/install/queue`, `/pkg/install/queue/{image}/{name}` |
| `/pkg/recipe-commit`, `/pkg/recipe-revise` | `/pkg/recipes/commit`, `/pkg/recipes/revise` |
| `/pkg/source-catalogue`, `/pkg/source-ownership`, `/pkg/source-policy` | `/pkg/sources/catalogue`, `/pkg/sources/ownership`, `/pkg/sources/policy` |
| `/schedule-actions` | `/schedules/actions` |
| `/storage-roles`, `/storage-roles/{name}` | `/storage/roles`, `/storage/roles/{name}` |
| `/storage/{name}/partition-table` | `/storage/{name}/partitions/table` |
| `/system/backup-config` (and `/snapshot-now`, `/status`) | `/system/backup/config` (and the same two) |
| `/system/boot-console`, `/system/boot-manager`, `/system/boot-next` | `/system/boot/console`, `/system/boot/manager`, `/system/boot/next` |
| `/system/data-dir`, `/system/data-storage` (and `/migrate`) | `/system/data/dir`, `/system/data/storage` (and `/migrate`) |
| `/system/hostauth-config` | `/system/hostauth/config` |
| `/system/kmod-build`, `-config` (and `/{name}`), `-policy`, `-scan` | `/system/kmod/build`, `/config` (and `/{name}`), `/policy`, `/scan` |
| `/system/log-storage` (and `/migrate`) | `/system/logs/storage` (and `/migrate`) |

**A literal beside a `{name}` is a reserved name** of that collection: a source cannot be called `catalogue`, a package `cache`, an image `gc`. The list is derived from the contract's own paths (`cix_api_name_reserved()`, generated by `apigen`), so it is every such word the contract has. A name that arrives in a body (a source, an image, a package's recipe) is refused with 400. A name in a path (a schedule, a kernel module) never reaches its `{name}`, because the router prefers the literal route.

## The running configuration as one document (ADR-0206)

`GET /config` answers the question an operator actually asks -- *what is
this box configured to do?* -- in one call instead of a dozen.

```
GET /v1/config
```

Three properties are the contract, and each exists for a reason:

**It is derived, never stored.** The document is rendered fresh from the
daemon's own live state on every call. Nothing keeps a copy, because a
kept rendering would be a second source of truth for every setting and
would drift -- the exact failure `One Source of Truth` exists to prevent,
and one this project has already been bitten by in its own documentation.
`GET /config` is a view, exactly like the dashboard.

**Order is part of the contract.** A section never depends on one below
it: identity and resolver, then storage, then networks, then the DNS and
DHCP that sit on those networks, then images, then the packages installed
into them, and containers last because they consume all of it. A
rendering whose order cannot be replayed is not replayable.

**Secrets are never rendered.** A configuration document is the single
most likely artifact to be pasted into a ticket or committed to git, so
this is a hard rule rather than a default. Where a subsystem holds a
secret, the document carries a set/not-set boolean instead of the value:

```json
{
  "package_sources":      [ { "name": "...", "url": "...", "token_set": true, ... } ],
  "package_repositories": [ { "name": "...", "url": "...", "token_set": true, "push": true } ],
  "ldap":                 { "bind_dn": null, "bind_password_set": false }
}
```

PKI private key material never appears at all.

### Where the section list comes from

Not from the daemon. The `ConfigDocument` schema in
[`openapi.yaml`](openapi.yaml) lists the sections, in order, and is the
**only** place that list exists: `tools/apigen.c` reads it and generates
the section table `daemon/src/config.c` builds its renderers from. A
section in the schema with no renderer does not compile.

That is deliberate. Agreement between two hand-maintained lists is
precisely what drifts, and adding a configurable subsystem while
forgetting the document would produce something worse than no document --
one that looks complete and is not. So adding a subsystem to this
platform means adding it to that schema, and forgetting fails the build.

### Rendering

The document is the daemon's; the presentation is not. `cixctl show
running-config` renders it Cisco-style, and the dashboard renders the
same document its own way. That text is never parsed back by anything,
so its format is deliberately not a contract -- which is what lets the
CLI iterate on it without a daemon rebuild, an A/B slot write and a
reboot.

```
$ cixctl --host=... show running-config
!
site
  instance_name cix-01
  site_name home
  domain_suffix home.arpa
!
networks
  name lan
  bridge cixbr0
  subnet 10.0.0.0/24
!
```

`--json` gives the document itself, unrendered.

### Writing it back (ADR-0292)

```
POST /v1/config/diff    -- what this document would change; changes nothing
POST /v1/config         -- change it
```

Both take the document itself as the body, the same shape `GET /config`
returns, so the workflow is fetch, edit, send back:

```
$ cixctl --host=... --json show running-config > c.json
$ vi c.json
$ cixctl --host=... config diff --file=c.json --section=resolver
resolver             changed    appliable
  replace  nameservers[1]               192.168.15.100 -> 9.9.9.9
1 supplied, 1 changed, 1 appliable, 0 blocked
$ cixctl --host=... config apply --file=c.json --section=resolver
```

**An apply is the caller's own requests** (#783). The `ldap_groups` and
`ldap` sections change through `createLdapGroup`, `updateLdapGroup`,
`deleteLdapGroup` and `updateLdapConfig`, each asking its own permission
of the caller and refusing what that endpoint refuses: an app password
writing identities, a protected group, the last group granting
`identity:write`. Since ADR-0419 stage 1 every other section does the same
through its own operations (`putSystemSite`, `createDnsRecord`,
`setPkgPolicy`, `putSystemSysctl`, `createStorageRole`, `putDaemonConfig` and
so on), so an apply needs each section's own permission, not only
`config:write`
([ADR-0419](../adr/0419-the-host-configuration-round-trips.md)). The
`daemon` section renders exactly the fields `putDaemonConfig` takes, its
`port` being the port the HTTP listener is on, and an apply that changes
one sends the changed fields in one request, so a new port is bound at
once, as the endpoint does (#789). An applied
`sysctl` entry is set in the kernel at once as well as saved, as
`putSystemSysctl` does. Because an
apply runs other operations itself, it is not an MCP tool; `getConfig` and
`diffConfig` are.

**Send only the sections you are changing.** That is a real constraint,
not tidiness. The document carries running state alongside configuration
-- a container's `pid` and `status`, a volume's `created_at`, a
network's current `address`, a DHCP server's `running` -- so a whole
document fetched a minute ago can differ from live for reasons that have
nothing to do with what you edited. `--section=NAME` rebuilds the body
with just those sections; a name that is not in the file is an error
rather than a silently narrower request.

**A section is replaced whole.** Every field it renders must be present
and nothing else may be. An absent field is an error, never "leave this
one alone" -- that is what keeps the document you fetch and the document
you send the same language.

**Except what the section OBSERVES.** A container's `pid` and `status`,
a volume's `created_at`, what the kernel currently has under
`zswap.kernel`, the whole of `routes` -- those are reported, not set.
Each section declares them in the schema (`x-cix-config-state`), they
are left out of the comparison entirely, and they may be omitted from
what you send. So a document survives a change to itself (before this,
raising `zswap.max_pool_percent` and replaying the document you fetched
beforehand was refused, because its `kernel` mirror had gone stale), a
container restarting between fetch and apply no longer makes a whole
document unusable, and a hand-written section need not recite fields
the kernel decides. The plan reports them as `observed_fields`, so "no
changes" is never read as "nothing here moved".

A **redaction marker** is different and is still refused: a stale
observation means nothing, but `auth_token_set: false` against a host
that has a token reads as an instruction to clear it, and quietly doing
nothing about that would be worse than saying no.

**Each section declares how it may be written.** `replace` (9
sections) means one setter replaces it whole. `reconcile` (13) means it
is applied element by element: **what the document names is created or
updated, and what it does not name is removed** -- the same thing
`replace` already means for a list like `resolver.nameservers`. `manual`
(11) means it is changed through its own endpoints only: removing an
element there would destroy something this document cannot describe
well enough to recreate (a volume's data, a container's processes), or
the section is an observation with no setter at all (`routes` is the
kernel's own table). `ldap_users` is `manual` for a subtler reason --
a password renders as a marker, so a user created from this document
would be one nobody can log in as.

A `manual` section carrying real changes **refuses the whole request**
with nothing touched. The plan comes back with the refusal, so the
reason arrives with the evidence for it:

```json
{
  "sections": [
    { "name": "containers", "apply": "manual", "status": "changed",
      "appliable": false,
      "reason": "applying \"containers\" means creating, updating and deleting individual resources, which this endpoint does not do yet (ADR-0292) -- use that section's own endpoints",
      "changes": [ { "path": "[web].image", "op": "replace", "from": "base", "to": "dev" } ] }
  ],
  "summary": { "sections_supplied": 1, "sections_changed": 1, "appliable": 0, "blocked": 1 }
}
```

An array element is named by its identity key (`[web]`) rather than its
index, because comparing by position reports one insertion at the front
as "everything after it changed". Where a declared key does not uniquely
name the elements in the document at hand, the comparison falls back to
position and says so in `compared_by_position` rather than answering
confidently from a wrong pairing.

**Secrets cannot be set here.** The document never carried the value, so
there is no spelling for one -- sending back a `..._set` marker that
differs from live is refused by name. Applying a section that has a
secret behind it (the repo URL, the artifact base URL, the LDAP client
settings) leaves that secret exactly as it was.

**What `appliable` promises, precisely.** It comes from running the real
apply code in dry-run, so it checks the document's shape: fields present,
types right, nothing derived or redacted being changed. It cannot check
whether a subsystem will accept the *values*, because none of them offer
a way to ask without doing. So an apply can still fail after its plan
validated -- the response says per section what was applied and which one
stopped it, and returns `500` rather than pretending the whole thing was
atomic.

## A container's consoles are declared, not assumed (issue #248)

A console used to be the same thing for every container: `/usr/bin/bash`, with an argv of exactly one token. That was wrong in both directions. A container built from a minimal image without bash got a console session that opened and instantly died — a `101 Switching Protocols` followed by nothing, which looks like a broken daemon rather than a missing binary. And a console that genuinely needed arguments (`tail -F /var/log/messages`, `chronyc tracking`) could not be expressed at all, because the argv had room for one string.

What a useful console is depends entirely on the workload, and the daemon cannot know. So the container says:

```
POST /v1/containers
{
  "name": "jump", "image": "jumpbox",
  "consoles": [
    { "name": "shell", "cmd": ["/usr/bin/bash", "-l"] },
    { "name": "logs",  "cmd": ["/usr/bin/tail", "-F", "/var/log/messages"] }
  ],
  ...
}
```

```
GET /v1/containers/jump/console               -> the FIRST declared console ("shell")
GET /v1/containers/jump/console?console=logs  -> that one
GET /v1/containers/jump/console?console=nope  -> 404, listing what IS declared
```

**Order is significant**: the first entry is what an attach with no `console` parameter gets. That is deliberately not a separate `default` flag, which could disagree with the list it points into.

**A container that declares nothing has no console**, and says so — `409`, rather than attaching to a command nobody chose:

```
GET /v1/containers/dns-1/console
-> 409 {"error":"this container declares no console, so there is nothing
         to attach to -- add one to its definition"}
```

That is the intended outcome for most of this platform's own containers, not a gap: `dns`, `ldap`, `syslog` and `chrony` images each hold one static binary and no shell, so there has never been anything for a console to run. Both clients render it as "this container declares no console" instead of offering a control that cannot work.

**There is no way to name a program the container has not declared.** ADR-0261 removed the `cmd` query parameter and `POST /containers/{name}/exec` together, so `consoles` is not the *published* surface — it is the *only* one. Removing one and keeping the other would have left the model claiming to be declarative while the same hole stayed open under a different name.

This narrows a real capability and the cost is accepted knowingly: a scripted, non-interactive query is no longer a single request. Every diagnostic in this repository's own tooling used that endpoint. The trade is that a debugging tool becomes something a container *declares*, and changing what you can debug with means editing a recipe — the set is meant to be fungible, not fixed at image-build time.

A declared command whose binary is missing fails at exec and is reported as an error naming it, not as a session that opens and dies.

From the CLI:

```
cixctl container run --name=jump --image=jumpbox --console='shell=/usr/bin/bash -l' --service='jumpbox=/usr/bin/bash /usr/local/bin/jumpbox-start.sh'
cixctl container console jump                  # first declared
cixctl container console jump --console=logs   # by name
```

The `--console=NAME=/path args` form splits the command on spaces, so an argument containing a literal space cannot be written that way — a real limit, and the reason a deployment (`recipes/deployment/<name>@<version>.json` in cix-recipes, a real JSON array with nothing to lose in quoting) is the better place to declare anything non-trivial.

## The console is a real terminal: size and type

A full-screen program — `htop`, `btop`, `vim` — asks the terminal two questions before it draws anything: *how big are you* (`ioctl(TIOCGWINSZ)`) and *what can you do* (`$TERM`, naming an entry in the terminfo database). This endpoint used to answer neither. A PTY is created at the kernel's default of 0×0 and nothing ever sized it, and nothing ever set `$TERM`.

The result was not an error, which is what made it easy to miss. Measured against a real host before the fix: `stty size` reported `0 0` and `$TERM` was `linux` — `cixd` runs as pid 1, so it hands on the kernel console's own terminal type. ncurses does not fail on that; it falls back to the terminfo entry's own `lines#`/`cols#`. So `vim` started normally and drew itself a 24-line screen. Full-screen programs *ran*, in the top-left 80×24 corner of whatever the operator's terminal really was, and no resize ever reached them. A plain shell needs neither answer and never noticed.

Three optional query parameters answer both questions at attach time:

```
GET /v1/containers/jump/console?term=xterm-256color&cols=203&rows=51
```

Omitting any of them takes the documented default (`xterm-256color`, 80, 24) rather than erroring — a caller with no terminal of its own, such as a piped `cixctl`, is making an ordinary request. Sending a *malformed* one is a `400`: a caller that tried to say something specific and got it wrong should hear so rather than silently receive a terminal of a different size than it believes.

They are query parameters rather than headers for one decisive reason: a browser's `WebSocket` constructor cannot set request headers at all. A header would have worked for `cixctl` and been permanently unreachable from the dashboard — the same feature with two different capabilities depending on the client.

That reasoning applied to `X-Cix-Exec-Cmd` too, which sat alongside them as a header and was exactly the split it warns about: `cixctl --cmd` worked and the dashboard could not offer it at all. It became the `cmd` query parameter for that reason — and ADR-0261 has since removed it altogether, along with the exec endpoint. The lesson it was carried here to teach still stands: a capability reachable from one client and not the other is one capability with two behaviours, which is worse than not having it.

**Resizing a session already in progress** uses the WebSocket's own opcodes rather than any new framing. RFC 6455 already distinguishes a UTF-8 text message from an opaque binary one, so that distinction carries the two kinds of traffic:

| Frame | Meaning |
|---|---|
| BINARY (client → server) | Keystrokes. Written verbatim to the process's stdin. |
| TEXT (client → server) | A control message about the session itself. |
| BINARY (server → client) | PTY output. |

The only control message today is a resize:

```json
{"type":"resize","cols":120,"rows":40}
```

Applying it to the PTY makes the kernel raise `SIGWINCH` on the running program, which is the whole mechanism — the daemon sends no signal itself. A control message that is malformed, of an unknown type, or out of range is **ignored and the session continues**: a presentation hint is not worth killing a live shell over.

Both clients already sent keystrokes as BINARY before this, so nothing was relying on TEXT carrying input.

`cixctl console` sends its real terminal size and `$TERM` on attach, and installs a `SIGWINCH` handler that sends a fresh size whenever the local window changes — so resizing the terminal resizes the remote program. When stdio is piped it has no terminal to describe and sends nothing, taking the defaults.

The container must actually carry the terminfo entry being named. The `ncurses` package installs the full database — 2903 entries at `usr/share/terminfo`, including `xterm` and `xterm-256color` — and anything linking `libncursesw` already depends on it, so an image with `htop` or `vim` in it has this by construction.

Both clients use this. `cixctl console` sends the terminal it is running in; the dashboard measures its own character cell, works out how many columns and rows fit the pane, and sends those — then a resize control message whenever the pane changes. The dashboard's renderer is a full VT written for it ([ADR-0243](../adr/0243-the-dashboard-terminal-is-a-real-vt.md)), so full-screen programs render there too.

## Host authentication (ADR-0144)

One rule applies uniformly, not per-endpoint: **every operation needs a session (or an [app password](#every-operation-declares-the-permission-it-requires-adr-0317)) holding the permission its `x-cix-permission` names**, except the four `public` ones — `POST /login`, `POST /logout`, `GET /health` and `GET /whoami` (the full model is [below](#every-operation-declares-the-permission-it-requires-adr-0317)). A session is an `Authorization: Bearer <token>` from `POST /login`. No valid session answers `401`, with the message `authentication required -- POST /v1/login first`; a valid session whose user lacks the permission answers `403` with `{"error": "...", "permission": "<word>"}`, because logging in again cannot fix that. The dashboard's static assets are not API operations and stay open. `openapi.yaml`'s `components.securitySchemes.bearerAuth` carries this note once rather than repeating it on every operation.

The check runs once per request, after the generated route table has matched the operation and before anything else about the request is looked at — so an unknown `/v1/...` path is a `404` with or without a session, and an unauthenticated caller cannot learn an operation's query-parameter contract from its `400`s. Until [#541](https://git.home.arpa/itdlabs/cix/issues/541) the check ran before routing and decided by path: every non-`GET`, plus the container console and the identity reads, with login and logout exempted by name. Those exceptions are annotations now, and `apigen` refuses a spec that leaves one out.

**`HEAD` is authorized as its `GET` ([#498](https://git.home.arpa/itdlabs/cix/issues/498)).** `HEAD` is answered for the dashboard's static assets, with every header a `GET` would carry (`Content-Length` is the file's real size) and no body. It is **not** answered for `/v1/...`: the router is keyed on the methods this document declares and none declares `HEAD`, so making the API `HEAD`-aware would be a contract change. But a `HEAD` of an API path is authorized against the `GET` it shadows before it is refused, so it answers `401` or `403` exactly as that `GET` would, and `404` only when the `GET` would have been allowed. A gate that a change of verb can step around is not a gate.

```
POST /v1/login
{"username": "alice", "password": "correct horse battery staple"}
-> 200 {"token": "6245f4...", "expires_in_seconds": 900}

POST /v1/containers            (every later request)
Authorization: Bearer 6245f4...
{"name": "web-1", ...}
```

**Gating only ever activates once someone exists to gate for.** It is active while at least one enabled user **who has a password** holds `identity:write` (#720) — the permission that changes who holds what, and so the one that can grant every other. Until then every operation answers without a session: a fresh install, or one where nobody has been given that permission yet, can never lock itself out of its own API. Giving a user with a password `identity:write` — putting them in a group that holds it, which includes any group named in `admin_groups` — or setting the password of a user who already holds it, activates gating for every subsequent request. So creating the first administrator and then setting its password, in either order, never locks anyone out. There is no in-band break-glass credential (nothing reachable over this API bypasses gating once it is active, by design) — the recovery path for a genuine lockout requires physical/hypervisor console access instead: `cix-recover`, a second boot option on the installer media, resets `admin_groups` and the permission mapping on an already-installed system after a real typed confirmation. See [`docs/guides/security.md`'s break-glass recovery section](../guides/security.md#break-glass-recovery-adr-0146) and [ADR-0146](../adr/0146-ldap-startup-resync-and-break-glass-recovery.md).

**One user cannot lock everyone out of logging in ([ADR-0394](../adr/0394-one-users-sessions-never-refuse-another-users-login.md), #738).** A user holds at most 16 sessions; a login past that ends that user's own least recently used session, and a full table (64) ends the least recently used session of the user holding the most. A login is never refused for room, and each ending is in the audit log.

**Reads were open until #541, and the first two gated were the ones describing people ([#490](https://git.home.arpa/itdlabs/cix/issues/490)).** `GET /system/hostauth/sessions` and `GET /ldap/users` (and one user by name) were gated before any other read, and the reasoning still says what they give away. The session list carries `expires_in_seconds`, which counts down and refreshes on use — polling it tracks a live operator's working window. The roster is not a list of names but a profile per account: `mail`, `givenname`/`sn`, `homedirectory`, `loginshell`, `ssh_public_key`, `primarygroup`, `secondary_groups`, `has_password`, `disabled`. Gating them costs name resolution nothing: `nslcd` resolves over LDAP against the directory server — `uri`/`base`/`binddn`/`bindpw` in the `/etc/nslcd.conf` this daemon writes — not through this API. The same holds for every read since #541: nothing in the tree reads the API but the dashboard, `cixctl` and the tests.

**Whether gating is actually in force is reported, and its precondition is protected (#370, restated by #541).** This host once answered unauthenticated writes for four days and nothing anywhere said so — `/health` returned `{"status":"ok"}`, nothing was logged at boot, and the dashboard rendered an open box exactly like a secured one. Two things follow:

- **It is visible.** `GET /system/hostauth/config` carries a computed `gating_active`, `GET /health` carries `auth_gating_active`, the log store gets a `warning` at every boot where gating is inactive, and the dashboard shows a banner. `status` in `/health` deliberately stays `"ok"` — a fresh install has no one holding `identity:write` by design and would otherwise report unhealthy forever, and liveness and authentication are different questions. `/health` is `public`, so the field reaches the operator who needs it.
- **Nothing ordinary may leave nobody holding `identity:write`, once someone does.** Refused with `409`: deleting the only group that grants it to anyone, or changing that group's `gidnumber` (members carry gids and nothing rewrites theirs when the group's own gid moves, so it empties); deleting, disabling, or removing from those groups the last user who holds it; taking it from the last group that grants it through `PUT /system/hostauth/permissions/{group}`; and a `PUT /system/hostauth/config` whose `admin_groups` would do the same. **Renaming a group is allowed** — [ADR-0147](../adr/0147-ldap-user-group-rename.md) moves its grants with it. Two limits keep this from obstructing anything else: **only the last holder is protected** (while another remains, removing one is ordinary), and **only turning ACTIVE gating off is refused**, so granting permissions before any user holds them still works and remains the normal way to enable gating for the first time.

Deliberately *not* done: making gating fail closed when its precondition is broken. That would turn an orphaned configuration into an API lockout recoverable only via `cix-recover` on a shell-less host. State arriving from outside the API — a restored config, or a reinstall — still cannot be refused, which is what the visibility half is for. See [ADR-0268](../adr/0268-gating-is-visible-and-its-preconditions-are-protected.md).

**Sessions are a sliding idle window, and they survive a restart** ([ADR-0325](../adr/0325-a-login-survives-a-restart.md)) — the host keeps each session as the sha256 of its token, never the token, so a release deployed or a reboot does not sign anyone out; a session whose window lapsed while the daemon was down is gone, as it would have been. `idle_timeout_seconds` (`PUT /system/hostauth/config`) refreshes on every request that presents a still-valid token; `0` means something deliberately stronger — no session reuse at all: a token is consumed the instant it is checked once, by a read as much as by a write, and every subsequent request needs a fresh `POST /login`. Only `public` operations leave a token untouched. The dashboard sets the timeout on the host's **Sessions** tab. Because this `PUT` replaces the whole config, and an omitted `ldap_*` field reverts to disabled, the dashboard reads the current config first and writes every field back with only `idle_timeout_seconds` changed.

**Session introspection (ADR-0152)**: `GET /system/hostauth/sessions` lists every currently active session: `username`; `expires_in_seconds`, `null` specifically for the `idle_timeout_seconds=0` single-use case, since no fixed "expires in" applies there; `logged_in_at`, when `POST /login` issued it, in Unix seconds; and `source_ip`, the address of the client that logged in, as cixd saw it on the TCP connection. Both are recorded at login and never updated by use, so a token carried to another machine still shows where it was issued. The raw token itself is never included — it is shown exactly once, in `POST /login`'s own response, and never again anywhere. `DELETE /system/hostauth/sessions/{username}` revokes every active session for that user at once ("log out everywhere") rather than one specific session — the only genuine per-session identifier is the raw token, which this API deliberately never surfaces again after issuance, so there is no safe way to target just one. Always `204`, even for a user with no active session (the same idempotent posture `POST /logout` has for an unknown token).

**Self-introspection, distinct from admin introspection, and deliberately non-mutating (ADR-0164)**: `GET /system/hostauth/sessions` (above) answers "who's logged in, from an admin's point of view" — `GET /whoami` answers the narrower "is *my own* current token still good, and what may I do". It is `public`, so any caller reaches it, and the authorization check never looks at its token: it does not refresh a session's sliding idle window, and — the case that motivated it — it does not consume a single-use (`idle_timeout_seconds: 0`) token the way any other authenticated request would. `cixctl`'s own interactive shell prompt (`host.site.tld>` unauthenticated, `host.site.tld#` authenticated, refreshed after every `login`/`logout` command) is built on it, and the dashboard asks it once on load to tell a lapsed stored session from a live one.

**One directory, two interchangeable ways to check a password.** `POST /login` always checks against this platform's own LDAP user store (`POST /ldap/users`, below) — the same store, the same `passbcrypt` field, regardless of which path answers. With `ldap_enabled: false` (the default), it's a local, in-process bcrypt check, no network call. With `ldap_enabled: true`, a real LDAP simple-bind is attempted first against each server in `ldap_servers`, in order (a hand-rolled minimal LDAPv3 client, `daemon/src/ldapclient.c` — no `libldap` dependency, matching this project's own precedent for the daemon's other wire protocols); the first server to answer authoritatively — a successful bind, or a real credential rejection — decides the outcome, and only when every configured server is unreachable does this fall back to the local check. The fallback changes *availability*, never *which password is actually correct*.

**A login waits for its check; nothing else does** ([ADR-0340](../adr/0340-a-credential-is-checked-off-the-loop-and-the-request-waits-for-it.md), [#609](https://git.home.arpa/itdlabs/cix/issues/609)). The bcrypt comparison alone was measured at about 350 ms on 192.168.15.95, and a login with every LDAP server down waits out each one's 3-second timeout first. Both used to run on the daemon's single event loop, so every operator's dashboard and every `cixctl` command froze for the length of somebody else's login. The check now runs in a helper process: `POST /login` is held until it finishes and still answers `200` with the token in one round trip, while the loop goes on serving everything else. At most half the host's CPUs check at once and 32 more logins may wait their turn; one arriving beyond that is answered `503` with `Retry-After: 1` -- the box is busy, which says nothing about the caller, so unlike `429` it is not counted as a failure.

### Every operation declares the permission it requires (ADR-0317)

Each operation in `openapi.yaml` carries `x-cix-permission`, naming the one permission a caller needs. The words come from the spec's own top-level `x-cix-permissions` list, a closed vocabulary:

- `public`: no session needed. `POST /v1/login`; `POST /v1/logout`, which revokes only the token it is given and is idempotent, so requiring a live session would turn a repeat logout into a `401`; `GET /v1/health`; and `GET /v1/whoami`, which answers "am I logged in, and what may I do" to a caller who may not be.
- `authenticated`: any valid session. Today that is the event stream (`GET /v1/events`, `GET /v1/events/status`) and a user's own app passwords (`/v1/whoami/app-passwords`): operations every user may perform on their own account.
- `<area>:read|operate|write` for the areas containers, images, volumes, networks, storage, devices, packages, services, identity, pki, schedules, config and system. `operate` changes the running state of something that exists without creating or destroying it; today that is container start, stop, pause, unpause and service start, stop and restart.
- `containers:console`: an interactive shell in a container, which is more than any `write`.

`apigen` refuses to generate if an operation has no permission, names one outside the list, or names two, so an endpoint with no stated authorisation cannot be added. Each permission is generated into the route table, and the dispatcher checks it there ([#541](https://git.home.arpa/itdlabs/cix/issues/541)).

### A secret a caller TYPES is marked `format: password`

Nine request fields carry it: `POST /login`'s `password`, the `passphrase` on `POST /pki/export` and
`POST /pki/import`, the `token` on the add and update of both `/pkg/sources` and `/pkg/repositories`,
`LdapUserCreateRequest`'s `password`, and `LdapConfig`'s write-only `bind_password` (`PUT /ldap/config`). It changes nothing on the wire -- it is OpenAPI's own standard hint
that a value is a secret being entered -- and the dashboard renders such a field obscured, because since
[ADR-0338](../adr/0338-the-dashboard-renders-from-the-contract.md) a form is generated from this schema and
a generated `type: string` would otherwise be a plain text input showing the password as it is typed.

**It is deliberately NOT on `AppPasswordCreated.password`**, which is the one place a secret travels the
other way: that field is a generated app password in a *response*, shown once so an operator can copy it,
and obscuring it would defeat the only reason it is returned.

**A structured secret is marked `x-cix-secret: true`** ([ADR-0422](../adr/0422-a-cli-flag-is-a-field-name-and-a-command-is-the-default-rule.md)):
deployment apply's `secrets` map and a restore's `deployment_secrets` file, which no string format can
mark. Both marks mean the same to cixctl: the value is given as `@PATH` or `-` (stdin), never typed on the
command line. `apigen` fails the build on a request field whose name ends in a secret word (`password`,
`passphrase`, `token`, `secret`, `secrets`, `private_key`, `key_pem`) and carries neither mark, and an
object field whose schema holds a secret field counts as a secret too. Twelve request fields are marked
(measured 2026-12-07).

### An integer that is a moment is marked `format: unix-seconds`

Thirty-eight response properties carry it -- every `*_at`, `*_until` and `*_unixtime`, plus `created`,
`at`, `last_attempt` and a stall record's `ts`. It changes nothing on the wire: the value is the same integer of Unix seconds it
always was. What it changes is that the fact is now **machine-readable**, so the dashboard renders a
moment from the contract instead of from its own arithmetic -- there were twenty separate
`new Date(x * 1000)` call sites before it, and two of them printed a bare clock time for a block that may
lift tomorrow.

**Zero means absent.** No instant this daemon reports is legitimately 1970-01-01, and two properties say
so outright (`blocked_until` is *"0 if it is not currently blocked"*). A reader of this format must render
`0` and `null` the same way, as absent; the dashboard's `formatInstant()` is the one place that decides it.

**It is coined, not borrowed**, which is the one thing worth knowing before copying it elsewhere. OpenAPI
has no standard format for an epoch integer, and the pattern usually recommended is `format: int64` plus a
description saying "Unix seconds" -- which is precisely the shape no generated client can act on. The
spelling is therefore the phrase this contract's own prose already used. Two properties that previously
carried `format: int64` were changed to it: an instant is implicitly 64-bit, and OpenAPI allows one format.

A `type: string` property with `format: date-time` is unaffected and stays as it is -- an RFC 3339 string
is already self-describing. `test_apigen` refuses an **integer** whose name ends `_at`, `_until` or
`_unixtime` and whose block declares no format, because a convention nothing checks is one the next
property quietly skips. Note what that gate relies on and the renderer must not: a gate may read a
property's name, a renderer may only read its contract.

Durations are a separate question and deliberately unanswered: `expires_in_seconds`, `window_seconds` and
sixteen others are counts rather than moments, they have no format, and they must not borrow this one.

**Eight of the thirty-eight are declared but not yet reachable** (measured 2026-10-17: 29 reach
`CIX_API.FIELDS`), and this is a real limit rather than an oversight. apigen emits `CIX_API.FIELDS` per
*named* component schema, so a property of an inline nested object -- a pipeline run's `ended_at`, a
measurement's `measured_at` -- carries the format in this document and does not reach the renderer, which
would therefore print a bare integer. Those cells keep calling `formatInstant()` by hand until the object
they belong to is a named schema. Do not read the gap as permission to skip the format: the contract is
where the fact belongs either way, and promoting the schema is what makes it usable. A schedule's
`next_run_at` and `last_run_at` were on this list until apigen learned to read `allOf`, below; a file's
`modified_at` until `BuildLogEntry` was named.

### A property is written in block form, never as a flow mapping

`restarts: {type: integer}` is valid YAML and apigen refuses it. apigen reads a property's `type`,
`enum`, `items` and the rest one key per line below the property's name; a flow mapping puts them all
on the name's own line, where nothing looked, so until 2026-10-16 such a property was recorded with no
type at all and every generated consumer read it as a string. Fifteen were written that way, all in the
service schemas: `Service.pid`, `restarts`, `restart_delay_seconds` and `stop_timeout_seconds` reached
the dashboard as strings, `on_exit` and `type` lost their enums (a generated form would have offered
free text), and `cmd` and `after` lost their item type. They are block form now, and apigen refuses the
flow form for a property and for an array's `items` -- refusal rather than a smarter parser, because a
generator that silently mis-reads is the failure every other check in apigen exists to prevent. An
`example:` value may still be written in flow form: it is data, not a property definition.

### `allOf` is merged, in the one shape this contract uses

Eight schemas compose another: `Schedule` is `ScheduleWrite` plus what a schedule reports about itself,
the three pipeline rows are `PipelinePosition` plus their own fields, `PkiCertIssued` is `PkiCert` plus
the key, and the three recipe details are their recipe plus its content. Until 2026-10-17 apigen read
none of them -- an `allOf`'s own properties sit four columns deeper than a plain schema's, under a list
item -- so all eight generated no fields, nothing could render them from the contract, and
`test_apishape` checked none of the pipeline's item keys. apigen now merges them: the referenced schema's
fields, required names and array properties first, then the schema's own.

It reads exactly the shape used here, `allOf: [ {$ref: X}, {type: object, properties: ...} ]`, and
refuses a second `$ref`, any other kind of member, a `$ref` naming no schema, and an `allOf` whose base
is itself an `allOf` -- each with a `test_apigen` case. A refusal rather than a general implementation,
because a composition apigen half-understood would generate a plausible field list that is wrong.

### An inline object the dashboard renders gets promoted to a named schema

The same limit, stated as the rule it implies. `Dhcp.static`'s items were an inline `type: object` with
three properties, and the dashboard's reservations table therefore had to be told their types by hand --
which it was, by being handed a schema name (`DhcpReservation`) that did not exist. Nothing failed: a
missing schema means every column takes its type from nothing, which is indistinguishable from correct for
a string column and wrong for every boolean, array and instant. `test_web_tree` refuses an unresolvable
schema name now, and it found four more the same way, all of them shipped (`DnsServer`, `LdapServer` and
`NtpServer` are each `*Binding`).

So: **if a surface renders an object, that object is a named schema here.** `DhcpReservation` is promoted
out of `Dhcp.static.items` and `$ref`'d back into it, which changes nothing on the wire and gives the three
properties somewhere to carry their own descriptions. `ContainerConsole` is promoted out of
`Container.consoles` the same way, for the container page's consoles table.

The create form drew the rest (#592). `ContainerCreateRequest.consoles` carried a second, inline copy of
`ContainerConsole` with the constraints on it; it references the one schema now and the constraints live
there. A service's `ready` probe is `ServiceReady`, a `devices` entry's object form is
`DeviceGrantRequest` (a bare id is still shorthand for it), and the two role declarations are
`DnsServerRole` and `LdapServerRole`. None of this changes a byte on the wire. What did change is that
`ldap_client` and `ldap_allow_groups`, which the daemon has always read, were described only in the
operation's prose and declared nowhere in the schema -- so nothing generated from it offered them.
They are declared now. apigen emits `of: "<Schema>"` on a field that holds one of these, and the
dashboard draws it as a group of that schema's fields, or as rows of them, instead of a JSON box.

**And an array's item that declares `required` is always a named schema; apigen refuses one written
inline** (#605). The contract-vs-daemon gate (`test_apishape`) is handed an array's item keys only when
the item is a `$ref`, so an inline item's `required` reached nothing. Fifteen did, wherever they were
written: twelve in component schemas, two inside inline 200 responses, which are promoted whole
(`BuildEnvironments`, `PkgVerifyReport`), and `PipelineRun.stages`, nested one inside another. They are
named now (`PipelineRun`, `PkgDriftEntry`, `PkgBadVersion`, `HostInterfaceStats` and the rest). The two
`networks` items stay two schemas, because `HostInterfaceStats.name` is an interface and
`ContainerNetworkStats.name` is a network. The gate walks one level into an array, so the item keys of
`Device.interfaces` and `PipelineRunStage` are declared but still unchecked.

### A property's `title` is the operator's label, and its description's first sentence is the hint

Two standard JSON Schema keywords doing the two jobs a form needs, so neither is an extension:

```yaml
sn:
  type: string
  title: Surname
loginshell:
  type: string
  title: Login shell
  description: >
    An absolute path that exists in the image this user logs into --
    /usr/bin/bash, never /bin/bash: this project's minimal images ship
    no /bin entry but sh.
```

**`title` is the label.** Without one the dashboard de-cases the schema key, which is all it can do, and
real forms rendered **"Sn"**, **"Ip"**, **"Uidnumber"** and **"Givenname"** — the API's own vocabulary
pointed at a person. `web-ux-guidelines.md`'s fifth principle forbids exactly that, and its Primitives
board states where the fix belongs in one line: *"a label that needs to differ goes in the contract, not in
app.js."* `apigen` refuses a `title` of 48 characters or more, because at that length it is a description
wearing a label's clothes.

**The first sentence of `description` is the field's hint**; the whole description stays available on
hover. That is a writing convention rather than a second key, and it was chosen by measurement: across
this contract's 684 property descriptions, **89% have a first sentence that works as a hint on its own**,
mean 81 characters. So a description leads with what an operator needs and lets the reference detail
follow — which is better technical writing anyway. An opening of *"Optional."* or *"(ADR-0144) …"* is the
thing to fix, not a reason for another field.

Both gates are **self-scoping**, because the contract has 385 request-schema fields and the dashboard
renders 35 of them today: `test_apigen` fails a schema that carries `title` on *some* of its fields and not
others, and fails a *titled* field whose description runs past 160 characters before its first sentence
break. A schema nobody has started is not judged; one that has started gets held to finishing.

### `x-cix-ui`: the one override, for what the schema cannot say

A generated form derives its control from the field's own facts -- an `enum` is a select, `minimum`/`maximum`
are a number input's bounds, `format: password` is obscured, `type: boolean` is a checkbox. **`x-cix-ui`
names a control where no fact in the schema can**, and it has four values:

```yaml
content:
  type: string
  x-cix-ui: textarea
```

`textarea` is for a string that is a **document** -- an image recipe, a deployment, a config file, a
PEM block. JSON Schema has no way to distinguish one line of text from twenty, so without this the contract
describes a recipe exactly as it describes a hostname and a form would render it in a 15rem text box. The
other three (#592): **`lines`**, an array of strings typed one per line -- an argv, or a boot console that
carries commas of its own (`ttyS0,115200n8`), where a comma list cannot hold one item; **`tristate`**, a
boolean whose absence means a default only the host knows (`userns`), so a form offers "host default"
rather than sending `false`; and **`bytes`**, an integer that is a size, typed with a unit and sent in
bytes, because JSON Schema has no unit.

Two more facts a form reads that are standard JSON Schema rather than extensions: **`nullable: true`**,
whose empty value is `null` (a storage migration to no disk is the default placement, a volume owner left
empty is root) and which apigen reads in OpenAPI 3.0's spelling as well as `type: [x, "null"]`; and
**`x-cix-destructive: true`**, which `factoryReset` and `resetPki` carry now, so any client confirms them
because the contract says so.

Two rules keep it from becoming a second place where the dashboard is designed:

- **`apigen` refuses any other value**, naming the set, because an unknown control would fall through to a
  plain text input: the field would be silently wrong rather than visibly broken. Generation is when a
  contract typo is cheap.
- **Reach for it only when the derivation has nothing to work from.** A free-form object
  (`additionalProperties`) needs no annotation and gets none -- the dashboard renders `type: object` as a
  JSON textarea on its own, because a one-line input is never right for JSON. If a control can be derived,
  it is derived.

**And where operation-level prose goes.** Each hand-written form used to carry a paragraph under it
explaining the operation; a generated form renders each field's own `description` as that field's hint and
has nowhere to put a form-level one. That is the right pressure: those paragraphs were almost always *about
one field* -- the recipe's JSON shape, what happens to an unmatched `{{SECRET:KEY}}` token -- and they now
live in that field's `description`, where the CLI's help and this document get them too.

**Which groups hold which permissions ([#540](https://git.home.arpa/itdlabs/cix/issues/540)).** `GET /system/hostauth/permissions` returns `{"vocabulary": [...], "groups": {"<group>": ["containers:read", ...]}}`, and `PUT /system/hostauth/permissions/{group}` with `{"permissions": [...]}` replaces one group's set. A user holds the union over every group they are in, read on every request, so a grant or a membership change takes effect on the next request of a session already open. A word outside the vocabulary is a `400` naming it. `GET /whoami` reports the caller's own set as `permissions`.

The mapping is the one stored statement; `admin_groups` in `hostauth-config` is derived from it -- the groups holding every permission. A `PUT /system/hostauth/config` naming a group grants it every permission, and a group that held every permission and is no longer named loses its entry. On the first start after upgrading to #540, each existing admin group was granted every permission, so nobody gained or lost anything. Deleting an LDAP group removes its entry, so a new group of the same name inherits nothing; renaming one moves its grants.

**Standard groups ([#542](https://git.home.arpa/itdlabs/cix/issues/542), ADR-0317 section 7).** A host is given four groups, in the directory and in the mapping: `cix-admins` (every permission), `cix-operators` (`public`, every `read`, every `operate`), `cix-readers` (every `read`) and `cix-agents` (`mcp:call` and every `read`, the group for an MCP agent, ADR-0368). The sets are derived from the vocabulary by suffix when a group is provisioned. After that a group holds what it was saved with: a permission a later build adds reaches an admin group by itself (ADR-0369), and any other group only by an operator's grant. It happens once per host and group — `hostauth_config.json` records each one done by name — so a standard group you delete stays deleted, and a standard group a later build adds still reaches a host that has the others, the same rule the default package sources and schedule follow. A group that already exists under one of those names, in the directory or the mapping, is never re-granted: on a host whose own admin group is already called `cix-admins`, that group keeps exactly what it had. They start with no members, so they change nothing until someone is put in one.

**App passwords: machine credentials ([#543](https://git.home.arpa/itdlabs/cix/issues/543), ADR-0317 section 8).** A script, CI job or agent does not log in; it presents an **app password** on every request as HTTP Basic:

```
POST /v1/ldap/users/agent-1/app-passwords        (identity:write)
{"name": "ci"}
-> 201 {"name": "ci", "created": 1790720000, "password": "3f9c..."}   (shown this once)

GET /v1/containers
Authorization: Basic base64("agent-1:3f9c...")
```

- **It carries exactly its user's permissions**, so least privilege for a machine is a dedicated user in a narrower group -- there are no per-credential scopes. There are two exceptions, and both take a login session. `authenticated` means a *session*, so an app password cannot manage app passwords through `/whoami/app-passwords`, and a leaked one cannot mint successors that outlive its revocation. `identity:write` is never an app password's either ([ADR-0370](../adr/0370-an-app-password-never-writes-identities.md)), even when its user holds it: an app password cannot create or change users, groups, permissions or app passwords. It is the credential an agent or a script holds, and one that could would be able to widen its own reach.
- **The owner may name users whose app passwords do write identities** ([ADR-0410](../adr/0410-a-named-users-app-passwords-may-write-identities.md)): `app_password_identity_writers` in `PUT /system/hostauth/config`, at most 8, optional and unchanged when absent. For a user on that list, `identity:write` is decided by its groups like any other permission, through its app passwords too. It exists for one site agent (lab) that manages the site's accounts; the list is empty by default, which is ADR-0370 unchanged. **Even then, only ordinary identities** ([ADR-0411](../adr/0411-an-app-password-never-writes-an-identity-that-can-write-identities.md)): an app password never changes an account that holds `identity:write`, `system:write` or `config:write` (every admin among them), a group that grants one, a membership of such a group, permissions or the host-auth configuration. Each answers `403` naming the identity and takes a login session, so an agent cannot take over an admin's account or make itself one. `protected_groups` in the same configuration lists further groups protected the same way, with their members ([ADR-0413](../adr/0413-an-owner-listed-group-is-protected-like-an-identity-writing-one.md)), for a group whose writes the owner does not delegate, such as an agent group.
- **Some deployments are the owner's alone** ([ADR-0412](../adr/0412-an-owner-only-deployment-changes-only-from-an-owners-session.md)): `owner_only` in `PUT /system/hostauth/config` names deployments, and `owner_users` names the owners. For anyone but an owner's *login session* (never an app password, never another admin), every operation on a marked deployment, its container (same name) or a volume that container mounts answers `403`, except its status reads (`getDeployment`, `getContainer`, `getContainerStats`, `getVolume`, `getVolumeUsage`, `getVolumeBackups`). Reading its files, opening its console, creating a container or deployment by its name, or mounting its volume elsewhere are refused too. Once `owner_users` names anyone, only an owner's login session changes the host-auth configuration or an owner's own account, so no other session can become an owner; until he names himself, any admin session could. Server registrations naming a marked container are refused too. Marked containers still follow rolling packages and image recipes; the guard covers requests, not the daemon's own rolls.
- **The main password is not accepted per request** -- it goes through `POST /login` and a session. Basic is checked against the user's app passwords only.
- **cixd checks its own store on every request**, which is what makes revocation immediate and what makes it work on a host with no LDAP server at all. A bcrypt comparison costs about 350 ms on 192.168.15.95, so a verified secret is remembered in memory against the stored hash it matched (as a SHA-256); the memo is only ever reached through a hash the store still holds, so revoking one ends it at once. A user holds at most 8.
- **The first use of one waits for its check, off the event loop** ([ADR-0340](../adr/0340-a-credential-is-checked-off-the-loop-and-the-request-waits-for-it.md)). A secret the memo has not seen needs that comparison, which runs in a helper process: the request is held until it finishes and then answers as it otherwise would, about 350 ms later, while every other request goes on being served. If no check can start -- at most half the host's CPUs run at once, and 32 more may wait -- the request is answered `503` with `Retry-After: 1`. That is not a failed authentication and does not count toward the [#547 throttle](#per-source-ip-throttling-for-failed-https-handshakes-adr-0134). Creating one makes its secret and hash off the loop too ([#610](https://git.home.arpa/itdlabs/cix/issues/610)), so a `POST` to either app-passwords endpoint waits about 350 ms for its `201` and can answer the same `503`.
- **They are rendered into glauth** as `passappbcrypt`, hex-encoded like `passbcrypt` (measured against the pinned glauth 2.4.0 source), so the same credential works for an LDAP bind. That is a copy for LDAP clients, made only when a glauth server is registered; it is never how the API authenticates.
- **Audited by name**: a request made with one is logged as `user (app-password NAME)`.
- `GET /whoami` describes a *session*, so it answers `authenticated: false` to a request carrying only an app password.

### What a read is, and what a change makes stale (`x-cix-read`, `x-cix-invalidates`)

[ADR-0339](../adr/0339-the-dashboard-is-told-what-changed.md) has the box tell its clients what changed instead of being asked every few seconds. The contract states the two facts that makes possible, on every operation, and `apigen` refuses one without them, as it refuses one with no `x-cix-permission`:

- **Every GET says what kind of read it is** with `x-cix-read`:
  - `state`: changes only when something changes it, and most reads are this.
  - `sample`: moves by itself, and carries `x-cix-sample-period` in seconds. Examples are health, NTP status, TLS-throttle counters, DHCP leases and, until its counters move to a read of their own, storage.
  - `session`: answers per session (`whoami`).
  - `stream`: a running tail or series (logs, stats, the console).
  - `derived`: a computation run on request (`pkg/verify`, `system/backup`).
- **Every other operation says which reads it makes stale** with `x-cix-invalidates`, a list of `operationId`s. A change no read shows, such as a reboot, says `[]` rather than leaving the key out. A bulk change that can alter any read there is, applying a whole config document (`applyConfig`) or restoring a backup (`postSystemRestore`), says `[*]`. A list of everything would be wrong the day a read is added. Only state, sample and session reads may be named, because a stream is subscribed to and a derived read is computed on request.
- **`x-cix-composed-of`** declares a view: a state read the daemon joins at read time from other reads.
  `getPipeline` joins packages, images, the ESP, deployments, containers and the source catalogue,
  `getPkgDrift` joins packages and recipes, and `listSoftware` joins image recipes, images, recipes,
  packages, deployments and containers. Announcing any input announces the view, so the view is declared once rather than added to every
  change and daemon site that touches an input. One level only: `apigen` refuses a view built from a
  view.
- **`x-cix-volatile-fields`** names a field of a state read that moves with the clock rather than with a change: a session's `expires_in_seconds`, a build environment's `idle_seconds`, a log's `size_bytes` and `modified_at` while it is written, and a job's `stage_seconds`, `run_seconds` and `last_output_seconds_ago`. One more is volatile in one read only: a container's `captured_output` tail in `listContainers`. Its own `getContainer` is announced on every line appended. The box's own drift check leaves these out of its comparison. A change of state that follows from the clock, such as a session expiring, is not volatile: the daemon makes it, and announces it, at the moment it is due.

**What a client sees** (0.2.57-520):

- **`X-Cix-Generation: <epoch>.<n>`** on every answer to a state, sample or session read. The number is that read's generation; the epoch is a random value the daemon chose at start, because counters start again with every daemon.
- **A change answered 2xx raises the generation** of every read in its `x-cix-invalidates`. A refused change raises nothing.
- **The daemon's own changes raise generations too**, from the code that makes them: a container starting or exiting, a service reported by `cix-init`, a package job changing state, an assembly, a hotplug event, a scheduled run, a storage migration.
- **`GET /events/status`** (`authenticated`, `cixctl events status`) returns the epoch and every announced read's generation.

**`GET /events`** (0.2.57-521) pushes them:

- **The frame:** a WebSocket of JSON text frames, `{"epoch": "...", "gen": {"<operationId>": n, ...}}`.
- **What a frame names:** the first frame and a heartbeat every 10 s carry every read the session may
  perform; a frame between them names only what changed since the last one.
- **What a session hears:** a read the session may not perform is never named. Each stream's permission
  mask comes from the same decision `authorize_route()` makes, recomputed when a grant changes.
- **When the session ends** (expired, logged out or revoked), the next heartbeat closes the stream with
  code 4401.
- **A slow reader:** a stream holds the reads changed since its last frame as a set, so it cannot
  overflow. One that stops reading is dropped after 30 s, like any connection that will not take its
  bytes.

`cixctl events --follow` prints the frames, one per line.

**Subscriptions on the same socket** (0.2.57-531, ADR-0339 phase 2). A `stream` read that declares
`x-cix-sample-period` is subscribable: host and container stats, processes, network ports, stalls, the
log tail and the kernel log.

- **Subscribe:** the client sends `{"subscribe": "<id>", "path": "/v1/..."}`, with the read's full path
  and query exactly as it would GET it. The answer is `{"subscribed": "<id>"}` or
  `{"refused": "<id>", "reason": "..."}`.
- **Why one is refused:**
  - the path names no subscribable read;
  - the query has a parameter the read does not take;
  - the session may not perform that read, which is the same decision `authorize_route()` makes;
  - the stream already holds 8 subscriptions;
  - it is a log read with any filter, which may have to read the whole store every period
    ([ADR-0342](../adr/0342-a-log-read-never-walks-the-store-on-the-event-loop.md)). Only the
    unfiltered log tail is a stream; a filtered history is a one-shot GET.
- **Samples:** `{"data": "<id>", "body": <the read's 200 answer>}`, the first at once and then one per
  period, sent only when the answer differs from the last one sent. A non-200 answer sends nothing.
- **Bounded:** each subscription holds only its latest unsent sample, and a newer one replaces it. A
  sample larger than 1 MiB ends the subscription with a refusal. One handler run per period serves
  every stream subscribed to the same path; `GET /events/status` counts `subscriptions`,
  `subscription_runs` and `subscription_frames`.
- **When a grant is withdrawn,** the subscriptions it allowed end with a refusal.
  `{"unsubscribe": "<id>"}` ends one, and closing the socket ends them all, so a client replays them
  after reconnecting.

**The box checks its own announcements** (0.2.57-524):

- **The rolling check:** every second the daemon re-runs any sample whose period has come round, and
  every third second one state read, round-robin, so the whole set takes about five minutes. A sample
  runs in-process. A state read runs in a helper child, so a slow handler never holds the event loop
  ([ADR-0376](../adr/0376-the-self-check-reads-in-a-helper-child.md)). The answer is hashed without
  its `x-cix-volatile-fields`, and a read that was announced while the child was reading it is not
  compared.
- **Samples:** a sample whose answer changed is announced. That is how health, NTP status and the other
  samples reach a client without anyone asking.
- **Drift:** a state read whose answer changed while its generation did not is logged with source
  `events` and counted on `GET /events/status`. Something changed what it shows and nothing announced
  it.
- **On demand:** `POST /events/verify` (`cixctl events verify`) runs the whole check now, in a helper
  child while the request waits, and lists what it found. One check runs at a time and four more may
  wait; beyond that the answer is 503 with `Retry-After`.

The lists were seeded from the path: a change marks a read stale when one path root is a segment-prefix of the other. Cross-resource effects were then added by hand: a package install changes images, a container changes networks and volumes, and a group change changes `whoami`. Marking too much costs one extra read. Marking too little is what the box's drift check reports, and what the events test fails on, so a missing name is a bug to fix in the contract.

### Which operations an MCP client may call (`x-cix-mcp`)

cixd can serve its API to MCP clients as tools, one tool per operation ([ADR-0368](../adr/0368-cixd-serves-the-api-as-mcp-tools.md)). **Every operation says whether it is one**, with `x-cix-mcp: tool` or `x-cix-mcp: none`, and `apigen` refuses an operation that says neither, as it refuses one with no `x-cix-permission` or `x-cix-read`. Neither value is a default, so an operation becoming callable by an agent is a visible line in a diff. It is a key of its own rather than a word in `x-cix-expose`: `cli` and `web` name clients that must call an operation, which `test_api_surfaces` enforces, while `tool` offers an operation to any MCP client and promises no caller.

342 of the contract's 356 operations are `tool`. The 14 that are not are the ones an in-process call cannot serve, and two gates hold them there:

- **The contract decides two of the cases, and `apigen` refuses them.** A WebSocket, which answers 101 (`getEvents`, `pkgBuildLog`, `consoleContainer`), is a session and never a tool. An operation whose permission is `authenticated` (`getEventsStatus` and the three self-service app-password operations) needs a login session, which an app password never is.
- **The handler's text decides the rest, and `test_mcp_exposure` refuses them.** It reads every tool's handler, one call deep. Four park on a credential check: login, and the three LDAP operations that set a password (`createLdapUser`, `updateLdapUser`, `createLdapUserAppPassword`). A connection holds one credential verdict, which the MCP request's own app password may already be using. Two read a request header (`getWhoami`, `postLogout`). One runs operations in-process itself (`callMcp`); `verifyEvents` has run its reads in a helper child since ADR-0376, and is a tool.

**Work that parks** -- a filtered log read, a backup, a system update, a boot manager install, an uninstall, a verification, the data-directory report, a module load, an announcement check -- parks the MCP request itself. Nothing is sent until the work is done; the request is then served again, the call made again, and this time it finds its result and answers. The client sees one slower response. The call is audited once, on the pass that answers.

**An answer that is not JSON** -- a container file (`getContainerFile`), a build log (`getBuildLog`), an artifact's bytes (`downloadPkgArtifactExport`) -- is an embedded resource: `{"type":"resource","resource":{"uri":"cix:/v1/...","mimeType":"...","blob":"<base64>"}}`, the bytes unaltered.

Every read that is a tool is checked against REST by `test_mcp_gateway`, from the same daemon: the same success, the same keys and the same error, with a filtered log read checked as a parked one. A write announces what its contract makes stale, as one made over REST does.

### The gateway: `POST /mcp`

`POST /v1/mcp` speaks MCP revision 2025-06-18 over Streamable HTTP, statelessly: one JSON-RPC 2.0 message per request, one JSON response, no server-sent events and no `Mcp-Session-Id`. It answers `initialize`, `ping`, `tools/list` and `tools/call`, accepts `notifications/initialized` (or any other notification) with a bodiless 202, and answers any other method with error -32601. The service is off until `PUT /system/mcp {"enabled": true}` (`cixctl mcp set --enabled=true`); while it is off, a caller holding `mcp:call` is answered 503. The permission is checked first, so a caller without it gets 403 either way.

The gateway itself needs `mcp:call`, which no group holds unless it is granted. Behind it, each tool is the operation of the same name, checked against that operation's own `x-cix-permission` for the same credential the request carried, so `tools/list` offers only what the caller may call and a `tools/call` is the REST request it names: the tool's arguments are the operation's path and query parameters, percent-encoded into the path, and, when the operation takes a request body, one `body` argument holding it, as its `inputSchema` (rendered by `apigen` from the contract) describes. One argument for the body means a body property can never collide with a parameter, and a free-form body such as `patchContainer`'s still has a form. The operation's own handler answers. A 2xx JSON answer is the tool's text result, and a 2xx answer that is not JSON is a base64 resource. Anything else is a result with `isError: true`, carrying the API's own error body, and an argument the operation does not take is JSON-RPC error -32602. Every call writes one audit line naming the user, the tool, the request it made, the status and the time it took, and a refused call writes a warning naming the permission it lacked.

```
POST /v1/mcp
{"jsonrpc": "2.0", "id": 1, "method": "tools/call",
 "params": {"name": "getContainer", "arguments": {"name": "dns-1"}}}
```

## Creating a network

```
POST /v1/networks
{"name": "internal", "subnet": "172.31.0.0", "prefix_len": 24, "address": "172.31.0.1"}
```

- `name` must match `[A-Za-z0-9_-]{1,15}` — it's used verbatim as the Linux bridge interface's name (IFNAMSIZ is 15 chars).
- `subnet` must be the exact network address for `prefix_len` (host bits zero) — `"172.31.0.5"` with `prefix_len: 24` is rejected, only `"172.31.0.0"` is valid. It must also not overlap any existing network's range.
- `prefix_len` must be in `[8, 30]`.
- `address` is optional (ADR-0037, renamed by ADR-0067). Omitted (the default): the bridge is created purely L2, with no host-owned IP address at all — for networks whose own routing is owned by whatever's attached to them (a router pair running a routing protocol, a shared VRRP address, etc.), not the host; containers on it get no default route from this network. Given, it must be a real address within `subnet` (not the network/broadcast address) — it's assigned to the bridge device itself, and every attached container's *primary* network attachment gets it as an automatic default route.

Response (`201`):

```json
{"name": "internal", "subnet": "172.31.0.0", "prefix_len": 24, "has_address": true,
 "management": false, "alloc_start_host": null, "alloc_end_host": null,
 "address": "172.31.0.1", "interfaces": []}
```

`alloc_start_host` and `alloc_end_host` report the auto-allocation pool (issue #137) as **host parts** --
the offset within the subnet, so `101` on a /24 is `.101` -- while `PUT /networks/{name}` sets it with
dotted addresses (`alloc_start`, `alloc_end`), because a host part is what the daemon stores. Null means
that bound is open. The daemon always returned both and the schema did not declare either until the
dashboard's network page began rendering from the schema, which is the case for keeping response schemas
complete in one sentence: a surface generated from the contract shows exactly what the contract says, so a
field missing from it is a field missing from the page.

Creating a network creates its bridge immediately via rtnetlink and persists the definition to `/var/lib/cix/state/networks.json` (ADR-0141) — unlike containers (safe to be in-memory-only, since they die with the daemon), a bridge outlives this process, so the daemon reloads and recreates every persisted network's bridge idempotently at startup.


### A constraint the daemon enforces belongs in the schema, not only in the prose

`ImageCreateRequest.name`'s description said *"restricted to [A-Za-z0-9_-]"* while only the dashboard's
hand-written markup enforced it. Since [ADR-0338](../adr/0338-the-dashboard-renders-from-the-contract.md)
a form is generated from the schema, so a rule stated only in prose is a rule the form cannot apply — and
the operator meets it as a round-trip `400` instead of a field that will not submit.

So a constraint goes in the schema as `pattern`, `minimum`/`maximum`, `maxLength` or `enum`, and the
description explains *why* rather than restating it. The three added with the first conversions are
`ImageCreateRequest.name`, `SyslogTargetCreateRequest.container` and `registerDhcpServer`'s own
`container`, all `^[A-Za-z0-9_\-]+$` — the same rule the container-name path parameter has carried all
along (and see the hyphen rule below: `\-`, never a bare `-`, or a browser discards the pattern). `NtpServerBindingCreateRequest.container`, `DnsServerBindingCreateRequest.container`,
`LdapServerBindingCreateRequest.container`, `addImageRecipeRequest.name` and `addDeploymentRequest.name`
followed with each conversion. The last two were read off the daemon rather than written from memory:
`image_recipe_add()` validates with `pkg_image_is_valid()` and `deployment_add()` with
`pkg_name_is_valid()`, both of which are `simple_name_is_valid()` in `daemon/include/namecheck.h`, and
that function accepts exactly a non-empty name of `[A-Za-z0-9_-]`.

**WRITE A HYPHEN IN A CHARACTER CLASS AS `\-`, OR THE BROWSER IGNORES THE WHOLE PATTERN.** Measured in
Chromium on 2026-10-10: HTML compiles an `<input pattern>` with the regex **`v` flag**, under which
`[A-Za-z0-9_-]` is a `SyntaxError` — and the HTML spec's answer to an uncompilable pattern is to skip the
constraint entirely, silently. So `checkValidity()` returned `true` for `db_1.arpa` against a pattern that
excludes `_`, while a control pattern (`^[a-z]+$` against `ABC`) correctly returned `false`. **27 of this
contract's 29 patterns were written that way** — every name field — so the one thing moving a constraint
into the schema buys, a form that refuses what the daemon refuses, was not actually happening. `\-`
compiles under `u`, under `v` and under no flag and matches identically, so every class now spells it that
way, and `test_apigen` refuses an emitted pattern with a bare `-]`.

**A path pattern has one trap, and it is YAML's rather than ours.** `DnsServerBindingCreateRequest`'s
`hosts_path` and `LdapServerBindingCreateRequest`'s `config_path` carry `'^/(?!.*\.\.).+$'` — absolute,
and no `..` anywhere — which is exactly the rule those two endpoints already enforced in prose. It is a
**single-quoted** YAML scalar deliberately: `apigen` reads the contract's raw bytes rather than parsing
YAML escapes, and the JS writer escapes each backslash again, so a double-quoted `"^/(?!.*\\.\\.).+$"`
would reach the browser demanding a literal backslash. The compiled regex is asserted against three real
paths in `test_web_form`, because nothing short of compiling it can tell the two spellings apart.

The same move applies to a field's **hint**: the dashboard had re-typed 185 of them into `index.html`,
and the richer wording generally lived there rather than in the contract. Converting a form moves that
text into the field's `description`, which is where a second client would have needed it too.
### Attaching a real host interface

```
POST /v1/networks/internal/interfaces
{"ifname": "eth1", "vlan_id": 0}
```

Enslaves a real host interface that is not a bridge port (`GET /devices`'s own `"net:<ifname>"` entries — not already moved into a container's netns, not already attached anywhere via this endpoint) directly into this network's bridge — the "physical ethernet on a host-managed switch" mechanism, distinct from `interfaces` on `POST /containers` (which moves a NIC straight into one container's own netns instead). `vlan_id` 0 or omitted enslaves `eth1` itself, untagged; a nonzero `vlan_id` instead creates and enslaves an 802.1q `eth1.<vlan_id>` sub-interface, leaving `eth1` free to attach (with a different `vlan_id`) to other networks too. `DELETE /v1/networks/internal/interfaces/eth1` detaches it — releasing the interface from the bridge, or deleting the VLAN sub-interface, whichever this call originally created.

## The management address and cixd's own listeners

cixd always binds `127.0.0.1` — unconditionally, on its own loopback listeners that no reconfiguration path can ever touch (so the on-box console and any local client always have a listener that cannot be reconfigured away) — **plus one off-box address of your choosing**. That off-box address is the *single source of truth* for where cixd answers from the network, and everything else about "the management network" is derived from it (ADR-0287).

At install time (`cix-install`'s `--ip=`/`--prefix=`/`--gateway=`/`--interface=` flags — see [`installing.md`](../guides/installing.md)), cixd creates a real, ordinary network from the given interface/prefix (exactly like `POST /networks` + `POST /networks/{name}/interfaces` above) and then sets its management address to the given IP. There is no special "management" network type — the host's own management IP lives on an ordinary bridge via the same `network_def` mechanism every other network uses, visible at `GET /networks`. (`--gateway=` is something different and unrelated: the box's own *upstream* default route, i.e. the home router outbound traffic egresses through — it lives in `GET /system/routes`, not on any network.)

**A network carries the management address, and this is derived, not stored.** `Network`'s own `management` boolean (in every `GET /networks` response) is `true` for exactly the network whose subnet contains the current management address — computed, never written, so it can never disagree with where cixd is actually bound. Because deleting or detaching from that network's bridge would sever the connection you manage the box through, `DELETE /networks/{name}` and `DELETE /networks/{name}/interfaces/{ifname}` both unconditionally refuse (`409`) while `management` is `true` — there is deliberately no override/force flag. Reset the management address (`DELETE /system/management-address`) or move it to another network (`PUT /system/management-address`) first. Setting the address is described under [Setting the management address](#setting-the-management-address) below; `daemon-config` no longer has anything to do with it.

**Recovering a stuck NIC: `POST /system/interfaces/{name}/flap`.** A physical interface can end up with a link but no connectivity — a carrier that came up in a bad state, or a bridge port stuck in `blocking`. `POST /system/interfaces/eth0/flap` brings the interface administratively **down and then straight back up** over rtnetlink, one atomic action that renegotiates the carrier. It is *flap-only* by design — there is no bare "set the interface down", because a down-only call is how an operator strands a box on the very interface they are trying to fix. Run it from the console (which talks to `127.0.0.1` and is unaffected); run it against an off-box address that rides the interface being flapped and the reply may not come back even though the flap succeeded — the interface is momentarily down — so reconnect and re-check rather than reading a dropped reply as a failure. `cixctl network flap-interface eth0` is the client for it.

### What is plugged in: the switch panel (issue #26)

```
GET /v1/networks/management/ports
```

```json
{"network": "management", "bridge_present": true, "ports": [
  {"ifname": "eth0", "kind": "uplink", "vlan_id": 0, "container": null, "ip": null,
   "link": "up", "rx_bytes": 918273645, "tx_bytes": 51234567, "rx_packets": 0, "tx_packets": 0},
  {"ifname": "vh4a7-0", "kind": "container", "vlan_id": null, "container": "dns-1",
   "container_ifname": "eth0", "ip": "192.168.15.101", "link": "up",
   "rx_bytes": 59895, "tx_bytes": 4240, "rx_packets": 952, "tx_packets": 68}
]}
```

**The port list comes from the kernel.** Everything currently enslaved to this network's bridge, read from `/sys/class/net/<bridge>/brif` — not from what this daemon believes it attached. If the two ever disagree, the kernel is the one that is right, and a port that cannot be accounted for is reported as `kind: "unattributed"` rather than dropped. A veth sitting on the bridge that belongs to no container we know of is exactly the thing an operator needs to see, and asking the switch what is plugged into it is the only way to see it.

The registry is the annotation layer on top: which container owns a port, what the interface is called inside it, which IP it holds.

**A container that is not running has no port.** It has no veth on the bridge — nothing is plugged in — and drawing a port for it would say otherwise. The containers *defined* on a network are a different question, already answered by cross-referencing `GET /containers`.

**`rx`/`tx` are from the port's own side**, which is the switch's side: `rx_bytes` is what reached the switch from whatever is plugged in. That is the inverse of what the container sees on its own interface, and saying which way round it is here is the difference between a useful number and a misleading one. Raw counters only — the caller computes rates, exactly as with [`/containers/{name}/stats`](#container-stats) and [`/system/stats`](#host-stats).

**No port numbers.** Ports come and go with containers, so any number would be positional and would move; `ifname` is what names a port. The order returned *is* deterministic (uplinks, then container ports by container name, then unattributed) so a rendered panel does not reshuffle between polls — the dashboard numbers what it draws, and says that number is its own.

A VLAN sub-interface is a port in its own right, carrying its `vlan_id`; its parent NIC is not a port of this bridge unless separately enslaved. `bridge_present: false` with an empty list means the network is defined in state but not realised on this host — a fact, not a fault.

`cixctl network ports NAME` is the CLI surface; the dashboard draws it as a switch panel on the network's own page, with a per-network traffic chart under it.

### HTTP, HTTPS and the listen port

`daemon-config` owns cixd's own listeners — the ports and HTTP/HTTPS exposure — and nothing else. It no longer has any say in *where* cixd binds off-box (that is the [management address](#setting-the-management-address)); a `GET` reports only:

```
GET /v1/system/daemon-config
```

```json
{"port": 80, "http_enabled": true, "https_enabled": true, "userns_default": true, "https_port": 443}
```

`userns_default` is whether a container whose definition does not say runs in its own user namespace (ADR-0207, `true` on a fresh install); a container's resolved value is pinned at creation, so changing it affects only containers created afterwards. `port`, `http_enabled`, `https_enabled`, `https_port` and `userns_default` are independently settable in the same request or separately. Both `http_enabled` and `https_enabled` default to `true` on a fresh install (ADR-0171, ports 80/443) — a genuinely fresh install just has HTTPS silently not come up at boot until a PKI root CA exists (non-fatal, logged), since there's no host certificate yet to serve TLS with:

```
PUT /v1/system/daemon-config
{"https_enabled": true}
```

Starts a second, independent listener on `https_port` (default `443`), reusing the already-issued PKI `"host"` leaf certificate (see [PKI](#pki-a-ca-chain-and-issued-leaf-certificates) below) — `500` if no root CA has been bootstrapped yet (`POST /pki/ca`), since there's no certificate to serve TLS with. Sent this way — an explicit `PUT`, as opposed to the one-time boot-time attempt — it's also how to bring HTTPS live *immediately*, with no reboot, right after bootstrapping PKI on a fresh install: the handler checks whether the listener is actually running, not just the persisted flag, so re-sending `{"https_enabled": true}` even though it's already the default still starts it for real once a certificate exists. `http_enabled` and `https_enabled` can each be toggled off, but never both in the same request (`400`) — cixd must always have at least one live listener, since (installed) it runs as real PID 1 with no "restart" to fall back on. Every change here — port or HTTP/HTTPS toggle — is live immediately and also persisted, so it survives a real reboot.

Since cixd is PID 1 on an installed system, there is no way to reach it again over the network if it's ever pointed at an address you can't get to — double-check reachability of a new management address (or a firewalled `https_port`) before relying on it as your only way in; physical console access (`docs/guides/installing.md`'s "Console login") is always the fallback, because `127.0.0.1` is always bound.

### Setting the management address

```
GET /v1/system/management-address
```

```json
{"configured": true, "address": "192.168.15.95", "bound": "192.168.15.95",
 "bind_unavailable": "", "network": "lan1"}
```

```
PUT /v1/system/management-address
{"address": "10.20.0.5"}
```

This is the single answer to "where does this box listen off-box". You give one address; the network is **derived** from it — whichever existing network's subnet contains it (subnets cannot overlap, so this is unique). You never name or create the network here. If the address falls in no existing network, the call is refused `400` ("no network contains A.B.C.D — create one first"): create the network with `POST /networks` and attach its interface, then set the address into it. The network keeps its own `address`; this never re-addresses the network — it adds cixd's bind address to that network's bridge (a no-op if it *is* the network's own address) and binds the off-box listeners to it.

**Applies live, then persists, in that order.** A box that answers after this call is a box that answers after a reboot. Concretely: validate, add the address to the derived network's bridge, rebind both off-box listeners (each created and added to `epoll` before the old is torn down, so a failure rolls back to the still-working listener), and write the persisted state last. If a step fails after the listeners have moved, the persisted state is *not* written — so the box is reachable now on the new address and returns to the previous working configuration on reboot, the safe direction to fail in.

**The superseded address is removed a couple of seconds later, not immediately.** The connection carrying this very request usually has the old address as its own local endpoint, and deleting it can leave the client waiting forever for a response the kernel accepted and can no longer deliver — measured (ADR-0068). Both addresses are briefly live on the bridge; that overlap is what makes the handover safe.

**Refused (`400`) when the change could not work**, before anything moves: an address in no existing network's subnet, a malformed address, the subnet or broadcast address itself, or an address in `0.0.0.0/8` or `127.0.0.0/8`. The upstream default route is not set here — it lives in `/system/routes` (ADR-0067).

**Reset drops the box to loopback-only, deliberately:**

```
DELETE /v1/system/management-address
```

```json
{"configured": false, "address": "", "bound": "", "bind_unavailable": "", "network": ""}
```

Clears the address, stops the off-box listeners, and removes the address from its bridge *unless it coincides with the network's own address* (never deleted out from under the network). The box stays fully reachable on `127.0.0.1`. `management` then derives to `false` on every network. This deliberate loopback-only state is distinct from a *configured* address that could not be bound at boot — that shows up as a non-empty `bind_unavailable`, and such a box must not be treated as a healthy off-box host. Reset is idempotent (a `200` no-op when already unset).

`cixctl management-address show`, `cixctl management-address set --address=A.B.C.D`, and `cixctl management-address rm` are the CLI surface. After a move, point subsequent commands at the new address with `--host=` (or just use the always-present `127.0.0.1` locally).


## Per-source-IP throttling for failed HTTPS handshakes (ADR-0134)

```
GET /v1/system/tls-throttle
```

```json
{"enabled": true, "threshold": 20, "window_seconds": 60, "block_seconds": 300, "log_interval_seconds": 5}
```

Found live, not designed speculatively: a sustained flood of failed HTTPS handshakes from an untrusting client (several hundred/minute, since this daemon deliberately never does HTTP keep-alive — every attempt is a brand-new TCP+TLS connection) had no peer IP in its own log line and no way to stop the daemon spending a real `accept4()`+`SSL_new()`+`SSL_accept()` attempt on every single one. A source that fails `threshold` handshakes within `window_seconds` is refused outright — a bare `close()`, before any allocation or TLS negotiation — on the HTTPS listener, for `block_seconds`. It is not enforced on plain HTTP ([ADR-0137](../adr/0137-tls-throttle-block-scoped-to-https-listener.md)): a failed handshake says nothing about a plain-HTTP client, and enforcing it there stranded an admin path behind an untrusted-cert browser's retries. One shared in-memory table.

`log_interval_seconds` is a second, independent knob: caps how often a "handshake failed" log line is actually written for a given source (`0` logs every single failure). **Found live, again**: a legitimate desktop's own browser repeatedly failing TLS against an untrusted self-signed cert — not a hostile source — flooded the consolidated log store at 10+ lines/sec, crowding out everything else in its rotation window, long before `threshold` failures would ever justify a block. The failure is still counted toward `threshold`/`window_seconds` every time regardless of this setting — only the *logging* is rate-limited, never the accounting a real block still needs to be accurate.

```
PUT /v1/system/tls-throttle
{"threshold": 10}
```

Partial update — fields omitted are left unchanged, same convention `PUT /system/daemon-config`/`PUT /pkg/sources/{name}` already use. `enabled` defaults `true`; disabling it stops all enforcement without losing the configured thresholds. Persisted (survives a restart); the live tracking table itself is not — the same "an in-flight thing the daemon restarts through is simply lost" posture every other transient daemon state already has.

```
GET /v1/system/tls-throttle/status
```

```json
{"entries": [{"ip": "203.0.113.9", "fail_count": 24, "blocked": true, "blocked_until": 1786490300,
              "auth_fail_count": 0, "auth_blocked_until": 0}]}
```

Every source currently tracked — live, read-only, in-memory state. `fail_count` is the count within the current rolling window; `blocked_until` is Unix seconds, `0` when not currently blocked. A clean, complete HTTP request (any status code — even a 404 proves the client speaks HTTP correctly) or a successful TLS handshake both reset a source's own count, so a client that had a handful of transient failures and then behaved normally isn't left one failure away from a block.

**Loopback (`127.0.0.1`) is never throttled or tracked, deliberately** — `cixctl`'s own default `--host=` is `127.0.0.1`, and tripping a block from loopback would lock out this daemon's own local admin access entirely, the same class of hazard as a firewall rule that can shut out its own operator. A genuinely hostile source is, by definition, never loopback.

**A known client is never blocked, and a peer that just closes is not a failure ([#751](https://git.home.arpa/itdlabs/cix/issues/751)).** An address that completed a handshake or a well-formed request in the last hour has its failed handshakes logged, never counted, so a tool retrying through a restart or an in-place switch keeps the API. Only a handshake the client got wrong counts (a protocol error, or an alert such as an untrusting client's); a peer that closes or vanishes mid-handshake, as a probe timing out does, is logged and not counted. Known clients appear in the status list with `fail_count` 0.

**Failed authentication is a second, separate count ([#547](https://git.home.arpa/itdlabs/cix/issues/547)).** The same `threshold`, `window_seconds` and `block_seconds` govern failed credential checks: a wrong password at `POST /login`, or an HTTP Basic app password that does not verify. Each such check is a bcrypt comparison, measured at about 350 ms on 192.168.15.95. Since [ADR-0340](../adr/0340-a-credential-is-checked-off-the-loop-and-the-request-waits-for-it.md) it runs off the event loop, so it no longer stalls the control plane, but it still occupies one of the few check slots and a CPU -- so without this, anyone who could reach the port could keep every slot busy and guess passwords at full speed. Past the threshold, that address's logins and app passwords get `429` for `block_seconds`, on **both** listeners, and the check comes **before** the password is looked at: a blocked attempt costs nothing, and the right password is refused too until the block ends. It is counted apart from failed handshakes because a well-formed request clears that count, and an attacker's failed logins are well-formed; only a **successful** authentication clears this one. A request that presents no credential never counts, so a dashboard polling without a session cannot trip it. Keyed by address, so clients behind one NAT share it. Each block is audited once, as `<ip> authentication blocked for N seconds after M failed attempts`; the status above shows it as `auth_fail_count` and `auth_blocked_until`.

## The box's own kernel routing table

```
GET /v1/system/routes
```

```json
{"routes": [
  {"dest": "default", "prefix": 0, "gateway": "192.168.15.254", "interface": "eth0", "protocol": 3, "scope": 0},
  {"dest": "192.168.15.0", "prefix": 24, "gateway": null, "interface": "eth0", "protocol": 2, "scope": 253}
]}
```

A real, read-only `RTM_GETROUTE` dump (ADR-0066) — not a Cix-managed resource of its own, just a window onto real kernel state. Exists purely because a real installed box has no SSH and no general shell at all (ADR-0034): before this, there was no way to ever confirm what the kernel actually did with the `--gateway=` value given at install time (fed into a real route add, `rtnl_route_add_default_ipv4()`, that otherwise runs invisibly at boot). `gateway`/`interface` are `null` for on-link routes the kernel derives automatically from each network's own assigned address (`GET /networks`) — only routes with a real next-hop (like the upstream default route) carry a `gateway`. `protocol`/`scope` are the kernel's own raw `rtm_protocol`/`rtm_scope` values, not reinterpreted into names.

### Adding and removing routes

```
POST /v1/system/routes
{"dest": "172.40.0.0", "prefix": 24, "gateway": "172.30.1.1"}
```

```
DELETE /v1/system/routes
{"dest": "172.40.0.0", "prefix": 24}
```

`204` on success. Thin wrappers over `rtnl_route_add_ipv4()`/the new `rtnl_route_del_ipv4()` (ADR-0067 Part 3) — like the `GET` above, neither call touches persisted state; a route added this way is gone on the next reboot, same as any other kernel route not re-applied at boot. Every field is optional: an empty body (or `prefix` omitted/`0`) identifies the default route, the same convention `rtnl_route_add_ipv4()` itself already uses; `gateway` omitted means a direct/on-link route. A `dest` with no `prefix` (or `prefix` `0`) is `400` on both methods unless it is `0.0.0.0`: it used to be dropped without a word, so `{"dest": "172.40.0.0", "gateway": "172.30.1.1"}` added a *default* route through that gateway, and the same body on `DELETE` removed the default route (#592). `POST` `400`s if the kernel itself rejects the route (already exists, unreachable gateway, malformed input); `DELETE` `404`s if no matching route exists to remove. Scoped to exactly what the existing primitives support — no interface/`RTA_OIF` binding, no route-replace semantics.

## A host swap file

```
GET /v1/system/swap
```

```json
{"enabled": false, "size_mb": 0, "path": "", "disk": null}
```

```
POST /v1/system/swap
{"size_mb": 8192}
```

```
DELETE /v1/system/swap
```

One on-demand swap file, off by default (ADR-0069) — raised after a real Rust/wasm package build ran a freshly-installed box out of RAM. `POST` creates a real, fully-backed (never sparse) file of exactly `size_mb` megabytes, writes a genuine kernel swap-file header into it directly (no dependency on an external `mkswap` binary), and activates it via `swapon(2)`; `409` if swap is already enabled — `DELETE` (swapoff + remove) first to resize. `size_mb` must be in `[64, 1048576]`. Enabled state is persisted and re-applied automatically on every daemon start (including a real reboot) — best-effort, never blocks startup if the file is somehow missing or stale. On modern SSD/NVMe-backed storage, file-backed swap performs identically to a raw partition; a partition was deliberately not pursued here since this project's own install-time partition layout is fixed and repartitioning a live disk on demand is not a risk worth taking for this.

**Disk placement (issue #28)**: `POST /v1/system/swap` accepts an optional `disk` field —

```
POST /v1/system/swap
{"size_mb": 8192, "disk": "sdc"}
```

— placing the swap file on a real disk carrying the `swap` storage role (`POST /storage/roles {"disk": "sdc", "role": "swap"}` first) instead of the default OS-disk location. Validated at the exact moment of this call (present, mounted, currently carrying the `swap` role) — the same "operator names a disk, real validation happens where the real action happens" posture the [backup disk config](#backup-and-restore) already established, not a separate migration mechanism: there's no existing swap *content* worth preserving across a placement change, unlike state/rebuildable/log storage's own live directories, so this reuses `storageplacement.h`'s pure "which disk" pointer with no `storagemigrate.c`-style move job behind it. Every `POST` repoints, whether `disk` is given or not — omitting it explicitly means the default location, not "whatever the last call left it at." `GET`'s own `disk` field reflects the *configured* placement regardless of whether swap is currently enabled; `path` (like today) is only meaningful while enabled. A disk currently backing active swap placement is protected the same way the other four storage singletons already are — its role can't be removed nor the disk reformatted while it's the active swap placement (`409`).

## A consolidated log

```
GET /v1/system/logs?source=audit&level=info&tail=50&since=1700000000
GET /v1/system/logs?source=container&container=dns-1&regex=error
```

```json
[{"ts": 1700000012, "source": "audit", "level": "info", "container": "", "msg": "alice POST /v1/networks"}]
```

```
GET /v1/system/logs/config
PUT /v1/system/logs/config
{"max_bytes": 5368709120, "min_level": "info"}
```

One consolidated, size-capped log (ADR-0070): real kernel `dmesg` (source `kernel`, read directly from `/dev/kmsg`), cixd's own internal diagnostics (source `cixd`, written to the store only — the daemon's stderr is a separate channel, never mirrored in either direction, and still the only one during boot, before the API is reachable), a per-request audit trail (source `audit`) — one entry per **mutating** (`POST`/`PUT`/`PATCH`/`DELETE`) REST request this daemon handles, `<who> <method> <path>`, covering every real action either `cixctl` or the web dashboard takes since both are pure REST clients. **`<who>` is the authenticated caller** ([ADR-0271](../adr/0271-an-action-is-attributable-to-a-person.md)), or `-` when nobody is authenticated — host-auth gating is off until an admin user exists, so `-` is a reachable, honest state and not an error. A **refused** write is audited too, at `warn`, with `REFUSED (no session)` or `REFUSED (lacks <permission>)`: auditing only what got past authorization would lose exactly the attempts worth seeing. A login is the one request with no token yet, so it records itself as `-` and the login handler audits by name on both outcomes instead (`<user> logged in from <ip>`, `<user> login REFUSED (invalid username or password) from <ip>` — never the password, never which half was wrong). The trail used to carry method and path alone, which answers "what happened" and never "who did it" — and, since ADR-0126, **every container's own stdout/stderr, transparently** (source `container`, tagged with the `container` field) — no opt-in needed; a container's own `"capture_output":true` (see the Containers section) only additionally mirrors the same bytes into that one container's own `GET /containers/{name}` tail, it's a separate, still-opt-in feature fed from the same pipe. `container=` filters to one container's own lines; `regex=` (POSIX extended, case-insensitive) matches against `msg`, `400` on a malformed pattern. Every `GET` (not just `/health`) is excluded from the audit trail (ADR-0132) — a query is never an action, and the web dashboard's own routine reads (a ~30-request poll cycle every 2s when this was decided) would otherwise drown real actions in noise. All sources interleave into one chronologically-ordered store, not siloed per-source streams.

**A filtered read waits; it never holds the box ([ADR-0342](../adr/0342-a-log-read-never-walks-the-store-on-the-event-loop.md)).** The store is read backwards, so a read with no filter (no `source`, `level`, `container` or `regex`, and `since` absent or 0) costs only what it returns and is answered at once; it is also the only log read the [event stream](#what-a-read-is-and-what-a-change-makes-stale-x-cix-read-x-cix-invalidates) will take as a subscription. A read with any filter may have to read every segment, because a filter that matches little finds nothing until it has looked everywhere, so it runs off the daemon's event loop: 2 at a time, up to 16 more waiting, and `503` with `Retry-After: 1` beyond that. Its answer is exactly what it always was, only later. Measured on 192.168.15.95 before the change: a regex matching nothing in a 100 MB store held the whole daemon for 1533 ms.

Storage is 8 rotating segment files, not a byte-exact ring buffer — the oldest whole segment is dropped once the configured `max_bytes` cap is reached (enforced at segment granularity, so expect a few percent of slop against the exact number, the same tradeoff `logrotate`/`journald` already make). `tail` defaults to 1000, which is also what a value outside `[1, 5000]` gets; `since` is Unix seconds.

`PUT .../config`'s two fields — `max_bytes` and `min_level` — are independent; a real request only ever needs to give the one actually changing, and the response always echoes back the resulting full config. `min_level` (any real syslog severity name: `emerg`/`alert`/`crit`/`err` or `error`/`warning` or `warn`/`notice`/`info`/`debug`, default `debug` — log everything) is checked *at write time*, before an entry ever touches a segment file — genuinely different from `GET`'s own `level` query filter, which only ever filters what's already stored. Each captured log message itself is capped at 4096 bytes (`LOGSTORE_MSG_MAX`, raised from an original, too-small 512 after a real deployment failure's own build-output capture was silently truncated away before the actual error line) — a real build failure's captured output (`pkg %s@%s: build output: ...`) keeps the *tail* of the output, not the head, since the actual error is almost always the last thing printed.

### The kernel's own ring buffer

```
GET /v1/system/kmsg?tail=200
```

```json
{"entries": [{"ts_usec": 4213377, "priority": 4, "message": "overlayfs: fs on '/lower' does not support file handles, falling back to xino=off"}]}
```

`GET /system/logs` above already carries kernel entries — but only the ones cixd was running to witness, and only for as long as the size cap keeps them. This reads `/dev/kmsg` itself, so it also carries what the kernel said *before* cixd started, and is unaffected by the log store's own rotation. Use it when the question is what the kernel did; use `/system/logs` when the question is what happened on the host.

An installed host deliberately has no shell, so this is the only way to read dmesg on one. That is not hypothetical: it is what made overlayfs's own `mounting read-only` warning visible on a real box while proving out user namespaces (ADR-0179 phase 2c) — a message nothing else on the machine could have surfaced.

Entries come back oldest-first. `tail` defaults to 200 and is clamped to 1..512 (the daemon drains the buffer through a fixed 512-entry window, so asking for more cannot return more). `priority` is the raw syslog level from the kernel's own prefix — 0 `emerg` through 7 `debug`. A kernel whose `/dev/kmsg` cannot be opened answers `500`.

## A container can declare what service it provides

A DNS, NTP, syslog or LDAP server is **two** pieces of state on this platform: the container itself, and a *binding* telling the daemon to keep it fed — writing the record set into its hosts file, re-sending `SIGHUP`, and so on. Deleting a container deliberately forgets the binding (`dns_server_forget()` and its siblings), because a container that no longer exists must not leave a dangling one behind.

That combination had a sharp edge. Recreating a container from its recipe — the documented recovery path — brought back the container and *not* the binding, so the server ran and served nothing. Measured on 192.168.15.95: after deleting and re-applying `dns-1` and `dns-2`, both reported `running`, `GET /v1/dns/servers` returned an empty list, dnsmasq answered for nothing, and the host could not resolve at all. Every individual thing an operator would check looked right, and nothing was logged ([#301](https://git.home.arpa/itdlabs/cix/issues/301)).

So the role belongs in the container's own definition, which is what a recipe renders to:

```
POST /v1/containers
{
  "name": "dns-1",
  "image": "dns",
  "services": [{"name": "dnsmasq", "cmd": ["/usr/sbin/dnsmasq", "-k", "-H", "/etc/dnsmasq-hosts", ...]}],
  "dns_server": {"hosts_path": "/etc/dnsmasq-hosts"}
}
```

`dns_server` registers it exactly as a `POST /v1/dns/servers` would. `ntp_server: true`, `syslog_target: true` and `ldap_server: {"config_path": "..."}` do the same for the other three, which are registered the same way and were losing their bindings identically.

Forget-on-delete stays correct — nothing dangles — and `POST /v1/deployments/{name}/apply` now restores a working server rather than half of one.

**A declared role that cannot be registered is a `500`, not a warning.** The container is created and the response says so, naming the role that failed. A server that is running and unregistered is the exact silent state this exists to end, so it is never the quiet outcome.

## What a container runs: services (ADR-0260)

Pid 1 in every container is `cix-init`, the platform's own supervisor — a freestanding binary the daemon stages into the container's tree at creation, that reads no file inside the image and holds no policy of its own. What it runs is the container's `services[]`:

```json
POST /v1/containers
{
  "name": "jump",
  "image": "jumpbox",
  "services": [
    {"name": "hostkeys", "type": "oneshot", "cmd": ["/usr/bin/ssh-keygen", "-A"]},
    {"name": "nslcd", "cmd": ["/usr/sbin/nslcd", "-d"], "ready": {"socket": "/run/nslcd/socket"}},
    {"name": "sshd", "cmd": ["/usr/sbin/sshd", "-D", "-e"], "after": ["hostkeys", "nslcd"], "ready": {"tcp_port": 22}}
  ]
}
```

- A **daemon** (the default `type`) is long-running and supervised; a **oneshot** runs to completion and must exit 0 — it is how setup work happens without a shell script in the image.
- `after` names services this one starts after, once each is *ready*: a daemon that passed its `ready` probe (or started, if it has none), a oneshot that exited 0. Any declaration order is accepted; a cycle or an unknown name is a `400` naming the service.
- `ready` is exactly one of `tcp_port`, `socket` (a unix socket path) or `command` (an argv that exits 0, run as the service's uid, 5 s timeout, output discarded), with `timeout_seconds` (default 30). A probe that never passes is reported as a failure and the service is treated as ready so dependents proceed — the behaviour the old container-level check had — unless it declares `required: true` ([ADR-0402](../adr/0402-a-ready-probe-may-be-required-to-pass.md), #774): then the timeout is reported once, the service stays **not** ready and is still probed, and becomes ready the moment the probe passes. Services after it wait, the container is not ready, a roll group holds on it, and a rolled container that never passes goes back after its rollback window. Use it when ready must mean the service does its job (a tunnel with a recent handshake, a router with its adjacency up). The timeout applies to all three kinds; before ADR-0402 a `command` probe was never timed out.
- A `tcp_port` probe connects on **any** of the container's own addresses: `127.0.0.1` first, then each attached network's address in declaration order, one candidate per supervision turn until one answers ([#477](https://git.home.arpa/itdlabs/cix/issues/477), [ADR-0298](../adr/0298-a-readiness-probe-tries-every-address-the-container-has.md)). There is no single right address — “listening” covers a service bound to `0.0.0.0`, one bound to loopback only, and one bound to exactly one interface of a multi-network container. Until #477 this probe only ever tried `127.0.0.1`, whatever addresses the container had, so a service binding only its network address could never be reported ready.
- `on_exit` is `restart` (daemons' default: restart after `restart_delay_seconds`, default 2 — **declared, never computed**), `stop` (leave it exited), or `fail-container` (oneshots' default: stop everything else in reverse order and end the container with this service's status, which the container-level `restart` policy then acts on). A failing daemon restarts alone; there is no cascade.
- `stop_signal` (default `SIGTERM`) and `stop_timeout_seconds` (default 10) govern both an operator stop and the container's shutdown, which stops services in reverse dependency order. `uid`/`gid` run the service (and its probe) as someone other than the container's root.
- `reload_signal` (no default) is how the program re-reads its files ([ADR-0384](../adr/0384-a-service-declares-how-it-reloads.md)). When the daemon rewrites files a container serves -- a DNS server's records, forwarders and lease names -- it asks the container's cix-init, which sends that signal to each ready service declaring one. A service that declares none is never signalled and picks the files up at its next start. A container whose cix-init predates this has those services restarted instead. dnsmasq declares `SIGHUP`.

The declaration is the only truth, and every state is read back: `GET /containers/{name}` carries `ready` (derived: every probed service passed, every oneshot exited 0) and `services[]` with each service's `state` (`pending`, `starting`, `running`, `exited`, `restart-wait`, `stopped`, `failed`), `pid`, `restarts`, `last_exit` and `failure`. Output is attributed: every captured or forwarded line is prefixed with the service that wrote it, `cix-init:` for the supervisor's own.

`POST /containers/{name}/services/{service}/start|stop|restart` are the control plane reaching inside. A stop is an **override, not an edit**: the service is held `stopped` until the next container start replays the declaration, and nothing an operator does here rewrites the persisted body — a recipe keeps describing the container it created.

The container's exit status is `cix-init`'s: the code of the service that ended it (`128+signal` for a signal death), `0` after an orderly shutdown, `125` for a table it could not read, `140+errno` for a service whose `execve()` failed. A container whose every service has exited and nothing restarts simply exits — a oneshot-only container is a job.

## Creating a container

```
POST /v1/containers
{
  "name": "my-container",
  "image": "test",
  "services": [{"name": "main", "cmd": ["/bin/some-binary", "arg1"]}],
  "memory_max": 67108864,
  "pids_max": 32,
  "cpu_max": "50000 100000",
  "cpuset_cpus": "0-1,3",
  "disk_quota_bytes": 1073741824,
  "networks": ["internal", "dmz"]
}
```

- `name` must match `[A-Za-z0-9_-]+` — it's used verbatim as the on-disk directory name under `/var/lib/cix/containers/`.
- `image` must already exist and be populated at `/var/lib/cix/rebuildable/images/{image}/<version>/rootfs` for its current version (ADR-0141, ADR-0108) — the daemon never creates image content itself (see ADR-0004); a missing image is a `400`, not a silently-empty container.
- `memory_swap_max` (issue #52) is the one limit here where **0 is a real setting**, not "off": it means this container may not swap at all, so under memory pressure it is reclaimed or OOM-killed rather than pushed to disk — a genuine choice for a latency-sensitive workload on a box that does have swap. Omit the field for unlimited swap; a negative value is refused rather than silently meaning "unset", because omitting it is what means that. It reads back the same way: `0` stays `0`, `null` means no limit, and the two never collapse into one another. `GET /containers/{name}/stats` reports `memory.swap_current` alongside it — a limit with no way to see usage against it is half a feature. No kernel-config change was needed: `CONFIG_MEMCG_SWAP` no longer exists upstream (removed before 6.1), and `memory.swap.max` is registered unconditionally wherever memcg and `CONFIG_SWAP` are on, both of which this platform's kernel already had.
- `memory_max`/`pids_max`/`cpu_max`/`cpuset_cpus` are optional cgroup v2 limits; omit for no limit. `cpu_max` is the raw cgroup-native `"<quota> <period>"` string in microseconds (e.g. `"50000 100000"` = 50% of one CPU); `cpuset_cpus` is the raw `cpuset.cpus` range-list value (e.g. `"0-1,3"`), restricting which host CPUs this container's processes may run on. Both are passed straight through, not reinterpreted into a percentage or another unit — the same pass-through convention `memory_max`'s bytes and `pids_max`'s raw count already use. `memory_max`/`cpu_max`/`pids_max`/`cpuset_cpus` (the last since issue #49) are echoed back on `GET /containers`/`GET /containers/{name}`, read live from the real cgroup rather than mirroring what was requested here — `null` for any not set. Previously write-only (settable here, but never retrievable again afterward) until Part 163 closed the gap.
- `disk_quota_bytes` is an optional, real, kernel-enforced hard limit on this container's own writes: a btrfs qgroup limit on the exclusive bytes of its rootfs snapshot, the bytes it has written that its image does not hold ([ADR-0103](../adr/0103-btrfs-quota-backend.md), [ADR-0207](../adr/0207-btrfs-storage-substrate-userns-by-default.md)). Writes past it fail with `EDQUOT` at the filesystem level. It is set after the files the daemon stages are written, so a small limit bounds what the container writes rather than refusing the create. The accounting mode, simple or full, is the host's ([ADR-0359](../adr/0359-a-filesystems-quota-mode-is-chosen-when-it-is-made.md)). The ext4 project-quota and overlay upper-layer backends went with the overlay path ([ADR-0360](../adr/0360-the-container-store-is-btrfs-and-build-containers-are-snapshots.md)). Omit for no limit.
- A container has no `disk` ([ADR-0360](../adr/0360-the-container-store-is-btrfs-and-build-containers-are-snapshots.md)): its rootfs is a btrfs snapshot of its image version beside the image store, and its base holds nothing else of its own, so there is nothing for a disk to place. Any value but `null` is `400`; `null` is accepted because definitions stored before this carry it. A volume is what puts container data on a disk. It used to place the container's base on a disk with the `container-storage` role ([ADR-0102](../adr/0102-per-container-disk-selection.md)).
- `networks` is optional: 1–64 entries, each either a bare name (auto-allocated IP) or `{"name": "internal", "ip": "172.31.0.50"}` for an explicit, operator-chosen address — each network must already exist via `POST /v1/networks` (`400` if unknown), and an explicit `ip` must be a usable address on that network: in its subnet, not the reserved address/network address, and not already taken (`400`/`409`). Omit `networks` entirely for no networking (isolated netns, only `lo` — same as before this field existed). The **first** entry is primary and gets the default route; the rest only get their own subnet's connected route.
- An attachment may also carry `ifname` ([ADR-0259](../adr/0259-an-interface-may-be-named.md)) — what that interface is called **inside** the container: `{"name": "management", "ip": "192.168.15.101", "ifname": "management"}`. Omit it and the container gets the positional `eth0`, `eth1`, … it always did, so leaving it out changes nothing. The name is 1–15 characters (`IFNAMSIZ - 1`) of `[A-Za-z0-9._-]`; `lo` is refused, and so is any `eth<digits>` name, since that is the namespace unnamed attachments are assigned from — refusing the prefix is a rule instead of a collision matrix. Two attachments on one container may not share a name (`400` at create, `409` on a live attach). The same field works on `POST /containers/{name}/networks`, and `cixctl container network attach NAME --network=NET --ifname=NAME` passes it.
- An attachment may instead be a **port of a bridge inside the container** ([ADR-0264](../adr/0264-a-container-may-bridge-its-own-interfaces.md)) — `{"name": "access", "ip": "192.168.151.1", "container_bridge": "br0"}`. Cix creates `br0` in the container's own netns at creation time, before any service starts, and enslaves the veth to it; the address goes on the **bridge**, never on the port, because a bridge port with an address of its own does not receive on it. Several attachments may name the same bridge — the first creates it, the rest join. Same name rules as `ifname`, since it becomes a real interface in the same namespace.

  This exists for access points, where the two halves of the bridge arrive from opposite directions. `hostapd` owns the radio and puts it into whatever bridge its own `bridge=` names, creating that bridge if it has to — but it knows nothing about the container's other interfaces and will never enslave one. Cix owns the wired half. Building the bridge first means `hostapd` finds it and adds the radio, so wireless clients reach the wired segment. The alternative — a service inside the container running `ip link` — would need iproute2 in the image, a shell to drive it, and a network the platform did not build.

  **Creation-time only.** `POST /containers/{name}/networks` refuses it with a `400`: building a bridge means acting inside the container's network namespace, which the live-attach path has no primitive for. Saying so beats accepting the field and ignoring it.
- `procfuse` is optional, default `true` ([ADR-0262](../adr/0262-a-container-sees-its-own-limits.md), issue #336) — whether this container's `/proc/meminfo`, `cpuinfo`, `stat`, `uptime`, `loadavg` and `swaps` report **its own cgroup's** limits instead of the host's. One host-side FUSE server answers every container, identifying the reader from the request's own pid, so `free`, `nproc`, a JVM sizing its heap or `make -j$(nproc)` see the container. Default on, because a virtualised `/proc` a recipe has to remember to ask for is useless — nobody knows they need it until something has already sized itself wrong, which is #278/#279 exactly: a build sizing itself by host memory against a 2 GiB ceiling it could not see, surfacing as an unexplained OOM against a machine reporting plenty free. `false` declines it. Silently a no-op when the host's server is not running, in which case the container reads the host's real `/proc` — degraded, never a reason to refuse to start a container. `cpuinfo` follows `cpuset.cpus.effective` and **not** the CPU quota, which is measured rather than chosen: a build job's `cpu.max` is one CPU while `nproc` reports 2, and `nproc` reads `sched_getaffinity`, which a cpuset constrains and a quota does not — a quota-derived `cpuinfo` would turn every `make -j$(nproc)` on this platform into `-j1`. Not a security boundary: it makes tools size themselves correctly, it does not hide the host.

  Nine files, not six: `/proc/{meminfo,cpuinfo,stat,uptime,loadavg,swaps}` plus `/sys/devices/system/cpu/{online,present,possible}`. The sysfs trio is there because a container's CPU count has two independent answers — `sysconf(_SC_NPROCESSORS_ONLN)`, which a great many libraries size a thread pool from, reads `/sys`, not `/proc`. A container pinned to one CPU on a two-CPU host measured `CONF=2 ONLN=2 NPROC=1`: `nproc` was right (it uses `sched_getaffinity`, which a cpuset constrains) and every ONLN-based sizing decision was wrong by a factor of two. All three report the container's cpuset verbatim, which is already a kernel range list and is the same set `/proc/stat`'s per-cpu lines are filtered to. **And the directory follows them** ([ADR-0355](../adr/0355-a-containers-cpu-directory-lists-only-its-own-cpus.md), #363): no file bind removes a directory, and `htop` counts the `cpuN` directories, so it drew a meter for a CPU the container cannot use and marked it offline. With `procfuse` on, `/sys/devices/system/cpu` lists only the CPUs in the container's affinity; every other entry is the kernel's own, bound in. A container whose affinity covers every CPU keeps the real directory untouched. (CPU topology is scoped by no Linux namespace, which is why the private sysfs every container already gets did not help.)

  `GET /containers/{name}` reports what actually happened, as `procfuse_expected` and `procfuse_bound`. The bind is deliberately non-fatal and the runtime's own failure text goes to the container's stderr, where nothing collects it, so the daemon counts the binds in the container's own `/proc/<pid>/mountinfo` instead of assuming the request took effect. That count is taken **live, each time you ask**, not stored at creation: the child is still building its mount table when the create call returns, so a count taken then reads a half-built namespace and reports a fault that is not there. `null` means the table could not be read (not running) and is deliberately distinct from `0`. `procfuse_bound < procfuse_expected` means the container is running and reading the **host's** real `/proc` for the missing files, while still reporting `status: running`. `procfuse_expected` of 0 means it declined with `procfuse: false`, or the server was not running when it was created; neither is a fault.

  One thing this count does **not** tell you, because it cannot: these files are answered from the **reader's** own cgroup. All six can be bound and a process that entered the container's namespaces from outside without also joining its cgroup will still read the host's memory and CPU count. The binds decide *which files are visible*; the reader's cgroup decides *what they say*.
- `dns_register` is optional, default `false` — see [DNS: records + a real dnsmasq container](#dns-records--a-real-dnsmasq-container) below. Requires `networks` to be set (`400` otherwise).
- `pki_issue`/`pki_cert_dir`/`pki_days` are optional, default `false`/`/etc/cix-tls`/`365` — see [PKI: a CA chain and issued leaf certificates](#pki-a-ca-chain-and-issued-leaf-certificates) below. Requires the CA to already be bootstrapped (`400` otherwise); does **not** require `networks`.
- `pki_cert` is optional and names an already-existing cert to deliver instead of issuing one — a durable identity the container does not own, see [A durable identity the container does not own: `pki_cert`](#a-durable-identity-the-container-does-not-own-pki_cert) below. Mutually exclusive with `pki_issue` (`400`).
- `pki_names` is optional (with `pki_issue` only, at most 8): extra DNS names for the issued certificate, such as aliases a DNS record points at the container, each added with its site-qualified form (#778). A container's own issued certificate whose names no longer match what it wants (this list changed, or an address moved) is reissued at its next create, so a deployment re-apply that changes `pki_names` reissues it. The SAN limit is 24 (it was 8).
- `pki_key_gid` is optional (with `pki_issue` or `pki_cert`, 400 otherwise): a group id, as the container sees it, that may read the staged `tls.key`. The key is then staged root:<gid> with mode 0640 instead of root-only 0600, which is what a TLS server that does not run as root needs (PostgreSQL as uid 70 accepts exactly that for `ssl_key_file`). The certificate stays 0644 (ADR-0406).
- `ldap_provision`/`ldap_user`/`ldap_group`/`ldap_uid`/`ldap_secret_dir` are optional, default `false`/(container's own name)/(required when `ldap_provision` is true)/(auto-allocated)/`/etc/cix-ldap` — see [Automatic provisioning: ldap_provision](#automatic-provisioning-ldap_provision) below. Requires `ldap_group` to name an existing LDAP group (`400` otherwise); does **not** require `networks`.
- `files` is optional: up to 16 `{"path", "content", "mode", "owner", "group"}` entries, staged directly into the container's own rootfs before its process ever `execve()`s. `mode` is an octal permission string, default `"0644"`. `owner`/`group` (ADR-0144) are real, raw numeric uid/gid — never a username (no NSS lookup happens this early, and no ordering dependency on some other staged file like `/etc/passwd` existing first) — both default to root (this daemon's own real euid/egid). The one real reason to reach for these: a file only one specific non-root container process should be able to read (e.g. a bind credential a script running as a dedicated, non-root `AuthorizedKeysCommandUser` needs but nothing else in the container should) — `mode` alone can restrict *what* is allowed, but only `owner` can restrict *who*.

Response (`201`):

```json
{
  "name": "my-container",
  "status": "running",
  "pid": 12345,
  "exit_status": null,
  "term_signal": null,
  "exit_reason": null,
  "networks": [
    {"name": "internal", "ip": "172.31.0.2", "ifname": "eth0", "live": false},
    {"name": "dmz", "ip": "172.32.0.2", "ifname": "eth1", "live": false}
  ],
  "ip_forward": false
}
```

Each attachment names its interface inside the container (`ifname`, ADR-0259) and says whether it was attached to the running container later (`live`): false for an attachment made at creation, true for one made by `POST .../networks`, and only a live one can be detached; one that is a port of a bridge inside the container also carries `container_bridge` (ADR-0264), and its address is then on that bridge.

**A `201` means the container's first process has exec'd ([#549](https://git.home.arpa/itdlabs/cix/issues/549)).** The create answers once the child has started its program in its own root, or has failed to (its reason is then in the container's diagnostics), rather than as soon as it was cloned. So `/proc/<pid>/root` and a console opened straight after the `201` see the container. That is a wait of milliseconds, bounded at 5 s; past that the create answers anyway, as it always did.

`exit_status` is the raw `waitid()` status and is ambiguous on its own — **`term_signal`** disambiguates it (issue #78): `0` means the container exited normally and `exit_status` is a real exit code; a nonzero `term_signal` is the signal that killed it, and `exit_status` is then that same signal number, *not* an exit code. A deliberate `stop`/`delete` asks `cix-init` to shut down (ADR-0260), so a container stopped while running normally exits `0` with `term_signal` `0`; `term_signal` is `9` when it did not stop within its grace and was `SIGKILL`ed — the reliable way to tell that apart from a genuine `exit 9`. Both are `null` while running.

**The platform's own containers are excluded by default (#426).** `GET /v1/containers` lists the operator's containers; names prefixed `__` — which today means exactly the build containers, `__pkgbuild-<chain index>` — are left out unless `?include_internal=1` (`true`/`yes` also work; anything else, a bare `?include_internal=` included, is false, because a malformed value meaning "show everything" would be the wrong way round for a flag whose purpose is to show less). Up to `max_concurrent_jobs` build containers exist at once, ten on a real host, so a busy box listed ten machine-owned entries among a dozen real ones with nothing to distinguish them but the name.

The response carries **`hidden_internal`**, the count left out, so they never silently vanish: an operator watching a build who cannot find `__pkgbuild-0` should be told it is hidden and that the parameter brings it back, rather than concluding the container is gone — the wrong conclusion to draw while debugging a build.

The filter is on the endpoint rather than in each client on purpose. A dashboard-side filter would have given the web a view `cixctl container ls` could not have, and "what counts as internal" would then exist twice, in two languages, free to drift. `cixctl container ls --all` and the dashboard's *Show the platform's own build containers* toggle both go through this one parameter. `show running-config` excludes them unconditionally — a `__pkgbuild-<n>` is a transient job the daemon created for itself, gone by the time anyone replays the document.

`exit_reason` (ADR-0080) is a human-readable why once `exit_status` is non-null — either the container's own real diagnostic text (e.g. `"child: execve(/usr/bin/foo): No such file or directory"`), the service that ended the container once its cix-init has started (e.g. `"service hostapd exited with status 1"`), a signal string (e.g. `"killed by signal 9 (SIGKILL)"`) when `term_signal` is set, or, when neither is available, a fixed category string (e.g. `"clean exit"`, `"chdir into the new root failed"`). `GET .../{name}` and `GET /v1/containers` both include it the same way; a failure that also reaches `500` at creation time (before any process exists) is instead surfaced directly in that response's own error message and in `GET /system/logs`.

## One recipe language: CPDL, in `build.cbs` (ADR-0305, [ADR-0329](../adr/0329-shell-recipes-and-tar-gz-artifacts-do-not-exist.md))

A recipe version is a CBS recipe in CPDL 1.0, stored as `<name>/<version>/build.cbs`, and nothing else. `POST /pkg/recipes` has no `format` field: the content must satisfy `cbs explain --json`, and anything that does not is refused with 400 and never becomes a stored file. Shell recipes (`build.sh`) do not exist ([#569](https://git.home.arpa/itdlabs/cix/issues/569)). A daemon carrying ADR-0329 deletes any it still holds at startup, together with every `.tar.gz` in its local artifact cache, and logs how many of each it removed.

What a CBS recipe declares maps onto the same fields every other endpoint already reports:

| cixd | CPDL 1.0 |
|---|---|
| version | `version` + `release`, joined as `<version>-<release>` |
| source / sha256 | `sources { main "…" { url … sha256 … } }` |
| `depends` | `requires { runtime { package "…" } }` |
| build tools | `requires { build { compiler "…" tool "…" } }` — composed into the build container ([ADR-0304](../adr/0304-a-hostbuild-composes-its-build-environment-like-every-other-build.md)) |
| build capabilities | `capability "CAP_…"` |
| changelog / artifact checksum | `metadata { "changelog" "…" "artifact_sha256" "…" }` (cix-build-system#161) |

A backup keys every recipe `<name>/<version>/build.cbs`. A restore skips a two-segment key, which is a shell recipe from a backup taken before #569, and logs that it did. A restored `build.cbs` has its identity **re-derived** rather than restored, since `explain.json` is what one particular `cbs` made of the document.

### What a version publishes ([ADR-0307](../adr/0307-a-packages-artifact-format-is-the-one-its-recipe-declares.md))

`GET /pkg/recipes` reports `artifact_format`, which is what the version publishes, and it is always `cixpkg`. The daemon reads it from the recipe rather than assuming it. CPDL accepts `format "tar.gz"`, but `cbs build` refuses to run it (*"standalone builds require cixpkg"*), so a recipe declaring `tar.gz` is **refused at publish** with a message saying so. Storing it would create an immutable version that fails at build time, every time.

**The derived document is rebuilt when the engine changes** (ADR-0307 clause 7). `parse_cbs_recipe()` reads `explain.json` and never the recipe, and `format` only exists from `cbs v0.1.26` — so documents derived by an older engine simply do not have it. They are re-derived once at startup, keyed on `cbs --version` against the version the last sweep recorded. Once, and at startup, because the host's `cbs` lives in the read-only control-plane root: the engine cannot change while the daemon runs, so there is no window that misses. It is emphatically not a re-derive per read — forking per read is how the event loop ends up blocked for eleven seconds ([#236](https://git.home.arpa/itdlabs/cix/issues/236)).

The daemon does not parse CPDL. It runs `cbs`, which is the only parser for that language on the box — a second one in `pkg.c` would be a parallel implementation of the thing being adopted.

## Two policy axes, and why they are not one setting (ADR-0255)

Both use the word "pinned" and they are **not** the same question:

| | Question | Endpoint |
|---|---|---|
| **Source policy** | Which upstream *release* do we build? | `/pkg/sources/policy` |
| **Artifact policy** ([ADR-0188](../adr/0188-per-package-rolling-policy.md)) | Which *built artifact* does an image take? | `/pkg/policies` |

Source decides what gets **built**; artifact decides what gets **consumed**. Keeping them apart is what lets a package roll its source while an image holds an older artifact — the control a staged rollout needs, and unexpressible if they were merged.

### A recipe declares how it discovers releases; an operator picks among what that offers

A recipe carries `upstream "<kind>"`. A recipe that carries none does not roll — it is **pinned**, which is a permanent, first-class answer rather than a gap: plenty of software publishes no machine-readable release list and no signed checksums. Absence being the safe default is what makes "cannot resolve" loud by construction, because a package that never said how it discovers releases is never silently left behind.

**Channels belong to the kind, never to free text.** `GET /pkg/upstreams` is how a caller learns the real choices:

```
kernel.org     mainline,stable,longterm    kernel.org releases.json; checksums from its signed sha256sums.asc
```

A kind that publishes one linear sequence reports `channels: null` — deliberately null and not `[]`, because "there is nothing to choose here" and "nothing has been chosen yet" are different facts and a picker needs to tell them apart.

An invented channel is refused **at configuration time**, with the valid list:

```
PUT /v1/pkg/hypothetical/source-policy {"channel":"lts"}
-> 400 upstream "<kind>" does not publish a "lts" channel; it has <the kind's channels>
```

**kernel.org's channel is the kernel policy's** (#814): `PUT /v1/system/kernel-policy` is the one setting for it, the package pipeline reads it, and a per-package channel (or the platform default) never applies to a `kernel.org` package. A per-package channel for one is a 400 naming the kernel policy; a `pinned` kernel policy chooses none, so the pipeline row says so instead of resolving.

That matters because the alternative is accepting it and failing later as an empty resolution. "You asked for a channel that does not exist" and "nothing found" read completely differently to whoever has to fix it, and only one of them names the mistake.

### Depth: `n-<lines>.<releases>`

How far back in the stream, read literally — go back that many release **lines**, then that many **releases** within the line. `.<releases>` is optional and defaults to 0.

Against kernel.org's `stable` (7.2.3 newest, 7.1.13 newest of the previous line):

| Depth | Means | Resolves to |
|---|---|---|
| `n` | newest in the channel | 7.2.3 |
| `n-0.1` | same line, one release back | 7.2.2 |
| `n-1` | previous line, newest of it | 7.1.13 |

`n-0.1` and `n-1` are spelled differently rather than being two readings of one token because here they differ by an entire release line, and guessing between them would silently walk a box across a major version boundary.

The grammar needs no per-project knowledge, because a "line" comes from the versions upstream actually published rather than a naming convention. The same expression reads correctly against a project with three live lines and one with a single sequence:

```
kernel  n-1  -> 7.1.13   (previous patch line)
glibc   n-1  -> 2.43     (previous release)
```

And an unsatisfiable depth says so instead of falling back:

```
glibc n-0.1 -> depth asks for release 1 back within line 2.44, which publishes only 1 release(s)
```

### The default acts

`PUT /pkg/sources/policy` sets a platform-wide default, and a rollable recipe then rolls without being named package by package — a default that has to be set for every package is a feature that exists and is off. What makes that safe is that rolling stops short of the running host: it moves artifacts and images, which are cheap to rebuild and discard, never a booted machine. Deploying is still a deliberate act.

**A package can be held** (#565): `cixctl pkg source policy set NAME --pinned=on`. Its catalogue row still reports the release its policy resolves to, as `author / not-implemented` "held by the operator", and discovery writes nothing for it until `--pinned=off`. The hold is separate from the channel and depth. Pinning records neither, and lifting the hold returns the package to exactly what it ran under before.

The default channel is a **preference, not a mandate**. It applies wherever the package's kind actually publishes it and is dropped where it does not, so one global setting cannot silently mean different things to different upstreams. When it is dropped and the kind does need a channel, the error names the package an operator can fix rather than complaining about a global setting that is correct elsewhere.

```
cixctl pkg upstreams
cixctl pkg source policy ls
cixctl pkg source policy set-default --channel=stable --depth=n
cixctl pkg source policy set hibr --depth=n-1
cixctl pkg source policy clear hibr
```

## Schedules — one scheduler for everything on a clock (ADR-0257)

Six periodic timers ran in this daemon before `/schedules` existed, three of them because an operator had set an interval, each owning its own copy of *is it on*, *how often* and *when did it last run*. Two of them back things up to a disk, and `main.c` had already noticed:

> *Issue #96: the volume sweep rides this same tick rather than arming a second timer. Both are "copy something to the backup disk on a schedule", the intervals are independently configured and each is checked against its own last-run time.*

That is a scheduler stopped one step short. This is the finished one.

### A schedule is structured, not a cron string

```json
PUT /v1/schedules/nightly-backup
{ "action": "system.backup",
  "schedule": { "daily": { "at": "02:00" } },
  "window_minutes": 180,
  "catch_up": true }
```

Exactly one of three forms, and two present is **refused** rather than resolved by precedence:

```json
{ "every":  { "hours": 6 } }          // fields add up; 10s to a year
{ "daily":  { "at": "02:00" } }       // local time
{ "weekly": { "on": "sun", "at": "03:00" } }
```

**Why not a cron-like string.** The decisive property of a schedule syntax is its *failure mode*, not its expressiveness — cron's real defect is that a mistyped expression still parses and means something else (`*/5` against `5`, day-of-month against day-of-week). A structured body has no syntax to mistype: a wrong field is a missing field, a wrong value is out of range, and every refusal names the field and its range.

It also serves the surfaces that are not a shell better. The **web form is the schedule** — a select, a time input, a number — where a string grammar forces the dashboard to encode one itself, a second implementation of the daemon's parser that can drift from it. And **CLI flags map one-to-one** onto the fields, so there is no sugar layer either.

### `describes` is rendered, never read back

```
$ cixctl schedule ls
NAME                   ACTION                     WHEN                       LAST     REASON
discover               pkg.discover               every 1h                   ok       kernel.org release list fetching; discovery follows
nightly-backup         system.backup              daily at 02:00 for 3h      never    -
```

One direction only. Nothing parses `daily at 02:00 for 3h` back, so there is no syntax here for anyone to mistype — cron's objection answered by construction rather than by a better grammar.

### Actions are a registry, and that is a security boundary

`GET /schedules/actions` lists what a job may run. It is never free text, and that is not a style preference: **a free-text command field on a host with no shell is a shell-exec endpoint wearing a friendly name.** A refusal names what *is* available:

```
PUT /v1/schedules/x {"action":"rm -rf /", ...}
-> 400 no action "rm -rf /"; this platform runs: pkg.discover, system.backup, volume.backup, system.roll, pkg.sync
```

Actions **enqueue**; they never do heavy work inline. Each calls an entry point that already exists and already respects its own queue — which is what keeps a scheduler from becoming a way around "never two heavy builds at once".

### The details that bite

- **`every` is anchored on the last run**, not on a fixed epoch. An epoch-anchored period fires the instant the daemon starts whenever the box has been down longer than one period, turning every reboot into a burst of work.
- **`catch_up` defaults to false.** A wall-clock job whose time passed while the daemon was down waits for the next occurrence unless it asked otherwise. A backup usually should catch up; a build sweep should not — it would start heavy work at the least predictable moment there is.
- **`window_minutes` is a duration, not a second job.** A schedule fires an instant; an update window is an interval during which an action may keep *starting* work. Modelling it as an open job and a close job would put a state machine in the operator's hands. **`system.roll` is the one action that consumes it** — it reboots only before `scheduler_running_window_end()`, the end of the running job's window; `scheduler_in_window()` still has no caller.
- **`POST /schedules/{name}/run` runs a disabled job too.** The enabled flag governs the schedule, not the button. It is also never a way to *define* a schedule — only to run one that exists.
- **`last_ok` is null before the first run.** "It has not run" and "it ran and failed" are different facts, and a boolean alone cannot hold both.
- **A `system.roll` schedule's `last_ok` and `last_reason` follow the roll** (#692). The roll keeps working after its action returns: it waits for package jobs, builds, stages and switches. Each step records its sentence as the outcome, and a confirmed switch records `switched in place to <release> on slot <x>`. So `cixctl schedule show host-roll` reads what the roll is doing now, and a step that fails later reads failed. `last_run_at` still says when it started.
- **The root follows `cix-root` (ADR-0379).** When `cix-root` has settled at a version the running root was not sealed from, cixd starts a root-only roll as soon as a package job ends, unless the `system.roll` job's params say `{"root": "window"}`, which leaves it to the roll itself. It assembles, stages the root alone, and switches in place. It never reboots. It waits for cix to be current and running, and for the installed kernel to be the running one; a kernel that is only published holds nothing (ADR-0380). Its line reads `root: cix-root X -> Y`. `GET /system/boot` says which version the running root came from (`root_image_version`), which failed (`root_image_failed`), and the `cixd` that failed version held (`root_image_failed_cixd`). A failed version is not tried again until `cix-root` moves past it and its `cixd`, so a release an operator left with `boot-next` stays off whatever else moves; a scheduled roll does not stage it either, and running the roll by hand clears the mark.

### What is scheduled, and what deliberately is not

Five actions are registered:

| Action | What it does |
|---|---|
| `pkg.discover` | ADR-0323 discovery: fetch what upstream has published for every discovery kind (kernel.org's releases.json, each gitea-tags package's own tags listing), authenticate a newer release the way its recipe says -- origin trust when its origin is trusted (`pkg trusted-origins`, rung 4), or a signed checksum list verified under a key installed for that package (`pkg upstream-keys`, rung 2) -- and write, commit and publish the next recipe revision, one per run. `params: {"kind": "kernel.org"}` or `{"kind": "gitea-tags"}` limits it to one kind; `{"refresh": false}` authenticates against the lists already held without fetching any feed. A run that includes kernel.org authenticates after its fetch ends. Replaced `pkg.refresh-upstreams` in 0.2.57-448 |
| `system.roll` | ADR-0327: bring the host to its newest packages. Hostbuild the kernel and then cix when a newer recipe exists (kernel first; the root carries its modules), assemble the root, stage root and kernel together on the inactive slot, and reboot, all within the job's window. Finished after the window, it stays staged and the next window reboots. A failure stops the roll, stages nothing, and logs why. The A/B boot counter is the rollback. A fresh host runs it as `host-roll`, daily at 03:00 for 3h |
| `system.backup` | Write a system backup to the configured disk |
| `volume.backup` | Snapshot every volume that opted in |
| `pkg.sync` | Fetch recipes from every configured source (ADR-0324) |

**The three interval fields are gone.** `backup-config`, `volume-backup-config` and the repo config (now the source list, ADR-0324) each lost their `interval_*`, and sending one is now a **400 naming its replacement** rather than being ignored — a caller who thought it had set a schedule and hadn't is worse off than one that was told. Those configs now answer only *where* and *whether*, never *when*.

On the first boot after the upgrade, a config file still carrying an interval becomes the equivalent schedule (`system-backup`, `volume-backup`, `recipe-sync`) with `catch_up: true`, once, and the field is dropped. A box that never set an interval gets no migrated schedule. Separately, **a host that has never saved a schedule file gets one default**, `recipe-sync` (`pkg.sync` every 6 hours, [ADR-0316](../adr/0316-a-fresh-host-syncs-recipes-on-a-schedule.md)), created after the migration so a migrated interval wins. An every-N job that has never run is due at once, so it syncs at first boot. Creating it saves the schedule file, so deleting or changing it afterwards sticks.

NTP and serverhealth are **not** on the list: their intervals are compile-time constants, not operator policy. `build-stall` and `boot-confirm` are internal watchdogs and never migrate — a scheduler that can switch off the thing that reports wedged builds, or the thing that falls a bad boot back to the other slot, is worse than five timers.

`build-stall` and `boot-confirm` are **deliberately never migrating.** They are internal watchdogs with no policy in them, and putting a watchdog under an operator-editable scheduler means an operator can switch off the thing that reports wedged builds, or the thing that falls a bad boot back to the other slot.

## The pipeline — where everything stands (ADR-0256)

`GET /pipeline` (`cixctl pipeline`) answers the only question an operator actually asks: **where is this package, and what is stopping it?**

Getting a package from an upstream release onto a running host takes eleven steps. This platform performed all eleven and had a name for the sequence nowhere — it had four unrelated vocabularies instead (the catalogue's four states, five package failure kinds, a build-log line, a boot-entry filename), so answering that question meant joining four things by hand. Nobody does that.

### The eleven stages

| Stage | The question | A failure reads as |
|---|---|---|
| `discover` | What has upstream published? | could not check for versions |
| `resolve` | Which of those does policy want? | could not resolve a version |
| `authenticate` | Are these really upstream's bytes? | could not verify the signature |
| `author` | Is there a recipe for it? | no recipe for the resolved release |
| `fetch` | Can we download it? | could not download |
| `unpack` | Is the archive usable? | could not unpack |
| `build` | Does it compile? | could not compile |
| `install` | Does the output merge into the image? | could not install |
| `publish` | Does the artifact reach the cache? | could not publish |
| `roll` | Do the images that use it rebuild? | could not rebuild dependents |
| `deploy` | Does the new root boot and serve? | could not deploy |

The list is ordered and total. Adding one is a deliberate act with an ADR, and `test_pipeline` asserts the count so it cannot happen quietly — it duly **failed** when [ADR-0269](../adr/0269-one-pipeline-model-for-four-kinds.md) took the list from eleven to fifteen, which is the gate working rather than an obstacle to it.

### Four kinds, one vocabulary (#371)

A package is not the only thing this platform delivers. An image is composed of packages, a deployment runs an image, and the host boots a root built from all of it. Each is a pipeline, and each walks a **subset of the same stage enum** — never a private list, which is the several-vocabularies failure ADR-0256 exists to end.

| Kind | Stages |
|---|---|
| `package` | `discover resolve authenticate author fetch unpack build install publish roll` |
| `image` | `author resolve acquire install publish roll` |
| `deployment` | `author resolve acquire deploy verify` |
| `host` | `build assemble stage deploy` |

Four stages are new. **`acquire`** is where a pipeline waits for what it depends on, and is where forking attaches — a deployment waiting for its image to be built sits exactly there (ADR-0270). **`assemble`** and **`stage`** are host-only and fail independently of each other (`GET /system/assembly` has its own generation counter; `POST /system/update` answers `{"status":"staged","slot":...}`). These two race by construction: assembly runs *after* the hostbuild reports `installed`, so a client acting on that status can call `/system/update` while the squashfs is still being written. That case now answers `409` naming the in-flight assembly generation (poll `GET /system/assembly` until `running:false` and retry), not the misleading `400 "image_path is not a squashfs image"` that reads as a wrong path or a corrupt build (#435). **`verify`** is deployment-only and is the ready probe — a container that started and is not ready is neither ok nor failed, which is exactly how a crash-looping dnsmasq reported `"status":"running"` and told nobody anything.

`deploy` moved out of the package pipeline into the host's, making structural what ADR-0256 already did by special case (it reported deploy *once*, beside the package list).

**A package row is a summary of its images, and `drift[]` is what the summary hides.** A package is not installed once — it is installed into N images, each with its own position, so the row folds them: a real problem always wins over good news elsewhere; between two problems the earliest stage wins (a pipeline stops at its first problem, so a package that could not be downloaded reads "could not download", not "could not compile"); and with nothing wrong, the furthest place it actually reached wins. `not-implemented` is never such a place — it means the stage does not apply.

That last rule is a fix (#371), and the bug it closes is worth knowing because the symptom looked like a rendering problem: an ok position could not displace the starting one, and the starting position is `discover/not-implemented` for every package with no `pkg_upstream=`. On a live host, `glibc` — installed and healthy in **eleven** images — reported `discover / not-implemented`, and so did 121 of 122 packages. The dashboard drew 124 boxes where 3 were the answer.

The fold is correct now and it still hides something real, which is why **`drift[]`** exists: `glibc` on that same host is at `2.44-12`, `2.44-14` and `2.44-16` across those eleven images. The row says `install/ok` — true, and silent about the only thing an operator would want to act on. `drift[]` lists every package sitting at more than one version, with the image and version of each install. Derived on every read like everything else here; empty when every package is at one version everywhere.

**`edges` are structural, not failure-driven.** An edge exists because a deployment *names* an image and a manifest *names* packages — present when everything is healthy. Status colours an edge; `blocked_on` names the live one among them; neither creates one. `relation` is `manifest`, `image`, or `follow-rolling` — and `follow-rolling` is emitted **only where it is live**, since the flag is stored but inert on a `restart:"no"` deployment.

**`kinds`** publishes each kind's ordered stage list, so a renderer draws its lanes from the daemon's own answer rather than a copy of the table that would drift.

`packages`, `stages` and `deploy` are unchanged by all of this — the new keys are additive, so a client written against ADR-0256 keeps working.

### Status is a second axis

`ok` · `blocked` · `failed` · `cancelled` · `not-implemented`

`cancelled` is what proves these are two axes rather than one longer list: a killed build is not a different *place*, it is the build stage with a different *outcome*, and the two need opposite responses from the same position.

`blocked` means waiting on something outside this stage — an earlier stage, or a person. `not-implemented` means this platform does not perform the stage for that package — `discover` for one that declares no upstream, which rolls only when someone publishes a recipe, and `author` for one an operator holds (#565) — and saying so keeps a manual step visible as a position in a sequence rather than as an absence. A green tick there would mean "we did not check".

### What a row means

One row per package, because that is the grain recipes have. Builds are per `(package, image)`, so a row reports the **earliest** stage that is not ok across that package's images, with per-image detail under `images`.

Earliest, not most severe — a pipeline stops at its first problem and everything after it is consequence. A package that could not be downloaded and therefore also could not be built reads *"could not download"*; ranking by severity would report the build and send the reader to the wrong log.

`deploy` is reported **once**, beside the package list, not on every row. It is a single fact about this host, and repeating it onto 116 rows would make the summary counts meaningless.

```
cixctl pipeline          # the flow, the deploy position, and what needs attention
cixctl pipeline --all    # every row, including ok and not-implemented
```

`stages` carries the per-stage tally the dashboard renders as a flow. Every stage appears even at zero: a pipeline drawn only from the occupied stages is a filtered list, and the empty stages are exactly the ones worth seeing are empty.

### `unpack` is new, and it fixes a real misdirection

`enum pkg_failure_kind` had `build` cover both unpacking a source archive and compiling it. So an archive that downloaded intact and could not be opened reported as a *build* failure, and an operator went to read a compile log for something that happened before any compiler ran. Splitting `unpack` out is the one behaviour change ADR-0256 makes to existing failure reporting.

`GET /pkg/{name}` and the package list therefore no longer carry `failure_kind`; they carry `stage` and `status`. A field that changes meaning is worse than a field that is gone.

### `deploy` means reachable, not bound

The deploy stage is only `ok` when the host is actually reachable at the address an operator uses. `confirm_boot()` used to run once cixd was "about to serve traffic" — which a box whose configured uplink NIC could not be attached satisfies: the management bridge and its address exist, cixd binds, boot confirmed. The result was a host that was up, permanently confirmed, and unreachable, having spent its A/B fallback on a slot that cannot serve anyone.

Now such a boot is not confirmed. It retries the attach for two minutes (a late-loading NIC driver is the benign case) and then **reboots**, spending a try so the loader falls back to the other slot. The guard is the whole safety of it: this applies only while the boot is unconfirmed. A confirmed slot whose NIC fails at runtime never reboots itself — otherwise a pulled cable becomes a reboot loop.

## Runs — what has happened, as opposed to where things stand (ADR-0272)

`GET /pipeline` answers *where is this now*. `GET /pipeline/runs` (`cixctl pipeline runs`) answers *what has happened to it*: one record per run, appended when the daemon stops working on a `(package, image)` pair and never touched again.

**This does not weaken the read-time join.** ADR-0256's rule is that a *position* is never stored, because a stored position is a second copy of the present that drifts from the first with no event to invalidate it. A run is not a position — it is a record that something happened, in the same class as a line in the audit trail. The pipeline view still derives every position live and never reads a run to compute one. If the two ever disagree, that is a finding, not something to reconcile.

**Why this exists at all is a measurement.** Build logs are capped:

```c
#define PKG_BUILD_LOG_KEEP 40
```

On a live host on 2026-09-10 that directory held 41 files spanning **two days** — 1.4 MB, mean 34 KB each. A build log on this platform lives under two days. What an operator wants from last week is not 34 KB of compiler output; it is forty bytes saying it ran, when, for how long, and how it ended. Those are two different things with two different lifetimes, and keeping only the expensive one is why the cheap one was being thrown away.

So a run carries `log` — the file it wrote — **and** `log_available`, whether that file is still there. Most historical runs name a pruned log, and both facts are reported so a caller can say *"the log has been pruned"* rather than offer a link that 404s.

**A run is closed at its final outcome, and never before.** The daemon marks a package installed *provisionally*, ahead of steps that may still revert it, so a package that is marked installed and then fails to produce a new image version records the failure it actually had. And a run in flight is not in the store at all: while a build is running it is live state, already reported by `GET /pkg/hostbuild/{name}` and by the pipeline view. A half-written record amended later would be exactly the mutable second copy this design avoids — which is also why the store never contains a run whose outcome is unknown.

**`trigger` is `request` or `rolling`, and it is not an actor.** *Who* made a request is already recorded, by name, in the audit trail ([ADR-0271](../adr/0271-an-action-is-attributable-to-a-person.md)). The runs that most need explaining are the rolling ones — nobody asked for those, a recipe publish caused them, and no audit line exists for them to carry a name.

The atom is the same atom the pipeline uses: `(package, image)`. A chain that installs `openssh` and pulls `openssl` and `zlib` with it produces **three** records, because three atoms moved — one per outcome, so a chain that succeeds on one dependency and fails on the next says so.

```
cixctl pipeline runs                      # everything, newest first
cixctl pipeline runs --name=glibc         # one package, across every image
cixctl pipeline runs --image=base --limit=20
```

**Each run says where its time went (#424).** A run record carries `stages`: `{stage, started_at, seconds}` for each of `fetch`, `build` and `install` it passed through, in order. Each stage ends where the next began and the last where the run ended, so the seconds add up to `duration_seconds` exactly. A stage the run skipped has no entry rather than a zero: a cache hit builds nothing, so it records fetch and install only. A run recorded before stage times were kept reports `stages: null`. `cixctl pipeline runs` prints them under each run as `stages: fetch 4s, build 311s, install 6s`.

Retention is a **count**, not a duration, and it lives in `/system/pipeline-config` rather than a `#define`:

```
cixctl pipeline config                        # show it
cixctl pipeline config --run-retention=1000   # set it
PUT /system/pipeline-config  {"run_retention": 1000}
```

CLI only, deliberately: the dashboard renders runs, and every setting does not need a control. `test_api_surfaces` holds that honest — declaring `x-cix-expose: [web]` for an operation the dashboard never calls fails the build, which is how the first attempt at this endpoint was caught.

A count because what an operator wants is "the last N things that happened"; a duration would make the store's size depend on how busy the host has been. 1 to 2000, default 1000 — at this platform's measured shape (13 packages tracked rolling across 15 images, maximum fan-out 6, median 1, against 84 pinned manifest entries) a publish causes at most a handful of rebuilds, so 1000 runs is a season of history for roughly 400 KB. Lowering it trims immediately, oldest first. A value outside the range changes nothing and answers 400. The setting is stored with the runs themselves, so it survives a restart — a setting that silently reverts on the next boot is worse than one that cannot be changed, because nothing reports the reversion.

## Gates — holding automation where a change escapes its blast radius (ADR-0273)

Three things happen on this platform without anyone asking, and each is a point where a change stops being local:

| Gate | Holds | Because |
|---|---|---|
| `publish` | an artifact before it is uploaded to the shared cache | every host that installs it inherits those bytes, checksum-verified and trusted |
| `roll` | a rolling rebuild before an image moves | the image moves to a version **nobody asked for** — a recipe was published and the drain converges |
| `deploy` | `POST /system/update` before it writes a boot slot | the next reboot runs it |

**All three default to `false`, and a host with them off behaves exactly as it did before they existed** — not approximately: the hold is one test at the head of each drain and one refusal in the update handler.

There are three because there are three escape points, not because three is tidy. Ten of the eleven pipeline stages hold a change inside the blast radius it already has, where there is nobody to ask.

```
cixctl pipeline config --gate-roll=on
cixctl pipeline approvals                        # what is waiting, and what is allowed
cixctl pipeline approve roll base                # let one through
cixctl pipeline revoke roll base                 # take it back before it is used (#381)
```

**A held item is `blocked`, not a new status.** It reports `blocked_on: {kind: "approval", name: "<gate>"}`. An earlier sketch added `awaiting-approval` as a sixth `pipeline_status`; that was wrong, and the reason was already written on the enum — `PIPELINE_BLOCKED` means *"waiting on something outside this stage, or a person"*. A sixth member would have been a second way to say what the set already said.

**`pending` is derived, `granted` is stored.** What is waiting is computed from the live queues and the gate flags at read time and is stored nowhere — turn a gate off and nothing is waiting, with no state to reconcile. Only what a person has *allowed* is kept, and it is consumed when that change goes through, so approving does not turn the gate off. An approval is an input to a decision, in the same class as the gate flags themselves; ADR-0256's rule is about storing a *position*, and this is not one.

**You cannot approve what nobody has asked for.** A target that is not currently held is refused with 409. Pre-approving is a standing permission dressed as a decision, and it would make the audit line claim a person approved a specific change they never saw.

**An approval can be taken back until it is used** (`POST /pipeline/revoke`, the same `{gate, target}`, #381). A `roll` or `publish` grant is dropped by itself when its target leaves the queue, but a `deploy` grant has no queue behind it. Only an update for that exact image path spends it. Without a revoke, a deploy approval typed against the wrong path, or granted and then reconsidered, stayed in force: the gate read as on and still let that one path straight through. A revoke works with the gate on or off, since a grant survives the gate being switched off and on. It answers 404 when nothing is outstanding. Its audit line names who revoked and who had granted.

`deploy` is the one exception, and the asymmetry is real rather than an oversight: `publish` and `roll` hold items that sit in a queue, so "held" is a readable fact, while an update is a single synchronous request with nothing behind it. A deploy target is accepted as given, and the 409 from `POST /system/update` names the exact target to approve.

**A held item never starves what is behind it.** The rebuild drain walks by index and skips a held image rather than stopping at the front; the push queue — which removes an entry as it takes it — steps over held ones while choosing. A gate on one thing must not become an outage for everything.

**This is not four-eyes.** The same identity may request a change and approve it, so a gate constrains *automation*, not a person. That is still worth having: the caller being held today is a token-bearing script (`pkg hostbuild --deploy`, or an agent), and making it stop for a deliberate second call is the pause being bought. Requiring approver ≠ requester needs roles — [#304](https://git.home.arpa/itdlabs/cix/issues/304).

Every approval writes an audit line naming the user, the gate and the target ([ADR-0271](../adr/0271-an-action-is-attributable-to-a-person.md)). That record is the point.

## The source catalogue — what upstream has that we do not

`GET /pkg/sources/catalogue` is the list this whole axis exists to produce. One row per package: the release its effective policy resolves to, the newest recipe on disk, and a verdict.

```
cixctl pkg source catalogue

PACKAGE          STAGE     STATUS           CHANNEL    RESOLVED   NEWEST RECIPE
kernel           author    blocked          longterm   6.18.46    7.2.3-2
  longterm resolves to 6.18.46 and no recipe builds it (newest recipe is 7.2.3-2)
zlib             discover  not-implemented  -          -          1.3.2-11
```

**The verdict is "do we have it", not "is upstream newer".** Those come apart, and the row above is the case that proves it: recipes exist for both `6.18.40-24` and `7.2.3-2`, so a longterm policy resolving to `6.18.46` needs a recipe written *even though the highest recipe on disk is numerically greater*. A "newer available" boolean answers no. Both versions are reported so the direction is never hidden behind the verdict.

Each row reports a `stage` and a `status` — ADR-0256's one vocabulary, the same pair `GET /pipeline` and `GET /pkg/{name}` use. The four situations the catalogue describes map onto it exactly:

| stage / status | Meaning |
|---|---|
| `discover` / `not-implemented` | The recipe declares no `upstream`. Finding a new release of that project is something a person does — a permanent, correct answer, not a gap |
| `author` / `ok` | A recipe exists for the resolved release |
| `author` / `blocked` | The policy resolved and no recipe builds that release yet. Blocked on a person, not failed |
| `discover` / `failed` | The release list has never been fetched on this host, or it could not be read, and the reason says why (a gitea-tags recipe with no `source` template, a listing the forge refused) |
| `resolve` / `failed` | The list is there and policy could not pick from it — a channel the project does not publish, a depth deeper than the feed goes |
| `author` / `not-implemented` | An operator holds the package (`--pinned=on`, #565). It resolved, and `reason` names the hold and how to lift it. Told apart from `discover` / `not-implemented` by the resolved release: a hold has one, a recipe with no `upstream` never does |

The last two used to be one `unresolved` state, and they need opposite responses.

**Two discovery kinds exist ([ADR-0323](../adr/0323-every-package-can-roll-discovery-authentication-and-a-green-build.md)).**

- `kernel.org` is one feed (releases.json) that serves every kernel.
- `gitea-tags` belongs to one package. Its recipe declares the block below, and `source`, expanded with the recipe's own version, must be its main url. CPDL ranks `upstream` with `sources`: it goes before `requires` or cbs refuses it (CPDL-E3003). `verify` takes a bare word:

  ```
  upstream "gitea-tags" {
      tag "v{version}"
      source "https://git.example/api/v1/repos/OWNER/REPO/archive/v{version}.tar.gz"
      verify origin
  }
  ```

  `source` is how the kind finds the repository: it lists tags from `<base>/api/v1/repos/OWNER/REPO/tags`, with the owning source's token. `tag` maps each tag to a version, and tags it does not match are skipped.

`pkg.discover` refreshes both kinds, then authenticates and authors releases of either kind (below). An own-forge template carries `{{REPO_TOKEN}}` in its url (cbs v0.1.104 treats `{{...}}` as opaque, cix-build-system#280); a recipe declaring no `source` is told to declare one.

**Rung 2, a signed checksum list.** A project that signs a list of its release checksums, as kernel.org signs `sha256sums.asc` in each release directory, is authenticated from that list:

  ```
  upstream "kernel.org" {
      source "https://cdn.kernel.org/pub/linux/kernel/v{major}.x/linux-{version}.tar.xz"
      verify checksums "openpgp-clearsigned" {
          url "https://cdn.kernel.org/pub/linux/kernel/v{major}.x/sha256sums.asc"
          key "B8868C80BA62A1FFFAF5FDA9632D3A06589DA6B1"
      }
  }
  ```

Discovery fetches the list and verifies it under the key with that fingerprint. That key must be installed for this same package. It normally arrives from the catalogue of the source that owns the package, as `recipes/keys/<package>@<FINGERPRINT>.asc`, adopted at sync when the host trusts that source for keys (ADR-0326). An operator can add their own with `POST /v1/pkg/{name}/upstream-keys`. No key is ever fetched or trusted on first use. Discovery then reads the archive's sha256 from the verified text, by the last path element of `source`. The archive itself is fetched by the build, which refuses bytes that do not match. When the key is not installed, the row names the fingerprint and the command that installs it. A url with only `{major}`, as in this example, needs cix-build-system#281: until then CPDL requires `{version}` in a verify url.

**A failure is a row with a reason, never an absence.** A package that vanished from the list would read as up to date, which is the one wrong answer that looks reassuring. So an unresolvable package appears with the sentence that explains it, and the sentences distinguish causes that need opposite responses:

```
kernel.org release data has never been fetched on this host -- refresh it,
  then read this catalogue again

depth asks for release 1 back within line 7.2, which publishes only 1 release(s)
  -- kernel.org publishes only the newest release of each line, so a depth
  reaching back within a line cannot resolve against it
```

**Computed on every read, never stored.** A row is a pure function of three things that each already have an owner: the kind's cached release list, the effective policy, and the recipes on disk. A stored fourth copy would go stale the instant a recipe is published, with no event to invalidate it. So reading this endpoint *is* running the check — which is what makes manual invocation free.

Reading never fetches. Refreshing a kind's release list is a network operation and belongs to that kind's own endpoint (`POST /system/kernel-policy/refresh` for kernel.org, or the `pkg.discover` action for every kind). Every row carries `upstream_fetched_at` so stale data is visible rather than implied.

> **Two kernel resolvers.** `GET /system/kernel-policy` (ADR-0193) steers `longterm` by the running kernel's own series; the catalogue uses the depth expression instead. Both are legitimate answers to different questions — ADR-0255 records the split and partly supersedes ADR-0193.

## Persisted containers and the `restart` policy

Every container is persisted at create time — its exact request is written to `container_defs.json` in the state directory, `/config/state` on an installed host (ADR-0141) — so it survives a daemon restart and is never destroyed by anything except `DELETE` (ADR-0181: *stop is stop, delete is delete*). The `restart` policy governs only whether, and when, it comes **back up on its own**, not whether it exists. A container with the default `restart: "no"` is fully persisted and kept; it just never auto-restarts:

```
POST /v1/containers
{
  "name": "router1",
  "image": "router",
  "services": [{"name": "bird", "cmd": ["/bin/bird", "-f"]}],
  "restart": "always"
}
```

For a policy other than `"no"`, the persisted request is replayed automatically at every future daemon boot, and again after any unprompted exit — each restart after a real, exponentially-backed-off delay (`restart_delay_seconds`, 1–300, default 2 — doubling per consecutive failure, capped at 30s, reset to the base value once the container has stayed up at least 30s before exiting again — never instant, so a genuinely crash-looping container doesn't hammer the host).

`restart` has four values:
- `"always"` — auto-restarts regardless of exit code, including a clean `0` exit.
- `"on-failure"` — auto-restarts only after a nonzero-exit/signal-killed exit, not a clean `0` exit; this only governs the crash-restart timer, boot-time autostart always attempts it regardless of how it last exited (that fact isn't persisted).
- `"unless-stopped"` — behaves like `"always"`, except a prior `POST .../stop` is remembered across a daemon restart (it won't auto-start again until explicitly started); the one policy where `stop` changes daemon-restart behavior.
- `"no"` (default) — **never** auto-restarted: not on its own exit, not at daemon boot, not by a rolling update. Still fully persisted and kept — after it exits it is retained (status `"exited"`, real exit code preserved, like Docker's `ps -a`), and a stop keeps it too (status `"stopped"`); bring it back with `POST .../start`, remove it with `DELETE`. (Before ADR-0181 `"no"` was ephemeral and a stop silently destroyed it — that surprise is fixed.)

`depends_on` controls the order persisted containers start in at boot:

```json
{"name": "router1", "image": "router", "services": [{"name": "bird", "cmd": ["/bin/bird", "-f"], "ready": {"socket": "/run/bird.ctl"}}], "restart": "always", "depends_on": ["dns1"]}
```

`dns1` (itself persisted) is guaranteed to have been *started* before `router1` — and **ready**, which since [ADR-0260](../adr/0260-a-container-declares-services-not-a-command.md) is derived from `dns1`'s own services rather than declared separately: every service with a `ready` probe has passed it, and every oneshot has exited 0. A container-level `readiness` field used to exist for this; it was a second definition of the same thing and is gone. Readiness is consulted in exactly one place — daemon-boot autostart, right before a dependent starts — best-effort: if a container is not ready within its services' longest probe timeout, a warning is logged and boot proceeds anyway, never blocking or failing it. It is never consulted for a live `POST` or for crash-restart. A `depends_on` naming an unknown or non-persisted container, or forming a cycle, is skipped at boot (logged, not fatal to anything else starting).

`GET`/inspect responses always report the current `restart`/`restart_delay_seconds`/`stopped`/`depends_on` state, read live from the persisted definition rather than a stale echo of what creation was originally given, and `ready` derived live from the services.

## Registered-server health (issue #81)

Cix lets you register redundant backend servers for four subsystems &mdash; LDAP, DNS, NTP, syslog. Until this existed it only tracked *that* a server was registered, never whether it was actually serving: [#80](https://git.home.arpa/itdlabs/cix/issues/80) was a registered LDAP pair that answered on the wire but could not resolve anything under the configured base DN, and every login failed with nothing anywhere reporting a server as bad.

`GET /v1/system/server-health` reports every registered server across all four kinds:

```json
{"servers": [
  {"kind": "ldap", "container": "ldap-1", "state": "healthy", "in_service": true,
   "drained": false, "probe": "tcp:636", "last_check_at": 1787400000,
   "last_ok_at": 1787400000, "consecutive_failures": 0, "last_error": null}
 ],
 "warnings": []}
```

- **`warnings`** &mdash; one sentence per subsystem Cix manages state for with nothing registered to serve it: DNS records with no DNS server, LDAP users or groups with no LDAP server (#83). That is a total failure of the subsystem, not one server's state, so it sits beside the list. The daemon always sent it; the contract declared it only on 2026-10-17, which is why no gate had compared it. The PUT below answers `servers` alone.

- **`state`** &mdash; `healthy` / `unhealthy` / `unknown` (registered, not yet probed). One good probe makes a server healthy immediately; it takes several *consecutive* failures to declare it unhealthy, so a single dropped probe never pulls a working server out of service, while recovery is never delayed.
- **`in_service`** &mdash; the question consumers actually ask. False only when drained or confirmed unhealthy; a never-yet-probed server counts as in service, so switching health tracking on can never black-hole a working deployment during the first sweep.
- **`probe`** &mdash; how the verdict was reached, reported so `healthy` is never read as more than it is. `tcp:PORT` is a real service check (the server accepted a connection). `process` means only that the providing container is running &mdash; used for the UDP services (NTP, syslog), where a TCP connect would be a meaningless check dressed up as a real one. The LDAP probe's `PORT` **follows `client_tls`** (#416): it reads the same `ldap_client_port()` the client URI does, so the probe can never test a port the clients were not given. It was fixed at 3893 until `ldap-1`/`ldap-2` 1.6.0 turned that listener off, at which point both servers reported `connect: Connection refused` against a deliberately closed door &mdash; clients kept working via the unfiltered-list fallback below, so the only symptom was a health view that was simply wrong.

**Servers that are not in service are withheld from generated client configuration.** Concretely: an unhealthy or drained LDAP server stops being handed to `ldap_client` containers. One deliberate safety rule &mdash; if filtering would leave *nothing*, the unfiltered list is used instead, because handing a client a possibly-down server beats handing it none at all.

This applies to an **explicitly configured `client_uri`** as well, not only to the list derived from registered servers (issue #84). It did not until that fix: an explicit list returned verbatim before any filtering ran, so every rule above was silently inert on any box that had one set &mdash; which included the real one, where draining a server changed nothing about what clients received. Health is keyed by container name and `client_uri` is free-form URIs, so each URI is mapped back to a registered server by resolving that server's live IP; two conservative rules bound it. A URI that maps to **no** registered server is left strictly alone (an operator may legitimately point at a directory this platform does not manage, and dropping it on evidence that does not exist would be far worse than not filtering), and a URI on a **different port** than the one health actually probes maps to nothing either &mdash; same IP, different port, is a different service, and dropping it on the strength of a probe that never touched it would be a guess dressed up as a health decision.

`GET /v1/ldap/config` reports **`effective_client_uri`** alongside the configured `client_uri`: what clients are handed right now, after derivation and after filtering. Configuration and effect are two different questions, and #84 stayed invisible for as long as it existed precisely because nothing anywhere answered the second one.

### LDAP over TLS: two switches, two different clients

There are two independent TLS switches, because there are two independent populations of LDAP client, and conflating them is how a change protects one and silently leaves the other in clear.

- **`client_tls` on `PUT /v1/ldap/config`** (#414) configures the clients *inside containers* — `nslcd`, `ldapsearch`, anything handed the `{{LDAP:URI}}` token. With `client_tls: true`, `effective_client_uri` names `ldaps://<ip>:<server_tls_port>` instead of `ldap://<ip>:<server_plaintext_port>`, and the certificate the server presents carries the container's IP as an `IP:` SAN, not just its name — a TLS client checks the name it *dialled* against the matching SAN type, so a server reached by address needs an address SAN or verification fails against an otherwise-correct certificate. There is no separate `client_tls_port`: #419 removed it, because there is one port per listener and the port clients get is the server's own. `client_tls` now selects *which enabled listener* clients are pointed at, and naming a disabled one is a 400 rather than a URI nothing answers.
- **`ldap_tls` on `PUT /v1/system/hostauth/config`** (#416) configures *cixd itself*. The daemon is an LDAP client too: `POST /login` with `ldap_enabled: true` performs a real bind against each entry in `ldap_servers`, and until #416 that bind had no TLS support at all — so `client_tls` neither affected nor protected it, and a bind credential still crossed the wire in clear on any install where it was in use. Both are LDAPS (TLS from the first byte, not StartTLS).

- **`server_plaintext` / `server_tls` (+ their ports) on `PUT /v1/ldap/config`** (#419, [ADR-0282](../adr/0282-glauths-listeners-are-configuration.md)) configure the *servers* — rendered straight into each registered glauth's own config file as `[ldap]`/`[ldaps]` `enabled` and `listen`, The value is also applied to what is **staged** for that container on its next start, before `clone3()` — glauth binds its listeners at startup and its config watcher reloads only the record datastore, so a value written into a live config is never adopted, and without the staging half a restart would re-stage the recipe's own value over it. Measured on v2.57.114 before that half existed: `[ldap] enabled` read true in both live configs while 3893 stayed refused, and a real stop/start did not change it. So a listener change reaches a **running** server when that server restarts — `cixctl ldap config set --restart-servers` does that one at a time, each back before the next is touched, and is off by default because this is the directory that authenticates the control plane. Until the first PUT carrying one of these, `listeners_managed` is `false` and the daemon writes neither section, leaving each server's own config in charge — the same posture the `baseDN` rewrite takes before `ldap_base_dn` is ever set, and for the same reason: a default derived from nothing would rewrite a live listener on the first boot after upgrade. Both listeners off is a 400; turning `server_tls` on while a registered running server has no delivered certificate is a 409 naming that container, because glauth exits on reload if told to serve TLS without one.

The daemon verifies against **its own CA**, not an image's staged trust bundle: `cixd` runs on the host root and *is* the certificate authority, so it loads the current chain from the PKI store directly rather than from a file on disk that could go stale after a CA reset or import. `PUT /system/hostauth/config` refuses `ldap_tls: true` together with `ldap_enabled: true` when no root CA is bootstrapped — there would be nothing to verify against, and "enabled with nothing to bind against" is never a valid saved state.

A failed handshake is a *connect-class* failure, so `POST /login` moves on to the next configured server and, if none answers, falls back to the local user records — a misconfigured `ldap_tls` degrades to local authentication rather than locking an operator out. The cause is written to the log store with the OpenSSL error text, because an unexplained fallback is indistinguishable from a wrong password.

`PUT /v1/system/server-health/{kind}/{container}` with `{"drained": true|false}` is the operator override for maintenance. Draining is an *intent*, so unlike the observed health state it is persisted across a daemon restart; health itself is re-established by the next probe.

Probing runs on the daemon's own event loop as a **non-blocking** connect &mdash; a blocking probe against an unreachable server would stall the entire control plane, the exact failure [ADR-0180](../adr/0180-async-container-teardown.md) exists to prevent. `cixctl server-health [ls] | drain KIND NAME | undrain KIND NAME` and the dashboard's **Services › Server Health** page are the CLI and web surfaces.


## Container lifecycle: start, stop, pause, unpause

`POST /v1/containers/{name}/stop` stops it now but keeps its persisted definition (and its on-disk state) — it reappears as status `"stopped"`, never vanishing, for **every** policy including `"no"` (ADR-0181: *stop is stop*). On the next daemon restart an `"always"`/`"on-failure"` container comes back (a fresh chance every boot), `"unless-stopped"` stays down until explicitly started, and `"no"` stays down always. `DELETE /v1/containers/{name}` is the only thing that removes a container — gone for good regardless of policy, it removes the persisted definition too, in the same call, and it won't come back on a pending crash-restart or any future boot. It also removes the container's own on-disk storage (its rootfs snapshot and its base, ADR-0106, ADR-0341) — best-effort, a cleanup failure is logged but never turns the delete itself into an error, since the registry/definition state is the one source of truth for whether a container exists.

Every configured limit now reads back in `GET /containers/{name}` — `memory_max`/`cpu_max`/`pids_max`/`cpuset_cpus` live from the real cgroup, `disk_quota_bytes` from the creation request (#49) — and unknown fields in a create or recipe body are a `400` naming the offender instead of being silently dropped (#68); `cixctl container ls` shows `cpuset=`/`disk_quota=`/`caps=` columns and the dashboard consolidates the resource envelope on the container's Hardware tab (#48/#69).

For a **running** container, both are asynchronous (ADR-0180, issue #67 — a synchronous kill-and-wait once froze the whole single-threaded daemon on a child stuck in uninterruptible D-state): the response means every durable effect is already applied (definition/ownership changes for delete, the stopped flag for stop) and the shutdown asked of `cix-init`, with `SIGTERM` alongside and `SIGKILL` after the container's grace; reaping, registry release, and (for delete) the disk cleanup complete when the kernel confirms the exit, typically within one loop turn. Until then the container reports status `"deleting"`/`"stopping"`, a same-name create `409`s (saying "still shutting down -- retry shortly" rather than the flat "already exists" it used to, which read as a conflict with a container `container ls` does not show -- #417), and anything the unreaped process still holds isn't released yet — concretely, `DELETE` on a network it was attached to can transiently `409` ("still in use"). Chain on the settled state, not on the response: poll the container's own `GET` to `404` (delete) or status `"stopped"` (stop) first.

`POST /v1/containers/{name}/start` is the counterpart: brings a container that isn't currently running back to life without a daemon restart, replaying its persisted definition through the same creation path a daemon restart's own autostart already uses — one source of truth for "how a definition becomes a live container." It handles both non-running states persist-all produces: a `"stopped"` container (no live entry) and an `"exited"` one (ran and exited on its own, retained with its exit code — the stale exited record is cleared first, so a start always genuinely restarts it rather than no-opping). Idempotent — an already-**live** (running/paused) container is a plain `200`, not an error. `404` if no persisted definition exists for this name at all (this endpoint only ever replays an existing definition; `POST /containers` creates a new one). Unlike boot-time autostart, this endpoint ignores `restart: "unless-stopped"` gating entirely — an explicit, manual start always means start it.

`POST /v1/containers/{name}/pause` and `.../unpause` freeze/thaw a running container via the cgroup v2 freezer (`cgroup.freeze`) — every task in it is stopped at the kernel level, uninterceptable and unignorable, unlike `SIGSTOP` which a process can catch or handle. Both require an already-live container (`404` otherwise — pausing a stopped-but-defined or nonexistent container makes no sense); unlike `.../stop`'s idempotent double-call tolerance, pausing an already-paused container (or unpausing an already-running one) is a `409`, not a silent `200` — the caller should already know this from its last `GET`. A paused container's own on-disk state (cgroup leaf, rootfs, everything) is otherwise completely untouched — no stop/delete/recreate is involved, it's purely a freeze/thaw of already-running tasks.

`GET`/inspect responses report the current `"status"` (`"running"`/`"paused"`/`"stopped"`) live, not a stale echo.

## Host stats

```
GET /v1/system/stats
```

The host-wide counterpart to container stats below (ADR-0073) — mirrors its own conventions exactly: raw cumulative counters only, no server-side history, client computes its own deltas. Response shape:

```json
{
  "uptime": {"host_seconds": 157590, "daemon_seconds": 412},
  "load": {"load1": 0.42, "load5": 0.61, "load15": 0.55},
  "cpu": {"user_jiffies": 12345, "nice_jiffies": 0, "system_jiffies": 4321, "idle_jiffies": 987654, "iowait_jiffies": 12, "irq_jiffies": 0, "softirq_jiffies": 5, "steal_jiffies": 0, "pressure": {"some": {"avg10": 3.03, "avg60": 2.8, "avg300": 2.36, "total_usec": 5812475431}, "full": {"avg10": 1.06, "avg60": 0.63, "avg300": 0.44, "total_usec": 1272027550}}},
  "memory": {"total_bytes": 17179869184, "free_bytes": 10066632704, "available_bytes": 15828671488, "buffers_bytes": 0, "cached_bytes": 5375279104, "swap_total_bytes": 4294967296, "swap_free_bytes": 4294967296, "pressure": {"some": {"avg10": 0, "avg60": 0, "avg300": 0, "total_usec": 17464583}, "full": {"avg10": 0, "avg60": 0, "avg300": 0, "total_usec": 15910263}}},
  "disk": {"total_bytes": 105492467712, "free_bytes": 45524393984, "avail_bytes": 40869130240, "pressure": {"some": {"avg10": 0, "avg60": 0, "avg300": 0, "total_usec": 111434355}, "full": {"avg10": 0, "avg60": 0, "avg300": 0, "total_usec": 90687340}}},
  "networks": [{"name": "eth0", "rx_bytes": 1024, "tx_bytes": 2048, "rx_packets": 12, "tx_packets": 9}]
}
```

- `uptime.host_seconds` is `/proc/uptime`; `uptime.daemon_seconds` counts from this daemon process's own start. The two are separate on purpose — they diverge after a control-plane restart that was **not** a reboot (an update confirm, a crash and respawn), and "the box has been up for days but `cixd` restarted four minutes ago" is exactly the thing worth being able to see. The dashboard's status bar shows both.
- `load` is `/proc/loadavg`'s own 1/5/15-minute averages; `cpu` is `/proc/stat`'s own first `cpu` line (jiffies, cumulative since boot); `memory` is `/proc/meminfo` (bytes, converted from the source file's kB); `disk` is `statvfs()` on the daemon's own data directory (not necessarily the whole root filesystem, if `--data-dir=` points elsewhere).
- `workload_memory` is the `cix-workload` parent cgroup's own memory — every container and package build this daemon starts lives under it (ADR-0165) — reported beside the host's because **both numbers are true at once and only the host's was ever visible**. That is how a live OOM presented as a healthy, mostly-idle machine: 5.88 GB available on the host while `cix-workload/cix-pkgbuild` sat pinned at its 2 GiB ceiling, OOM-killing continuously ([#279](https://git.home.arpa/itdlabs/cix/issues/279)). `usage_bytes` against `limit_bytes` is the pair that answers "is something at its ceiling"; `pressure` is what distinguishes a workload merely near its limit from one being hurt by it. `limit_bytes` is `-1` when the parent is unlimited (the default) rather than `null`, because `null` would read as "unknown" when it means "no ceiling to hit". The whole object is **absent** on a host that has never started a workload — there is no ceiling to report then, and zeroes would read as a workload pinned at nothing. The dashboard charts it against its own limit rather than host total, since a build pinned at 2 GiB is a flat line near the bottom of an 8 GiB axis, which is precisely what the host memory chart looked like while that build was dying.
- `memory.available_bytes` is the kernel's own best estimate of reclaimable-and-usable memory — the number that actually answers "is the box under real memory pressure," unlike a hypervisor's own guest-level "used" figure which typically conflates page cache with genuinely unavailable memory.
- `cpu.pressure`/`memory.pressure`/`disk.pressure` (ADR-0074) are the host-wide cgroup v2 PSI numbers (`cpu.pressure`/`memory.pressure`/`io.pressure`, read from the cgroup v2 root) — `avg10`/`avg60`/`avg300` are percentages of the last N seconds some/all tasks on the box were stalled waiting on that resource, `total_usec` is cumulative stalled time. This answers "is anything actually being held up," a genuinely different question from the raw usage counters above it — a box can show low CPU usage and still have real, measurable stall if something's contending hard for a moment. Zeroed on a kernel without PSI support, not an error.
- `networks` enumerates every real interface under `/sys/class/net` — not scoped to containers (unlike `networks[]` in container stats below, this can include bridges, physical NICs, and any leftover interface the kernel still reports).
- Every field is best-effort: a missing/unreadable source leaves that section zeroed rather than failing the whole request.

## Reachability (ICMP ping)

```
POST /v1/system/ping
{"host": "1.1.1.1"}
```

A real, hand-rolled ICMP echo (ADR-0075) — no shelling out to a `ping` binary, no DNS involved (`host` must be a literal IPv4 address; resolving a hostname through a possibly-broken resolver would reintroduce exactly the DNS-vs-routing ambiguity this endpoint exists to eliminate). Same "kick off + poll" shape as every other uncertain-duration job in this daemon:

```json
{"state": "pending", "host": "1.1.1.1", "reachable": null, "rtt_ms": null, "timed_out": null}
```

`GET /v1/system/ping` polls the same job — `state` moves to `"done"` within a fixed ~2s timeout either way:

```json
{"state": "done", "host": "1.1.1.1", "reachable": true, "rtt_ms": 12.4, "timed_out": false}
```

v1 single-job constraint (same as disk format/ISO build/every other async job here): `409` if a ping is already in flight. `cixctl ping HOST` polls to completion and exits nonzero on an unreachable result, so it's usable directly in a script.

## The host's own outbound DNS resolver (ADR-0076)

```
PUT /v1/system/resolv
{"nameservers": ["1.1.1.1", "192.168.15.31"]}
```

A real, installed Cix host has no outbound DNS resolution mechanism at all by default -- `cixd`'s own `curl` subprocess (every recipe source fetch, `pkg hostbuild`'s git fetch) fails immediately against any real hostname. This endpoint fixes that directly: up to 3 IPv4 addresses (matching glibc's own resolver limit), persisted at `<data-dir>/resolv.conf` and bind-mounted onto the real `/etc/resolv.conf` at boot -- a `PUT` here takes effect **immediately**, no reboot needed, because it writes *in place* (same inode throughout, ADR-0132) to the same file the bind mount already points at, rather than the rename-based atomic write most other persisted state in this daemon uses -- a bind mount binds to the inode, not the path, so a rename-based write would silently swap in a new, unmounted inode and detach `/etc/resolv.conf`'s own bind mount from every write after the first one post-boot (confirmed the hard way; fixed in ADR-0132). An empty `nameservers` array clears it (falls back to no outbound resolution, the historical default).

A real internal `.home.arpa`/`.internal` DNS record (`POST /dns/records`, above) is **not**, by itself, resolvable by this host's own outbound `curl` -- that internal DNS is served by whatever container is registered via `POST /dns/servers` (e.g. `dns-1`/`dns-2`), a separate, containerized DNS server this endpoint has no relationship to unless that container's own IP is explicitly `PUT` here as a nameserver. If that container's own dnsmasq is also configured with real upstream forwarders (`PUT /dns/forwarders`, see [Upstream forwarders](#upstream-forwarders)), pointing this endpoint at it resolves both this platform's own internal names and real internet hostnames through the one configured resolver -- the practical fix for "I added a DNS record but the host still can't resolve it."

This is deliberately generic -- a plain IP list, no notion of "which container is my DNS server." It covers pointing at one of this platform's own DNS containers (resolve its IP once via `GET /containers/{name}`, `PUT` it here) and pointing at a real external resolver, with the exact same mechanism. `GET /v1/system/resolv` reports the current list.

Note this fixes host-level resolution generally, not just for `pkg`'s own fetches -- every current and future tool `cixd` shells out to (`git`, anything added later) resolves through the same, single, canonical `/etc/resolv.conf` path.

## Host-level sysctl (ADR-0160)

```
PUT /v1/system/sysctl/net.ipv4.ip_forward
{"value": "1"}
```

Distinct from the existing per-container `--sysctl=` flag (`POST /v1/containers`, create-time only, restricted to `net.*` keys applied inside that container's own netns): this endpoint writes directly against the **host's own** `/proc/sys`, with no key restriction -- anything writable there is writable through this endpoint, matching this project's own "fully open, no allowlist" scope decision. Dots translate to slashes the same way the kernel's own `sysctl` tool does (`net.ipv4.ip_forward` -> `/proc/sys/net/ipv4/ip_forward`); the key may not contain a literal `/` (`400` if it does -- that would escape the translated path).

Some kernel sysctl values are a single token; others (`net.ipv4.ip_local_port_range` being the standard example) are a whitespace-separated tuple. Rather than a curated table of which keys are which shape, this endpoint types generically by content: a `GET` or `PUT` value is a plain JSON string for a single-token value, or a JSON array of strings for a multi-token one -- always symmetric between what a `GET` reports and what a `PUT` accepts.

```
PUT /v1/system/sysctl/net.ipv4.ip_local_port_range
{"value": ["32768", "60999"]}
```

Every successful `PUT` takes effect immediately (a real `write()` against `/proc/sys`) and, by default, is also persisted to be reapplied automatically at every boot, right after configured kernel modules load and before the management network comes up. Pass `"persist": false` to write the live value without adding it to that boot-apply list -- useful for a one-off tuning change that shouldn't survive a reboot. `GET /v1/system/sysctl/{key}` always reports the true current live value, whether or not it's persisted. `DELETE /v1/system/sysctl/{key}` removes a key from the persisted boot-apply list only -- it never touches the live value (`404` if the key wasn't persisted to begin with). `GET /v1/system/sysctl` lists every currently-persisted key and its value; it is not a dump of the full kernel sysctl tree.

## Kernel module management (ADR-0159 Phase A)

```
GET /v1/system/kmod
```

A live `/proc/modules` read (no fork at all) -- every module the kernel currently has loaded, whether or not it has a persisted `kmod-config` entry below.

```
POST /v1/system/kmod/e1000e
{"options": {"debug": "1"}}
```

Real `modprobe <name> [key=value ...]` -- real dependency resolution (via the already-harvested `modules.dep`, see the `kernel` recipe/ADR-0061) and real module-parameter passing, neither reimplemented. `options` given in the body is used as-is; an omitted (or entirely absent) `options` field falls back to this module's own persisted `default_options` below, if one exists, otherwise loads with none. `DELETE /v1/system/kmod/{name}` is `modprobe -r <name>` -- real, reverse-dependency-aware removal, not a bare `rmmod` that would leave now-unused dependencies loaded. Both respond `404` if `modprobe` itself failed -- overwhelmingly "no such module" in practice, the one case a bare exit code can't usefully distinguish from "bad option" or "the real binary isn't staged on this box at all" (this project's own dev/build sandbox has neither `modprobe` nor `modinfo` -- only a real installed image does, via the `kmod` package).

**The status stays a uniform `404`; the message no longer does.** Both calls used to capture modprobe's stdout and stderr into a pipe and discard it, so a real refusal on a live box read `{"error":"modprobe -r could not unload this module"}` and named nothing -- while modprobe itself had written the answer (`FATAL: Module usb_storage is in use.`, `is builtin.`, `not found in directory /lib/modules/...`), each pointing at a different fix. Quoting the tool verbatim is not the same as parsing it for a status code, which is what the uniform `404` was actually protecting against, so the message now carries whatever modprobe said. The same applies to `autoload` at boot, which additionally reports to the log store rather than stderr -- boot-time stderr goes nowhere an operator can read (#132), so an autoload that silently did not happen was indistinguishable from one never configured.

**`POST` with `options` on an already-loaded module is `409`, not `200`.** `modprobe` on a loaded module succeeds and does nothing, so the endpoint used to answer `200` and echo back parameters the kernel had never seen -- a reported success for work that did not happen. Module parameters are set when a module is inserted; changing them means unloading first, and whether unloading a live module is acceptable is the operator's call rather than the daemon's, so this refuses instead of deciding for them. A `POST` with no `options` on something already loaded is still `200` -- idempotent, and claiming nothing untrue.

```
GET /v1/system/kmod/e1000e
```

Real `modinfo <name>` output, parsed -- the one place this can't be replaced by `GET /v1/system/kmod` above, which only ever shows what's currently *loaded*, not what's available to load. Reports description, version, license, author, `depends` (an array), `in_tree` (built as part of this project's own kernel source vs. a genuinely third-party module), and `params` (every real `module_param()` the module declares, with its type and description) -- `404` if the module isn't built/available at all.

`params` and `current_params` answer different questions and the difference is the point. `params` is modinfo -- what the module *accepts* -- and reads identically whether the module is loaded or not. `current_params` is `/sys/module/<name>/parameters` -- what the kernel is *running with right now* -- and is an empty object when the module isn't loaded. Before it existed, an operator could set a module parameter and had no way to confirm the kernel took it (#354), and that confirmation is not a formality: `modprobe` on an already-loaded module exits 0 without applying anything, a parameter can be rejected, and a read-only one quietly keeps its built-in default. "It worked" was an inference from an exit status.

**Persisted per-module defaults + boot autoload** -- `kmod-config`, a small persisted table distinct from, and unrelated to, ADR-0061's own hardcoded, hardware-detection boot module list:

```
PUT /v1/system/kmod/config/e1000e
{"default_options": {"debug": "1"}, "autoload": true}
```

Read-modify-write, matching `daemon-config`'s own established `PUT` shape -- either field alone updates just that field (`400` if neither is given). `default_options` is what a bare `POST /v1/system/kmod/{name}` with no body falls back to; `autoload` marks this module for reload on every future boot, applied last of four ordered boot-time steps (`load_boot_modules()` -- ADR-0061's own fixed hardware-detection list -- then `apply_configured_sysctls()`, then the management network, then this one) -- deliberately last, since operator-configured autoload is the least boot-critical of the four. Best-effort per module at boot: a module that fails to load (hardware not present, or never actually got built) is logged and skipped, never a reason to fail boot, matching `load_boot_modules()`'s own established posture. `GET /v1/system/kmod/config` lists every module with a persisted entry; `DELETE /v1/system/kmod/config/{name}` clears both fields (`404` if there wasn't one) -- it never touches whether the module is currently loaded.

## One policy decides every module load (ADR-0348)

```
GET /v1/system/kmod/policy
PUT /v1/system/kmod/policy
{"autoload": "both", "blacklist": ["floppy"], "allowlist": []}
```

Every module load asks one verdict over this policy before `modprobe` runs, whoever asks: an explicit `POST /v1/system/kmod/{name}`, a `kmod-config` autoload entry, the boot NIC list, a sweep and a plugged device. **The blacklist refuses every one of them**, and a load whose dependency is blacklisted (from this kernel's `modules.dep`), because `modprobe` would load that dependency too. An explicit request it refuses is a `409` naming the module; a name that is an alias is decided as given and then as each module `modprobe -R` resolves it to. **The allowlist, when not empty, binds only the automatic loads**, sweeps and plugged devices: an operator who names a module has allowed it. `autoload` is `off`, `coldplug` (the sweep at start), `hotplug` (a device as it is plugged in) or `both`. `PUT` replaces each field it is given and keeps the rest; an empty list clears one. A host that has never saved a policy uses `both` with empty lists, and `saved` says which.

Blacklisting never unloads. A loaded module the policy refuses is marked `"blacklisted": true` in `GET /v1/system/kmod`, and the `PUT` that blacklisted it logs one warning naming it. Unloading it is `DELETE /v1/system/kmod/{name}`, the operator's decision.

The kernel's own `request_module()` route loads nothing on a Cix host: `kernel.modprobe` names `/sbin/modprobe`, which the control-plane root does not carry. That is kept. A module the kernel would have asked for by name, such as a filesystem type, is a `kmod-config` autoload entry or an explicit load.

**After start, `modprobe` never runs on the daemon's event loop.** Every load and unload goes through one queue served by a helper child, one `modprobe` at a time with up to 256 waiting: a plugged device, a sweep, and an explicit `POST` or `DELETE` of `/v1/system/kmod/{name}`, which waits its turn and is answered when its `modprobe` has run. A full queue answers `503` with `Retry-After`. A plugged device is a uevent with `ACTION=add` and a `MODALIAS=`; each module that claims the alias is decided and loaded with its `kmod-config` options, and a load, refusal or failure is logged once.

```
GET /v1/system/kmod/scan
POST /v1/system/kmod/scan
```

A sweep walks `/sys/devices` for each distinct `modalias`, resolves it with `modprobe -R`, and decides and loads each module through the policy, with that module's `kmod-config` options. One runs at start, before the API serves anything, when `autoload` includes coldplug: the order is the NIC list, the sweep, `kmod-config` autoload, then boot autostart, so a container never starts before a driver it needs. `POST` queues one and answers `202` with `running` true; it is the operator's request, so it runs whatever `autoload` says. And one runs when the kernel's uevent socket overflowed, so plugged devices may have been missed, when `autoload` includes hotplug. `trigger` says which: `start`, `request` or `overflow`.

`GET` is the last sweep's report: every alias with its device, the module that claims it (`null` when none does), and `loaded`, `already_loaded`, `builtin`, `unclaimed`, `refused` or `failed`, with the verdict's sentence or modprobe's words as `reason`. Loads, refusals and failures are logged once each, with one summary line. Unclaimed aliases and modules already loaded are in this report only, since a host has hundreds of the first. `ran` is `false` with `not_run_reason` when no sweep has produced a report: autoload excludes coldplug, the daemon is not a real `--init-mode` boot, or `modprobe` is not present.

## Building an extra kernel module (ADR-0159 Phase B)

```
POST /v1/system/kmod/build
{"config_symbols": ["CONFIG_DUMMY"]}
```

For a driver that isn't already in this platform's own curated `=m` module set, but does live in mainline Linux (the overwhelmingly common case) -- an ordinary hostbuild against the `kernel` recipe itself, the exact same mechanism `POST /pkg/hostbuild` drives (same shared pool of pkg-build chain slots, the same one-hostbuild-at-a-time `409` (#362, #627), same `PkgEntry` response shape, progress polled the identical way via `GET /pkg/hostbuild/kernel`), gaining only an optional `config_symbols` list. Each entry (a bare `CONFIG_*` name) is merged into the same curated kernel config this platform already builds from, forced to `=m`, via a second `merge_config.sh` fragment -- strictly additive: an empty or omitted list reproduces the exact existing kernel build unchanged. The build environment is composed from the `kernel` recipe's own declared build tools (`requires { build { … } }`) like any other build ([ADR-0304](../adr/0304-a-hostbuild-composes-its-build-environment-like-every-other-build.md)) — there is no `build_image` to name, and a GCC toolchain and `kmod` are present because the recipe declares them (see [`kernel-build-and-ab-updates.md`](../guides/kernel-build-and-ab-updates.md)).

Deliberately **not** a new, separate, persistent kernel-build-tree mechanism -- an initial design draft proposed exactly that (a `KDIR` kept around indefinitely for on-demand module builds), abandoned per direct "keep the mechanics simple, no extra moving parts" feedback in favor of reusing the already-proven whole-kernel rebuild this platform's own `kernel.recipe` already does, which guarantees kernel/module ABI match by construction rather than needing new freshness-tracking bookkeeping. The real, honestly-stated tradeoff: this rebuilds the *whole* kernel (heavier than compiling one driver) and needs a reboot to take effect -- the resulting `bzImage` + `lib/modules/` tree only actually applies via the existing A/B kernel-update cutover, never a live, same-boot addition. Genuinely out-of-tree (third-party, not-in-mainline) module support is deliberately left undesigned until a real, concrete need for it shows up (ADR-0159's own Phase C).

A kernel build is exactly the shape of failure the `keep_on_failure` mechanism (ADR-0175, see [Debugging a failed build](#debugging-a-failed-build-keep_on_failure-adr-0175-issue-35) above) exists for -- pass `"keep_on_failure": true` here too (`cixctl kmod build ... --keep-on-failure`) to preserve a crashing host-build container for real inspection instead of losing it the instant the build fails.

## NTP: host clock sync (ADR-0110)

Two related but genuinely independent mechanisms:

**1. The host's own clock.** A small hand-rolled SNTP client (the client subset of RFC 5905) -- setting the host's own clock needs `CAP_SYS_TIME` from the host's own namespace, which no container can do without either breaking isolation or `cixd` doing the `clock_settime()` call itself anyway, so this can never be delegated to a containerized workload the way DNS/dnsmasq or LDAP/glauth are.

```
PUT /v1/system/ntp
{"upstream": ["192.168.15.1", "10.0.0.1"]}
```

Same list convention `PUT /v1/system/resolv` already has: up to 3 IPv4 addresses, tried in order at every sync attempt; an empty array clears it, and the host then has no time source: a registered `/ntp/servers` container serves the network and is never a source for this host (ADR-0391, #718). Synced automatically every hour, or immediately via:

```
POST /v1/system/ntp/sync
```

`202` starts a sync attempt (`409` if one's already in flight, `400` if no upstream server is configured). `GET /v1/system/ntp/status` reports the outcome once it lands:

```json
{"state": "ok", "synced_from": "192.168.15.1", "last_sync_unixtime": 1735689600, "reason": null}
```

`state` is `never` (nothing attempted yet), `ok`, or `failed` (every candidate exhausted with no valid reply, or a valid reply arrived but the final `clock_settime()` itself failed -- e.g. no `CAP_SYS_TIME`). When it is `failed`, `reason` says why in words an operator can act on -- for example `no server answered within 1500 ms each (asked 192.168.15.1)` -- and the same sentence is logged once when it changes (#716).

**2. Container-to-container NTP:** `POST`/`GET /v1/ntp/servers` and `DELETE /v1/ntp/servers/{container}`, registering a running container as an available time source -- mirrors `POST /v1/dns/servers`/`POST /v1/ldap/servers` exactly:

```
POST /v1/ntp/servers
{"container": "ntp1"}
```

Simpler than either: NTP is itself a live query/response protocol, so this is pure bookkeeping -- no pid/pidfd, no config-file push, no signal. A registered container serves time to the network. It is never a source for the host it runs on (ADR-0391, #718): its clock is the host's own, so asking it measured nothing, and a box that did so reported `ok` while running 8 hours wrong. `404` if the named container doesn't exist or isn't currently running.

Once a running chrony container exists (`chrony.recipe`, this platform's own standard NTP server -- `chronyd`, plain from-source, `--without-libcap --without-seccomp` so it never attempts privilege dropping in the first place, since it's already the container's own root):

```
POST /v1/containers
{
  "name": "ntp1",
  "image": "ntp_server",
  "services": [{"name": "chronyd", "cmd": ["/usr/sbin/chronyd", "-d", "-f", "/etc/chrony.conf"]}],
  "capture_output": true,
  "files": [
    {"path": "/etc/chrony.conf", "content": "local stratum 10\nallow 192.168.15.0/24\ndriftfile /run/chrony.drift\n"},
    {"path": "/etc/passwd", "content": "root:x:0:0:root:/root:/usr/bin/bash\n"},
    {"path": "/etc/group", "content": "root:x:0:\n"}
  ]
}
```

`-d` (not daemonizing) is the same "stay in the foreground, log to stderr" requirement every containerized service here has (`cixd` has no init to reap a forking child). `local stratum 10` makes this an orphan reference -- a stable internal time source that doesn't need real upstream internet reachability, appropriate for a LAN-internal NTP source other containers or the host register against; a real deployment wanting real wall-clock accuracy would add real `server`/`pool` directives instead (see (1) above for the DNS-resolution caveat that applies to any hostname used inside a container's own config on a real installed host). **The `/etc/passwd`/`/etc/group` files are not optional**, confirmed the hard way: `chronyd` calls `getpwnam()` to resolve its own `--with-user=root` compile-time default even though privilege-dropping itself is compiled out and it never actually changes UID -- with no `/etc/passwd` at all (this project's minimal images ship none by default), that lookup legitimately fails and `chronyd` exits immediately with `Fatal error : Could not get user/group ID of root`. `capture_output` is what makes this diagnosable at all; see [Diagnosing a container that starts but exits on its own](#diagnosing-a-container-that-starts-but-exits-on-its-own-capture_output) above.

```
POST /v1/ntp/servers
{"container": "ntp1"}
```

`GET`/`PUT /v1/system/time` is a separate, manual escape hatch alongside automatic sync -- view or directly set the host's current clock:

```
PUT /v1/system/time
{"unixtime": 1735689600}
```

Real `clock_settime(CLOCK_REALTIME, ...)` -- immediate, host-wide effect, no reboot needed. Independent of NTP sync, which will overwrite it again at its own next scheduled or on-demand attempt.

## Syslog forward targets (ADR-0127)

`GET /system/logs` (below) stays the one source of truth this API and the web UI ever read from -- registering a syslog forward target is purely an optional, additional side channel for operators who already have real external syslog tooling and want this platform's container logs to reach it too:

```
POST /v1/syslog/targets
{"container": "syslog1"}
```

Mirrors `POST /v1/ntp/servers` exactly: pure bookkeeping, no pid/pidfd, `404` if the named container doesn't exist or isn't currently running, `409` if already registered. Once registered, every subsequent container-sourced log line (`source="container"` only -- kernel/cixd/audit entries are never forwarded) is also sent to it as a real RFC 3164 UDP datagram (`local0` facility; `HOSTNAME` is the originating container's own name; `TAG` is always `cixd`) -- fire-and-forget, silently dropped on any failure, since `GET /system/logs` already holds the durable, replayable copy of everything ever sent. A registered target never receives its own captured output forwarded back to itself.

A real `sysklogd` reference recipe (`sysklogd.recipe`, an unmodified upstream build) is this platform's own standard syslog-receiving container, the same "real protocol server as an ordinary containerized workload" precedent `dnsmasq.recipe`/`chrony.recipe` already established:

```
POST /v1/containers
{
  "name": "syslog1",
  "image": "syslog_server",
  "services": [{"name": "syslogd", "cmd": ["/usr/sbin/syslogd", "-F", "-K", "-n", "-H", "-P", "/run/syslogd.pid", "-C", "/run/syslogd.cache", "-f", "/etc/syslog.conf"]}],
  "networks": ["management"]
}
```

`-K` disables kernel-log reading (not meaningful inside a container), `-n` skips DNS lookups for senders (this project's own hostname-resolution caveats apply the same way here as everywhere else, see the NTP section above), `-P`/`-C` point at `/run` rather than the traditional `/var/run` (this platform's own minimal images have no `/var/run`, the same class of gap `chrony.recipe`'s own `--with-pidfile=/run/chronyd.pid` already worked around). **`-H` is not optional**: sysklogd's own default behavior for a remote-received datagram is to substitute the *sending* address as the logged hostname (cixd's own host IP, since every forward originates from the daemon's root netns) rather than trust the message's own embedded `HOSTNAME` field -- confirmed live, the difference between a `/var/log/messages` full of `cixd`'s own IP address on every line versus one correctly showing each real originating container's own name. `-H` tells it to trust the message's own `HOSTNAME` field instead, which is exactly what this daemon's own RFC 3164 datagrams already carry (ADR-0127). Received messages land in `/var/log/messages` inside the container's own persistent rootfs (unlike `/run`, never reset on restart) -- any real external syslog tooling pointed at this container from outside sees the same standard, durable log file it would expect from any other syslog receiver.

### A container can already pull the full DNS record set itself

`GET /v1/dns/records` (below) is a real, working REST endpoint returning every current record as JSON -- any container that can route to the daemon's own bind address can already `curl` it directly and reformat the result into whatever its own DNS server software needs (a zone file, a different hosts format, etc.), as an alternative or supplement to the daemon pushing records into a registered server (`POST /v1/dns/servers`, below). No new mechanism needed for this -- it's a documented usage pattern of an endpoint that already exists, not a new capability.

## Container stats

```
GET /v1/containers/{name}/stats
```

A real, host-side, point-in-time snapshot — no in-container agent, no server-side history (the daemon never stores a sample; call again to get a fresh one, and compute rates/percentages client-side from consecutive samples, exactly what `cixctl container stats` and the web dashboard's own Stats tab both do). Response shape:

```json
{
  "cpu": {"usage_usec": 1234567, "user_usec": 900000, "system_usec": 334567, "pressure": {"some": {"avg10": 0, "avg60": 0, "avg300": 0, "total_usec": 0}, "full": {"avg10": 0, "avg60": 0, "avg300": 0, "total_usec": 0}}},
  "memory": {"current": 8388608, "peak": 12582912, "max": null, "pressure": {"some": {"avg10": 0, "avg60": 0, "avg300": 0, "total_usec": 0}, "full": {"avg10": 0, "avg60": 0, "avg300": 0, "total_usec": 0}}},
  "disk": {"usage": {"bytes": 4096, "measured_at": 1789470000, "source": "qgroup", "accounting": "ok"}, "read_bytes": 0, "write_bytes": 16384, "read_ios": 0, "write_ios": 4, "pressure": {"some": {"avg10": 0, "avg60": 0, "avg300": 0, "total_usec": 0}, "full": {"avg10": 0, "avg60": 0, "avg300": 0, "total_usec": 0}}},
  "networks": [{"name": "internal", "rx_bytes": 1024, "tx_bytes": 2048, "rx_packets": 12, "tx_packets": 9}],
  "load": {"load1": 0.63, "load5": 0.18, "load15": 0.06, "running": 1, "threads": 12}
}
```

- `cpu`/`disk.read_*`/`disk.write_*`/`networks[].*_bytes`/`networks[].*_packets` are cumulative counters (since the container started); `memory.*`/`disk.usage.bytes` are gauges (current value, not a delta). **`disk.usage.bytes` has two possible sources and `disk.usage.source` says which answered — read it before using the number** (#475). The three were flat `disk.upper_*` until [ADR-0301](../adr/0301-a-containers-disk-usage-is-named-for-the-question-it-answers.md): `upper_` named an overlayfs upperdir over the image as a lower layer, and ADR-0207 replaced that mechanism with a subvolume *seeded* from the image, so the prefix described something that no longer existed. Nested rather than flattened to `bytes`/`source`/`measured_at` because `disk` also carries `read_bytes` and `write_bytes`, beside which a bare `bytes` reads as their total — and `usage` is deliberately the same name and shape as [`GET /volumes/{volume_name}/usage`](#volumes), which answers the same question about a different resource. This document used to describe the field as the diff from the container's image, and containers built from the same image disproved it: two on 192.168.15.95 both read exactly `29360580`, which a real per-container diff cannot do. On the btrfs substrate a container's writable tree is a subvolume *seeded* from its image (ADR-0207) rather than an overlay upperdir over it, so a walk of that tree sums the whole rootfs.

    - **`usage.source: "qgroup"`** — the writable subvolume's **exclusive allocated extents**: what this container has written that its image snapshot does not hold, which is the number the field always promised. Same accounting and same preference order as [`GET /volumes/{volume_name}/usage`](#volumes), so two endpoints answering "how big is this tree" agree on what counts. One ioctl, so it is read live on every request and forks nothing — but it settles at btrfs transaction commit, so it can be ~30 s behind, and `usage.measured_at` is when it was *read*. It also carries **`usage.accounting`**, the same field and values the volume usage read reports (`"ok"` is full qgroup accounting, `"stale"` mid-rescan or inconsistent, `"simple"` squota) — the mode of the filesystem the rootfs shares with its image (#613).
    - **`usage.source: "walk"`** — the summed content of the whole writable tree, which on the seeded-subvolume layout includes the image content. It is the only figure available where no qgroup answers (storage not on btrfs, quotas disabled, or a writable tree that is not a subvolume), and it is now *labelled* rather than passed off as a diff. On this path the figure is **measured in the background, not while answering the request** (#474): the walk is `nftw()`, O(files) and unbounded, and it used to run inline on every stats request, on a pid-1 daemon whose one event loop is the only way into the host. A request serves the last figure and starts a new measurement when that one has aged out, so `usage.bytes` is **`null` until the first measurement lands** (normally the request after the first). Reporting `0` for "not measured yet" was the alternative and it is a lie a caller cannot detect.
- `cpu.pressure`/`memory.pressure`/`disk.pressure` (ADR-0074) are this container's own `cpu.pressure`/`memory.pressure`/`io.pressure` (`disk.pressure` maps to `io.pressure` — kept alongside the existing `disk` object's other I/O-derived counters rather than a separate top-level key), same shape and semantics as host stats' own pressure fields above. `cpu.pressure.full` is structurally always near-zero for a lightly-threaded container — the kernel only populates it when every task in the cgroup is stalled at once.
- `load` ([ADR-0349](../adr/0349-a-containers-load-average-is-sampled-from-its-own-threads.md)) is this container's own load average, the same figure to the hundredth that its own `/proc/loadavg` shows, named as host stats name the host's (`load1`/`load5`/`load15`). The kernel keeps no load average per cgroup, so procfuse samples the container's running and uninterruptible threads every 5 s and applies the kernel's own averaging; `running`/`threads` are `/proc/loadavg`'s fourth field. A new or restarted container starts at 0 and climbs, as a host does after boot. **Absent until the first sample**, normally within 5 s of the start, and absent for good on a host without FUSE; never `0` for "not sampled".
- Works for a container that exited on its own (it stays queryable, same as `GET /containers/{name}` itself does, until a real `DELETE`); `404`s once actually removed.
- `networks[].name` is always the container-facing network name (`"internal"`), never the host-side veth implementation name — a host implementation detail this API never leaks.

## Container rootfs: ephemeral or persistent, and what it has written

```
GET /v1/containers/{name}/rootfs/changes
```

**A container's `rootfs` setting decides whether each start begins from its image ([ADR-0421](../adr/0421-a-container-starts-from-its-image-unless-it-declares-otherwise.md)).** `"ephemeral"`: every start (a crash restart, the restart timer, boot autostart, an operator's start, a restarting re-apply, a roll) takes a new snapshot of the image version, so nothing the container wrote outside its volumes survives it. `"persistent"`: the rootfs is kept until the image version changes, as before. Volumes are never affected. An in-place switch, pause and unpause, and cix-init restarting one service are not starts. The default is `"ephemeral"` since 0.2.57-771 (ADR-0421 release B); a container that needs its writes declares `"persistent"`, or better puts them on a volume. Every container read returns the effective value. A re-apply that changes only `rootfs` stores it and restarts nothing; it applies from the next start. Any other value is a 400.

The read answers what the container's rootfs holds that the image version it was seeded from does not, which is what an `"ephemeral"` start would discard:

```json
{
  "container": "web-1",
  "image_version": "3f9c…",
  "rootfs": "persistent",
  "staged_recorded": true,
  "count": 2,
  "changes": [
    {"path": "/etc/nginx/nginx.conf", "change": "added", "type": "file", "staged": true},
    {"path": "/var/cache/app", "change": "added", "type": "dir", "staged": false}
  ]
}
```

- `change` is `added`, `changed` or `removed`; `type` is what is at the path now (`file`, `dir`, `symlink`, `other`), or what was there for `removed`. Entries are in tree order, each directory's entries sorted by name. An added directory is listed with everything under it; a removed one once.
- A file counts as changed when its size, mode, owner or bytes differ, a directory only by mode or owner, a symlink by its target or owner. A snapshot's untouched files are the image's own inodes with the image's ctime, so they are settled without a read; any other file of equal size (one written in place, or every file of a rootfs that is a copy because its image version is not a subvolume) is compared byte for byte.
- `staged: true` marks a path cixd wrote itself at the container's last create — a `files[]` entry, a rendered configuration, an LDAP account, `cix-init`, a baseline device node — which it writes again at every start whatever the setting. So the paths an `"ephemeral"` start would really lose are the `staged: false` ones. Also staged: the directories every start creates to mount over (`/proc`, `/sys`, `/run`, `/tmp`, `/dev` and its `pts` and `shm`, `CIX_RUNTIME_MOUNT_POINTS`), each volume's mount point, and any added directory with a staged path beneath it, which staging created as a parent. What is mounted on them, and every volume, is never part of the rootfs and never listed.
- **`staged_recorded: false` means the files cixd writes are not marked yet.** The record of what a create staged began with 0.2.57-769, and an in-place upgrade keeps containers running, so a container that has not started since has none. Its fixed paths are still marked; its staged files (`files[]`, `cix-init`, the resolver and name-service files) read as `staged: false` until its next start writes the record. Read it again after that start before deciding what it needs.
- It walks both trees, unbounded, so it runs in a helper child and the request waits for it ([ADR-0342](../adr/0342-a-log-read-never-walks-the-store-on-the-event-loop.md)'s park). `503` with `Retry-After` when reports are busy; `409` when the container has no rootfs to compare (never created, or waiting for its image) or the image version it was seeded from has left this host; `404` for no such container. Owner-only containers ([ADR-0412](../adr/0412-an-owner-only-deployment-changes-only-from-an-owners-session.md)) answer only an owner's session.
- `cixctl container rootfs changes NAME` prints one line per path (`+` added, `~` changed, `-` removed, `(staged)`); `cixctl container run --rootfs=ephemeral|persistent` sets the field.

## Host processes (ADR-0131)

```
GET /v1/system/processes
```

A real, direct `/proc` scan — every process on the box, not just ones this daemon itself spawned (host-level daemons, a shell an operator started over SSH into a jumpbox container's own console, everything). A point-in-time snapshot, same posture as `GET /system/stats`/`GET /containers/{name}/stats` above — no history, call again for a fresh one. Response shape (one entry per process):

```json
[{"pid": 1234, "ppid": 1, "comm": "chronyd", "command_line": "/usr/sbin/chronyd -d -f /etc/chrony.conf", "container": "ntp-1", "state": "S", "wchan": "do_select", "user_id": 0, "group_id": 0}]
```

`container` is populated by walking the process's own real host ppid chain against every currently-running container's own root pid — every container's own init is a direct `clone3()` child of `cixd` itself, so this reaches either a known container root (a match) or `cixd`'s own pid / pid 1 (empty string, a plain host-level process) for every case that matters. `command_line` is `/proc/<pid>/cmdline`'s own space-joined argv, or `"[comm]"` for a kernel thread (or a process caught between `execve()` calls) — the same convention `ps(1)` itself uses for an empty cmdline. `user_id`/`group_id` are the real (not effective/saved/filesystem) uid/gid from `/proc/<pid>/status`.
`state` and `wchan` (added alongside the build-stall reporter) are `/proc/<pid>/stat`'s state character and `/proc/<pid>/wchan` -- the kernel symbol a sleeping process is blocked in, empty while it is running. `wchan` is the field that turns "it is stuck" into a diagnosis, and it is worth knowing how to read: in a stalled build every process shows `do_wait`, which only means "waiting for a child" and says nothing, *except* the one process blocked on something else -- `__futex_wait` for a lock that will never be released, a filesystem symbol for I/O that never returns. That one is where the work actually stopped. Diagnosing a real gcc deadlock this way previously required `exec`ing into the container by hand, because this daemon collected everything about a process except what it was waiting for.


```
DELETE /v1/system/processes/{pid}
```

A real, immediate `SIGKILL` — no grace period, unlike `DELETE /containers/{name}` (which has real container-lifecycle semantics: the container's own restart policy, network/cgroup teardown, etc.). Refuses `pid 1` outright (`400`): on an installed host `cixd` *is* `pid 1`, and killing init crashes the machine.

**This daemon's own pid is refused too** (`400`), whatever number it carries. On an installed host that is `pid 1` and the rule above already covers it; a `cixd` started by hand is refused for the same reason, since nothing would bring it back and the caller would be left with no control plane and no way to say so. ADR-0246 briefly made this killable-when-supervised, and ADR-0247 removed the supervisor along with that allowance. Every other pid is allowed, **including one that happens to belong to a running container** — killing a container's own init pid this way is exactly equivalent to that container crashing on its own; the existing `SIGCHLD`-driven exit handling already covers it correctly, restart policy and all. `404` for a pid that isn't currently running, `400` for a non-numeric path segment. `cixctl process ls`/`process rm PID` is the CLI surface.

## Reading a file back out of a container

```
GET /v1/containers/{name}/files?path=/etc/hosts
```

The read-path counterpart to `POST /containers`' own `files[]` (write-only, host-to-container, staged before the container's own `clone3()`). Response is raw bytes (`application/octet-stream`), not JSON — one of this daemon's few non-JSON responses, beside the web dashboard's own static assets, `GET /pkg/{name}/artifact/export/download`, `GET /pkg/build/logs/{file}` and the three WebSocket upgrades (`/containers/{name}/console`, `/pkg/build/log`, `/events`).

Path resolution depends on whether the container is currently running: while running, the file is read through `/proc/<pid>/root/<path>` (the container's own mount namespace and root, no privilege boundary crossed since the daemon already runs as real root). Once the container is down — **whether it exited on its own or was cleanly stopped** — the file is read from its rootfs on the host, the snapshot of its image that holds the whole of its tree ([ADR-0360](../adr/0360-the-container-store-is-btrfs-and-build-containers-are-snapshots.md)). There is no further fallback to the image: the image's copy of a file the container does not have is not the container's file (#394), so `X-Cix-Source` is `container` or `writable`, never `image` any more.

A cleanly **stopped** container is a valid target (issue #162). It used to be a `404`, and the asymmetry was the confusing part: a clean stop removes the registry entry asynchronously, so this call raced that teardown and then failed permanently — while a container that exited *on its own* kept its entry and stayed readable indefinitely. An operator could read a crashed container's config but not a deliberately stopped one's, and nothing explained why. The container exists either way (startable, definition persisted, on-disk state intact), so the handler reads its rootfs whenever a definition exists. Only a container with no definition at all is a `404`.

`path` must be an absolute, `/`-leading, traversal-free path (no `.`/`..` component, no empty `//` component) — the exact same validation `POST /containers`' own `files[].path` already applies, reused verbatim. In the default mode a path resolving to a directory is `400`, not an implicit directory listing — a client that meant to read a file and hit a directory is told so rather than handed something else. Listing is a **separate, explicit mode**: `?list=1` (any value that is neither empty nor `0`) returns a directory listing of `path` instead of file content. That parameter had been honoured by the daemon since the endpoint was written and was simply absent from `openapi.yaml`; it is declared there now, because an undeclared query parameter is no longer ignored (see below). `cixctl container files show NAME --path=/some/path [--output=PATH]` is the CLI surface (stdout if `--output=` is omitted).

## A query parameter this API does not declare is refused

Every operation's query parameters come from `openapi.yaml`, and the dispatcher rejects anything else with `400`, naming the parameter and the operation:

```
DELETE /v1/pkg/htop?image=jumpbox
400 {"error": "unknown query parameter \"image\" for deletePkg -- it is not part of this operation's contract and was not applied"}
```

That example is the reason the check exists ([#282](https://git.home.arpa/itdlabs/cix/issues/282)). `GET`/`DELETE /v1/pkg/{name}` take their target image as part of the path (`{name}@{image}`), never as a query parameter. The router strips everything from `?` onward to match path segments, and nothing afterwards was obliged to look at it again — so `?image=jumpbox` was accepted, dropped, and the operation ran against the **default** image, deleting a package the caller never named and answering `204`. A selector that is silently ignored is worse than one that is rejected: the caller is told the operation succeeded, and it did, on the wrong object.

The spec was already the authority on which routes exist (ADR-0218 generates the dispatch table from it); this extends the identical authority to the parameters those routes accept, so the failure cannot recur on some other endpoint that forgets to read one. Adding a query parameter to an operation therefore means declaring it in `openapi.yaml` first — the same order every other contract change already follows.

## Writing a file into an existing container, live, without a recreate

```
PUT /v1/containers/{name}/files?path=/etc/motd
{"content": "...", "mode": "0644", "owner": 0, "group": 0}
```

The write-path counterpart to the read above (ADR-0153) — same request shape as a `POST /containers` `files[]` entry (`content` required, `mode`/`owner`/`group` optional), applied to a container that already exists instead of staged at creation time. `204` on success.

Path resolution mirrors the read side's own running/not-running split: while running, written through `/proc/<pid>/root/<path>` (the result lands in the container's rootfs, same as any in-container process writing that path would produce); once stopped or exited, written directly into its rootfs on the host. Same traversal-free, absolute-path validation as the read side.

A cleanly **stopped** container is a valid target here too (#162) — and this is the case that motivated the fix, since editing a file before starting a container is exactly the operation an operator wants on one that is down. It resolves to the same tree the next start will run from.

**Deliberately live and ephemeral, never persisted into the container's own `files[]` body** — a future restart or recreate replays the original persisted definition unchanged, with no memory of this write. If the change needs to survive a recreate, the durable path is a deployment (ADR-0151): edit the recipe, `POST .../recipes/{name}/apply`. `cixctl container files set NAME --path=/some/path --file=LOCAL_PATH [--mode=0644]` is the CLI surface.

## Attaching/detaching a network on an already-running container

```
POST /v1/containers/{name}/networks
{"name": "internal", "ip": "172.31.0.42"}
```

Same request shape as one entry of `POST /containers`' own `"networks"` array (a bare name string for an auto-allocated IP, or `{"name":..., "ip":...}` for an operator-chosen one) — attaches a network to a container that's already running, live, no recreate (ADR-0156). A real veth pair is created, moved into the running container's own network namespace via `setns()`, and the interface renamed/addressed/brought up from inside it — the identical mechanism `POST /containers` already uses at creation time, just performed against a live netns instead of a brand-new one. `200` with the container's full current state, networks included.

```
DELETE /v1/containers/{name}/networks/{network}
```

The reverse — but **only for a network attached this same live way**. A network attached the ordinary way, at container creation, gets `409` (not silently torn down): tearing it down mid-life would diverge the running container from its own persisted definition, which nothing else in this API does. `GET /containers/{name}`'s own `networks[]` entries each carry a `"live"` boolean so it's always clear which is which.

**Deliberately live and ephemeral, the same posture as `PUT .../files` above** — never persisted into the container's own definition; a restart or recreate replays the original `"networks"` list unchanged, any live attachment gone. The durable path is again a deployment. `cixctl container network attach NAME --network=NETWORK [--ip=A.B.C.D]` / `container network detach NAME NETWORK` is the CLI surface.

**`cmd` has no equivalent, permanently, not just unimplemented** (ADR-0156): changing a running container's command means killing its own init process, which — per `pid_namespaces(7)` — makes the kernel `SIGKILL` every other process in that PID namespace and permanently retires it. There is no way to swap what a container runs without destroying and recreating its PID namespace, which is architecturally a real recreate regardless of what it's called.

## Making a container act as a router

A container attached to two networks with `ip_forward` on will actually forward packets between them — enough for a container running BIRD/FRR to do dynamic routing on top, or for pure static routing on its own:

```
POST /v1/containers
{
  "name": "router",
  "image": "test",
  "services": [{"name": "main", "cmd": ["/sbin/some-router-process"]}],
  "networks": ["internal", "dmz"],
  "ip_forward": true
}
```

Other containers then need a static route pointing at the router's IP on their own network to actually reach the far side:

```
POST /v1/containers
{
  "name": "internal-host",
  "image": "test",
  "services": [{"name": "main", "cmd": ["/bin/some-binary"]}],
  "networks": ["internal"],
  "routes": [{"dest": "172.32.0.0", "prefix_len": 24, "via": "172.31.0.2"}]
}
```

- `routes` is optional: 0–8 entries, each `{dest, prefix_len, via}` (all required). `dest`/`via` must be well-formed IPv4; `prefix_len` in `[0, 32]`. Only format is validated — whether `via` is actually reachable is the caller's responsibility. Set once at creation; not modifiable on an already-running container.
- `ip_forward` is optional, default `false`. Per-netns — never affects the host or other containers.

## Interactive container console (`docker exec -it`-style)

`GET /v1/containers/{name}/console` opens a real, fully-interactive shell inside an already-running container (ADR-0043) — not a normal request/response endpoint, an HTTP/1.1 Upgrade to a hand-rolled RFC 6455 WebSocket (no fragmentation, 64KiB payload cap; OpenAPI 3.0 has no first-class way to type this, so `openapi.yaml` documents it as a GET whose success response is `101 Switching Protocols`). The exec'd process joins the target container's own mount/UTS/network/pid namespaces (`setns()`, equivalent to `nsenter --mount --uts --net --pid --target <pid>`) **and its cgroup** — the latter because ADR-0262's virtualised `/proc` answers from the *reader's* cgroup, so a session that joined only the namespaces saw the container's bound `/proc` files and read the **host's** memory and CPU count out of them (`htop` in a console reporting 7.71 GiB against a 1 GiB limit). It also means a console session is accounted against the container's own memory and pid limits, which is intended: it is workload, not control plane. The PTY is allocated from the **container's own** `devpts` — `/proc/<pid>/root/dev/pts/ptmx`, so the kernel's `path_pts()` puts the slave in the container's instance and the process can name its own terminal (#290; a slave from the daemon's devpts reads and writes fine but fails `ttyname()`, which silently breaks `login(1)`, `agetty`, `who`, `w` and anything writing utmp). The command comes from the container's declared `consoles`, and only from there (ADR-0261).

Two real, ready-to-use clients — neither requires hand-rolling the handshake yourself:

- **`cixctl console NAME [--console=NAME]`** — a full, `termios` raw-mode terminal: tab completion, Ctrl-C, `vim`/`top`/`less` all work correctly, since it drives a real local terminal end to end.
- **The web dashboard's own Console tab** (a container's default view when selected in the left tree) — the browser's native `WebSocket` object talks directly to this endpoint, no hand-rolled handshake needed client-side. Deliberately reduced fidelity by design (ADR-0010's "no framework" constraint, confirmed with the user rather than silently accepted): a line-buffer renderer with `\r`/`\n`/backspace/Tab and SGR color support, no cursor-addressable screen model, so full-screen redraw programs (`vim`, `top`, `less`) render wrong there specifically — `cixctl console` has no such limitation.

Any frame-parse failure post-upgrade (including an unmasked client frame, which RFC 6455 requires a server to reject) — or a WebSocket CLOSE frame from either side, or the exec'd process exiting on its own — ends the session the same way: `SIGKILL` the exec'd process, then close the raw connection immediately (no WS CLOSE frame is sent back, no HTTP status is possible once the connection is a WebSocket at all) — no leaked processes survive session teardown. The upgrade is answered before `dispatch()`, so it is authorized by `authorize_upgrade_route()` itself: it needs a login whose groups hold `containers:console` ([ADR-0317](../adr/0317-permissions-are-declared-by-the-api-contract.md)), the permission `openapi.yaml` declares for it.

## Diagnosing a container that starts but exits on its own (`capture_output`)

The console endpoint above needs the target process to still be running — no help for a container whose command execve()s fine and then exits on its own, taking whatever it printed to stderr with it. `capture_output` (optional, default `false`, on `POST /containers`) closes that gap: it captures the container's own stdout/stderr — interleaved, oldest-first, bounded at 4096 bytes — into an in-memory buffer readable back afterward via `GET /containers/{name}`'s `captured_output` field, the same mechanism `pkg.c`'s own build containers have used internally since ADR-0087, now opt-in for ordinary containers too.

```
POST /v1/containers
{
  "name": "jumpbox1",
  "image": "jumpbox",
  "services": [{"name": "sshd", "cmd": ["/usr/sbin/sshd", "-D", "-e"]}],
  "capture_output": true
}
```

```
GET /v1/containers/jumpbox1
{
  "name": "jumpbox1",
  "status": "exited",
  "exit_status": 1,
  "captured_output": "sshd: no hostkeys available -- exiting.\n",
  ...
}
```

**The field is `captured_output`, and a container object has no `output` field at all.** Worth stating plainly, because reading the wrong name is indistinguishable from a capture that produced nothing, and that cost two separate investigations before it was noticed (#358). There *is* an `output` field in this API — on the **command-exec** result, a different object — which is what makes the mistake easy. If `captured_output` looks empty, check the key name first and whether the process actually wrote anything second; those are the two answers, and the daemon cannot tell them apart for you.

`captured_output` is `null` (not `""`) when `capture_output` was never requested — the two are deliberately distinguishable: `null` means "opted out," `""` means "opted in, nothing written yet." It keeps growing live while the container runs and simply stops once the process (and every descendant it forked) exits and the capture pipe's write end fully closes — not a live tail (see the build-log WebSocket below, or the console endpoint above, for that), just a diagnostic snapshot worth reading after the fact. Bytes past the 4096-byte cap are silently dropped, not the earliest ones — generous enough for a real startup failure's own error text, bounded so one runaway-logging container can't grow a registry entry unbounded.

## Live-tailing an in-flight package build (task #676, ADR-0101)

`GET /v1/pkg/build/log` streams a currently-running `pkg install`/`pkg hostbuild` job's own stdout/stderr live, over the same minimal WebSocket upgrade the console endpoint uses — but it's a genuinely different, much simpler mechanism: a one-way relay of an already-epoll-drained pipe (ADR-0087), not an interactive exec/PTY session. Before this existed, a build's output was only ever visible after the fact, and only on failure (folded into the logged error, `GET /pkg/{name}`'s `error` field) — a slow build in progress (this project has hit real multi-minute ones: `perl`, `gcc` from source) had no REST-visible signal at all while it ran.

**The dashboard attaches here too** (#433): clicking a running build on Software > Build > Overview opens the floating build-log window on this stream. It authenticates the way the console does, since a browser WebSocket cannot send an `Authorization` header: the session travels as the subprotocol `cix.bearer.<token>` beside `cix`, and the daemon selects `cix` in its 101. It counts toward the four attached clients like any other. A socket that closes having sent nothing, because no such build is in flight, sends the window to the newest saved log instead.

On a successful upgrade, whatever of the build's output was already captured is sent immediately as one frame (so attaching mid-build doesn't start blind), then every further chunk streams live as the build produces it. The daemon sends a real WebSocket CLOSE frame — and tears every attached client down — the instant that specific build finishes, success or failure; there's no "reconnect and keep watching," since by definition there's nothing left to watch. `404` if no matching build is currently in progress; `503` if 4 clients are already attached to it (a soft cap, not a silent drop).

ADR-0157 Phase 2: several builds can genuinely be in flight at once, up to `pkg-build-config`'s own `max_concurrent_jobs` (10 by default, and at most). Optional `?name=`/`?image=` query params pick which one to attach to — omitting `name` falls back to "the one build in progress" when that's unambiguous (zero or one running); with two builds running at once, omitting `name` gets a `400` asking for an explicit one rather than guessing which the caller meant.

**`?image=` is not defaulted to `base` here, and that is the one place this endpoint deliberately differs from every image-optional endpoint that installs something** ([#476](https://git.home.arpa/itdlabs/cix/issues/476)). A `name` with no `image` means "whichever image is building that package" — the caller is asking about a job that already exists and already chose its own target, so there is nothing to default. Defaulting it made a running host build unreachable by name, because a host build's job is filed under the internal `__hostbuild` image an operator has no reason to know: `cixctl pkg build log --name=cix` answered `404 no build in progress` for the whole of a running `cix` host build. If two images really are building the same package at once, a bare `name` gets a `400` naming `image` as the way to disambiguate rather than attaching to an arbitrary one.

The two `404`s are also distinct now, because they mean different things to an operator. When nothing matching is building, the message names the builds that *are* — so a lookup miss can never be reported as "there is no build" while one is running. When the build exists but has no live output to attach to at that instant (during the source fetch, between chain steps, or while the artifact is finalized, all states in which no build container exists) the message says to retry shortly.

`cixctl pkg build log [--name=NAME [--image=IMAGE]]` is the CLI client — no raw terminal mode, no input relay (this stream is one-way), just prints each chunk to stdout as it arrives and exits cleanly once the daemon's own CLOSE frame lands. `--name`/`--image` map straight onto the query parameters above and are what make the command usable while several builds are running, which a recipe publish causes by itself. Without them the bare command is refused with `400 multiple builds in progress` and no way to comply ([#245](https://git.home.arpa/itdlabs/cix/issues/245)) — the endpoint had accepted both parameters since ADR-0157 Phase 2 and the CLI simply never sent them.

### Which container a running build is in (`build_container`, issue #407)

`PkgEntry` carries `build_container` — the registry container this build is running in right now, `__pkgbuild-<chain index>` (ADR-0157 Phase 2). With up to `max_concurrent_jobs` builds in flight, the chain slot a given job took was previously not discoverable at all: the name existed inside the daemon (`build_container_name`, assigned when the fetch completes and the container is created) and was reported only in the one case where a *failed* build's container was deliberately kept (`kept_build_container`, ADR-0175). So the container of a build that was working fine — the one an operator actually wants to look inside — had no name in the API.

With it, everything the container API already offers applies to a live build: `GET /v1/containers/{name}/stats` for real CPU/memory/disk, `GET /v1/system/processes` (whose `container` field names it) for what the build is actually running (which is the honest answer to "is this configure loop stuck"), and the console for a look inside. None of that is new machinery; it was simply unreachable without the name.

Non-null **exactly while `state` is `"building"`**. It is null during `"fetching"`, because the container does not exist yet — it is created after the source is fetched and its checksum verified — and null again once the build leaves that state. The last part is a deliberate gate, not an accident of bookkeeping: the daemon clears its own `build_container_name` only when a later job claims the same chain slot, so reporting the field unconditionally would show an installed package still sitting in a container that has since been torn down, or — once that slot is reused — one now running an unrelated build. Gated on state, the field can only ever name a container that exists and belongs to this job.

`build_container` and `kept_build_container` are opposites and a row can never carry both: the first is a container that exists *because the build is still running*, the second one that outlived its build *because it failed with `keep_on_failure`*.


## DNS: records + a real dnsmasq container

DNS records are a REST resource; the actual name resolution is done by a real DNS server (dnsmasq recommended) running as a normal containerized workload — not hand-rolled, the same reasoning BIRD wasn't hand-rolled for routing (ADR-0007's "no external libraries" rule is about this project's own platform components, not about workloads a container runs).

```
POST /v1/dns/records
{"name": "db.internal", "ip": "172.31.0.5"}
```

- `name` is a hostname (dot-separated labels, `[A-Za-z0-9-]`, RFC 1035 length limits) — a different charset from network/container names, which don't allow dots. A `name` with no `.` at all gets this install's own site suffix appended by default (`<name>.<site_name>.<domain_suffix>`, see [This install's identity](#this-installs-identity-site-config) below) — fully overridable by including a `.`.
- `ip` must be well-formed IPv4.

`PUT /v1/dns/records/{name}` (task #749) edits an existing record's `ip` in place — `name` is authoritative from the URL path and, unlike `POST`, is never re-qualified with the site suffix (that qualification only ever applies at creation time). `400` on a malformed `ip`, `404` if no record with that name exists.

Once a container running dnsmasq exists (e.g. `cmd: ["/usr/sbin/dnsmasq", "-k", "-u", "root", "-p", "53", "-H", "/etc/dnsmasq-hosts", "-R", "-h", "--pid-file=", "--servers-file=/etc/dnsmasq-servers"]` — `-u root` since a minimal container image typically has no `/etc/passwd` for dnsmasq's default privilege drop to resolve; `-R`/`-h` skip `/etc/resolv.conf`/`/etc/hosts`, which likely don't exist either; `--pid-file=` (empty) disables dnsmasq's own default pidfile write, `/var/run/dnsmasq.pid` — confirmed the hard way, this project's own minimal images have no `/var/run` (only `/run`), so without this flag dnsmasq dies immediately with its own `EC_FILE` (exit status 3) on every single startup attempt, an instant, silent crash-loop under `restart: always` with no REST-visible cause; `--servers-file=` points dnsmasq at a file the daemon owns and rewrites, which is where upstream forwarders now come from — **not** the `--server=1.1.1.1 --server=8.8.8.8` command-line flags this example used to carry (ADR-0076), since baking them into a container's argv meant changing a forwarder required recreating core infrastructure and two replicas could silently disagree; see [Upstream forwarders](#upstream-forwarders) below), register it:

```
POST /v1/dns/servers
{"container": "dns1", "hosts_path": "/etc/dnsmasq-hosts"}
```

This writes every current record into `dns1`'s own `/etc/dnsmasq-hosts` (dnsmasq's `--addn-hosts` format) and sends `SIGHUP` so it reloads immediately. Every subsequent `POST`/`DELETE` on `/v1/dns/records` re-writes that file and re-signals `dns1` — genuinely live updates, not a one-time snapshot at registration.

The write goes to the container's rootfs on the host (#269), not through `/proc/<pid>/root`: a userns container's rootfs is presented through an id-mapped mount, where the daemon has no mapped identity and the write is refused, while on the host side the same tree is plain host-uid-0, which the container sees as its own root.

### Provisioning DNS in one call

Standing up DNS by hand is four distinct steps — create each replica from its recipe, register each as a DNS server, read back the addresses they actually got, point the host resolver at them — and getting any one of them wrong leaves a half-configured service that looks healthy. This does all of it:

```
POST /v1/dns/provision
{"replicas": ["dns-1", "dns-2"], "set_resolver": true}
```

Both fields are optional. Omitting `replicas` uses this platform's own default topology (`dns-1`, `dns-2`), so the standard case needs no body at all.

**This is an endpoint rather than a client-side sequence on purpose.** It was briefly implemented as four calls driven from `cixctl`, which the API-First Mandate (see `CLAUDE.md`) forbids outright — and the moment the dashboard wanted the same button, that sequence would have had to be written a second time in JavaScript. The workflow is the product, so the workflow is an endpoint and both clients are thin.

- **Re-runnable by design.** A replica that already exists reports `"created": "exists"` and counts as success, not a conflict. Provisioning is precisely what an operator retries after fixing whatever failed the first time; a call that refused because half its work was already done would be useless there.
- **Per-replica reporting, not one overall status.** `200` when everything worked, `207 Multi-Status` when anything did not, with `created`/`registered`/`ip` for each replica. "Created but not registered" and "registered but the resolver was not updated" are genuinely different states to be stranded in, and recovery depends on knowing which one happened.
- **The address comes from the container, not the recipe.** The recipe is intent; the running container is fact, and only the fact is worth writing into `resolv.conf`.
- **The host resolver is set only if nothing failed.** Pointing the host at a resolver list that is missing a replica, or at one that was never registered, leaves the machine worse off than before the call.

`cixctl dns provision [--replica=NAME ...] [--no-resolver]` is the CLI surface — argument parsing and printing over this one call.

### Upstream forwarders

A registered DNS server is authoritative for this platform's own names and, on its own, nothing else — `-R` tells dnsmasq to ignore `/etc/resolv.conf`, so without upstream forwarders it has no way to answer for anything outside `.home.arpa`/`.internal`. The forwarders are what give it recursion:

```
GET /v1/dns/forwarders
PUT /v1/dns/forwarders
{"forwarders": ["1.1.1.1", "8.8.8.8"]}
```

These used to be `--server=` flags baked into each DNS container's `cmd` at creation time (ADR-0076). That had three concrete problems, all of which showed up in practice: changing a forwarder meant **recreating core infrastructure**, two replicas could **silently disagree** with each other because nothing tied their argv together, and nothing could answer "what does this platform resolve through?" at all — the value existed only inside a running container's command line.

They are now ordinary daemon-owned configuration. The daemon writes the list into a servers-file each dnsmasq reads (`--servers-file=/etc/dnsmasq-servers`) and `SIGHUP`s every registered server, so **one `PUT` updates every replica consistently** and a newly registered server picks up the current list at registration time without being told about it separately (the write happens before the binding is recorded, so a server is never left half-registered with a hosts file but no forwarders).

- The `PUT` **replaces** the whole list rather than appending; the response echoes the list as applied. At most 8 entries, each a valid IPv4 address — `400` otherwise, with nothing applied.
- An empty array is legal and means exactly what it says: authoritative-only, no upstream recursion.
- This is separate from [`/system/resolv`](#the-hosts-own-outbound-dns-resolver-adr-0076), which is what *this host itself* resolves through. The common setup points `/system/resolv` at the DNS containers and `/dns/forwarders` at real upstream resolvers, so host lookups resolve both internal names and the wider internet through one path.

### Automatic registration: `dns_register`

Instead of a separate `POST /v1/dns/records` call, a container can register its own name at creation time:

```
POST /v1/containers
{
  "name": "db",
  "image": "test",
  "services": [{"name": "main", "cmd": ["/bin/some-binary"]}],
  "networks": ["internal"],
  "dns_register": true
}
```

This creates a record named `db` pointing at `db`'s IP on its primary (first) network, as part of container creation — any already-registered dnsmasq container (`POST /v1/dns/servers`) picks it up immediately via the same live-reload path as a manually-created record, so `dig db.internal.example @dns1` (or whatever domain dnsmasq is configured to answer for) resolves right away. `GET /v1/dns/records/db` shows `"owner": "db"` to distinguish it from a manually-created record (`"owner": null`). Deleting the `db` container automatically removes its record; a manually-created record is never touched by any container's deletion, even if it happens to share that container's name but wasn't the one that created it.

Registration is best-effort and non-fatal to container creation: if a record named `db` already exists (e.g. a stale one persisted from a previous container of the same name — DNS records outlive a daemon restart, containers don't), registration is silently skipped rather than overwriting it, and the container is still created successfully.

Also auto-maintained: this install's own instance DNS record (its FQDN pointing at its own `--bind=` address), reconciled at daemon startup and again on every `PUT /system/site` — see [This install's identity](#this-installs-identity-site-config) below.

## LDAP: server registration, user/group CRUD, and automatic provisioning

LDAP server registration mirrors DNS server registration's own REST shape and persistence discipline, but with one real, deliberate difference: **registration never sends a signal**. `glauth` (its recipe in cix-recipes, this platform's own standard integrable LDAP provider, replacing `lldap`) runs a real `fsnotify` watcher on its own config file whenever that file sets `watchconfig = true` — confirmed directly against glauth's own source (`v2/glauth.go`'s `startConfigWatcher()`) — and reloads automatically on any write. DNS server registration exists because dnsmasq only reads its hosts file once at startup; glauth has no equivalent gap to work around. Registration *does* immediately write into the container's own config file, though: the full current user/group set (task #726, so a fresh/replacement instance starts current instead of empty) and, as of ADR-0148, the `baseDN` line kept in sync with `hostauth-config`'s own real `ldap_base_dn`.

Once a running glauth container exists (its own config file staged at creation time, `datastore = "config"` and `watchconfig = true` set, the same `--file=` staging convention `lldap.recipe` established), register it so its config file's path is on record for the LDAP user/group CRUD endpoints below to render into:

```
POST /v1/ldap/servers
{"container": "ldap1", "config_path": "/etc/glauth/glauth.cfg"}
```

- `container` must already exist and be running (`404` otherwise, same rule `POST /v1/dns/servers` enforces).
- `config_path` is the container's own absolute view of glauth's config file (the one it was started with `-c`) — rejected (`400`) if not absolute or if it contains `..`. Nothing is read or written at registration time beyond a full user/group sync (see below); this call is otherwise pure bookkeeping.

`GET /v1/ldap/servers` lists every current binding; `DELETE /v1/ldap/servers/{container}` unregisters one (does not touch the container itself). Deleting the container automatically removes its binding (`ldap_server_forget()`, called from the same container-delete cleanup path as `dns_server_forget()`). Bindings are persisted (`<data-dir>/ldap_servers.json`) and survive a daemon restart, the same as DNS server bindings (ADR-0091).

### User/group CRUD

Same durable-record-store model DNS records use (`dns_record_create()`/`delete()`/`find()`): Cix itself is the source of truth for every user/group (persisted to `<data-dir>/ldap_users.json`/`ldap_groups.json`, survives a glauth container being deleted or rebuilt), and every create/update/delete re-renders the **full** current user/group set as glauth "config" datastore TOML and writes it into every currently-registered, currently-running server's own config file — the same always-whole-file-rewrite behavior `dns_write_hosts_file()`/`dns_server_sync_all()` already use for dnsmasq's hosts file. No signal is sent; glauth's own config watcher picks up the write. The write preserves everything above the first `[[users]]`/`[[groups]]` stanza in the container's current config file byte-for-byte (the operator's own `[ldap]`/`[api]`/TLS settings, and `[backend]`'s own `datastore`/`behaviors`), with one deliberate exception (ADR-0148): a `baseDN = "..."` line in that prefix, if present in that exact form, has its quoted value rewritten to match `hostauth-config`'s own real `ldap_base_dn` on every one of these same writes — the base DN is a real, canonical, API-owned value, not a copy the operator has to keep in sync by hand. A config that spells it differently (single quotes, or omits it) is left untouched; this never invents structure that isn't already there.

```
POST /v1/ldap/groups
{"name": "superheros", "gidnumber": 5501}

POST /v1/ldap/users
{"name": "j_doe", "uidnumber": 5001, "primarygroup": 5501, "mail": "j.doe@cix.internal", "password": "dogood"}
```

- Group `name`/user `name` follow POSIX-ish username rules (lowercase letters/digits/`_`/`-`, must start with a letter or `_`).
- A user's `primarygroup` must name an existing group's `gidnumber` (`404`-equivalent `LDAP_RECORD_ERR_GROUP_NOT_FOUND` otherwise) — create the group first.
- A `uidnumber` or `gidnumber` already used by another user or group is refused with `409` (#720), on create and on update.
- `password`, if given, is hashed with bcrypt (ADR-0144) and rendered hex-encoded into glauth's own `passbcrypt` config field (glauth's own config-backend bind path expects it hex-encoded, then decodes it back before comparing — see `daemon/src/ldap.c`'s `render_users_groups_toml()`) — never stored or echoed in plaintext, and never returned by any `GET` (only a `has_password` boolean is). Omitting `password` on `PUT .../users/{name}` leaves the existing credential unchanged. A password is at most 511 bytes; a longer one is a `400`.
- **Making the hash costs about 350 ms on 192.168.15.95, so it happens off the event loop** ([ADR-0340](../adr/0340-a-credential-is-checked-off-the-loop-and-the-request-waits-for-it.md) phase 2, [#610](https://git.home.arpa/itdlabs/cix/issues/610)), the same way a login's check does. The request waits for it and answers as before, and every other request is served meanwhile. An app password's secret is made with its hash, in the same helper. If no hash can start, the request is answered `503` with `Retry-After: 1` and nothing changes. The two hashes cixd makes for itself, with no request to wait — a container's `ldap_provision` secret and the service bind account's — are still made on the loop ([#611](https://git.home.arpa/itdlabs/cix/issues/611)).
- `secondary_groups` (ADR-0144) is an optional array of additional `gidnumber`s, each validated the same way `primarygroup` is; rendered as glauth's own `othergroups` array.
- `can_search` (ADR-0144 task #838) grants glauth's own minimal "search" capability (object `"*"`) — off by default. A real bind/service account (an `nslcd` `binddn`, a live `AuthorizedKeysCommand`'s own search bind) needs this to search the directory at all; ordinary user accounts don't. Settable directly on `POST`/`PUT` like any other field — the auto-provisioned service accounts below (task #727) are simply one caller among others now, not the only path that can grant it.
- `gidnumber`/`uidnumber` are optional on `POST` (task #748): omit either one and it's auto-allocated — `ldap_gid_alloc()`/`ldap_uid_alloc()` scan upward from a configurable floor (see below) for the next value not already in use, the same "scan for next free above floor" algorithm both have always used, just with the floor itself now settable instead of a hardcoded `10000`.

`GET`/`DELETE` follow the same `/v1/ldap/users/{name}` and `/v1/ldap/groups/{name}` shape as every other named resource in this API; `PUT /v1/ldap/users/{name}` updates an existing user (full field replacement, `password` optional as above); `PUT /v1/ldap/groups/{name}` updates an existing group's `gidnumber` (task #750) — unlike `POST`, `gidnumber` is always required in the body on `PUT` and is never auto-allocated, matching every other PUT resource's full-replacement semantics. gidnumber changes don't cascade to records referencing the old value: editing a group's `gidnumber` does not update any user's `primarygroup`, and callers are responsible for that themselves if needed.

**A partial edit is `PATCH` (ADR-0420, #782).** `PATCH /v1/ldap/users/{name}` and `PATCH /v1/ldap/groups/{name}` take a JSON merge patch (RFC 7396): a key that is absent keeps the stored value, a key that is present sets it, and `null` clears it (to empty, an empty list or false; `name`, `uidnumber`, `primarygroup` and `gidnumber` cannot be cleared, and `password` is set or kept, never cleared). The daemon lays the patch over the stored record and runs exactly what `PUT` runs, guards included, so `PUT` keeps meaning full replacement. `cixctl ldap user update` and `ldap group update` send `PATCH`, and a boolean flag takes `=on|off`.

**Renaming (ADR-0147)**: on either `PUT`, a real, different `name` in the body — not the URL path's own `{name}`, which always identifies WHICH record — renames it in place. Omitted, or identical to the current name, means no rename (the pre-existing behavior). A group rename has one real, deliberate cascade: if the group's old name is currently a member of `hostauth-config`'s own `admin_groups` list, that list is automatically rewritten to the new name too, before the rename is considered committed — a renamed admin group can never silently drop out of write-gating, the same class of incident ADR-0146 closed once already for a different cause. A user rename has no equivalent cascade (nothing else in this directory indexes a record by a user's own name; group membership is already by `gidnumber`, not name). Neither rename updates external config that referenced the record's old rendered LDAP DN (`cn=<user>,ou=<group>,<base-dn>`) — `nslcd.conf`'s own `binddn`, for instance — this daemon has no visibility into config it didn't itself render, so that stays the operator's own responsibility, same as it already was for a `gidnumber` change.

### Configurable uid/gid auto-allocation floor

```
GET /v1/ldap/config
{"start_uid": 10000, "start_gid": 10000}

PUT /v1/ldap/config
{"start_uid": 50000, "start_gid": 50000}
```

`start_uid`/`start_gid` (task #748) are the floors `ldap_uid_alloc()`/`ldap_gid_alloc()` scan upward from when `POST /v1/ldap/users`/`POST /v1/ldap/groups` omits `uidnumber`/`gidnumber`. A gid counts as taken if a group has it or any user still carries it as a primary or secondary group: membership is by gid, so a new group handed an orphaned gid would silently take its users in, and since ADR-0317 a group carries permissions ([#542](https://git.home.arpa/itdlabs/cix/issues/542)). Both default to `10000` until changed. Setting a new floor takes effect immediately for the *next* auto-allocation only — it never renumbers any user or group that already exists, and a floor given must be a positive integer (`400` otherwise). Each floor may be sent alone and the other is kept (#592); they used to be both-or-neither, which refused a change to just one. Persisted to `<data-dir>/ldap_config.json`, survives a daemon restart.

The same `PUT` carries the client login settings and the glauth listener settings, every field independently optional. Two details matter to a client that edits the config it read. A client string field given JSON `null` is **cleared**, as `""` is (#592) — `GET` reports an unset field as `null`, and `null` used to mean "unchanged", so the value the endpoint reports was one it could not be told to return to. And the `server_*` listener fields are **not idempotent**: sending any of them, even unchanged, puts the listeners under the daemon's management for good and rewrites every registered server's config, which is why the dashboard sends only the fields an operator changed. `bind_password` is write-only and is now declared in `LdapConfig`; `bind_password_set`, `listeners_managed` and `effective_client_uri` are `readOnly`.

### Real, live-LDAP SSH login (ADR-0144 task #838)

`sshd` queries LDAP live, at connection time, instead of reading files Cix pre-renders — this platform's one real SSH-login mechanism (an earlier, file-rendered alternative from task #731 existed briefly during ADR-0144's own development and was retired once this one was proven working end to end; see [ADR-0145](../adr/0145-retire-file-rendered-ssh-target-sync.md) for why). Needs `openssh` built `--with-pam` (`openssh@10.4p1-8` onward -- `-8` specifically for a real, standard-OpenSSH fix: with `UsePAM yes`, PAM's own conversation (and therefore `pam_ldap.so`'s nslcd-socket conversation) runs inside sshd's own privsep pre-auth child, which `chroot()`s to `--with-privsep-path` before that conversation happens; `-8` relocates that path from `/var/empty` to `/run/sshd-empty` so a same-filesystem hard link of `/run/nslcd/socket` into the chroot is reachable at all, closing a real "invalid user"/PAM-auth-failure gap found live), plus `linux-pam` and `nss-pam-ldapd` (Parts 116-118) already installed on the target image. Not a container-creation flag — this is real per-container runtime configuration, staged the same way `glauth.cfg`/`dnsmasq.conf`/`chrony.conf` already are, via the container's own `files` entries at creation time:

- `/etc/nslcd.conf` (mode `0600`, root-only): `uri`/`base`/`binddn`/`bindpw` pointing at the real LDAP servers (`ldap-1`/`ldap-2`) and a real bind/service account carrying `can_search: true` (see below) — `nslcd` itself runs as root in this project's minimal images (no `uid`/`gid` directive; matches `chrony.recipe`'s own "no privilege drop" precedent), so no separate account is needed just for it to read its own config. Also needs `pam_authc_ppolicy no` — `glauth`'s `config` backend doesn't handle the LDAP password-policy control `nslcd` requests by default, and answers with a spurious `Invalid credentials` rather than ignoring the unsupported control, confirmed live.
- `/etc/nsswitch.conf`: `passwd`/`group`/`shadow: files ldap` — routes `getpwnam()`/`getgrnam()` through `nslcd`'s NSS module for any account not already in the container's own local `/etc/passwd` — plus `hosts: files dns`, the same line as the default variant every other container is staged with at creation ([ADR-0296](../adr/0296-the-platform-keeps-nsswitch-correct.md), [ADR-0333](../adr/0333-an-images-content-comes-only-from-packages.md)). This file **replaces** that default, so until [#478](https://git.home.arpa/itdlabs/cix/issues/478) it silently changed host resolution as a side effect of an LDAP feature: it carried no `hosts` line at all, and glibc's own compiled-in default supplied one. Both variants are now generated from a single definition in `daemon/src/nsswitch.c`.
- `/etc/pam.d/sshd`: `auth`/`account` each try `pam_unix.so` first (`sufficient` — succeeds for local-only accounts like `root`, silently falls through for LDAP accounts since glauth exposes no real shadow-compatible hash via NSS), then `pam_ldap.so` (`sufficient` — a real bind-as-user LDAP verification, the actual password check for every LDAP account), then `pam_deny.so` (`required` — reject anything neither step accepted).
- `AuthorizedKeysCommand`/`AuthorizedKeysCommandUser` in `sshd_config`, plus `UsePAM yes` and `PasswordAuthentication yes` (both default to `no` even in a `--with-pam` build, see `openssh/10.4p1-7`'s own header comment; `10.4p1-8`'s own header comment covers the separate privsep-chroot fix) — the command script itself does a real `ldapsearch` for the connecting user's `sshPublicKey` attribute (rendered by `render_users_groups_toml()`, see the `ssh_public_key` field above) and prints it as an `authorized_keys` line. Must be invoked via an explicit interpreter (`AuthorizedKeysCommand /usr/bin/bash /usr/sbin/ldap-authorized-keys %u`, not a bare shebang path) — confirmed live that `sshd`'s own direct `execve()` of a shebang script fails with `ENOEXEC` in this project's own TCC-built binary/kernel combination, root cause not further isolated once the working fix was found; a real, environment-specific gap worth remembering for any future `subprocess()`-style exec of a script from this exact `openssh` build.
- `can_search` (exposed as a real public API/CLI field by this same task, see the `LdapUser` schema above): grant it to one real, durable, named service account (e.g. `svc-nslcd`) and use that account's DN/password as both `nslcd.conf`'s own `binddn`/`bindpw` and the `AuthorizedKeysCommand` script's own bind credentials — glauth requires a real, capability-granted bind for any search, confirmed live (an anonymous bind gets `50 Insufficient access` even with `IgnoreCapabilities = true` set, which only bypasses *capability* checks for an already-authenticated bind, not the bind requirement itself).
- A real, unrelated gap this task also found and fixed: every standard device node (`/dev/null` etc., staged for each container by `container_dev_stage_baseline()` since ADR-0333, by the image baseline before it) ended up mode `0644` instead of the real `0666` requested — `mknod()`'s own requested permission bits are subject to whatever umask the daemon process inherits (POSIX), and nothing in this codebase ever called `umask(0)`. Fixed with an explicit `chmod()` immediately after `mknod()` (both `pkg_seed_image_baseline()` and `container_dev_mknod()`) rather than a process-wide `umask(0)` call. Confirmed the hard way: `AuthorizedKeysCommandUser`'s own script, running as an unprivileged, non-root user for the first time anywhere in this project, was the first process to ever actually need to *write* to `/dev/null` — every prior daemon in this project's own images runs as root, which a mode-`0644` `/dev/null` never blocks.
- LDAP users intended for real SSH login need a real `loginshell` set (e.g. `/usr/bin/bash` — this project's own real path, not `/bin/bash`, see `CLAUDE.md`) — an empty `loginshell` renders as glauth's own default, which doesn't resolve on this project's minimal images (`sshd` rejects the login: "User ... not allowed because shell ... does not exist"). **The symptom is actively misleading and has cost real debugging time**: `sshd` treats an account whose shell doesn't exist as invalid and then deliberately runs the PAM/LDAP auth with a *bogus* credential (so it leaks no information about whether the account exists), so the client sees a plain `Permission denied` and `nslcd -d` logs `ldap_sasl_bind(...) → Invalid credentials` for the user's own DN — pointing straight at the password, which is entirely correct the whole time. Confirmed by A/B: the identical account and password authenticate the moment `loginshell` is changed to a path that exists, and a bare `ldapsearch -D <user-dn> -w <password>` bind succeeds against glauth throughout. If a login fails with `Invalid credentials` in the nslcd log but a direct `ldapsearch` bind as that same user works, check `loginshell` before touching the password.

Verified end-to-end against a real throwaway LDAP account (created, tested, deleted) on the real `jumpbox1` container: real pubkey login via a live `AuthorizedKeysCommand` LDAP query, real password login via `pam_ldap.so`'s own live bind-as-user check, and a wrong password correctly rejected.

### Who may log in here: `ldap_allow_groups` (issue #76)

An `ldap_client` container hands every account in the directory to the container's own NSS and PAM stack, which means every account can log into every such container. `ldap_allow_groups` on `POST /v1/containers` narrows that to named groups:

```json
{"name": "jumpbox1", "image": "jumpbox", "services": [{"name": "sshd", "cmd": ["/usr/sbin/sshd", "-D"]}],
 "ldap_client": true, "ldap_allow_groups": ["jumpusers", "admins"]}
```

which renders one extra line into the staged `/etc/nslcd.conf`:

```
pam_authz_search (&(objectClass=posixAccount)(uid=$username)(|(memberOf=ou=jumpusers,ou=groups,dc=cix,dc=internal)(memberOf=ou=admins,ou=groups,dc=cix,dc=internal)))
```

`nslcd` runs that search *after* authenticating and refuses the login when it matches nothing, so the restriction is enforced by the same daemon that resolves the account — not by anything of Cix's that has to still be running for it to hold. Group membership is the mechanism because it is what this directory actually supports: a user entry carries `memberOf` DNs of the form `ou=<group>,ou=groups,<base-dn>` for both its primary *and* its secondary groups (verified live against the deployed glauth), and a user can be in many groups, which is exactly what "may log into several hosts" needs. The `host` attribute idiom this would traditionally use needs custom-attribute support glauth's `config` backend does not expose.

Three rules, all enforced at creation time so a mistake is a `400` rather than a container that silently admits everyone:

- **Every named group must already exist** — a typo is refused, naming the offending group, instead of rendering a filter that matches nobody and locks the container out entirely.
- **Names are refused, never escaped** — this string is written into a file `nslcd` parses as an LDAP filter, and a group name is already constrained to a plain character set everywhere else in this daemon.
- **`ldap_allow_groups` without `ldap_client` is refused** — there is nothing to restrict without it, and silently ignoring it would read as a restriction that is in force when it is not.

Omitting the field stages no `pam_authz_search` at all, which is the pre-existing behaviour: any valid account may log in. That absence is deliberate — a filter written to allow everyone is a filter that can be got wrong.

`cixctl container run ... --ldap-client --ldap-allow-group=jumpusers --ldap-allow-group=admins` is the CLI form; the web dashboard's New Container form carries it as a comma-separated field beside the LDAP login checkbox, in its LDAP section.

### Host defaults and a deny list (ADR-0414)

[ADR-0414](../adr/0414-who-may-log-in-has-host-defaults-and-container-overrides.md) adds two things to the allow list above:

- **`ldap_deny_groups`** on a container: members of these groups may not log in, whatever the allow list says. Deny wins.
- **Host defaults** `login_allow_groups` and `login_deny_groups` in `PUT /v1/ldap/config`, for every `ldap_client` container that does not declare its own list. A container's own list replaces the default; an empty one (`"ldap_deny_groups": []`) opts that container out. An owner-only container ([ADR-0412](../adr/0412-an-owner-only-deployment-changes-only-from-an-owners-session.md)) takes no default.

The rendered filter adds a `(!(|...))` clause for the deny list:

```
pam_authz_search (&(objectClass=posixAccount)(uid=$username)(|(memberOf=ou=people,ou=groups,dc=cix,dc=internal))(!(|(memberOf=ou=robots,ou=groups,dc=cix,dc=internal))))
```

With nothing set anywhere the file carries no `pam_authz_search`, as before. A container's `nslcd.conf` is rendered when it starts, so a change to the defaults reaches a running container at its next start. `GET /v1/containers/{name}` carries `ldap_login`: the effective `allow` and `deny` lists, `allow_from` / `deny_from` (`container`, `host` or `owner_only`), and `applied`, which is false while a running container still holds an older rule. A group a login list names cannot be renamed or deleted (`409`), since that would change who may log in. `cixctl ldap config set --login-deny-group=robots` sets a default, and `cixctl container run ... --ldap-deny-group=NAME` a container's own.

### Login shell and home (ADR-0415)

[ADR-0415](../adr/0415-a-login-shell-and-home-have-host-defaults-and-container-overrides.md) decides a user's shell and home from highest to lowest:

1. **The container's own** `ldap_login_shell` / `ldap_login_home`, which replace every user's value on that container.
2. **The user's own record.**
3. **The directory default** `login_shell` / `login_home` in `PUT /v1/ldap/config`, which cixd writes into glauth's config for a user whose record has none. Without it glauth answers `/bin/bash`, which a Cix image does not carry, and `/home/<name>`.

A home may hold `$uid`, the user's name. A container's own values render as constant lines:

```json
{"name": "jumpbox1", "image": "jumpbox", "ldap_client": true,
 "ldap_login_shell": "/usr/bin/zsh", "ldap_login_home": "/home/$uid"}
```

```
map passwd loginShell "/usr/bin/zsh"
map passwd homeDirectory "/home/$uid"
```

A value is an absolute path of letters, digits and `. _ / -` (plus `$uid` in a home), so it cannot change nslcd's expression. The container read's `ldap_login` carries the container's own `shell` and `home` (null when it declares none), and `applied` covers these lines too. Nothing checks that the winning shell exists on a host; a user's own shell missing there is refused by sshd, and the container's own value is the remedy.

### Automatic provisioning: `ldap_provision`

Mirrors `dns_register`/`pki_issue`'s own container-creation-hook shape closely, but provisions a **service/bind account for the container itself** — not a human login account, those stay entirely in the CRUD endpoints above:

```
POST /v1/containers
{
  "name": "svc1", "image": "myapp",
  "services": [{"name": "main", "cmd": ["/bin/some-binary"]}],
  "ldap_provision": true,
  "ldap_group": "svcaccts"
}
```

- `ldap_group` is required (`400` if omitted or the group doesn't exist) — the provisioned account's `primarygroup`.
- `ldap_user` is optional, defaults to the container's own name.
- `ldap_uid` is optional, defaults to an auto-allocated `uidnumber` (`ldap_uid_alloc()` picks the next free one above every currently-known user).
- `ldap_secret_dir` is optional, default `/etc/cix-ldap` — where `bind.secret` (chmod `0600`) is **staged before the container starts**, with every other file, so a service reading it at startup always finds it ([ADR-0389](../adr/0389-a-containers-ldap-account-is-staged-before-it-starts.md); it used to be written after start, through `/proc/<pid>/root`, and a service could start before it existed).
- **A file in `files[]` can name the account:** `{{LDAP:PROVISIONED_DN}}` and `{{LDAP:PROVISIONED_SECRET}}` are filled in when that file is staged, which is how a service whose config holds its bind credential binds as itself — `nas`'s lighttpd: `auth.backend.ldap.bind-pw = "{{LDAP:PROVISIONED_SECRET}}"`. These are not the deployment-apply tokens (`{{LDAP:URI}}` and friends): the secret only exists at create, so apply leaves them verbatim. Without `ldap_provision`, or with another `{{LDAP:PROVISIONED_…}}` name, the create is a 400; an account that cannot be made or a secret that cannot be staged is a 500, never a container started without its identity.
- A `"search"` capability (`object = "*"`) is granted by default — glauth denies all LDAP operations by default otherwise, and a bind-only account with zero capabilities couldn't do anything useful.
- The secret itself is generated fresh from `/dev/urandom` (`ldap_generate_secret()`, 16 raw bytes hex-encoded to 32 characters) on every single fire of this hook, including every `restart:"always"` respawn — **the plaintext secret is never persisted anywhere in Cix's own state**, only its bcrypt hash (`passbcrypt`, see above) survives in the durable user record. This means a respawned container always gets both a fresh secret and a fresh delivery, even though the underlying account (same name, same owner) already existed — tolerated the same way `pki_issue` tolerates re-delivery to a respawned container's fresh pid.
- The account's `owner` field is set to the container's own name and it is automatically removed when the container is deleted (`ldap_user_forget_owner()`, called from the same container-delete cleanup path as `dns_record_forget_owner()`/`pki_cert_forget_owner()`).

## PKI: a CA chain and issued leaf certificates

A single internal root CA, an optional second intermediate tier, and leaf certificate issuance. The cryptography (key generation, certificate signing, reading certificates back, the export cipher) runs in the OpenSSL libcrypto `cixd` already links for its HTTPS listener — real, unmodified OpenSSL, never hand-rolled, and since #351 never a forked `openssl` program ([ADR-0321](../adr/0321-cryptography-is-done-in-the-linked-libcrypto.md)). Certificates are what the CLI used to produce, measured: v3, sha256WithRSA, the same extensions in the same order, a random serial each.

Bootstrap the root CA once:

```
POST /v1/pki/ca
{"common_name": "Cix Root CA", "days": 3650}
```

Both fields are optional (shown defaults). **The CA private key is never returned over the API in the clear** — it's the root of trust. The one way it leaves the host is `POST /v1/pki/export`, the whole PKI store encrypted under an operator passphrase, to carry across a reinstall ([ADR-0281](../adr/0281-the-ca-leaves-the-box-encrypted-or-it-is-lost.md)); `POST /v1/pki/import` takes it back. A second `POST /v1/pki/ca` is a `409` — `pki_ca_create()` is a one-shot by design; see [Regenerating the whole chain](#regenerating-the-whole-chain-post-pkireset) below for the real "start over" operation.

### A second, intermediate CA tier

```
POST /v1/pki/intermediate
{"common_name": "Cix Intermediate CA", "days": 1825}
```

Requires the root to already be bootstrapped (`400` otherwise); a second call is `409`, the same one-shot-only precedent as `/pki/ca`. Once this succeeds, every future `POST /pki/certs` leaf is signed by the intermediate instead of the root automatically — transparent to that endpoint, no separate opt-in — and `GET /pki/certs/{name}` plus any `pki_issue`-delivered `tls.crt` then carries the real, complete chain (leaf + intermediate). The intermediate's own private key is never returned over the API in the clear either, same as the root's.

Issue a leaf certificate:

```
POST /v1/pki/certs
{"name": "svc.internal", "sans": ["svc.internal", "svc"], "days": 365}
```

- `name` is a hostname (same RFC 1035 rules as `DnsRecord.name`) — it becomes the certificate's CN and this endpoint's REST identifier. A `name` with no `.` gets this install's own site suffix appended by default, same rule as DNS records — fully overridable by including a `.`.
- `sans` is optional and defaults to `[name]`. A cert always carries its own qualified name as its first Subject Alternative Name, whether or not `sans` lists it (#734), so at most 7 others fit, and an entry equal to the name is not repeated. The default-qualification rule above is never applied to an explicitly-supplied `sans` entry, only to `name`.
- `days` is optional, default 365.

The `201` response (`PkiCertIssued`) is the **only** place the leaf's private key is returned in the clear at issuance (a `POST /pki/reset` reissue returns the new one the same way, below):

```json
{
  "name": "svc.internal",
  "serial": "11EAFF2213CAE630340F388C62AE620833EBEDFF",
  "not_after": "Jul 27 10:25:19 2027 GMT",
  "sans": ["svc.internal", "svc"],
  "cert_pem": "-----BEGIN CERTIFICATE-----\n...",
  "key_pem": "-----BEGIN PRIVATE KEY-----\n..."
}
```

Neither `GET /v1/pki/certs` (list) nor `GET /v1/pki/certs/{name}` (single) ever includes `key_pem` again — save it now. Both do include `cert_pem` on the single-item view (list omits it too, to keep listing lightweight).

Deleting a cert (`DELETE /v1/pki/certs/{name}`) removes its key and cert files from disk, not just the metadata index entry.

### Automatic issuance + delivery: `pki_issue`

Instead of a separate `POST /v1/pki/certs` call (and then figuring out how to get the result into the container), a container can get its own cert issued *and delivered into its own filesystem* at creation time:

```
POST /v1/containers
{
  "name": "web",
  "image": "test",
  "services": [{"name": "main", "cmd": ["/bin/some-binary"]}],
  "pki_issue": true,
  "pki_cert_dir": "/etc/cix-tls",
  "pki_days": 365
}
```

`pki_cert_dir` and `pki_days` are optional (shown defaults). This issues a cert named `web` (CN and sole SAN) and writes `tls.crt`/`tls.key` (chmod 0600) into `/etc/cix-tls` **inside the `web` container's own filesystem** — the same `/proc/<pid>/root/<path>` mechanism `POST /v1/dns/servers` already uses to reach into a running container (ADR-0013), just delivering a cert+key instead of a hosts file. Unlike DNS server bindings, delivery is **one-time**: there's no live resync, since a cert doesn't change after a container starts — except after a `/pki/reset` (below), which explicitly redelivers to every still-live container that owns a reissued leaf. `GET /v1/pki/certs/web` shows `"owner": "web"`; deleting the `web` container automatically removes its cert (both the index entry and the on-disk key/cert files) — a manually-created cert is never touched by any container's deletion, even if it happens to share that container's name but wasn't the one that created it.

Unlike `dns_register`, `pki_issue` does **not** require `networks` — the cert identifies the container by name, not by IP, and delivery works for any running container regardless of networking. It **does** require the CA to already be bootstrapped, checked upfront as a `400` (you can't issue a cert with no CA). A *name collision* discovered only at issuance time (e.g. a stale cert persisted from a same-named container created before a daemon restart) is best-effort instead: issuance is silently skipped rather than overwriting it, and the container is still created successfully.

### SANs: a cert is verified against the name you dialled

`pki_cert_create()` emits an `IP:` SAN for any SAN that parses as an IPv4 literal and a `DNS:` SAN for everything else. That distinction is not cosmetic — a TLS client checks the name it **dialled** against the matching SAN *type*, and an address dialled as an address is never matched against a `DNS:` SAN however identical the string looks.

`pki_issue` therefore issues for the container's name, **its site-qualified name when a site is set** (the name `dns_register` publishes, ADR-0052; #727), **plus every address it is actually reachable at**, read from the container's own `networks[]` rather than typed by hand into a separate `POST /pki/certs` call — the address is declared once, in the container body, and a second copy is what drifts the first time a container moves. Up to `PKI_MAX_SANS` (8) entries: the name, the qualified name, then the addresses.

This is what makes LDAPS work here (#414): `effective_client_uri` hands clients the registered servers' **live IPs**, so a cert carrying only `DNS:ldap-1` cannot verify no matter how correct it looks.

One limit, recorded rather than solved: a container whose address later changes hits `PKI_ERR_DUPLICATE` on its next start and keeps the cert it already has, stale IP SAN included. Delete the cert (or the container) to reissue.

### A durable identity the container does not own: `pki_cert`

`pki_issue` is the right default for a leaf TLS certificate, because a cert that identifies a service *should* stop working when that service is gone. But it is the wrong tool for an identity that has to outlive any single container instance, and the reason is in the record's own shape:

```c
/* daemon/src/pki.c */
	/* Empty: created directly via POST /v1/pki/certs, not tied to any
	 * container's lifecycle. Non-empty: this container's name -- the
	 * cert is auto-deleted when it's deleted (pki_cert_forget_owner()). */
	char owner_container[DNS_NAME_MAX];
```

A cert's **identity** is its name and SANs. Its **lifetime** is `owner_container`, and nothing else reads that field — only `pki_cert_owned_by()` and `pki_cert_forget_owner()`, which shreds a cert solely when its owner equals the container being deleted. An unowned cert therefore matches no container name and survives every delete.

`pki_cert` delivers such a cert by name, creating nothing and owning nothing:

```
POST /v1/pki/certs
{"name": "jump-ssh", "sans": ["jump-ssh"], "days": 730}

POST /v1/containers
{
  "name": "jump",
  "image": "jump",
  "services": [{"name": "sshd", "cmd": ["/usr/sbin/sshd", "-D", "-e"]}],
  "pki_cert": "jump-ssh",
  "pki_cert_dir": "/etc/cix-tls",
  "follow_rolling": true
}
```

A bare name is qualified with this install's site suffix exactly as `POST /v1/pki/certs` qualifies the name it creates (ADR-0052), so the two always agree and a deployment recipe never has to hardcode one install's domain — the same inconsistency ADR-0092 fixed for `dns_register`.

Both are **staged into the container's tree before it starts**, like every other file the daemon writes for it, rather than written in once it is running — so the file is already there when the container's first process runs, and a container that asks for a TLS identity and cannot be given one fails to create rather than starting without it (#414). The delivered files are identical to `pki_issue`'s — `tls.crt` (leaf + intermediate chain) and `tls.key` at chmod 0600 — so a service config written for one works unchanged with the other.

**The motivating case is an SSH host key.** SSH is trust-on-first-use: the client pins the exact key bytes and treats any change as a possible attack. Measured on 192.168.15.95 (2026-09-12), `jump` with `pki_issue` moved from `2048 SHA256:nCR2Epsa...` to `2048 SHA256:H8urRHcL...` across a single `follow_rolling` rebuild — a rolling rebuild is a delete-and-recreate (`apply` cannot recreate in place while the address is still held, `409`), and the delete took the owned cert with it. TLS does not have this problem: a TLS client verifies the CA, not the specific leaf, so `pki_issue` remains correct for LDAPS, HTTPS and friends.

Two `400`s, both checked before the container is created: the named cert must already exist (the message names which one is missing), and `pki_cert` is mutually exclusive with `pki_issue` — both write `tls.crt`/`tls.key` into `pki_cert_dir`, so declaring both is a conflict with no sane resolution. Unlike `pki_issue`, delivery repeats on **every** start rather than once, because each fresh container instance starts with a fresh filesystem. See ADR-0280.

This install also always keeps a `"host"` leaf current for itself, auto-(re)issued whenever `PUT /system/site` changes this install's identity, or whenever the CA chain changes at all — nothing an operator needs to request separately. Its own `"owner"` is `"__host"` (ADR-0128), a reserved sentinel distinguishing "owned by the daemon itself" from a plain `null` owner — the CLI and web dashboard both render it as "host (this daemon)" rather than the raw sentinel string. Same sentinel on the auto-maintained instance DNS record mentioned above.

### Regenerating the whole chain: `POST /pki/reset`

`pki_ca_create()`/`pki_intermediate_create()` are one-shot by design and refuse a second call outright (`409`) — this is the explicit, real "start over" operation that design deliberately doesn't provide implicitly:

```
POST /v1/pki/reset
{"root_common_name": "Cix Root CA - lab.internal", "intermediate_common_name": "Cix Intermediate CA - lab.internal"}
```

Destructive: deletes the root (and the intermediate, if one was bootstrapped) and every leaf's on-disk key/cert, then re-bootstraps the root (and intermediate, only if one existed before this call) with new common names (each defaults to `"Cix Root/Intermediate CA - <domain_suffix>"` if omitted), then reissues every leaf that was tracked beforehand — same name/SANs/owner, a fresh keypair and validity period for each. Every reissued leaf's `cert_pem` **and** `key_pem` are included in the response — a genuine new issuance moment for each, the identical "returned exactly once, right now" treatment a leaf's key already gets at first issuance. A leaf whose reissue itself fails is simply gone, not left in its old state, since its old key/cert (signed by a CA that no longer exists the instant this proceeds) are already unlinked before any reissue is attempted. Any leaf owned by a still-live, `pki_issue`-created container is automatically redelivered into that container's own filesystem afterward, so a running service's `tls.crt`/`tls.key` don't go stale.

## Device passthrough (PCI/USB/GPU)

```
POST /v1/containers
{
  "name": "nas",
  "image": "base",
  "services": [{"name": "main", "cmd": ["/bin/some-binary"]}],
  "devices": ["usb:1-2", "gpu:0"]
}
```

- `devices` is optional: 0–N entries, each a discovered device id from `GET /v1/devices` (`"pci:..."`, `"usb:..."`, `"gpu:N"` for a whole GPU — `gpu:N` is never itself listed by `GET /v1/devices`, only its individual member nodes are — or `"disk:<name>"` for a raw whole disk, ADR-0142), **or** the name of a persistent device mapping (below). Real `/dev` nodes are granted via a `BPF_CGROUP_DEVICE` program on the container's own cgroup (ADR-0017) — nothing else on the host can reach them once bound. A bare `gpu:N` id expands into every node that physical GPU needs in one grant (DRM `cardN`/`renderDN` plus the shared `/dev/kfd` compute node) — see ADR-0028/ADR-0029. A `"disk:<name>"` entry is a disk or a partition, handed to the container as a raw block device. Every disk and partition `GET /storage` reports is listed, and the ones the host uses — the OS disk and its structural partitions, a disk or partition with a storage role, anything mounted — are listed with state `host` and a reason, and refused (ADR-0344).
- `interfaces` is optional: 0–N real host network interfaces moved directly into the container's own netns (not a veth pair) — fd-anchored teardown, correct even if the container crashes mid-move. See [ADR-0022](../adr/0022-real-nic-passthrough-netns-move.md).

  **Name the interface by a `mac` mapping, and choose its name inside** ([ADR-0345](../adr/0345-a-record-id-says-where-a-device-is-a-mapping-says-which-device-it-is.md)). An entry is a string or `{"interface": ..., "ifname": ...}`; the string is shorthand for the object without `ifname`. `interface` is a `mac` mapping's name, which follows the interface whatever the kernel calls it, or a kernel name as before. `ifname` defaults to that reference and follows `networks[].ifname`'s rules: 1–15 characters of `[A-Za-z0-9._-]`, not `lo`, not `eth<N>`, and unique within the container. So a host `eth1` passed through needs an `ifname`.

  ```json
  {"interfaces": ["radio-ap"]}
  ```

  With a mapping `radio-ap` on the radio's permanent MAC, the interface is called `radio-ap` inside on every host and after every reboot, and `hostapd.conf` can say `interface=radio-ap` for good. It is renamed on the host before it moves, so it arrives named, and renamed back on the host after it returns. A container's `interfaces` reads `[{"ref": "radio-ap", "host_ifname": "wlan0", "ifname": "radio-ap"}]`. A mapping of another kind is a 400 naming `devices[]`, and an ambiguous one is a 409.

  **This is not the same mechanism as `devices` above, and a wireless adapter deliberately uses this one.** `devices` grants a `/dev` node through a `BPF_CGROUP_DEVICE` program on the container's cgroup; `interfaces` moves a live kernel netdev between namespaces. By the time a container exists, a WiFi adapter's USB endpoint has already been claimed by its driver on the host and turned into `wlan0` — so handing the container the raw USB device would grant it something its driver has already taken, while what `hostapd` actually drives is the interface. `ar-1`'s recipe therefore names an interface and grants no USB device at all.

  **A radio moves as a whole PHY, not as an interface** ([ADR-0265](../adr/0265-a-radio-moves-as-a-phy-not-as-an-interface.md), issue #341). `rtnl_link_set_netns_pid()` on a wireless interface returns `EINVAL`: the netdev belongs to a wiphy, one wiphy can own several netdevs, and the kernel refuses to let one leave alone. Cix detects this over netlink (never sysfs — a sysfs instance is bound to the namespace it was *mounted* in, so it answers about the host from inside a container, which stranded a radio for real in #345) and uses `NL80211_CMD_SET_WIPHY_NETNS` instead. Everything on that wiphy goes with it. The interface is brought **down** before the move, because `nl80211.h` requires it, and brought back **up** afterwards from inside the target namespace by a forked `setns()` helper — the kernel administratively downs a link as part of moving it either way, so "up" always belongs after the move.

  **The grant is exclusive, and `GET /v1/devices` says who has it.** The daemon records each grant when it makes it, so after `wlan0` has left the host's namespace it is still listed, as `held` by `ar-1`, under its PHY and the USB dongle it belongs to. A second container asking for it, or for the dongle's raw USB node, gets `409` naming `ar-1`. While `ar-1` runs, the host has no `wlan0`; `DELETE`ing the container moves the PHY back and the host has it again within about a second. An interface enslaved to a host bridge, or carrying the management address, is `host` and refused (ADR-0344).
- `GET /v1/containers` echoes the real, expanded grants actually made, not an echo of what was requested.


### What a device's state says (ADR-0344)

Every entry from `GET /v1/devices` carries one `state`, decided by the same function every grant asks — so a device shown as `free` is one a grant would be given, and a refusal names the same reason the list shows:

| `state` | Meaning | A grant is |
|---|---|---|
| `free` | nothing holds it, the host does not use it, and it has something to grant | given |
| `held` | a running container holds it, an ancestor or a descendant | refused `409` naming the holder, unless both sides are `shared` |
| `reserved` | a stopped container with `reserve_devices` claims it | refused `409` to anyone but that container |
| `host` | the host uses it: `reason` is `os-disk`, `os-partition`, `storage-role`, `mounted`, `bridge-port` or `management-interface` | refused `400` with the reason |
| `unavailable` | nothing on this record can be granted: `reason` is `no-driver` or `no-node` | refused `400` with the reason |

```json
{"id": "usb:2357:012e@0000:07:1b.0-usb2-1", "bus": "usb", "parent": "pci:0000:07:1b.0",
 "state": "held", "reason": "",
 "held_by": [{"container": "ar-1", "granted": "phy:phy0", "shared": false}],
 "reserved_by": []}
```

**Records form a tree.** Each `/dev` node belongs to exactly one record, and `parent` names the nearest record above it — a partition under its disk, a disk under its PCI function, an interface under its PHY, a PHY under its USB or PCI device. Holding follows the tree: a grant conflicts with a grant of the same record, of anything above it and of anything below it, so the dongle above reads `held` because `ar-1` holds its radio, and `granted` says which record it actually holds. Siblings do not conflict — two partitions of one disk can go to two containers.

**Held comes from the grants the daemon recorded**, never from what the host can see, so an interface moved into a container's netns is still listed. `held_by` is running containers only; matched against the **resolved** record each grant recorded, never the text an operator wrote (a mapping name or a `gpu:N` group).

**Sharing.** A grant to a device a running container already holds is refused unless **both** sides set `shared` — the newcomer and every existing holder (#356):

```json
{"devices": [{"id": "disk:sr0", "shared": true}]}
```

If only the newcomer had to opt in, a container that asked for a device without saying `shared` would silently lose exclusive use because someone else asked nicely. Default `false`. The host-wide ROCm node `gpu:kfd` is shared by nature (ADR-0029) and never conflicts.

**Reservation is a per-container setting, off by default.** `reserved_by` lists the stopped definitions that name a device, and running containers waiting for it (ADR-0161 Phase B). An entry is `binding` only when its container was created with `"reserve_devices": true`: the device is then `reserved`, and only that container may be given it. Without the setting a stopped container holds nothing, and a conflict surfaces when it starts — the start is refused naming the holder. A reservation never displaces a running holder.

The same verdict decides `devices[]` and `interfaces[]` at create and at every start, the live attach `POST /containers/{name}/devices`, and a hotplugged device matched to a waiting container.

**What a device is, as opposed to where it is (ADR-0345).** Each record also carries the facts a device mapping can select by: `serial` (USB), `wwid` (whole disks, the kernel's value without its trailing padding), `fs_uuid` (disks and partitions carrying ext4 or btrfs, read with the filesystem type), and `mac` with `mac_permanent` (interfaces). They are never part of the `id`. A USB serial names a device only together with its `vendor_id` and `product_id`, since many devices of one model report the same serial (the dongle above reports `123456`). An interface can be named by its address only when `mac_permanent` is true. Each field is empty, or `false`, on buses it does not apply to. For an interface a running container holds, `mac` is the address read when it was granted.

### Multi-mode USB devices (ADR-0398)

Many USB Wi-Fi and cellular dongles first appear as a fake disk holding a Windows driver, and become the real device only after the host sends a vendor-defined message. Every USB record carries `modeswitch`: `null` when no rule in the `usb-modeswitch-data` package names the device, otherwise `{state, rule, device, targets, reason}`:

- `switchable`: a rule applies and the verdict allows a switch. `POST /v1/devices/{id}/modeswitch` queues it and answers `202`; a helper child sends the rule's messages (the SCSI eject, or the rule's own bulk messages), every transfer with a timeout.
- `switching`, then `switched` on the record of the device it came back as (`targets` lists the ids it can become), or `failed` with a `reason` when the messages could not be sent or the device did not come back in time.
- `refused`, with a `reason`: two rules match, the rule needs a method cixd does not carry out yet (it is named), or the device is held, reserved or the host's, or has a disk below it. Nothing is ever switched by heuristic.
- `already`: interface 0 already has the rule's `TargetClass`.

A rule is chosen by `idVendor:idProduct` and, where its file name carries one, a substring of the manufacturer, product or serial string, as upstream's dispatcher matches. Switching runs only on an installed host. A switched modem still needs its kernel driver. **Automatic switching** (`GET`/`PUT /v1/system/modeswitch`, `mode: auto | off`; `auto` on a host that never saved a setting) looks at the USB devices a moment after any is added or removed, and once after start, and queues a switch for every `switchable` one, through the same verdict and queue as the POST. A device that comes back in its fake-disk mode after a switch is `failed`, said once, and left alone until it is unplugged; a failed port is never retried by itself. What each port did travels in the handover record, so the guard outlives an in-place upgrade.

```
$ cixctl device modeswitch 'usb:0bda:1a2b@0000:00:14.0-usb2-1'
usb:0bda:1a2b@0000:00:14.0-usb2-1: switching by rule 0bda:1a2b:uMa=Realtek -- `cixctl device ls` shows when it is back
```

### Composite USB devices (ADR-0161 Phase A)

The passthrough unit is always the whole device — never an individual USB interface, even for a composite device (a combo HID+storage device, say). `GET /v1/devices` still reports what such a device is actually made of, purely descriptively:

```json
{"id": "usb:0a12:4007:...", "bus": "usb", "state": "free",
 "interfaces": [{"number": 0, "class": "03", "subclass": "00", "protocol": "00"},
                {"number": 1, "class": "01", "subclass": "01", "protocol": "00"}]}
```

`class`/`subclass`/`protocol` are the real `bInterfaceClass`/`bInterfaceSubClass`/`bInterfaceProtocol` values (2 hex digits each). Empty for every non-USB device, and for a USB device with only the one implicit interface a single-function device already has.

### A device the container wants but doesn't have yet (ADR-0161 Phase B)

```json
{"devices": [{"id": "printer-map", "optional": true}]}
```

Alongside the bare-string shorthand (`{"id": ..., "optional": false}`), a `devices[]` entry can opt into being **optional**: if `id` doesn't currently resolve to a present device, container creation still succeeds — without that grant — instead of the usual `400`. The reference itself is remembered (`GET /containers/{name}`'s own `pending_devices` field echoes it) for later automatic hotplug attachment or a manual live-attach call (below). `optional` defaults `false`, so every existing bare-string caller's behavior is unchanged.

### Live device attach/detach + real hotplug reaction (ADR-0161 Phases C/D)

```
POST /v1/containers/{name}/devices
{"id": "usb:0a12:4007:ABCDEF0123456789"}
```

Grants one more device to an **already-running** container, live — no recreate. Same request shape as a creation-time `devices[]` bare-string entry (a raw id or a devicemap name, resolved fresh); the underlying `BPF_CGROUP_DEVICE` program is atomically replaced (empirically verified against 2,000,000 concurrent `open()` attempts spanning the swap — see ADR-0161's own "Phase D verification" for the real probe), so there's no window where an already-granted device is briefly ungranted or unrestricted. `404` if `id` doesn't currently resolve to a present device; `400` if its state is `host` or `unavailable`; `409` if another container holds or reserves it, or the container is already at the maximum device count. Deliberately live and ephemeral, the same posture `PUT .../files`/`POST .../networks` already established — never persisted into the container's own create-request body.

```
DELETE /v1/containers/{name}/devices/{id}
```

The reverse — but **only for a device attached this same live way**. A device granted at container creation gets `409` (recreate the container to remove it), the same rule `DELETE .../networks/{network}` already enforces for networks; `GET /containers/{name}`'s own `devices[]` entries each carry a `"live"` boolean so it's always clear which is which.

This same live-attach/detach primitive is also what the daemon's own hotplug reaction calls internally, automatically: a persistent `NETLINK_KOBJECT_UEVENT` listener reacts to real kernel USB add/remove events. On a real `add`, every running container's own `pending_devices` entries are re-resolved against current hardware — a match live-attaches it, removing the entry from `pending_devices`. **Contention**: if more than one running container's own pending reference would resolve to the exact same newly-appeared device, it's granted to **neither** (logged, not silently arbitrated by scan order) — give the devices distinct devicemap names instead of matching the same raw vendor:product pair if this matters. On a real `remove`, every currently-granted device (creation-time or live, either one) whose underlying hardware can no longer be found has its grant **actively revoked** — never left in place as an inert grant for hardware that's gone. Every hotplug-driven grant/revoke is written to the consolidated log (`GET /system/logs`).

**An unplugged device is given back when it returns** ([ADR-0345](../adr/0345-a-record-id-says-where-a-device-is-a-mapping-says-which-device-it-is.md)). Each grant records the `ref` its `devices[]` entry or live attach named: a mapping, the id, or a `gpu:N` group. A revoked grant's `ref` goes back into `pending_devices` with its `shared` flag, and the next hardware `add` that matches it re-attaches it: a USB, block, PCI or SCSI add, since a USB stick's disk node arrives in a block add after the USB one. Revocation reacts to a USB remove. Through a mapping that means in any port; through a raw USB id, the same port. A `pending_devices` entry is `{"ref": ..., "shared": ...}`. A reference that names several devices gives back all of them and skips any the container still holds, and it leaves the list once everything it names is held again. `DELETE .../devices/{id}` is a decision rather than an unplug, so nothing waits for that device afterwards. Revocation reacts to a USB whole-device remove and a PCI remove.

**An interface whose hardware leaves fails its container** ([ADR-0347](../adr/0347-a-container-whose-interface-leaves-the-host-has-failed.md)). An `interfaces[]` grant cannot be given back to a running container: no process can be handed a new interface. So when the device an interface hangs off leaves the host, the daemon logs it once and stops the container gracefully, with status `stopping`. The exit counts as a failure whatever its exit status. Its restart policy then applies: `on-failure` restarts it like `always`, and `no` leaves it exited. The restart is refused while the interface names nothing present, and is shown as `restart_refused`. It is retried until the device returns, then the container comes back with the interface named inside as before. A USB reset reports a remove and an add, so it is treated as an unplug. Only a running container holds a device. A container kept as exited counts as stopped, so it appears in `reserved_by` and blocks another container only with `reserve_devices`.

### Persistent, named device mappings (ADR-0345)

A device's `id` says **where** it is: a USB port, a PCI slot, a kernel name. A device mapping says **which device** it is. An operator creates it once, and a container's `devices` field names it, so the spec survives a re-plug into another port, a second identical device, and a reboot that probes in a different order:

```
POST /v1/devicemaps
{"name": "radio", "kind": "usb_serial", "selector": "2357:012e:123456"}
```

| `kind` | `selector` | Names |
|---|---|---|
| `usb_serial` | `vendor_id:product_id:serial` | one USB device, in any port. A serial alone is not an identity: the dongle above reports `123456`, as does every unit of its model. |
| `wwid` | a disk's `wwid` from `GET /devices` | one disk |
| `fs_uuid` | a filesystem UUID, the record's `fs_uuid` | one disk or partition, for as long as that filesystem exists |
| `mac` | a permanent address (`mac_permanent: true`), any case | one interface, including one a running container holds |
| `exact` | a `usb:` or `pci:` id | whatever is in that port or slot. A `disk:`, `net:`, `gpu:` or `phy:` id is a kernel name, not a location, and is refused with the kind to use instead. |
| `vendor_model` | `vendor_id:product_id` | every device of that model; every match is granted |

`GET /devicemaps` re-resolves every mapping on every call and reports its `state`. `present` means it matches. `absent` means nothing matches now, an ordinary state for unplugged hardware. `ambiguous` means a kind that names one device matches several. An ambiguous mapping is refused with `409` naming every match, whether or not the grant is `optional`, because being ambiguous is not the same as being unplugged. The fix is a narrower mapping, usually `exact` on the port. `resolved_ids` lists what matched.

A `mac` mapping names an interface, so `devices[]` refuses it with `400` naming `interfaces[]`. `DELETE /devicemaps/{name}` does not touch a container already using the name: grants are resolved when they are made.

## Disks (multi-disk management)

```
GET /v1/storage
```

Real host block devices, live-enumerated from `/sys/class/block` on every call, the same "real hardware, never persisted" convention `GET /devices` already established. Since task #844, every partition on a disk is also listed as its own ordinary entry (`is_partition`/`parent_disk`) alongside the whole disk itself — a partition is independently assignable everywhere a whole disk name is accepted (`POST /storage/roles`, `POST /storage/{name}/format`, and see "Partition-level disk management" below). `model`/`removable` are always empty/`false` for a partition entry — neither sysfs attribute exists per-partition, only on the parent whole disk. `is_os_disk` flags the one disk holding this platform's own fixed ESP/root-a/root-b/config/containers layout, and (propagated) every one of its own partitions — never a candidate for a role of its own or for formatting/repartitioning; every other disk or partition is available for a role assignment and, once role-assigned, formatting.

`mounted`/`mount_path` are real, current ground truth read fresh from `/proc/mounts` on every call — true if any partition on the disk (or the whole-disk device itself) is currently mounted, regardless of whether this daemon is the one that mounted it. Deliberately independent of the disk format job's own `state` (`GET /storage/{name}/format`, `"ready"` once a format+mount this daemon itself ran succeeds), which is purely in-memory, per-daemon-process state — forgotten across a restart even though the real mount persists, and blind to a disk mounted by hand or from before this mechanism existed. `GET /storage` is the one place to check whether a disk is *actually* mounted right now.

`reads_completed`/`writes_completed`/`sectors_read`/`sectors_written`/`io_time_ms` (ADR-0142) are real, live counters straight from `/sys/block/<name>/stat` — monotonically increasing since boot, the same "poll and difference two samples yourself for a rate" convention this API's other cumulative counters already use, never a rate this daemon computes on your behalf. `io_time_ms` (the kernel's own "time spent doing I/Os") is the closest real, cheaply-available proxy for disk I/O delay/business this daemon exposes. `used_bytes`/`free_bytes` are real `statvfs(2)` numbers for `mount_path` — only meaningful when `mounted` is true; an unmounted disk has no filesystem context to ask, and both are `0` in that case (check `mounted`, don't infer it from these being zero).

### Persisted disk roles

```
POST /v1/storage/roles
{"disk_name": "sdb", "role": "backup"}
```

`role` is `"volume-storage"`, `"backup"`, `"rebuildable-storage"`, `"log-storage"`, `"swap"` or `"data-storage"` (ADR-0141; `swap` added by issue #28, `data-storage` by ADR-0364) — a small, fixed, closed vocabulary, not an arbitrary operator-chosen string the way a `devicemap` name is, since a role only means something insofar as this daemon actually understands and acts on it. `rebuildable-storage`/`log-storage`/`swap`/`data-storage` are each a daemon-wide *singleton* placement: several disks can carry the same one of these roles as eligible candidates, but only one is ever the currently-active placement, tracked separately (`GET /system/rebuildable-storage`, `GET /system/swap`, etc.), not by this role field alone. `swap` reconciles with the existing on-demand host swap *file* mechanism (`POST /system/swap`, ADR-0069) rather than duplicating it — the role names which disk is *allowed* to back an operator-chosen placement; `POST /system/swap`'s own `disk` field is what actually resolves and activates it (see [A host swap file](#a-host-swap-file) above).

Real and creatable even for a `disk_name` that isn't currently present (`present: false` on `GET`, not an error — the same tolerant convention `/devicemaps` already established for hardware that might be temporarily absent). Rejected (`400`) for the **fixed OS layout** — the OS disk itself, and its first four partitions (the ESP, both root slots and `/config`), the same set `protected: true` marks on `GET /storage`. A partition an operator appended into the OS disk's reserved free space is *not* part of that layout and can be given a role like any other disk: being able to create such a partition and then never use it was the gap (issue #9). `409` if `disk_name` already has a role (`DELETE` it first to reassign, the same no-silent-overwrite convention `/devicemaps` already established).

`fs_type` is present on a `GET`/`POST` response once this disk has been successfully formatted at least once (`POST /storage/{name}/format`) — persisted here specifically so it survives a restart even though the format job's own `state` (below) doesn't: at daemon startup, every present, unmounted, role-assigned disk with a remembered `fs_type` is automatically remounted with it (ADR-0142), closing what used to be a real gap where a formatted-but-unmounted disk after a reboot needed a manual, destructive re-format to recover.

A disk that already carries an ext4 or btrfs filesystem is **mounted when it is given its role**, by the same per-disk step the startup remount runs (#660). Before, the mount waited for the next boot, so a role re-added to a formatted disk left it unmounted and every volume placed on it landed on the OS disk instead (#661). A disk with no filesystem is left unmounted, never formatted -- that stays the separate, explicit action below -- and the log store says which happened.

`fs_uuid` is the filesystem a role follows (#255, #745). A role disk that comes back under another kernel name, at start or while the daemon runs (unplugged and plugged back in), keeps its role: `disk_name` moves to the new name and the disk is mounted when it appears. Only that filesystem is mounted, so another disk that takes the old name is left alone, and a disk that was unmounted on purpose and is still plugged in stays unmounted. The volume-backup and configuration-backup targets follow the same filesystem.

### Format + mount

```
POST /v1/storage/sdb/format
{"confirm_disk_name": "sdb", "fs_type": "btrfs"}
```

Multi-disk management Phase C: destructively formats and mounts a disk that already has an assigned role (`POST /storage/roles` — a disk with no role is `400`, `"assign one via POST /v1/storage/roles first"`). Deliberately a **separate, explicit** action from role assignment — assigning a role never has a destructive side effect of its own — confirmed with the operator during design rather than assumed. `confirm_disk_name` in the request body must match `disk_name` in the URL exactly (`400` otherwise): a deliberate double-confirmation before overwriting every byte of existing content on the disk. Always rejected for the OS disk, same as role assignment.

`fs_type` is optional (ADR-0104): `"btrfs"` (the default since ADR-0207) or `"ext4"` — `400` for any other value. Both `mkfs` programs are in every control-plane root, which is the `cix-root` image's tree (ADR-0371).

Async, like every other potentially-slow host operation this daemon runs (`pkg install`, ISO assembly) — `POST` returns `202` immediately with the job's initial status; poll `GET` on the same path for completion:

```
GET /v1/storage/sdb/format
{"disk_name": "sdb", "state": "ready", "fs_type": "btrfs", "mount_path": "/mnt/cix/sdb"}
```

`state` is `"none"` (no job has ever run for this disk — including when a job ran/is running for a *different* disk, so a status check never shows another disk's unrelated job), `"running"`, `"ready"`, or `"failed"` (`error` distinguishes `mkfs.<fs_type>` failing outright from it succeeding but the subsequent `mount(2)` failing). Only one format job may run daemon-wide at a time (`409` otherwise). Mounted at a fixed path under this platform's own data directory by default; a `container-storage`-role disk can also be selected explicitly per container via `POST /containers`' own `disk` field (ADR-0102, Phase D, already built).

### Unmount (issue #34)

```
POST /v1/storage/sdb/unmount
{"confirm_disk_name": "sdb"}
```

Found live: a disk with its role already removed (`DELETE /storage/roles/{name}`) had no way to actually be let go of — it just stayed mounted forever, and a real, currently-mounted-but-role-less disk was found to correlate with a genuine `mountns_pivot()` `EXDEV` ("Invalid cross-device link") failure in every subsequent container creation on the box where it was found. A real, synchronous `umount2(2)` against whatever `GET /storage` currently reports as this disk's own `mount_path` — synchronous, not async like format, since a plain `umount2(2)` is fast. Unlike `POST .../format`, this never touches the filesystem's own on-disk content, only its attachment to the running system; a later `POST .../format` (destructive) or a real `mount(2)` are the only ways back. Deliberately does **not** require an assigned role the way format does — the opposite precondition direction, since unmounting a role-less disk is exactly the case this exists to cover. Same double-confirmation shape as format, and the identical two data-safety checks: `409` if this disk is the active placement for log-storage, rebuildable-storage, or swap, or the currently configured backup-config disk, or a `container-storage`-role disk one or more containers currently have their own storage on — unmounting any of those out from under whatever relies on it would break it the instant this succeeds, migrate away first. `400` if the disk is the OS disk, doesn't exist, or isn't currently mounted at all. One further `409` is **structural rather than a migration away** (issue #249): the filesystem carrying the daemon's own data directory is refused by rule. The data directory is fixed at control-plane assembly (`cixd --data-dir=`) and there is no runtime endpoint that moves it, so no sequence of migrations frees that filesystem — emptying its *contents* changes nothing about its *mount*. This used to fall through to `umount2(2)` and surface as a `500`, which was luck rather than a guarantee: it returned `EBUSY` only because the daemon happened to hold files open under its own data directory, and an idle daemon would have let the unmount **succeed**, leaving the control plane running against whatever empty directory the mountpoint was covering. Response is the disk's own current state (`GET /storage` shape):

```
{"name": "sdb", "mounted": false, "mount_path": "", ...}
```

### Partition-level disk management (task #844, ADR-0158)

```
POST /v1/storage/sdb/partitions/table
{"confirm_disk_name": "sdb"}
```

Writes a fresh, empty GPT partition table to a whole disk — destructive (wipes any existing table and everything on it), same double-confirmation as `POST .../format`. Rejected (`400`) if `disk_name` is itself a partition or the OS disk, `409` if it already has a role assigned directly to it or is currently mounted. Synchronous — unlike `mkfs`, writing a partition table is metadata-only and near-instantaneous, so there's no async job/poll shape here.

```
POST /v1/storage/sdb/partitions
{"name": "data", "size_mib": 51200}
```

Appends one new partition to a disk's existing table via `sfdisk --append` — never touches any partition already on the disk. `name` is the new partition's cosmetic GPT name attribute; `GET /storage` reports the new partition by its real kernel device name (e.g. `"sdb2"`), never by this. `size_mib` is optional — omit it (or `0`) to consume all remaining space on the disk (must be the last partition added, if so). Same preconditions as `partition-table` above: a disk in whole-disk role/format use must never also be partitioned underneath that use. Response is every partition currently on the disk after the add:

```
{"disk_name": "sdb", "partitions": [{"name": "sdb1", "is_partition": true, "parent_disk": "sdb", ...}]}
```

```
DELETE /v1/storage/sdb/partitions/sdb1
```

Removes one partition — every other partition on the disk is untouched. `404` if `partition_name` doesn't currently exist or doesn't actually belong to `disk_name`; `400` if it isn't actually a partition at all (a whole disk name given where a partition was expected); `409` if it's part of the OS disk's own layout, still has a role assigned (`DELETE /storage/roles/{name}` first, same no-silent-data-loss convention role removal already has elsewhere), or is currently mounted.

A disk is used in exactly one of two mutually-exclusive modes: role assigned directly to the whole disk (the original model), or partitioned with roles assigned to the individual partitions instead — `diskrole.c`/`diskformat.c` needed no code changes of their own for this, since both already operate purely on whatever `GET /storage` reports, partition or whole disk alike.

`POST /storage/{name}/partitions/{partition_name}/resize` grows a partition. **Grow only, deliberately** — shrinking is not the mirror image of growing: the filesystem has to shrink *first*, and cutting the table entry before that destroys the tail of a live filesystem. Refusing is the difference between an operation that cannot lose data and one that can.

It does **both halves** of the job: the table entry, then the filesystem inside it. Growing only the entry would leave the extra space invisible to everything using the filesystem, which reads as the resize having silently done nothing. ext4, btrfs and unformatted partitions are all grown (issue #163). The table entry is grown with `sfdisk --no-tell-kernel` and the kernel is then told about **just this one partition** via `BLKPG_RESIZE_PARTITION` — no whole-disk re-read, so the grow works on a disk that carries other mounted partitions (issue #94), the same mechanism the append path uses. The filesystem half depends on the type: `btrfs` grows *mounted* (the opposite of `resize2fs`), so an unmounted one is mounted at a private scratch point and unmounted again, while an **already-mounted btrfs is grown online, in place, on its live mountpoint** — the one path that extends the daemon's own data directory (`/var/lib/cix`, which can never be unmounted). `ext4` grows unmounted: `resize2fs` requires a clean filesystem, so `e2fsck -f -p` runs first; preen mode makes only the automatic, unambiguous repairs and refuses anything needing a human, and if it refuses, the partition table is left unchanged and you are told to check by hand. A mounted **non-btrfs** partition is refused (`409`) — unmount it first.

Only free space **immediately after** the partition can be used. Free space elsewhere on the disk cannot extend it, so a `409` here is about adjacency, not about the disk being full. Re-issuing the same request after a filesystem-grow failure is safe and idempotent: the table is already the right size, so it finishes the filesystem grow rather than refusing as a shrink.

`GET /storage/{name}/free-space` answers what will actually fit before you ask for it. It looks like a client could subtract the reported partition sizes from the disk size instead — it can't: that misses partition alignment, the GPT's own reserved areas at both ends, and any gap an earlier delete left in the middle. Two numbers come back and they are genuinely different: `total_free_bytes` and `largest_free_bytes`, the latter being what actually bounds one new partition, since free space split across several gaps can't be handed to a single request. `has_partition_table` is reported separately rather than inferred from a zero total, because "partitioned and full" and "not partitioned yet" are different problems with different fixes and sfdisk reports the second as no output at all. It is its own endpoint rather than a field on `GET /storage` because it forks a subprocess and `GET /storage` runs on every poll for every disk.

A partition also carries `part_label` — its own name in the GPT, which is what created it actually called it. The fixed OS layout carries `cix-esp`, `cix-root-a`, `cix-root-b`, `cix-config` and `cix-containers`; a partition created through `POST /storage/{name}/partitions` carries the `name` that request gave it. That field was **write-only** until this was reported: the API accepted it, the installer set it, and nothing could ever read it back — which left the five most load-bearing devices on the box showing as indistinguishable partitions with no role at all. It is read straight from the partition table rather than via `/dev/disk/by-partlabel` (which needs udev and device nodes) or by forking sfdisk (a subprocess per partition per poll).

`role` and `part_label` answer two different questions and both matter: `role` is what an **operator assigned**, which the OS partitions never have and never should, while `part_label` is what they **are**. Clients showing only the first make the OS layout look unused.

Disks and partitions come back in a stable, meaningful order rather than `readdir()`'s: disks sorted naturally by name (so `dm-2` precedes `dm-10`), each partition grouped under its parent and ordered by **start sector** — its real order on the disk, which is also the order that makes "the free space after this one" obvious to read.

Every disk and partition row also carries `fs_type` and `role` (issue #90). `fs_type` is read from the device's own superblock — `ext4`, `btrfs`, `vfat`, `swap`, `squashfs`, or `""` for none recognised, which on a partition means genuinely unformatted. It is answered regardless of role, which is the point: the OS layout carries no role at all, and its partitions are exactly where "is this formatted, and as what" is least guessable. It is read directly rather than by shelling out to `blkid`, because a compiled-in binary path that was never staged into the control-plane image is precisely how partitioning came to be broken for a whole release (see above). `role` is joined in here rather than leaving every client to fetch `GET /storage/roles` and match by name, which is what every client was doing.

**The superblock is read by the disk snapshot, never by the request** ([ADR-0377](../adr/0377-a-block-device-is-read-only-in-a-helper-child.md)). `fs_type`, `fs_uuid`, `part_label` and a mounted device's `used_bytes`/`free_bytes` come from a snapshot that a helper child refreshes in three cases: whenever a device changes (a format, a partition write, a kernel block event), every 30 s, and once at start. So `GET /storage` never waits on a busy disk. While a device has changed and not been probed since, those fields are `null` and the dashboard shows "probing". `null` is never "no filesystem", which is still `""`. `probed_at` is the time of the probe the values came from. A format's status reads `running` until its disk is known again, so a client that waits for `ready` sees the new filesystem. Growing a partition whose filesystem is not known yet is a `409` with `Retry-After`.

**`btrfs_errors` is the kernel's btrfs error count for the device** (#797): `write`, `read`, `flush`, `corruption` and `generation`, read by the same snapshot probe as `used_bytes`, so it is at most 30 s old. The counts are kept on the device across mounts, and the probe never resets them. A non-zero `corruption` or `generation` means data on this device failed its checksum or was stale when read. They count only what has been read, so zeros say nothing about data that has not been read since. `null` means the device is not a mounted btrfs filesystem, or its counters could not be read.

**A scrub reads everything a btrfs device holds, so errors on data nobody has read are found** ([ADR-0424](../adr/0424-a-btrfs-scrub-pauses-for-a-switch-and-resumes-after-it.md)). `POST /v1/storage/{name}/scrub` starts one in the background and answers 202; the device's `scrub` member then shows its `state`, `position_bytes` and its counts, which are the totals of every call so far, the running one included as the snapshot last read it. A paused or `interrupted` scrub continues from `position_bytes` when it is started again, and any other starts over. `POST /v1/storage/{name}/scrub/cancel` stops it, and every other scrub on the same filesystem with it, since the kernel cancels them together.

- **Repair:** a scrub repairs from a good copy unless `readonly` is true. A filesystem holding an adopted volume is scrubbed read-only only, and asking for a repair there is a 409.
- **A switch pauses it:** an in-place switch pauses every running scrub and the next cixd continues it by itself (`pausing`, then `paused`, then `running` again). A reboot also continues it, from the position last written, which is at most a minute behind.
- **It holds its mount:** while a device is scrubbed, unmounting it, formatting it and removing its role answer 409. Cancel the scrub first.
- **Volumes created with `nocow`** (ADR-0405) have no btrfs data checksums, so a scrub verifies their metadata only.

`mounted` on a partition means that partition itself is mounted, and `mount_path` is its own mountpoint. A whole disk carries a separate `has_mounted_partition` for "something on this disk is in use" — that is what makes `POST .../partitions/table` and `POST .../partitions` return `409`, and it is reported so an operator with no shell can see why. The two were one field until partitions became addressable, at which point a genuinely mounted partition started reporting `mounted: false` while its parent reported the partition's mountpoint as its own. That mattered because `DELETE .../partitions/{name}` reads exactly this flag to refuse deleting a partition that is in use — confirmed on real hardware: the delete returned `204` and removed a partition whose ext4 was live and mounted.

## Multi-disk storage placement (ADR-0141)

Two platform-level concerns can each be moved onto their own disk: the
consolidated log store and rebuildable content (images, packages,
artifacts, staged ISOs). Each has the same three endpoints — read the
current placement, start a migration, poll its status — and its own
independent job slot, so the two can run concurrently.

Each target disk must already carry the matching role (`POST
/storage/roles`) and be currently mounted. `disk` is required in a migrate
body: a real disk name, or `null` to migrate *back* to the default
OS-disk placement, which is a real symmetric operation rather than a
dead end. Omitting the field entirely is a `400`, deliberately distinct
from an explicit `null`, since the two mean different things. `404` for
an unknown disk; `400` for the OS disk itself, a disk with the wrong
role, or a role-correct disk that is not currently mounted; `409` if a
migration is already running or the requested disk is already the
active placement.

**A placement is identified by filesystem UUID, not by the disk's name (#255).** A kernel device name like `sda` is assigned in probe order, so it is a *location* rather than an identity — it moves when the driver set, the controller set or the set of attached disks changes. That is not theoretical: adding SCSI low-level drivers to the kernel config renamed this platform's scratch disk from `sda` to `sdb`, every record naming it went stale at once, and the daemon would not boot. The UUID is read from the filesystem when a placement is set (and when a disk is formatted), stored alongside the name, and resolved back to whatever name the disk currently answers to at every boot. A placement made before this existed adopts its UUID automatically on the next boot. The `disk` field still reports a name, because a name is what you use everywhere else — it is simply no longer what the record *is*.

**A placement whose disk is missing no longer stops the daemon (#256).** It used to refuse to start, and on a host with no shell that removed the only means of correcting the record that was wrong — the API is the way in, and the API was what had refused to run. Recovery needed console access and the other A/B slot. Now the daemon starts on the default OS-disk location for that kind, reports `"degraded": true` with a `degraded_reason` on the placement's own `GET`, and logs the reason to the log store once it is open (it is resolved before the log store exists, and stderr is never mirrored into it — #132). **Nothing on the configured disk is deleted**; it is simply not consulted for that boot, so images and packages living there will not be visible until the placement is corrected and the host rebooted. A daemon that will not start cannot be told anything, which is the whole argument.

**State was a third concern here and is no longer relocatable at all.**
`GET`/`POST /system/state-storage(/migrate)` and the `state-storage`
disk role are retired ([#251](https://git.home.arpa/itdlabs/cix/issues/251)).
The platform's own state — networks, DNS/DHCP/NTP/LDAP/syslog
configuration, the CA and every issued certificate, container
definitions, device maps, site identity — lives on the **config
partition** now (`/config/state`), which survives an A/B upgrade and is
reformatted only by a full reinstall. The role existed to let that
content survive the loss of the OS disk, and it could not: the
migration copied current state onto the target rather than adopting
state already there, the record of which disk held state lived on the
OS disk itself, and boot read only that record — so a reinstalled box
did not know the state disk existed, and the natural recovery copied
fresh empty state over the real one. Durability is `GET /system/backup`.


### Log-storage placement (ADR-0141 Phase 3)

```
GET  /v1/system/logs/storage              {"disk": null}
GET  /v1/system/logs/storage/migrate      {"state": "none"}
POST /v1/system/logs/storage/migrate      {"disk": "sdd"}
```

For where the consolidated log store (kernel dmesg, this daemon's own diagnostics, the per-request audit trail, every container's stdout/stderr — ADR-0070/ADR-0126) lives, with its own independent job slot (a log-storage migration and a rebuildable-storage migration can run concurrently, each acting on its own kind). The one real difference under the hood, not in the contract: `logstore.c` holds a persistently-open file handle across writes (`ensure_current_segment_open()` only reopens when it's `NULL`, not per write) — the finalize step closes it and lets the next write naturally reopen (in append mode, resuming the same logical segment) against the already-migrated new location, rather than leaving it silently still writing to the old disk.

### Rebuildable-storage placement (ADR-0141 Phase 4)

```
GET  /v1/system/rebuildable-storage              {"disk": null}
GET  /v1/system/rebuildable-storage/migrate      {"state": "none"}
POST /v1/system/rebuildable-storage/migrate      {"disk": "sde"}
```

Same contract, for where container images, installed packages, build artifacts, and staged ISOs live — content that's regenerable from recipes/sources, never irreplaceable, the reason it is a separate concern from the platform's own state in the first place. Every container's rootfs lives here too, as a btrfs snapshot of its image version ([ADR-0341](../adr/0341-a-containers-rootfs-is-a-snapshot-on-its-images-filesystem.md)), and a move leaves those behind: a container keeps running on its old tree, and at its next start it is seeded again from its image at the new location. Its own independent job slot, same as log-storage. Every consumer (`image.c`, and `pkg.c`'s several distinct concerns — package state, repo-sync config, cache config, artifact-fetch config, image-recipe-apply state) was confirmed to cache nothing but plain path strings with no persistently-open handle of its own, so the finalize step is a straightforward repoint across all of them, no `logstore.c`-style extra care needed.

### Container-storage migration (removed, ADR-0360)

`POST /v1/containers/{name}/migrate-storage` moved a container's base to a disk with the `container-storage` role ([ADR-0142](../adr/0142-disk-health-passthrough-and-io-stats.md) Section 4). [ADR-0360](../adr/0360-the-container-store-is-btrfs-and-build-containers-are-snapshots.md) removed it with the container `disk` it moved: a container's rootfs is a snapshot beside the image store and its base holds nothing else of its own. The role is now `volume-storage` and places volumes only, and a stored assignment of the old name is renamed when the daemon starts. `DELETE /v1/storage/roles/{name}`, unmount and `POST /v1/storage/{name}/format` refuse (`409`) a disk that holds a volume, which they never did before: the check used to count containers placed with `disk` and nothing else.

## Per-container config files + sysctls + env

```
POST /v1/containers
{
  "name": "router2",
  "image": "router",
  "services": [{"name": "bash", "cmd": ["/usr/bin/bash", "/usr/local/bin/pbr.sh"]}],
  "files": [{"path": "/etc/bird.conf", "content": "...", "mode": "0644"}],
  "sysctls": {"net.ipv4.conf.all.rp_filter": "0"},
  "env": {"DEBUG": "1", "LOG_LEVEL": "info"}
}
```

- `files` is optional: 0–N `{path, content, mode}` entries, staged directly onto the container's own filesystem *before* its process ever `execve()`s — so `cmd` can point straight at a staged script (e.g. `pbr.sh` above). `path` must be absolute with no `.`/`..` component (`400` otherwise); `content` is bounded at 64KiB per file. `GET`/`PUT /containers/{name}/files?path=...` (above) are the read/write counterparts for after the container already exists — `PUT` there is live/ephemeral only, unlike this creation-time `files[]`, which is part of the container's real persisted definition.
- `sysctls` is optional: an object of up to 32 `"key": "value"` entries; `key` must start with `net.` (the one sysctl subtree the kernel actually namespaces end to end — `400` for anything else, a real security boundary, not incidental). Applied inside the container's own netns right after `clone3()`, the same mechanism `ip_forward` already uses.
- `env` is optional: an object of up to 32 `"KEY": "VALUE"` entries, merged into the container's own process environment at `execve()` time — a container gets *only* these, never a copy of `cixd`'s own environment. Its services and its console sessions get the same environment; a console adds only the `TERM` of the terminal attached (#663). `KEY` must be a POSIX-portable environment variable name (letters, digits, underscore, not starting with a digit; `400` otherwise). This is a real runtime value, not a config-templating mechanism — compare to `files[]`'s own `{{SECRET:KEY}}` substitution (a one-time, build-time text fill-in with no runtime presence at all, see deployments' `{{SECRET:KEY}}` substitution further below); `env` is the same shape `docker run -e KEY=VALUE` gives a container.
- All three survive exactly like everything else in `restart: "always"`'s own replay mechanism — no separate persistence work needed. See ADR-0030.
- `services`, each with its `cmd`, is echoed back on every `GET /containers`/`GET /containers/{name}` response (`ADR-0100`) — previously there was no way to ask a running or stopped container "what is your entrypoint," since the create request's own `argv` only ever pointed into that request's transient parsed body. `env` is echoed back the same way.

**Changing sysctls on an existing container** is `PUT /v1/containers/{name}/sysctls` (#447), which saves deleting the container and POSTing its whole definition again. The body maps keys to values: a string sets a key, `null` removes it, and keys not mentioned stay as stored. The same `net.*` rule as create applies, checked by the same function.

```
PUT /v1/containers/jump/sysctls
{"net.ipv4.ping_group_range": "0 10002"}
```

A running container gets the values first: the daemon enters its netns and writes each one, and stores them only if the kernel accepted every one. A value the kernel refuses is a 400 naming the key and the reason, and nothing is stored. Storing it would crash-loop every later start, since sysctls are written at each start. A stopped container has no namespace to write into, so the change is stored and takes effect at its next start. `applies` says `now` or `on next start`. A removed key stops being set from the next start; its live value stays until then, because no default was recorded to restore it to. From the CLI: `cixctl container sysctl jump net.ipv4.ping_group_range="0 10002"`, and `--unset=KEY` to remove one.

## Persistent volumes (issue #88, ADR-0183)

Everything a container writes at runtime lives in its rootfs, and `DELETE` removes it outright ([ADR-0106](../adr/0106-container-delete-disk-cleanup.md)). A **volume** is the one exception: a named directory whose lifetime is independent of any container using it.

```
POST /v1/volumes
{"name": "jump-home"}

POST /v1/containers
{
  "name": "jump",
  "image": "jumpbox",
  "services": [{"name": "bash", "cmd": ["/usr/bin/bash", "/usr/local/bin/jumpbox-start.sh"]}],
  "volumes": [{"name": "jump-home", "path": "/home"}]
}
```

That `/home` now survives the container being deleted and recreated — which for a container with `follow_rolling: true` happens on every image rebuild, without anyone asking for it. This is exactly the case that raised the feature: a jump box recreated about a dozen times in one working session, taking every shell history and dotfile with it, silently.

- `volumes` is optional: 0–8 `{name, path, read_only}` entries. `name` must be an **existing** volume — an unknown name is a hard `400`, never an implicit create, because a typo silently producing a fresh empty volume is exactly how someone loses data and then concludes persistence "didn't work". `path` is absolute, with no `..`, and is created inside the container if the image has no such directory (so a volume can be mounted at a `/home` a minimal rootfs never had).
- The bind mount happens inside the container's own mount namespace, before `pivot_root`, so nothing accumulates on the host — the mounts go away with the namespace.
- **A volume that fails to mount kills the container** (exit 125) rather than starting without it. A container silently running without its persistent storage would write to its rootfs instead, look perfectly healthy, and lose that data on its next recreate. Same for `read_only: true`: if the read-only remount fails, the container fails to start rather than coming up writable, because a guarantee that silently isn't one is worse than none.
- `PUT /volumes/{volume_name}/quota` gives a volume a real, kernel-enforced size limit — an ext4 project quota on its own directory on an ext4 disk ([ADR-0062](../adr/0062-ext4-project-disk-quotas.md)), so a write past it fails with `EDQUOT` at the filesystem level rather than being noticed afterwards. Without one, a volume can grow until its disk is full, and it becomes an unbounded thing to copy when scheduled backups run. On a **btrfs**-backed volume the mechanism is a **qgroup** instead — the same one a container's own rootfs quota uses ([ADR-0103](../adr/0103-btrfs-quota-backend.md)). A qgroup attaches to a subvolume, so volumes are created as subvolumes (#364); one created before that is an ordinary directory and setting a limit **converts it in place first**, preserving its contents. That conversion is refused `409` while a container mounting the volume is **running**, because a bind mount resolves once at container start ([ADR-0183](../adr/0183-persistent-volumes.md)) and pins the directory's inode — a live container would keep writing into the tree being replaced. Stop it, set the limit, start it again; clearing a limit (`0`) never needs a subvolume and is never blocked. Until #364 this was refused outright on btrfs, which was right at the time but meant no volume on the default substrate could be bounded at all; a volume that is still a plain directory and could not be converted is still refused, for that original reason. It is re-applied automatically after a migrate, since the project-quota tag lives on the directory and a volume that moved would otherwise arrive untagged and unlimited.

- `GET /volumes/{volume_name}/usage` answers the one question the volume record could not: how much it actually holds. `{"name", "bytes", "source", "quota_bytes", "measured_at"}`, plus `limit_bytes` and `accounting` when `source` is `qgroup` — the limit is echoed so a caller has both halves of "how full" in one request. **Not a field on `GET /volumes`**, deliberately: one of the two ways to measure is a full tree walk, O(files), and the list is what the dashboard renders — a field there would walk every volume on every render. **Two sources, and `source` says which answered** (#369): a btrfs subvolume with quotas enabled is read straight from the kernel's own qgroup counter (`"qgroup"`, two tree lookups); anything else — a plain directory, a non-btrfs volume, or a subvolume on a filesystem where quotas were never enabled — is walked (`"walk"`). **They do not mean the same thing.** A walk sums apparent file content, the same accounting (and the same walker) as a container's own `disk.usage` on *its* walk path — and since #475 a container prefers its qgroup for the same reason a volume does. A qgroup counts *exclusive allocated extents*, so sparse, compressed and reflinked data read smaller, and it settles at the next transaction commit (~30 s) where a walk is instant — but it is the better number wherever it exists, because it is exactly what a `MAX_EXCL` limit is enforced against, and a walk can report a volume comfortably under a quota the kernel is about to refuse the next write on. On that path `limit_bytes` is the limit the *kernel* is enforcing, deliberately a separate number from `quota_bytes` (this daemon's record of what was asked for) so drift between them is visible; `accounting` is `"ok"`, `"stale"` (mid-rescan or flagged inconsistent, so `bytes` may read low) or `"simple"` (squota, different attribution rule). `df` inside the container is not an alternative and never will be: a volume is a bind of a directory, `statfs(2)` reports the superblock, so `df` shows the whole backing filesystem — true of a container's rootfs too, even one carrying a real qgroup limit, because btrfs does not reflect qgroups in `statfs`. `cixctl volume usage NAME`; the dashboard fills a **Size** column per row after the table is on screen, cached, rather than having the list carry it.
- **`POST /volumes` with `"adopt": true` and `"disk"` adopts an existing filesystem** ([ADR-0390](../adr/0390-a-volume-can-adopt-an-existing-filesystem.md)): a disk an operator brings with their data on it, given the `volume-storage` role (which mounts it unformatted), becomes one volume whose tree is that filesystem's root, followed by its UUID whatever the disk is called. Cix never moves, re-owns, limits, snapshots, restores or formats it (each is a 409), `DELETE` only forgets the record, an absent filesystem gives the volume no `host_path` (never a fallback directory), and `usage` answers the filesystem's own used space (`source: filesystem`). `cixctl volume create --name=share --disk=sda --adopt`.
- **`POST /volumes` with `"nocow": true` creates a volume without copy-on-write** ([ADR-0405](../adr/0405-a-volume-can-be-created-without-copy-on-write.md)): btrfs's no-copy-on-write flag is set on the new, empty root and read back, so every file a database writes into it is rewritten in place, and the volume reads `nocow: true`. It also turns off btrfs data checksums for those files, so a database keeps its own (`initdb --data-checksums`). Only at creation: a filesystem with no such flag (ext4) is a 409 with nothing created, and with `adopt` it is a 400. `cixctl volume create --name=pg-data --disk=sdb --nocow`.
- **A volume on a disk lives only there** ([ADR-0409](../adr/0409-a-disk-that-leaves-is-followed-and-its-volumes-wait-for-it.md), #745). It follows the disk's filesystem UUID when the kernel gives the disk another name, and while the disk is absent or unmounted it has no path (`host_path` is null), never the default location. A container mounting it is failed when the disk leaves, and its create or restart is a 409 until the disk is back, when the restart policy brings it up.
- `POST /volumes/{volume_name}/migrate` moves a volume's data to another disk or partition. A volume's placement was fixed at create time, which for storage that deliberately outlives its containers is the wrong thing to decide once and never revisit. The order is the safety property: copy, persist the new placement, and only then remove the original — a failure at any point leaves the volume still pointing at data that exists, whereas repointing first would open a window where it points somewhere the data has not reached. Refused while a container mounting it is **running**, because a bind mount resolves to a host path once at container start; a stopped or exited container picks up the new location on its next start like any other definition change. Synchronous, unlike container-storage migration (ADR-0142), which has to be async because it moves storage while the container keeps running — nothing is running here.
- `GET /containers`/`GET /containers/{name}` echo a container's `volumes` back by **name**, not by resolved host path, for both a running and a stopped container -- a field the API accepts and then never echoes is unverifiable from the outside, the same write-only gap Part 163 had to close for `memory_max`/`cpu_max`/`pids_max` (see [ROADMAP](../roadmap/ROADMAP.md)).
- `disk` on `POST /volumes` places the volume on a disk with the `volume-storage` role ([ADR-0141](../adr/0141-multi-disk-storage-placement.md), [ADR-0360](../adr/0360-the-container-store-is-btrfs-and-build-containers-are-snapshots.md)), which is the one thing that puts container data on a disk. Omitted means default OS-disk placement. A `disk` that names nothing is a `404`, and one that is not mounted or does not carry `volume-storage` is a `409` -- the same check a migrate makes of its target (#661). Both used to be accepted, and the volume landed on the OS disk while its record named the disk.
- `DELETE /volumes/{volume_name}` is the only thing that ever removes a volume's data, and is refused `409` while **any container definition** references it — not merely while one is running. A stopped container will come back and expect its data; the error names the container holding it.

Not covered, deliberately (each its own decision rather than a silent default): concurrent sharing between containers — nothing prevents it, but no locking or coordination is offered; and inclusion in the backup bundle — volumes are workload data, and [ADR-0033](../adr/0033-platform-state-backup-restore.md)'s config-only boundary stands.

### Attaching a volume to a container that already exists

```
POST /v1/containers/jump/volumes
{"name": "jump-home", "path": "/home"}

DELETE /v1/containers/jump/volumes/jump-home
```

Both edit the container's persisted definition, and an attach to a **running** container also takes effect immediately — the response's `applies` field says `now` or `on next start` rather than leaving you to infer it.

That is deliberately the opposite emphasis to `POST /containers/{name}/networks`, which is live and *ephemeral*: that one vanishes on the next restart. Here the definition is the source of truth and the live mount is it taking effect early, so nothing silently disappears later. A live mount that fails does not undo the definition — the volume genuinely is part of the container now and will be there next start, so rolling back a correct definition because one optional step failed would be worse; the response says `on next start` instead of claiming success.

The live path needed a primitive this daemon was described as lacking, and did not: `container_net.c` has used a short-lived forked helper that `setns()`es into a container's *net* namespace all along, and this is the same dance for the mount namespace. The helper is thrown away because `setns()` is whole-process — the daemon entering a container's mount namespace itself would leave every path it later resolves resolving inside that container.

Detaching never deletes the volume or its data — only this container's reference to it. One thing worth knowing: the mount point the attach created stays behind in the container's rootfs, so writes to that path still succeed after a detach; they simply land in the overlay and are lost on the next recreate, like any other unvolumed path.

A volume must already exist (`404` otherwise, never an implicit create), a container cannot mount the same volume twice or two volumes at one path (`409`), and the per-container maximum is 8.

### Backing up what a volume holds

The platform bundle above carries configuration only, and that boundary stands — but it left volumes with no recovery story at all. A volume exists *precisely* because its contents should outlive the container that wrote them, and "whatever you arranged yourself outside Cix" was the only answer available, with no way to arrange anything inside it either, since a volume is a host directory no container can reach.

```
PUT /v1/system/volume-backup-config   {"disk":"sdb","enabled":true}
PUT /v1/volumes/jump-home/backups     {"enabled":true,"retain":7}
POST /v1/volumes/jump-home/backup
POST /v1/volumes/jump-home/restore    {"snapshot":"20260822T030000Z","confirm_volume_name":"jump-home"}
```

- **Opt-in per volume.** Nothing is copied unless asked for — a volume holding a scratch build tree should not be snapshotted just for existing, and copying workload data is something to request rather than assume.
- **The policy belongs to the volume, not the container.** A volume is the thing with data; a container merely mounts one, and two containers can mount the same volume. Hanging the policy on the container would mean two policies over one set of bytes, and would still exclude the container's own rootfs, which is ephemeral by design. A container's detail page *shows* the backups of the volumes it mounts, derived — the same way it already shows which volumes those are.
- **One shared interval, per-volume retention.** How much history is worth keeping depends on what the volume holds; when the sweep runs does not, and N independent timers is N ways for a schedule to be quietly wrong. The sweep is one schedule with action `volume.backup` (`/v1/schedules`, [ADR-0257](../adr/0257-one-scheduler-structured-schedules.md)); `interval_hours` on this config is refused with a `400` saying so.
- **What happens when a container is using it is a per-volume choice**, and it decides whether the volume is ever actually backed up. A service container is normally `restart: always` and never stops, so the default means "never" — quietly, forever, for exactly the volumes that most need it.
  - `refuse` (default) — skip it. Safe, and useless for an always-on workload.
  - `pause` — freeze every running container that mounts this volume for the duration of the copy, then thaw. The freeze is the kernel cgroup freezer ([ADR-0045](../adr/0045-container-start-pause-lifecycle.md)), **not** SIGSTOP, so a process can neither ignore nor handle it: nothing writes while the copy runs and the snapshot is genuinely consistent rather than crash-consistent. **All** mounting containers are paused, not just one — any of them could write, and a snapshot that is only mostly quiesced is a crash-consistent one wearing a consistent one's label. The cost is real downtime for however long the copy takes, and every failure path thaws again, because a missed backup must not become an outage.
  - `allow` — copy live, accepting a crash-consistent snapshot: it sees whatever was on disk at that moment, so a file being written mid-copy is caught half-written. Normally fine for a home or config tree and exactly what an ordinary filesystem backup has always given you; wrong for a database, which wants its own dump from something that understands its format.
- **Restore is refused while a container is running whatever the mode says.** It replaces data rather than reading it, and no amount of pausing makes swapping a filesystem out from under a live process safe.
- In the scheduled sweep, a volume left on `refuse` with a running container is **skipped before an attempt is made**, so no failure is recorded. It is a normal, expected state, and logging it every interval would fill the status with something the operator already knows and drown the real failures in it.
- **Restore replaces, it does not merge.** Merging would leave files the snapshot never contained, producing a third state that is neither what was there nor what was backed up — a restore yielding something nobody has ever seen is worse than a refusal. It needs `confirm_volume_name` to match.
- **Retention is applied after a successful snapshot, never before.** Deleting the oldest to make room for one that then fails would lose history for nothing. A copy that fails part-way is removed rather than left behind to be restored later as though whole.
- Snapshots go to a disk carrying the `backup` role — the same role the configuration snapshots use, so there is one answer to "where do backups go" rather than two.


## What is declared, against what is actually here

```
GET /v1/software
-> {"software":[{"name":"jumpbox","kind":"image","declared":true,"installed":true},
                {"name":"glauth-cctc-test","kind":"image","declared":false,"installed":true}]}
```

Three states, each meaning something different:

- **declared + installed** — normal.
- **installed, not declared** — the one that matters. It has no recipe, so it **cannot be rebuilt from source control**, which on a platform whose premise is "compiled from source, reproducibly" is exactly what should be visible. Either capture a recipe for it, or it is debris.
- **declared, not installed** — a recipe nobody has applied. Harmless, but worth knowing.

This is reconciled by the daemon rather than left to each client, because the join spans four endpoints (images, image recipes, packages, package recipes) and two clients each implementing it is how they drift from one another — the same reasoning that folded the disk `role`/`part_label` join server-side for [#90](#partition-level-disk-management-task-844-adr-0158).

It reports; it does not act. Capturing a recipe from an existing image is a real operation with real choices in it, and deleting an image is destructive — seeing the three states is the piece worth having first.

The gap was not hypothetical: on a live box 11 images existed and 8 had recipes, and two of the three without one were leftovers from earlier investigations that nobody had noticed, because nothing anywhere put the two sets side by side.


`GET /containers/{name}/files?list=1` lists a directory instead of reading a file. A **running** container is listed through `/proc/<pid>/root`, the kernel's own view of it. An **exited** one is listed from its rootfs, which is the whole of its tree since [ADR-0360](../adr/0360-the-container-store-is-btrfs-and-build-containers-are-snapshots.md): there are no layers to merge and no overlay whiteouts to hide, as there were when an exited container's upper and lower layers were merged here.

## Factory reset

```
POST /v1/system/factory-reset   {"confirm": "<this install's instance name>"}
```

The most destructive endpoint here. It destroys every container and its storage, every image and all its versions, every network/route/DNS/PKI/LDAP/NTP/syslog registration, all package state, recipes, build cache and artifacts, the log store, and **every volume along with all data in it**. Volumes are the one category that is genuinely irreplaceable workload data rather than regenerable platform state — and a just-installed box has none, so a reset that kept them would not be a reset.

It keeps the installed OS itself (both root slots, the kernel, the ESP, the install-time config), so the box returns to how `cix-install` left it rather than to nothing. Disks that carried a role are **forgotten, not reformatted** — the filesystems on them are untouched. It also keeps the site CA (keys, certificates and serial counters) and the box's signing keys, as a reinstall does (#415), so machines that trust the CA keep trusting the box; issued certificates go (#699).

`confirm` is this install's own instance name, not a boolean. A boolean can be sent by a client that misunderstood the call; a name can only be sent by something that looked it up first.

**The mechanism is a sentinel plus a reboot, and both halves of that are correctness rather than taste.** The daemon holds this state in memory and rewrites its files on any change, so deleting them underneath a running daemon is a race it usually loses — the next container event or health probe writes the file straight back and the reset silently half-happens. And it is crash-safe: once armed the reset happens, on this boot or the next. A reset that got as far as telling the operator "yes" and then evaporated because the reboot did not complete is the worst possible outcome for an operation whose entire purpose is being certain of the starting state.

The wipe runs at startup **before any subsystem reads its state**. That placement is the whole correctness of it: put later in the sequence — which is where it was first written — the earlier subsystems have already loaded the old world into memory and will write every bit of it back on the next change. The files vanish, the API still answers with everything that was supposed to be gone, and the reset looks like it worked.


## Control-plane reservation (issue #86)

```
GET  /v1/system/control-plane-reservation
PUT  /v1/system/control-plane-reservation   {"enabled": true, "cpu_percent": 10, "memory_bytes": 536870912}
```

```json
{"enabled": true, "cpu_percent": 10, "memory_bytes": 536870912,
 "host_cpus": 4, "host_memory_bytes": 17179869184,
 "workload_cpu_max": "360000 100000", "workload_memory_max": 16642998272,
 "cgroup": "cix-workload"}
```

Here the REST daemon is not one management path among several — it is the only one. There is no SSH and no general shell ([ADR-0034](../adr/0034-console-login-via-supervised-cixctl.md)), so a starved `cixd` is not a degraded box, it is a box nobody can reach until someone walks to the hypervisor. That is not hypothetical: four concurrent package builds oversubscribed a 2-CPU machine, the kernel stayed perfectly healthy throughout (ping 0% loss, 0.26ms), and the daemon simply stopped answering.

**The mechanism bounds everything else rather than favouring the daemon.** Every container and every package build is a leaf under one `cix-workload` cgroup whose ceiling is the machine minus this reservation (builds nest one level deeper, under `cix-workload/cix-pkgbuild`, so the build budget sits *inside* the workload budget rather than beside it — beside it would be two ceilings that add up to more than the machine, which is the same class of mistake issue #85 was). What the control plane has left is then enforced by the kernel, not hoped for. Priority (`nice -20`, `oom_score_adj -1000`, set at startup) is the cheap 80% of the same goal and remains in place.

**It is expressed as what the control plane keeps, not as what workloads may have.** An operator reasons about "leave the daemon a tenth of the box", and that reasoning stays correct when the box is replaced by a bigger one — the ceiling is derived from live host totals on every apply, so the same config means the same thing on a 2-CPU VM and on a 32-core machine. `workload_cpu_max`/`workload_memory_max` report that derivation, raw, because a percentage on its own is not something anyone can act on.

**Enabled by default** (10%, 512 MiB). A reservation that has to be discovered and switched on is a reservation nobody has when they need it, and the failure it prevents is the worst one this platform has. `cpu_percent` is capped at 50 and `memory_bytes` floored at 64 MiB: a bigger reservation is not a safety margin, it is a second workload budget. Disabling it leaves the hierarchy exactly as it is and only removes the ceilings — turning it off is not a migration.

Changes apply to the live cgroup immediately, not at the next container creation: an operator raising the reservation because the box is under strain needs it while it is under strain.


## Build logs, and re-fetching one recipe version

```
GET /v1/pkg/build/logs
GET /v1/pkg/build/logs/{file}
POST /v1/pkg/sync   {"refetch": "kernel@6.18.40-13"}
```

**Every build's complete output is kept** (issue #57). The consolidated log store keeps a ~4KB *tail* of build output and `pkg build-log` is a live-only stream, so until now a finished build's real output survived nowhere unless the recipe itself redirected to a file *and* the container was preserved. That cost two multi-hour round trips on one package: first a verbose `configure` swamped the tail and hid the actual error; then the workaround — redirecting to a file inside the container — silenced the live stream, and a healthy 71-minute build was misread as hung and killed by hand. Two failure modes, one missing primitive.

The daemon now tees each build's stdout/stderr to `<data-dir>/pkg/build/logs/<name>-<version>-<started>.log` as it streams. A build that is killed keeps its log up to the moment it died, which is the case most worth reading. The directory is bounded (oldest pruned when a new build starts) — diagnostics must not fill the disk they exist to debug. `GET /pkg/build/logs/{file}` returns text, tail-first if the log is larger than the response cap, and says so on its own first line rather than only in a header. `cixctl pkg build log show --last` prints the newest one whole.

**Each listed log says whose it is** (#550): `name`, `version` and `image`, plus `in_flight` for a build still writing it. They come from what the daemon recorded when it wrote the log: the live job for a build in flight, whose version is the one being built rather than the one it replaces, else the run record naming the file. They are never parsed from the filename, where one package's name can begin another's (`cix-` also prefixes `cix-tests-…`). A file neither accounts for reports `null` for all three. The dashboard finds "the newest log for this package" by these fields, and `cixctl pkg build log ls` shows `name@image` after each file, with `(running)` for one in flight.

**`refetch` re-fetches exactly one recipe version** (issue #59). `pkg sync` is additive and never overwrites a `name@version` it has already seen — a sound default, since [ADR-0107](../adr/0107-package-image-versioning.md)'s resolution rules depend on version immutability. During active development of a recipe, though, the only workaround was burning a new version number per iteration, and the catalogue really did collect five dead kernel pins and four dead gcc pins from a single investigation. `{"refetch": "name@version"}` lets that one sync replace that one version. It is one-shot (cleared when the sync completes, so the periodic background sync can never inherit it), and a bare package name is a `400` — immutability is per version, so the escape hatch is too.


## Editing a container without recreating it (issue #11)

```
PATCH /v1/containers/{name}   {"env": {"TZ": "UTC"}, "files": [...]}
```

Until now, changing a `cmd`, an env var or a staged file meant delete-and-recreate — reconstructing the whole request body by hand, with every chance to drop a field. A `PATCH` merges the fields you give into the stored definition: a key present replaces that key, a key set to `null` removes it, everything else is untouched. The merge is top-level only; a deep merge would make "how do I clear one entry of `files[]`" unanswerable.

**It applies at the container's next start, and the response says so** (`"applies": "next-start"`, plus `"restart_required": true` when it is running right now). That is not a limitation being papered over: a running process's argv cannot be changed without re-exec'ing it, so "change `cmd` on a running container" is `restart` by another name. What genuinely *can* change live already does, through its own endpoints — [volumes](#persistent-volumes-issue-88-adr-0183) and [the management address](#setting-the-management-address).

Three groups of fields are refused rather than silently ignored:

- **`name`** — a container's name is its identity; that would be a different container.
- **`sysctls`** — the `400` names `PUT /v1/containers/{name}/sysctls` (above), which checks each entry and applies it live; through here it would be stored unchecked.
- **`restart`, `restart_delay_seconds`, `depends_on`, `follow_rolling`, `follow_rolling_jitter_seconds`** — these feed the definition index, and its one parser lives in the create path. A second parser here would be a parallel implementation of the same validation, which this project does not do. The `400` names the offending field and says to recreate the container; extracting that parser is the follow-up that lifts the restriction.

`cixctl container edit NAME --json='{...}'` is the CLI surface.


## Per-package rolling policy (issue #64)

```
GET    /v1/pkg/policies
PUT    /v1/pkg/policies/gcc      {"policy": "pinned", "version": "6.4.0-5"}
DELETE /v1/pkg/policies/gcc
```

Every omitted-version resolution here — a plain `pkg install`, dependency resolution, `update-all`, a `follow_rolling` image's rebuild, the "available" column — has always used one rule: dpkg-style **highest version wins** ([ADR-0107](../adr/0107-package-image-versioning.md)). That is the right default for a rolling-release platform and stays the default.

It is not always the right answer, and this project has the scar: the Part 201 toolchain work published gcc `4.7.4` and `6.4.0` *after* `16.2.0` already existed. For `gcc` the highest version and the newest published are different recipes, and neither is what an operator walking a bootstrap chain wants installed — they want one specific link of that chain, held.

| Policy | Resolves to |
|---|---|
| `highest` | The highest version (the default; no policy set means this) |
| `newest` | The most recently **published** recipe. A recipe version's file is written exactly once and never touched again (ADR-0107 immutability), so its mtime is a real first-published timestamp rather than an approximation |
| `pinned` | The version named, and nothing bumps it — a real hold. `update-all` and `follow_rolling` resolve to the pinned version, so there is simply never an update to apply |

Two deliberate refusals: a `pinned` policy with no version is a `400` (it would claim to hold something while meaning "highest" — the exact drift a pin exists to prevent), and a pinned version that is not published makes the package unresolvable rather than quietly resolving somewhere else.

The policy is applied in the single function every implicit resolution goes through, so it applies everywhere by construction rather than by each of thirteen call sites remembering to consult it. Policy is operator state, never recipe content: a recipe cannot know which link of a chain a particular box is meant to sit on. `cixctl pkg policy ls|set|clear`.


## Boot console (issue #24)

```
GET /v1/system/boot/console
PUT /v1/system/boot/console   {"consoles": ["tty0", "ttyS0,115200n8"], "extra": "nomodeset"}
```

An installed Cix host boots through `cix-boot.efi`, which reads systemd-boot's loader-entry format ([ADR-0215](../adr/0215-our-own-efi-boot-manager.md)), and every loader entry carried a hardcoded `console=tty0 console=ttyS0`. That is a reasonable default and a poor thing to be stuck with — real hardware sometimes needs a serial console at a particular baud, a framebuffer argument to produce any output at all, or exactly the opposite (`nomodeset`) when the framebuffer is what breaks it. None of it was reachable without reinstalling.

**A change is applied to the loader entries already on the ESP**, not only to entries written by future updates: an operator who cannot see the console is not in a position to wait for the next A/B update. It takes effect at the next boot, and the response says how many entries were rewritten.

**Everything from `root=` onward is preserved byte for byte.** That half of the options line — `root=`, `rw`, `init=` and the daemon's own arguments — decides whether the machine boots at all, and is deliberately not editable here. This is a display setting, not a kernel command line editor: letting the whole string be edited would turn "I want serial output" into a way to make the box unbootable.

Validation refuses rather than escapes. A console is a bare tty name with optional comma-separated options (`ttyS0,115200n8`, never `/dev/ttyS0`); extra parameters are plain kernel arguments; `console=`, `root=` and `init=` are refused inside `extra`, and anything that could split the boot line — whitespace inside a console name, a newline, a quote — is a `400`. The file being written is the one that decides whether this machine comes back.

`GET` reports the configured intent **and** the options line each entry on the ESP currently carries, because those differ on any box whose ESP is not writable from here. On a dev daemon `loader_entries` is empty — a fact, not an error.

`cixctl boot console show|set --console=… --extra="…"` is the CLI surface; the dashboard has a **Boot Console** tab under System > Host.

**The ESP itself is a REST resource (ADR-0202, issue #128)** — and this one exists because of a real failure that was expensive precisely because the state was invisible. A host could not complete an A/B update: `POST /v1/system/update` wrote the new image and staged a correct loader entry, the machine rebooted, and came back running exactly what it had been running. Repeatedly, with no error anywhere. The cause was one line, `default thinc-*`, written at install time under the project's previous name — because **systemd-boot's `default` is a glob PATTERN, not an entry name**, it went on matching six stale entries and outranking the one correctly-staged new one. Nothing could report that, and until this endpoint existed nothing could even read `loader.conf`.

```
GET    /v1/system/esp
PUT    /v1/system/esp                  {"default": "cix-*"}          # partial; timeout too
DELETE /v1/system/esp/entries/cix-a+3.conf
```

The most important field is the one you cannot set: **`selected_entry`** names the entry the boot manager would actually boot, and each entry carries `matches_default`. The daemon computes that rather than leaving an operator to derive it from a glob and a directory listing — which is the step that went wrong. `cixctl esp show` leads with `will boot: <entry>`.

Two refusals, both hard errors rather than warnings, because anyone using this endpoint is by definition not at the console: a `default` matching **zero** existing entries is refused with 409 (it is silent, and strands the host on next boot — the error names what does exist), and the **last remaining** entry for the running slot cannot be deleted, though duplicates of it can, since clearing accumulated duplicates is what removal is for. A `loader.conf` rewrite preserves directives this daemon has no opinion about (`console-mode`, `editor`, …) rather than regenerating the file and silently dropping them.


## DHCP: a self-contained service (ADR-0197, ADR-0386)

```
GET    /v1/dhcp/servers
POST   /v1/dhcp/servers          {"container": "dhcp-1"}
PUT    /v1/dhcp/networks/lab     {"enabled": true, "range_start": "172.30.7.100",
                                  "range_end": "172.30.7.200", "lease_seconds": 3600,
                                  "router": "172.30.7.1", "dns_servers": ["172.30.7.53"],
                                  "servers": ["dhcp-1", "dhcp-2"]}
POST   /v1/dhcp/static           {"mac": "aa:bb:cc:dd:ee:01", "ip": "172.30.7.50", "hostname": "printer"}
GET    /v1/dhcp/leases
```

**Contained is the design constraint.** DHCP registers its own servers, owns its own ranges and reservations, and every endpoint it has lives under `/v1/dhcp`. It reads no other service's registry and nothing DHCP-shaped hangs off another resource — which is what has to be true for a service to be made optional later rather than tangled through everything. That is why a range names its `dns_servers` itself rather than taking them from the DNS service.

**DHCP is served by ISC dhcpd, one server or a failover pair ([ADR-0386](../adr/0386-dhcp-is-served-by-an-isc-dhcpd-failover-pair.md)).** A range's `servers` names one registered server, or two that form a dhcpd failover pair in load-balancing mode: both serve the whole range and share its leases. When one is down, the other renews every lease and, after ten minutes without its peer (`auto-partner-down 600`), hands out the whole pool by itself; a peer coming back from that waits one MCLT (an hour) before serving again, while the survivor keeps serving everything. A restart takes seconds, so it never reaches partner-down. The name that sorts first is the primary; the order given does not matter. cixd never declares partner-down and never speaks dhcpd's control protocol. A server pairs with one partner only, and the two must share a network, which carries their failover channel.

```json
{"servers": [{"container": "dhcp-1", "running": true, "partner": "dhcp-2",
              "failover_state": "normal", "partner_state": "normal"},
             {"container": "dhcp-2", "running": true, "partner": "dhcp-1",
              "failover_state": "normal", "partner_state": "normal"}]}
```

`failover_state` is what the server's own lease file last recorded for itself (`normal`, `communications-interrupted`, `partner-down`, `recover`, `recover-wait`, ...), and `partner_state` what it recorded for its partner.

**A lease is not a DNS record.** A record is durable operator intent — persisted, surviving every server, listed at `/v1/dns/records`. A lease is short-lived state owned by the server that issued it, and mirroring leases into the record store would put two writers in one namespace. `GET /v1/dhcp/leases` reports them from the servers' own lease files: a helper child reads the files whenever one has moved, at most every 15 seconds, since a dhcpd lease file is an append log of no bounded size (ADR-0342), and merges a pair's two records for one address into one. A lease still resolves: cixd writes the current leases' names, and every named reservation, into `/etc/dnsmasq-leases` in each registered DNS server, which dnsmasq reads with `--addn-hosts` and re-reads on reload. A name a record or a container already resolves is left out, as is a client-supplied name that is not one DNS label.

**A range belongs to a network, and one server serves as many networks as you name it on.** DHCP config is keyed by network (`PUT /v1/dhcp/networks/{network}`), and each network owns its own `range_start`/`range_end`, `lease_seconds` (60 seconds to 30 days, 3600 for a new range), `router`, `dns_servers` and `servers`. The `PUT` is a partial update: omitting `router` or `dns_servers` keeps what is set, `"router": ""` or `"0.0.0.0"` removes the router (#592), and `"dns_servers": []` sends none. With no router declared, dhcpd sends none. A server serving a range alone gives that pool no failover peer, even when it is in a pair on another range.

**Every change that alters a server's configuration restarts it.** dhcpd reads `/etc/dhcpd.conf` only at start, and has no reload signal. So a range or reservation change restarts the servers whose own rendered file changed, through the same rolling-restart timer a rolling image update uses, and a pair's `roll_group` keeps its two members from restarting together ([ADR-0385](../adr/0385-a-roll-group-restarts-one-member-at-a-time.md)). Measured on 192.168.15.95: a member restarted with its lease file kept is back in failover `normal` within a second.

**A reservation is a fixed address outside every pool.** dhcpd gives a `fixed-address` host its address without a lease, so a reservation inside a range's pool, or a range covering a reservation, is a `400`. A reservation appears in the configuration of every server serving a pool on its network, as `host r-<mac> { ... }`.

Everything that could not serve is refused at the point of asking: a range outside the network's own subnet, a range covering the network's own address, a range that runs backwards, a lease time outside 60s–30d, no servers named, more than two, a server that is not registered, a server that cannot hear the network (not attached, and no relay to reach it), a pair whose members share no network, a server paired with a different partner on another range, or a range covering a reservation. Two reservations for one address is a `409`. MACs and hostnames are refused, never sanitised. Unregistering a server drops it from every range that named it, and disables any range left with no servers.

### Relays: serving a network the servers are not on (ADR-0383)

```
POST   /v1/dhcp/relays             {"container": "cr-1", "service": "dhcp-relay"}
PUT    /v1/dhcp/networks/remote-access
                                   {"enabled": true, "range_start": "192.168.152.100",
                                    "range_end": "192.168.152.200", "router": "192.168.152.254",
                                    "servers": ["dhcp-1", "dhcp-2"], "relays": ["cr-1", "cr-2"]}
```

A **relay** is a container attached to a network that carries its DHCP requests to servers that are not on it — the cores relaying `access` and `remote-access`, which the DHCP servers have no interface on. It runs dnsmasq in relay-only mode from `/etc/dnsmasq-relay.conf`, which Cix renders from DHCP's own state:

```
port=0
dhcp-relay=192.168.152.253,192.168.150.111,services
dhcp-relay=192.168.152.253,192.168.150.112,services
interface=remote-access
```

Each line relays from the relay's address on the relayed network (which becomes `giaddr`, how the server picks the subnet and where it replies) to one server's address on a network the two share, accepting replies on that shared interface, so a pair is two lines. `interface=` names only the relayed networks, so a core never acts on broadcasts from another (a LAN with its own DHCP server); replies are matched before that check, so they still arrive. A server declares every range's subnet with its netmask, and its own networks with no pool, since dhcpd listens only on an interface whose subnet is declared.

**A change restarts the relay service, never its container.** The cores also run bird and keepalived. Cix rewrites the file only when it differs from the one in the container, then asks that container's cix-init to restart the service named at registration (`service`, default `dhcp-relay`). The file is staged at create too, so a container restart starts with it, and it is re-rendered when a server or relay comes, goes or changes address, since it names their addresses.

Refused at the point of asking: a relay that is not registered or not on the range's network; a server not on the network that a named relay shares no network with, or that has no route back to the relay's address there (a connected network, a static route or a default route covering it, including the one the runtime adds via the first network's address); relays on a range whose servers are all attached, since a relay would only repeat what they hear. A container is a server or a relay, never both (`409`): on a shared interface dnsmasq's relay function wins. Unregistering a relay drops it from every range that named it, and a range left unable to reach a server is disabled.

The relay container declares the service: `/usr/sbin/dnsmasq -k -u root --pid-file= --conf-file=/etc/dnsmasq-relay.conf`, with `on_exit: restart`, so a bad relay never takes the container's other services down with it.

### Setting up a serving container

A server runs the `isc-dhcp` package's dhcpd against two well-known paths:

```
/usr/sbin/dhcpd -f -cf /etc/dhcpd.conf -lf /var/lib/dhcp/dhcpd.leases --no-pid
```

Mount a volume at `/var/lib/dhcp` (`"volumes": [{"name": "dhcp-1-state", "path": "/var/lib/dhcp"}]`), so the leases and the failover state survive a restart and a recreate. Then `POST /v1/dhcp/servers`. dhcpd will not start until it is registered — it has no configuration, and it refuses to start without a lease file; a container that is defined but down is accepted, and starts with both at its next start (a running one is restarted). Every start stages the **rendered** `/etc/dhcpd.conf` before dhcpd runs, and creates an empty `dhcpd.leases` on the volume when there is none; Cix never writes that file otherwise. Give a pair a common `roll_group`. Deleting a server's container keeps its registration and its place in ranges, so a member recreated from its deployment rejoins its pair; only `DELETE /v1/dhcp/servers/{container}` ends it, and the same holds for relays.

> **Enabling DHCP on a network that reaches a real LAN will answer requests from machines that are not this platform's.** A home or office LAN almost certainly already has a DHCP server, and a second one is not a redundant pair — it is two servers with separate lease databases handing out overlapping addresses. Nothing here prevents it, because nothing here can tell a lab bridge from an uplinked one. Use an isolated network unless you own the LAN's addressing.

`cixctl dhcp server ls|add|rm`, `cixctl dhcp relay ls|add|rm`, `cixctl dhcp enable --network=… --range=… --server=… [--server=…] [--relay=…] [--dns=…]`, `cixctl dhcp static add|rm`, `cixctl dhcp show|leases` is the CLI surface; the dashboard has DHCP under Services (Servers / Relays / Ranges / Reservations / Leases), with each network's own page showing the leases on it.

## Samepage merging: KSM (issue #50)

```
GET /v1/system/ksm
PUT /v1/system/ksm
```

KSM scans anonymous memory and collapses identical pages onto one physical copy. It earns its place here for a specific reason: containers on this platform are overwhelmingly built from the **same image**, so identical pages across them are the ordinary case rather than a lucky one.

**The container half exists now (#260).** A container opts in with `"ksm": true` on `POST /v1/containers`, or `cixctl container run --ksm`. The daemon applies it with `prctl(PR_SET_MEMORY_MERGE)` in the container's own process just before exec, which covers memory the payload has not allocated yet and is inherited by anything it forks — the payload is an arbitrary program with no call sites this daemon could add a `madvise()` to. Off unless asked for, because merging is not free: a container whose memory is genuinely unique pays the scanner's comparison cost for no return. A failure to apply is reported in the container's log and does **not** stop the container, since merging is an optimisation and refusing to start would trade a working container for it.

The two halves are independent and both are needed: opting a container in while the scanner is off does nothing, and running the scanner with nothing opted in does nothing. KSM merges nothing that has not volunteered, so the scanner costs CPU and saves nothing until a container opts in. That is exactly why it defaults to **off**, the opposite of zswap, which costs nothing until the box is already swapping.

Same intent-versus-reality split as zswap: what was asked for and what the kernel reports are separate fields, because a page that only echoed its own input could never show a kernel that ignored it. `kernel_run` has **three** values rather than two — `0` stopped, `1` running, `2` unmerging — so a host someone left mid-unmerge by hand is visible instead of being flattened into a boolean.

`pages_sharing` is the number that decides whether this is worth its CPU: it counts pages actually eliminated. If it stays near zero, the scanner is running for nothing.

`pages_to_scan` must be 1–10000 and `sleep_millisecs` 1–60000. Zero is refused for both deliberately — `pages_to_scan: 0` stops the scanner while still reporting as running, a state an operator can reach by accident and never diagnose.

Requires `CONFIG_KSM`, which this platform's kernel gained in 6.18.40-23 along with `CONFIG_ADVISE_SYSCALLS` — without the latter `madvise(2)` itself returns `ENOSYS`, so KSM's per-region opt-in could never have been used.

## Compressed swap cache: zswap (issue #51)

```
GET /v1/system/zswap
PUT /v1/system/zswap   {"enabled": true, "max_pool_percent": 20, "compressor": "lzo"}
```

zswap compresses pages in RAM before they would otherwise be written to the real swap device — memory pressure costs CPU instead of disk I/O. It is here because of a specific incident, not as a general nicety: 192.168.15.95 went fully unresponsive during a heavy `-j6` gcc bootstrap that drove it into swap thrashing, on a disk that had already produced two kernel Oopses in the page-cache/writeback path that same session. zswap does not fix a bug in that path; it reduces how often that path is entered at all.

```json
{"supported": true, "enabled": true, "max_pool_percent": 20, "compressor": "lzo",
 "kernel": {"enabled": true, "max_pool_percent": 20, "compressor": "lzo"},
 "available_compressors": ["lzo", "lz4", "zstd", "deflate"]}
```

**Configured intent and kernel state are reported separately, and the interesting case is when they differ.** The kernel silently ignores a parameter it cannot honour, so an endpoint that echoed back its own input would report success for a setting that never took. `kernel.*` is read back from `/sys/module/zswap/parameters`; when `kernel.enabled` disagrees with `enabled`, that is the whole story.

**`available_compressors` comes from `/proc/crypto`** — what this kernel was actually built with. It is what decides whether the `compressor` knob means anything at all, and it is why a compressor this kernel lacks is a `409` rather than a write the kernel would quietly drop. An empty list means no zswap at all (`supported: false`).

**On by default**, unlike the swap file itself, which is opt-in because it consumes real disk. zswap consumes nothing until the box is already swapping, and at that point there is no reading of "off by default" that helps the operator whose box is thrashing. The kernel's own `CONFIG_ZSWAP_DEFAULT_ON` is deliberately **not** set: whether zswap is on is a setting this platform owns, and a kernel that also decided it at boot would be a second source of truth for one fact.

Validation happens before the write, never after. An out-of-range percentage or a compressor name that is not a plain algorithm name is a `400` — the string goes into a sysfs file, so it is refused rather than escaped. And if the kernel refuses the settings, the previous ones are restored and **nothing is persisted**: a config file describing a state the machine is not in is worse than the failure it was recording.

`cixctl zswap show|set [--enabled=true|false] [--max-pool-percent=N] [--compressor=NAME]` is the CLI surface; the dashboard has it under System > Host > Swap, below the swap file itself.

## Wireless regulatory domain (ADR-0354)

```
GET /v1/system/wireless
PUT /v1/system/wireless   {"country": "GB"}
```

The country decides which channels a radio may use and whether it may start transmitting on them, which an access point must do. The kernel holds **one domain for the whole host** and accepts it only from the initial user namespace, so a container's hostapd is refused (`Failed to set country code`, #355) and the daemon sets it instead. There is no per-radio or per-interface field because the kernel has nothing of the kind to set: its request takes a country and nothing else.

```json
{"country": "GB", "apply_error": null,
 "kernel": {"country": "GB"},
 "radios": []}
```

**The configured country and the kernel's are reported apart.** The kernel applies a country asynchronously and drops one its regulatory database lacks, so `kernel.country` is read back rather than echoed, and a disagreement means the setting did not take. A refusal (for example `Operation not permitted` from a daemon that is not in the initial user namespace) is `apply_error`, and the setting is kept.

**`radios` lists only a radio that runs under a domain of its own**: `driver` when its driver hinted one from its hardware (the kernel combines it with the host's), `self-managed` when the driver ignores the host's. Every radio not listed, a container's included, runs under the host's domain. The list comes from the kernel's regulatory dump, which covers every radio whatever network namespace it is in, so a radio a container holds is listed too, with `phy` null because its name lives in that namespace. A radio is reported, never configured.

The daemon sends the country at start, before the kmod sweep and before any container starts, so a radio and an access point find it in place. An access point already running keeps the channels it computed when it started; restart it after a change. A recipe for an access point carries no `country_code`.

`cixctl wireless show|set --country=CC|null` is the CLI surface; the dashboard has it under Devices > Wireless. The configuration document (`GET`/`POST /v1/config`) carries it as the `wireless` section, with `apply_error`, `kernel` and `radios` observed; a document carrying the country the host already has sends nothing to the kernel.

## Kernel line (issue #65)

```
GET  /v1/system/kernel-policy
PUT  /v1/system/kernel-policy          {"channel": "longterm"}
POST /v1/system/kernel-policy/refresh
```

The platform used to make one judgment call on every operator's behalf: a single pinned kernel version in the recipe, with nothing anywhere expressing which *line* it belonged to or how far behind that line it had drifted. Both facts matter, and neither was anywhere. A cautious box wants `longterm`; an aggressive one wants `stable` or `mainline`; that is operator state, exactly like the per-package policy [#64](#per-package-rolling-policy-issue-64) introduced.

**The channels are kernel.org's own monikers**, resolved from kernel.org's own `releases.json`. There is no copy of that data in this repo, deliberately: a mirror of a fact that changes weekly without anyone here noticing would be a second source of truth by construction.

```json
{"channel": "longterm", "running_version": "6.18.40", "running_series": "6.18",
 "resolved_version": "6.18.46",
 "resolved_source_url": "https://cdn.kernel.org/pub/linux/kernel/v6.x/linux-6.18.46.tar.xz",
 "behind": true, "running_series_maintained": true,
 "newest_longterm": "6.18.46", "newest_longterm_series": "6.18",
 "releases_fetched_at": 1787496132, "refreshing": false, "last_refresh_error": null}
```

**Three states, not two.** `resolved_version` and `behind` are `null` until a refresh has succeeded, and `null` on the `pinned` channel, which proposes no version at all. A box that has never asked is not a box that is up to date, and reporting `behind: false` for it would be the one wrong answer that reads as reassuring.

**`longterm` resolves within the line you are already on.** kernel.org lists six longterm lines at once (6.18, 6.12, 6.6, 6.1, 5.15, 5.10), so the moniker alone does not name a version. Resolving it to whichever is newest would silently propose a cross-major jump to a box deliberately sitting on an older longterm line. It falls back to the newest only once kernel.org stops listing your line — `running_series_maintained` tells you which of those happened, and `newest_longterm` reports the newest line either way, so both facts are visible rather than one hidden behind the other.

**`running_version` comes from `uname()`, not from the recipe pin.** The pin says what was last built; the running kernel says what actually booted, and after a failed A/B update those are not the same fact.

**Selecting a channel never moves the pin and never fetches anything.** It changes what is *reported*. `POST .../refresh` is the only thing that reaches the network, and it returns `202` immediately: the fetch is a forked `curl` watched by a pidfd, never a blocking call inside the event loop — a host with no upstream resolvers set (see [`/system/resolv`](#the-hosts-own-outbound-dns-resolver-adr-0076)) would otherwise stall the whole control plane behind a DNS timeout, which is precisely the class of wedge the [stall watchdog](#control-plane-stalls-issue-100) exists to catch. A failed fetch keeps the previous answer and says why in `last_refresh_error`.

The fetched file is cached on disk, so a box that has resolved once still answers "how far behind am I" after a restart with no network at all.

`cixctl kernel-policy show|set --channel=…|refresh` is the CLI surface; the dashboard has a **Kernel Line** tab under System > Host.


## Control-plane stalls (issue #100)

```
GET /v1/system/stalls
```

```json
{"stalls": [
   {"ts": 1787476574, "event": "recovered", "seconds": 10, "state": "S", "wchan": "do_epoll_wait", "activity": ""},
   {"ts": 1787476569, "event": "stall", "seconds": 5, "state": "T", "wchan": "do_signal_stop", "activity": "POST /v1/system/update"}
 ],
 "threshold_seconds": 5,
 "loop": {"worst_pass_ms": 3120, "last_pass_ms": 1, "slow_passes": 47,
          "slow_pass_threshold_ms": 750, "worst_pass_activity": "",
           "service_probe_armed": true, "service_probes_sent": 412, "service_last_ok_seconds_ago": 2},
 "store": {"path": "/config/state/control_plane_stalls.jsonl", "exists": true,
           "dev": 65028, "inode": 22, "size_bytes": 197904, "first_nul_offset": -1}}
```

**Three different questions, because a daemon can fail all three ways separately.** `stall`/`recovered` answer *is the loop turning* — a heartbeat the loop bumps each pass, watched by a forked child. `slow-pass` answers *how long does one turn take*, which is the latency floor every waiting client is subject to. `service-stall`/`service-recovered` answer the one that actually matters to a client — *is it answering* — and it exists because a daemon satisfied the first two while serving nobody: it kept accepting connections and replying to none, so the heartbeat stayed fresh and every pass looked fast ([#247](https://git.home.arpa/itdlabs/cix/issues/247)). That state left no record anywhere and needed a physical reset.

The service check is deliberately not another inference from shared memory. The watchdog is a separate process that cannot be wedged by the one it watches, so it simply **asks**: a plain-HTTP `GET /v1/health` every few seconds with a short timeout, and two consecutive unanswered probes are recorded. Nothing about the daemon's own bookkeeping can make that answer wrong, which is the point — every other signal here is the daemon's opinion of itself.

The daemon is a single-threaded event loop, and on an installed host it is the only way in — no SSH, no shell ([ADR-0034](../adr/0034-console-login-via-supervised-cixctl.md)). It has been observed accepting TCP while answering nothing for minutes, then recovering on its own, with **nothing in the log store from inside the window**. That silence is structural rather than an oversight: the loop that would record "I am stuck" is the one that is stuck, so a wedge's only trace is its own absence and nothing about it can be analysed afterwards.

**These records are written by a separate process**, forked at startup, so they exist precisely when the daemon cannot write anything. That also buys something a signal handler could never do safely: the watchdog reads `/proc/<pid>/wchan` — the kernel function the daemon is sleeping in — which is the single most useful fact about a wedge and is unavailable from inside it. `state` is the process state (`D` is uninterruptible sleep, the kind that cannot even be killed); `activity` is the request being served when the loop went quiet, so a stall names the thing that did not come back.

A stall is five seconds without the loop completing an iteration. The loop wakes at least once a second on its own, so an idle daemon is never mistaken for a stalled one — and a legitimate slow synchronous operation crossing the threshold is not a false positive, it is exactly the thing worth knowing about.

**`loop` answers the other question, and it is the one that was missing (issue #229).** The records above say when the loop *stopped*. A daemon can be entirely unusable without ever stopping: on 2026-09-01 a publish went unanswered for **247 seconds** while this store recorded nothing at all — correctly, by its own definitions. The loop never went quiet, and no single request was in flight for long; it simply spent seconds of *every pass* starting a rebuild, with every other client waiting to be accepted. Alive by the only measure it had, and unusable by every other.

So each pass is now timed, counting work and excluding the epoll wait, because that duration is the latency floor every waiting client is subject to. `worst_pass_ms` is the worst single pass since boot, `slow_passes` counts those over `slow_pass_threshold_ms`, and a rising count on an otherwise quiet box means the daemon is spending itself on something. `worst_pass_activity` names the request in flight at the time — **empty is informative rather than missing**: it means the loop was busy with work no client asked for, which is precisely the case that used to be invisible. A `slow-pass` record is also appended (rate-limited) so the trail survives a reset, kept as a distinct event from `stall` because "what is it blocked on" and "what is it spending itself on" are different questions.

**`store` says which file you are actually reading (issue #229).** The watchdog logs its own path, dev, inode and size to `/dev/kmsg` after every append; the reader reported none of that, and that asymmetry cost a real investigation. Measured on the reference host: the writer logged `stored to /config/state/control_plane_stalls.jsonl (dev 65028 ino 22 size 196970)` three minutes before a `GET /system/stalls` whose newest record was **four days old** — and whose records contained none of the `slow-pass`, `service-stall` or `service-recovered` events the writer had been emitting for days. A file holding none of those stopped being appended to before they existed, so the two sides were not looking at the same bytes. With only one side instrumented, "a different file" and "the same file the reader cannot show" were indistinguishable from the API. They are deliberately the same three facts in the same order, so the two can be compared by eye.

**A NUL byte used to hide every record after it, and `first_nul_offset` is why that is now visible.** The reader split the file with `strtok()`, which treats the buffer as a C string — so the first zero byte ended the scan permanently and silently, and the report froze at one timestamp while the file went on growing. That is what was actually wrong: measured on the reference host, `store` reported the **same `dev` and `inode` the writer was appending to**, with a rising `size_bytes`, while the newest record returned stayed four days old. Not a different file — the same one, read through a C-string function.

The scan is bounded by length now and a NUL ends a line the same way a newline does, so nothing after the damage is lost. A zero run is the expected damage rather than an exotic one: this file is appended to by a watchdog whose entire purpose is to be running when the machine is about to be reset by hand, and a reset mid-append leaves the size updated with the block still zeroes. The one file that must survive a hard reset is the one most likely to carry a zero tail from it. Surviving that is not the same as reporting it, so `first_nul_offset` says where it happened; `-1` means the file is clean.

Records are appended to `<data-dir>/state/control_plane_stalls.jsonl` and survive the daemon, a restart and a reboot: a wedge is usually followed by one of those, and a diagnostic that dies with what it was diagnosing is not a diagnostic. `cixctl stalls` prints them; the dashboard has a **Stalls** tab under System > Monitoring.


### Volume ownership (issue #102)

```
POST /v1/volumes              {"name": "home", "owner_uid": 10000, "owner_gid": 10000}
PUT  /v1/volumes/home/owner   {"uid": 10000, "gid": 10000, "recursive": false}
PUT  /v1/volumes/home/owner   {"uid": null, "gid": null}     # hand it back to root
```

A volume is a directory this daemon creates as **root**, and until now nothing could change that — so a workload that does not run as root could not write to its own volume. That was found the plain way: an operator logged into the jump box and their home directory, which is a volume, belonged to root.

`pam_mkhomedir` does not save you here, and it is worth knowing why: it creates a home that does *not* exist, and does nothing at all to one that does. Any directory the daemon has already put inside a volume — staged files, a restored backup, a migration — is there before the first login, and stays root's.

- **Both ids together.** `owner_uid` without `owner_gid` is a `400`: a volume owned by one user and an unrelated group is almost always a typo. On the `PUT`, pass the value a field already has to leave it alone.
- **`recursive` defaults to false**, and is the caller's explicit choice. A volume that has been in use holds files whose ownership someone may have set deliberately, and rewriting all of them because the top-level owner changed is a quiet kind of data loss.
- **Null uid and gid hands it back to root**, and really `chown`s it there rather than leaving whoever owned it last still owning it. One null beside a number is a `400`, never read as uid or gid 0.
- **`owner_uid` is null, not 0, when nobody has said.** 0 is a real uid, and a field that cannot tell "deliberately root" from "unsaid" is one that gets read wrong eventually.
- The ids are the numeric ones **the container sees**, which for every container without a user namespace are the host's own ids too.

For an `ldap_client` container the right ids are already known — `GET /v1/ldap/users` reports each account's `uidnumber` and `primarygroup` — so giving a user their home is one call rather than a `chown` through an exec.

`cixctl volume create --name=home --owner-uid=10000 --owner-gid=10000`, `cixctl volume owner home --uid=10000 --gid=10000 [--recursive]`, `cixctl volume owner home --root`; the dashboard has the same controls on the volume's own page.


## Capability restriction (issue #29)

A container created with `"userns": false` runs its process as real root; a user namespace is the default (`daemon-config`'s `userns_default`, on for a fresh install, ADR-0207). For every container `cixd` also closes the single most severe consequence of real root directly: right before a container's `cmd` is `execve()`'d, its capability bounding set is permanently trimmed to a small default-safe list via `prctl(PR_CAPBSET_DROP, ...)` (see `src/container_caps.c` for the exact list and the reasoning behind each entry). `CAP_SYS_MODULE` is the headline case — kernel modules aren't namespaced, so an untrimmed container could otherwise call `init_module()` directly and compromise the host kernel with no exploit required at all. `CAP_SYS_ADMIN`, `CAP_SYS_PTRACE`, `CAP_SYS_RAWIO`, `CAP_SYS_BOOT`, `CAP_BPF`, and a dozen others narrower still are dropped the same way. `CAP_NET_ADMIN`/`CAP_NET_RAW`/`CAP_SETUID`/`CAP_SETGID` stay by default — confirmed, real, in-use needs on this project's own containers today (e.g. `jumpbox1`'s `sshd`).

```
POST /v1/containers
{
  "name": "ntp-1",
  "image": "chrony",
  "services": [{"name": "chronyd", "cmd": ["/usr/sbin/chronyd", "-d", "-f", "/etc/chrony.conf"]}],
  "cap_add": ["CAP_SYS_TIME"]
}
```

- `cap_add` is optional: 0–8 capability name strings (e.g. `"CAP_SYS_TIME"`), each an explicit exception to the default deny-list above — chrony's own `clock_settime()` call is the confirmed real case. Only a name that's actually on the default deny-list is meaningful; an unrecognized name is a `400`.
- Because the drop happens on the bounding set (not just the current process's own effective/permitted sets), it persists through every exec a container's process tree ever makes afterward — a shell script execing a further binary can't reclaim a dropped capability, regardless of how many levels deep.
- `GET /containers`/`GET /containers/{name}` echo back whatever `cap_add` the container was actually created with (empty means the fixed default list applies with no exceptions).
- Set once at creation; not modifiable on an already-running container, same as `interfaces`.

## Container DNS resolution (ADR-0143)

```
POST /v1/containers
{
  "name": "app1",
  "image": "base",
  "services": [{"name": "myapp", "cmd": ["/usr/bin/myapp"]}],
  "dns_servers": ["192.168.15.101", "192.168.15.102"]
}
```

`dns_servers` is optional, and omitting it is not the same as sending `[]` — see below. 0–3 IPv4 addresses (matches glibc's own `resolv.conf` `MAXNS`, the same `RESOLV_MAX_NAMESERVERS` constant `PUT /system/resolv` already enforces for the *host's* own resolver). When given, staged as a real `/etc/resolv.conf` (`nameserver a.b.c.d` per line) directly into the container's own rootfs before its process ever `execve()`s — the exact same pre-clone3 staging mechanism `files` above already uses, just a dedicated field so an operator doesn't have to hand-construct resolv.conf syntax themselves. `400` if the request also supplies a `files` entry whose `path` is `/etc/resolv.conf` — an unresolvable ambiguity, surfaced loudly rather than one silently overwriting the other. Echoed back on every `GET /containers`/`GET /containers/{name}` response (id-only, like `files`), and survives `restart: "always"`'s own replay mechanism the same way every other creation-time field does.

**Omitting it is a request for the default, and an explicit `[]` is the only way to ask for none** ([ADR-0295](../adr/0295-a-container-in-the-directory-can-read-it.md), [#451](https://git.home.arpa/itdlabs/cix/issues/451)). A container that names no `dns_servers` is given the registered DNS server containers (`dns server register --container=NAME`, see below) that share a network with it, in registration order, up to 3 — so a container attached to `services` on a box running `dns-1` and `dns-2` there gets both, with no operator action.

Three things get no default, each for its own reason:

- **An explicit `dns_servers: []`** — an operator saying "no resolver", which stays sayable.
- **An operator-supplied `files` entry for `/etc/resolv.conf`** — the same question, already answered by hand. (Combining that with an *explicit* `dns_servers` is still the `400` above; supplying only the file is not.)
- **A container that is itself a DNS server.** A resolver's upstream is `PUT /v1/dns/forwarders`, not its own `/etc/resolv.conf`; staging one would be a second, conflicting answer to where that resolver sends queries.

**The default is read from each server's persisted definition, never from the running registry**, and that is the load-bearing part of the design rather than an implementation detail. Autostart runs in `depends_on` order, so among containers that declare no dependencies the order is arbitrary — a registry-backed lookup would find `dns-1` on the boots where it happened to start first and nothing on the others, which makes the original symptom intermittent instead of fixing it. Reading the definition gives the same answer on every boot and on every replay, including while the DNS server is stopped.

Two consequences worth knowing. A registered server whose definition gives it no explicit `ip` on the shared network **contributes nothing** — an auto-allocated resolver address is not stable across boots, so a `resolv.conf` pinned to a previous allocation would be confidently wrong rather than honestly absent; that case is logged naming the server, and the fix is one explicit `ip` in its definition. And because the default is recomputed on every replay while the stored request body keeps no `dns_servers`, **registering a DNS server later reaches containers created before it existed**, on their next start.

Earlier behaviour, for anyone reading an older host: ADR-0143 made this field deliberately explicit, on `PUT /system/resolv`'s no-auto-discovery precedent (ADR-0076). That was coherent for an arbitrary container and incoherent for one the platform publishes in its own DNS — `jump` carried `dns_register: true`, so its name resolved for everyone else while it had no `/etc/resolv.conf` at all. ADR-0295 reverses that one decision; the field, its `400`, and its staging mechanism are unchanged.

Before this field existed, a container had no DNS resolution capability from Cix at all — not even the host's own outbound resolver config was ever propagated into a container's namespace. A container that needs DNS and shares no network with a registered DNS server still has none unless its own image bakes one in, or `dns_servers` names one.

## Package manager: source-based, asynchronous installs

A package manager built from scratch: recipes are CBS recipes in CPDL (`build.cbs`, [ADR-0305](../adr/0305-a-recipes-format-is-its-filename.md)), builds happen inside this project's own container runtime, and the daemon **never executes a recipe on the host** — it reads what a recipe declares (name, version and release, sources and their `sha256`, runtime and build requirements, `metadata { }`) from `cbs explain --json`, and the recipe's phases only ever run inside the isolated, network-less build container. Shell recipes do not exist ([ADR-0329](../adr/0329-shell-recipes-and-tar-gz-artifacts-do-not-exist.md)). See [`docs/guides/writing-recipes.md`](../guides/writing-recipes.md) for the full recipe-authoring contract.

**Every install targets one image**, producing a new version of it at `/var/lib/cix/rebuildable/images/{image}/{version}/rootfs` (ADR-0141, ADR-0107) — `"base"` by default (any container created with `"image": "base"` gets everything installed there, no separate host/container package paths to keep in sync), or an explicit other one (see [Per-image installs](#per-image-installs) below) for software that shouldn't be part of every container's baseline.

**Installs are asynchronous.** The daemon is single-threaded and non-blocking; a network fetch or a real compile can take anywhere from seconds to minutes, so `POST /v1/pkg/install` returns immediately (`202`) and the actual work happens in the background — poll `GET /v1/pkg/{name}` for progress. **Fetching happens on the host** (a `curl` subprocess — this project's networking plane has no outbound NAT, so a build container has no network access at all, a stronger isolation boundary for untrusted build scripts, not a limitation worked around).

**Publishing a recipe commits this host to work, and now says so (`GET /v1/pkg/rebuilds`, issue #236).** A publish is documented and implemented as a metadata write. It is not only that: it queues an image rebuild for **every image whose manifest tracks that package as `rolling`** — and nothing anywhere reported that. Not the request, not the response, not any endpoint. So a publish silently started real work, and a handful in sequence made the box unusable for reasons nothing named.

```
GET /v1/pkg/rebuilds
{"queued": ["toolchain", "cix-builder"], "depth": 2, "capacity": 32}
```

`cixctl pkg rebuilds` renders it. The queue is **in memory and deliberately not persisted**: a rebuild is re-derivable from the manifests at any time, so a restart drops pending work rather than resuming a stale intention — which also makes a restart a legitimate way to abandon a queue doing more than you want. `depth == capacity` means further rebuilds are being discarded rather than the queue growing without limit. Publishing also logs what it queued, by name, so the consequence is visible in `GET /v1/system/logs` at the moment it happens and not only as a pending count afterwards.

**A build in flight reports when it started and how long it has been going (#423).** `run_started_at` is Unix epoch seconds for the whole job, fetching included; `build_started_at` is the same for compilation, which is `null` for a run still fetching — and a run that never gets past fetching is among the most interesting, so the two are deliberately separate. `run_seconds` is that span computed by the daemon.

Both forms exist on purpose. The absolute timestamp is what renders a real start time, which a relative figure cannot; the server-computed elapsed is what a counter should tick from, because differencing an absolute daemon timestamp against the *client's* clock turns any skew between them into a wrong elapsed time from the first frame — the same reason `last_output_seconds_ago` is relative. All three are `null` unless a run is open, so a finished entry never reports the start time of a job that is over.

Before this, a build reported that its output was 60 seconds old but not that it was in its fortieth minute. Both clocks already existed on the entry — ADR-0272's own run clock and the stall detector's build clock — and neither was ever reported.

**And which stage it is in, for how long (#424).** `current_stage` names the stage now in flight: `fetch`, `build` or `install`, and `fetch` throughout a cache hit, whose build container builds nothing. `stage_started_at` is when that stage began and `stage_seconds` the daemon-computed span, for the same no-skew reason as `run_seconds`; `install_started_at` is the install stage's own clock. All four are `null` when no run is open. Both clocks are cleared when a run opens: an entry is reused across runs, and an upgrade used to report the previous run's `build_started_at` while it was still fetching.

**And which phase of the build, and what failed in it (#388, #489, [ADR-0275](../adr/0275-a-stage-has-phases.md)).** A CPDL build runs its recipe's phases in order, and cixd reads them from cbs's own build event stream: `cbs build ... --events human --events-file /build/cbs-events.jsonl` (cbs v0.1.107), where the operator's log keeps the human reporter and the file carries one JSON record per event, read host-side from the build container's rootfs as output arrives and at least every 2 seconds while the build runs. While a build runs, `current_phase` names the phase it is in and `phases` is the plan: all six phases of the closed vocabulary (`prepare configure build check install finalize`), each `{phase, status, duration_ms}`, with `not-implemented` for a phase the recipe does not declare and `null` for one still to come or running. When the build fails, `phase` names the phase that failed and `failed_command` the command it failed in, `{command, log_path, message, exit_status, signal}`; both are reported only beside `stage: build`, because `phase: install` alone would read as the install stage. `finalize` has no event of its own: it is what cbs does after the recipe's last phase (the finalize command, pruning, writing the artifact), and it is the failed phase when every recipe phase ended well and the build did not. `exit_status` is the command's own exit code, or -1 when it did not exit, and `signal` is what killed it, or 0, both from cbs's `command-end` event since cbs v0.1.118 (cix#666): 9 under a memory-limited build is usually the out-of-memory kill. Both are `null` when the engine did not report them, and on a run; `log_path` is inside the build container and readable only while a kept container exists. A finished build's plan and outcome are on its run (`GET /pipeline/runs`), which reports `phases`, `phase` and `failed_command` too, all `null` for a run that built nothing.

**A build or a fetch can be stopped, and only by a person asking (`POST /v1/pkg/cancel`, issues #213 and #239).** A build that will never finish — one whose own `configure` is waiting on stdin, which is exactly how `perl` hung — otherwise holds its chain slot until the daemon restarts, because nothing else can stop it. `GET /v1/pkg` has reported `last_output_seconds_ago` since issue #58; this is the verb that acts on it. **A stuck fetch counts, and used to not.** Cancel accepted a fetching entry, set the flag and stopped there, on the reasoning that a fetch is a subprocess rather than a container so there was nothing to kill — leaving the flag to whichever completion path ran next. If the fetch never completes, none ever runs: a fetch retrying an unreachable upstream held its chain slot indefinitely, every later install was refused `409`, and cancel returned `200` having changed nothing. The fetch child is now killed, which drives the ordinary completion path that honours the flag. **A build whose container has already vanished is the same shape from the other side (#339):** cancel used to set the flag and hand back a build-container name that no longer resolved in the registry — so neither the "stop the running container" nor the "already-exited, drive completion" path ran, and cancel returned `200` while the slot stayed held, recoverable only by a reboot. It now drives the completion directly in that case too; `pkg_build_container_chain_index()` derives the slot from the container's own name suffix, so the release does not depend on the registry still knowing the container, and `cancel_requested` makes the completion record it as `cancelled` and free the slot.

Deliberately **not** an automatic timeout on silence. "No output for N minutes" does not mean "hung": `gcc`'s own bootstrap goes quiet for long stretches and a large link produces nothing for minutes at a time. A threshold tight enough to catch a real hang eventually kills a legitimate build, mid-way through, on nobody's schedule — and the asymmetry decides it, because failing to kill a hung build costs a slot while killing a live one costs the whole build. A person looking at an hour of silence can tell `gcc` linking from `perl` waiting on stdin; a threshold cannot.

The cancelled entry records `failure_kind` **`cancelled`**, which is not `build`: a build an operator stopped did not fail on its own merits, and a reader who cannot tell those apart goes looking for a defect that is not there (the same reasoning issue #101 used to make the kind a required parameter rather than something inferred from the message). A cancelled **upgrade** leaves the package installed at the version it already had, exactly as any other failed upgrade does. Cancelling something with no build in flight is refused with `409` rather than half-acted on, so a cancel racing a build that has just finished cannot mark a completed install as cancelled.

**Up to `max_concurrent_jobs` install/hostbuild jobs may genuinely run at once (ADR-0157), default 10** — each its own independent chain, its own build container, its own captured output; a `POST /pkg/install`/`POST /pkg/hostbuild` while every chain slot is already busy gets `409`, same as before this existed (v1 was hardcoded to exactly one). `GET`/`PUT /v1/system/pkg-build-config` (`max_concurrent_jobs`, range 1-10 — 10 is also the daemon's own hard compile-time ceiling, not just this config's default) show/set the real ceiling; lowering it never disrupts jobs already in flight, only future ones. `GET /v1/pkg/build/log`'s own `?name=&image=` query params (below) exist specifically because more than one build can now be live-tailed at once.

**Every build's own sandbox is now cgroup-limited (ADR-0165), not just its job-count slot** — found missing the hard way: a burst of concurrent installs with no per-build resource ceiling hung a real production `cixd` entirely (TCP still accepted connections, no HTTP request ever completed again). `memory_max` (bytes, default 2GiB) and `cpu_max` (raw cgroup v2 `cpu.max` syntax, default `"100000 100000"` — one full CPU's worth) are the same `PUT /v1/system/pkg-build-config` resource, applied to the one parent cgroup every `__pkgbuild-N` container lives under (`cix-workload/cix-pkgbuild`), so they are the aggregate budget of all builds together rather than a per-build limit (issue #85), via the identical mechanism a regular container's own `memory_max`/`cpu_max` fields already use — not a second implementation. 0/null means unlimited for either field, a deliberate opt-out for a box that genuinely has spare capacity to give, not a validation error.

**A build runs in an environment composed from its recipe's declared build tools** ([ADR-0199](../adr/0199-recipes-declare-their-build-tools.md)): the packages named in `requires { build { … } }`, plus the `cbs` engine and the C library, which are always added, laid out from each package's recorded file list as an ordinary image named `__buildenv-<hash>` for the hash of that set, so the same set is composed once and reused. A declared tool must therefore be installed in some image. The shared build sandbox is the `cix-builder` image ([ADR-0198](../adr/0198-build-sandbox-is-a-real-image.md)), made from its recipe like any other since `POST /v1/pkg/bootstrap` was retired ([ADR-0365](../adr/0365-pkg-bootstrap-is-retired.md)), resolved through the ordinary image mechanism rather than living at a flat path beside it (this used to compare itself to a hostbuild's `--build-image=`, which [ADR-0304](../adr/0304-a-hostbuild-composes-its-build-environment-like-every-other-build.md) retired). It used to be an unversioned directory grown silently by every successful install, so what it contained was a function of one box's entire install history — expressible nowhere, comparable to nothing, and the reason a recipe could stop building with no visible change anywhere. Now `GET /v1/images/cix-builder` shows its version history like any other image, and a version can be rolled back to.

Until #168 this image was grown by **every** ordinary install, so a later build could see what an earlier one installed — real content no manifest described. No install grows it any more: a build sees its dependencies because its recipe named them.

A box upgrading from the flat layout has its existing sandbox folded in as a real version at startup and the old directory **set aside, not deleted** (renamed with the version it produced). What the sandbox contains does not change; only how it is tracked does.

**Recipes are managed live, via the API itself (ADR-0040), and are version-keyed and immutable once published (ADR-0107)** — `POST /v1/pkg/recipes` publishes a new `(name, version)`, no ISO rebuild or reinstall needed:

```
POST /v1/pkg/recipes
{"name": "hello", "content": "package \"hello\" {\n    version \"2.12.1\"\n    release 1\n..."}
```

`content` is validated (`cbs explain --json` must accept it, and its own package name must equal `name`) *before* anything on disk changes — `400` on a mismatch or a recipe that fails to parse. Unlike the old flat-file layout, publishing an already-existing `(name, version)` pair is `409 Conflict`, not a silent overwrite — fixing a mistake means publishing a new release. `204` on success. `GET /v1/pkg/recipes/{name}` returns one recipe version's full detail (including its raw `build.cbs` text and a `created_at` timestamp, unlike the list view's metadata-only shape) — powers the web dashboard's per-package Recipe tab; an optional `?version=` selects a specific published version, omitted resolves to the highest available. The returned `content` is **redacted**: every recipe source's auth token is put back as the `{{REPO_TOKEN}}` placeholder it is substituted from at fetch time (#60). This endpoint returns a recipe's stored bytes -- and it needed no authentication when this was written, which ADR-0317 changed: every read needs a login now. At the time, 24 recipes written before that placeholder existed carried a live token with push access to the private repository (#405) — a published recipe is immutable (ADR-0107), so those files are unchanged and it is the response that no longer carries what is inside them. `POST /v1/pkg/recipes` redacts on the way in for the same reason, so one cannot be stored again. `DELETE /v1/pkg/recipes/{name}` removes recipe version(s) — `?version=` removes just that one, leaving any other published versions of `name` intact; omitted removes every version. Either way it only affects future `pkg install`/`update-all` lookups, never anything already installed via it. `GET /v1/pkg/recipes` lists every published version this daemon currently knows about — a package name with multiple published versions appears as multiple separate entries, not merged. Recipes are not in this repository at all: they live in the cix-recipes repository as one flat `recipes/package/<name>@<version>.cbs` file each (ADR-0308), they are CPDL and never `build.sh` (ADR-0329), and a host gets them by syncing a source rather than by anything being baked into the installer ISO.

**Every published recipe has a source (ADR-0324).** An optional `source` names the recipe source the package belongs to. A package a source already owns stays with it; naming another is `409`. A package no source owns yet — a new one, or one published here before its source's next sync carries it — takes the named source, or the only source when the host has one, and that is recorded as the operator's ownership choice (it appears in `GET /v1/pkg/sources/ownership`). That owner is whose token a `{{REPO_TOKEN}}` fetch carries: a recipe never spends a token held for a different source. With several sources and none named, an unowned package is `409` naming them; a host with no source publishes with no owner. `cixctl pkg recipe add --source=NAME`.

**A host stays current with recipe repositories -- any number of them -- instead of every recipe needing an individual manual push (ADR-0121, ADR-0324).** Each is a *source*, added with `POST /v1/pkg/sources`:

```
POST /v1/pkg/sources
{"name": "site", "url": "https://git.example.internal/team/recipes", "kind": "gitea", "ref": "master"}
```

`GET /v1/pkg/sources` lists them in order, and `PUT` / `DELETE /v1/pkg/sources/{name}` change or remove one. A `PUT` is a **partial update**: a field left out keeps its value, `"token": ""` clears a token, a token is never returned (only `token_set`), and a source's name never changes. `kind` is one of `gitea`/`github`/`gitlab`, three explicit branches because each forge has its own archive URL and auth convention (`gitea` and `github` have run against real forges, `github` anonymously against the public catalogue on 2026-09-29; `gitlab` follows GitLab's documented API and has not). `url` needs only `<scheme>://<host>/<owner>/<repo>`; a forge *browse* URL pasted verbatim works too (ADR-0133), since only the first two path segments are read.

Each source has a **role** and a **key trust**. `write: true` lets this host commit the recipes it writes to that source (ADR-0323, `POST /v1/pkg/recipes/commit`, gitea only); every other source is read. `trust_keys: true` lets the signing keys the source carries in `docs/keys` be trusted for artifacts; off by default, because a source that supplies keys can vouch for packages.

**A host that never saved a source list starts with one**: `cix-public`, the public catalogue (`https://github.com/The-Cix-Project/cix-recipes`, `github`, `main`, read, trusted for keys, [ADR-0315](../adr/0315-the-public-catalogue-and-cache-are-the-defaults.md)). A fresh install can therefore sync with no configuration, and does at first boot through the default `recipe-sync` schedule ([ADR-0316](../adr/0316-a-fresh-host-syncs-recipes-on-a-schedule.md)). It also gets an hourly `discover` schedule (`pkg.discover`, #722), without which no rolling package ever moves; a discovery run with no recipe source configured does nothing and fetches nothing. A host upgrading from the single repo config has that config as its first source, named after its repository, with its token and commit switch, and trusted for keys. Removing every source is saved, and survives restarts: the default never comes back.

`POST /v1/pkg/sync` fetches every source and merges each into this host's catalogue. **Merge is additive**: an already-known `(name, version)` is counted as `skipped`, never overwritten (ADR-0107), so a sync never discards a recipe a host has, and an applied artifact approval counts as `approved` (#404). Two rules decide *which source* supplies what:
- **A package, image or deployment name belongs to exactly one source.** A name offered by one source belongs to it. A name offered by several is **held**: it is merged from none of them until the operator chooses one with `PUT /v1/pkg/sources/ownership {"item": "package:glibc", "source": "site"}`. `GET /v1/pkg/sources/ownership` lists every held item and every choice. List order never decides.
- **The same version with different content is refused, not picked.** If a source offers a version this host already holds and its recipe means something different, it is counted as `divergent`, logged, and the stored recipe is kept. The comparison is over the recipe text, because `cbs explain` does not carry a phase's operations. Git is authoritative for recipes, so a copy that differs only in comment or blank lines, or that carries an artifact approval this host lacks, is not divergent: the stored text is replaced with git's, this host's own approval is kept, nothing rebuilds, and it is counted as `refreshed`. A recipe a sync could not add is logged with its name and the reason.
- **A signed source is taken only as signed (ADR-0324 step C).** A source with a `catalogue_key` (a minisign public key, set with `PUT /v1/pkg/sources/{name}`, and stored ending in exactly one newline whatever trailing whitespace it was sent with, since it is staged as a key file) must carry `recipes/INDEX`, the sha256 and path of every recipe and `docs/keys` file, signed in `recipes/INDEX.minisig` with trusted comment `cix catalogue sha256=<index> time=<t>`. The whole tree is refused, and reported as not synced with `catalogue: …` in its `error`, when the index is missing, does not verify, or is older than the newest this host accepted from it. A refused source keeps what it offered before. Otherwise only files the index lists with their bytes are taken, and anything else is refused and logged. The host that may write a source and holds the catalogue key (`/system/catalogue-key`) re-signs it on every sync whose tree has changed, committing the index before it verifies. A source without a key syncs unsigned.

`202`, then poll `GET /v1/pkg/sync`: `state` (`never`/`running`/`success`/`failed`), the totals `added`/`approved`/`skipped`/`divergent`/`refreshed`/`held`, an `error`, `sources`, one entry per source with its own counts and whether it was fetched, and `writeback`: artifact approvals this host holds that git lacks are written back to the owning source when this host may write it -- queued after a build approves its artifact and by every sync that finds one, one commit per batch, written only where git's copy is the same recipe without the approval and naming the blob it read (ADR-0324). One source failing to fetch does not stop the others, and it keeps what it offered before, so a network failure never moves who owns a package. `400` if there is no source, `409` if a sync is already running. When syncs run is a schedule (ADR-0257).

**Installs are also backed by a local build-artifact cache and, optionally, a plain-HTTP precompiled-artifact server (ADR-0122)** — deliberately two separate, independently-configured things from the git-forge recipe repo above: recipes are small, versioned text that belongs in git; a compiled package artifact does not, and reusing the same git-forge fetch mechanism for binaries would mean checking them into that same git tree to make them fetchable. Every successful real build is cached locally (`<name>-<version>.cixpkg`, keyed exactly like the recipe itself — the *local* cache carries no architecture because a host has only one, and stamping it would claim a distinction that does not exist there); installing the identical package into a second image, or reinstalling after deletion, hits the cache instead of re-fetching and recompiling — `GET`/`DELETE /v1/pkg/cache` show/clear what's cached, `GET`/`PUT /v1/pkg/cache/config` show/set its size cap (always a real, enforced cap — least-recently-used entries are evicted first when the cache is over it). Since [ADR-0377](../adr/0377-a-block-device-is-read-only-in-a-helper-child.md) the cache is walked, and evicted, by the disk snapshot's helper child: within about a second of a store, a clear or a lowered cap, and every 30 s. `GET /v1/pkg/cache` and each package's `artifact_cached` answer from that walk and are announced when it lands, so until it runs the cache can exceed its cap by what was just stored. A recipe can additionally opt in to network-fetched precompiled artifacts by declaring an `"artifact_sha256"` in its `metadata { }` block alongside its usual source `sha256` — when package repositories are configured (`/v1/pkg/repositories`, ADR-0324: each a plain-HTTP `url` + optional bearer token, never a git API; a host that has never saved a list starts on the public cache, `cix-public` → `https://cache.cix.world`, pull-only — no token, push off, [ADR-0315](../adr/0315-the-public-catalogue-and-cache-are-the-defaults.md) — and a saved empty list stays empty), an install tries each repository in order at `<url>/<name>-<version>-<arch>.cixpkg` and verifies every copy against the recipe's own declared checksum before ever trusting it. A copy that fails is refused, logged naming the repository, and the next one tried: the repositories are mirrors, and their order decides speed, never trust. Only when every repository misses (none configured, 404, checksum mismatch) does it fall back to the recipe's real source and a real compile, exactly as if the artifact tier didn't exist. A recipe that declares no artifact checksum touches this tier only when this host trusts a release key (see below).

**A built artifact can leave the host that built it, and can publish itself (ADR-0201, issue #129)** — the artifact tier above describes *pulling*; this is the other direction, and it exists because an artifact's default fate used to be to be forgotten. Two halves. First, **export**: a hostbuild's harvested output (`kernel`, `cix`) lands in a plain host directory that is deliberately never container-visible (ADR-0056), so `GET /containers/{name}/files` cannot reach it — it had no retrieval route at all, meaning the self-hosted kernel, roughly a 50-minute build at the end of a four-stage toolchain chain, existed as bytes in exactly one directory on one machine, excluded from backup and wiped by factory reset. `POST /v1/pkg/{name}/artifact/export` packages it with `cbs package` (202, poll the GET, then pull `?offset=&length=` chunks), producing `<name>-<version>.cixpkg` whatever language the recipe that built it was written in (ADR-0328). The *published* name additionally carries this host's architecture (`<name>-<version>-<arch>.cixpkg`, issue #183): the cache has made architecture part of an artifact's identity since its own ADR-0008 and deliberately never infers one, so a host that does not assert it publishes unlabelled artifacts that have to be stamped by hand afterwards — which really happened, repeatedly. Architecture is added at the single point that builds the request URL for **both** fetch and push, so the two directions cannot drift apart. One export runs at a time. There is no image export: issue #126 once tarred an image's rootfs for ADR-0123's image-artifact fetch, ADR-0209 retired that consumer, and ADR-0328 removed the export with it. Second, **publish on request**: `POST /v1/pkg/{name}/artifact/publish` sends an artifact that already exists to the configured artifact server — the recovery path for a push that failed, was disabled, or predated the server's configuration, none of which should cost a rebuild. A hostbuild's artifact is packaged from the installed tree first (same export), while its push waits in the queue. **The push queue is kept on disk and retried** (#648): a hostbuild's push is queued when the build ends and waits for its export, one export runs at a time with the next started as one ends, a restart carries every queued push over and tries it at once, and a push that gets no answer, a 5xx, a 408 or a 429 is retried after 1 minute, doubling to at most an hour, for up to 12 attempts. Before this the queue was memory and nothing retried, so a host roll that rebooted during the kernel's export lost the kernel's publish. A package name is not unique -- it names one installed entry per image -- and given only a name this means the *hostbuild* entry, that being the artifact this host produced and the only kind whose artifact can be rebuilt from an installed tree; it used to mean whichever entry came first internally, so `kernel`, installed both in `base` and as a hostbuild, was refused with a 409 while its hostbuild artifact sat on disk, and no host-built kernel was ever published (#520). This endpoint ran in production before it appeared in this contract; it entered during the ADR-0218 cutover, whose generated dispatch refuses to route an operation the spec does not declare — the exact drift that ADR makes impossible from now on. **A successful push queues a second one: the artifact's detached minisign signature** (ADR-0279), uploaded beside it as the artifact's own file name plus `.minisig`, with a trusted comment of `cix pkg <name>@<version> sha256=<hex>` — binding the signature to that exact revision and those exact bytes, and covered by minisign's global signature so none of the three can be edited afterwards. That is what lets a host which did not build the package install it without rebuilding, rather than depending on a `artifact_sha256` line that only ever reached the publishing host (#403). **On the install side, a signature is an approval in its own right.** The artifact tier is tried when *either* the recipe carries a `artifact_sha256` *or* this host holds a trusted key, and where both exist both must pass. A recipe with a checksum behaves exactly as ADR-0122 made it — 624 artifacts are published unsigned and stay installable — while a recipe with none now has a way in at all, which is the cold-box case (#306, #403): a freshly installed host can install `glibc` from the cache instead of building it, without any approval line ever having reached git. The signature's trusted comment is compared in full against `cix pkg <name>@<version> sha256=<hex>` built from the bytes just downloaded; a comment that does not say exactly which package, revision and bytes it approves is not an approval of this artifact. A host with an empty trust store verifies nothing and falls back to building from source, which is correct rather than degraded. Artifact first, then signature — the reverse of the ISO rule, because an ISO may not be published unsigned and a package may. A host holding no release key publishes the artifact and logs that it went out unsigned; the publish is not failed for it. If the signature push fails, the artifact stays published and the log names it, because an artifact whose signature never arrived looks complete and is silently rebuilt on every other host.

Second, **push**: mark a repository `"push": true` (it needs a `token`) with `PUT /v1/pkg/repositories/{name}` and a **genuine fresh build** uploads its own result to every repository so marked, each its own queued upload with its own retry, the first to take it recording the approval — a `PUT` to exactly the URL a puller will later fetch from, carrying the bearer token and an `X-Cix-Sha256` header. Four properties hold. It never publishes what it did not build: a cache or artifact *hit*'s bytes already came from there, so only the fresh-build branch enqueues. It never becomes a trust boundary: the consumer still verifies every byte against the recipe's own git-tracked `artifact_sha256`, and the digest header is a corruption check at the door, not a claim taken on faith — the three-way validation (recipe from git, binary from the server, checksum from the recipe) is untouched. It never blocks the event loop: the upload runs in a forked child that also computes the digest. And it is never silent: every reason to skip is logged, and the reaper reports what the server actually said, because a host that silently publishes nothing looks exactly like a host with nothing to publish. Push is **off by default** — publishing is outward-facing, so it is opted into deliberately rather than inherited from having a repository to pull from.

Cache tarballs were made **reproducible** by the same change (`--sort=name --mtime=@0 --owner=0 --group=0 --numeric-owner`), which is what made an artifact server's immutability rule usable: two hosts building the same content produced byte-identical output, so a rejected re-push meant two builds genuinely diverged. That tar pipeline is gone with the tarball (ADR-0328); an artifact is now written by `cbs package`, and whether its bytes are reproducible across hosts is a property of CBS that this document does not claim.

**Image versions are reclaimable, and before ADR-0209 they were not (`POST /v1/images/gc`)** — every `POST /pkg/install` produces a new immutable image version (ADR-0107/0108), a container pins whichever version was current when it was created, and until this endpoint existed *nothing anywhere in the API ever removed one*. That is not a theoretical leak: 66 versions of an 8 GB rootfs filled a 16 GiB partition, and the disk filling up is how it was noticed. A version is kept if it is its image's `current_version`, if a live container pins it, or if a stored container definition names it — that third case matters because a stopped container has no registry entry at all, and collecting the version its definition points at would leave it permanently unable to start. `{"dry_run": true}` reports what would go without touching anything, which is worth using first since the removal is irreversible. **`{"measure": true}` is opt-in and off by default**, because sizing walks every collectable version and this daemon is single-threaded: on a real host with 80 of them that walk took 117 seconds during which nothing else could be served, and deletion needs no size at all. Without it every `apparent_bytes` is `null`. Refused with `409` while any package job is in flight: a build snapshots its image's rootfs for its container, and collection is never urgent enough to race one. `apparent_bytes` is the summed file size of what was removed — on btrfs a version is a snapshot sharing extents with its neighbours, so the space actually returned is typically well below it. Measured live on a real host: the walk reported **390 GB apparent** where the filesystem returned **4.5 GB**, which is why the field is named `apparent` and never presented as reclaimed space.  **A failure now says why, in the response (#503).** `failed` was a bare count whose detail went to the log store alone — and the message said so, "see the log store", which on 2026-09-21 pointed at a store frozen by the same full disk that caused the 77 failures. The reply now carries a `failures` array naming the first few with human-readable reasons, capped so a wholesale failure still returns something readable while `failed` stays the exact total. A delete or persist failure names free space on the data directory, because that is overwhelmingly the cause.

**Since ADR-0343 an image keeps a bounded history, and collection never deletes on the event loop.** Each image keeps its referenced versions plus its policy's `keep` newest unreferenced ones (default 3); the request has no `keep` of its own. The same pass runs by itself after the last package job ends for an image that got a version, and once after daemon start, so `POST /v1/images/gc` is "run it now" rather than the only way anything is ever reclaimed. Measured before it on 192.168.15.95: `jumpbox` held 256+ versions, 813 were collectable box-wide, and the dry run alone held the loop for 1909 ms because the reference check was recomputed for every version; it is now collected once per pass. A pass first repairs the image's recorded history from the disk: a version on disk the history does not name is added, dated by its directory's birth time, which matters because the history stopped recording at 256 and was missing exactly the newest versions. A collected version's trees are renamed into `IMAGES_DIR/.discard` and deleted by helper children, so `reclaimed` names versions set aside and their space comes back afterwards. When those deletes drain, a helper waits for the kernel to finish freeing them and starts a btrfs quota rescan if accounting reads inconsistent; container disk usage reads `"accounting": "stale"` until it finishes.

**An image's own whole package list can be declared as one recipe, not N individual manifest edits (ADR-0123)** — `POST /v1/images/recipes` with `{"name": "<image name>", "content": "{\"packages\": [{\"package\": \"bird\", \"mode\": \"pinned\", \"version\": \"2.19.1-1\"}]}"}`, the recipe a JSON document (ADR-0311; the `image_packages=` text form is gone, cix#569) (a recipe's own name is always its target image's name, a 1:1 relationship). `POST /v1/images/{name}/apply-recipe` realizes it, always synchronously: it bulk-declares the manifest — exactly what N manual `POST /images/{name}/manifest` calls already do — without touching a rootfs, so packages still need real `POST /pkg/install` calls afterward to actually build. **ADR-0209 removed the artifact fast path this used to have**, where a fully-`pinned` recipe declaring an `image_artifact_sha256` fetched one whole-rootfs tarball and extracted it as the new version, skipping every per-package build. That was the mechanism that shipped one contaminated capture to every host (issue #168), and it was a second representation of something a package set plus a manifest already describes completely. Package artifacts are now the only published binaries, each checksummed and traceable to the recipe and the Cix host that built it.

**What applying does is the image's policy (ADR-0320).** `GET` / `PUT /v1/images/{name}/policy` holds three settings about recipes, and `keep`, the history bound described above (ADR-0343). `recipe`: `manual` (default) or `follow`, where a changed recipe is applied as it reaches the store, by the sync or a publish. `apply`: `declare` (default) or `converge`, where applying also puts the image on the rolling rebuild queue, which installs, upgrades or downgrades each entry to match, one job at a time. `downgrade`: `refuse` (default) or `allow`. Under `follow` the manifest becomes exactly the recipe, so an entry the recipe drops is removed, and with `converge` the drain then uninstalls every package outside the recipe's runtime closure once the image is satisfied ([ADR-0330](../adr/0330-a-followed-image-holds-its-recipe-and-nothing-else.md)). An install the drain cannot start is logged with its reason, and such an image is not trimmed. `apply-recipe` answers `200 {"image","declared","removed","converging","downgrades":[]}`. A pinned entry older than the version the image has (installed, else its current pin) makes it `409` with every such `{"package","from","to"}` and nothing changed, unless the body is `{"allow_downgrade": true}` or the policy allows it. Independently of the policy, an explicitly requested install moves that package's pin to the version it installed, and `GET /v1/images/{name}/recipe/export` renders the live manifest as an image recipe for committing back to cix-recipes.

**A container's own full runtime definition can be declared as one git-syncable DEPLOYMENT, not retyped by hand on every recreation (ADR-0151; renamed from "deployment" in #371, because it describes what to run and where, not how to build anything)** — `POST /v1/deployments` with `{"name": "<name>", "content": "<a complete POST /containers body, as raw JSON text>"}`. Unlike an image recipe's own small declarative format, a deployment's content already IS the exact JSON `POST /v1/containers` accepts — the recipe's own `"name"` field must equal the name it's published under (a mismatch is rejected, 400), and `POST /v1/deployments/{name}/apply` renders it and creates the container via the identical code path a direct `POST /containers` uses: 201 with the new container. A recipe's `files[].content` may embed `{{SECRET:KEY}}` tokens anywhere inside a string value — `apply`'s own request body's `secrets` object (`{"KEY": "real value"}`) substitutes each one, correctly JSON-escaped, before the container is ever created, so a real credential (an LDAP bind password, say) never has to be committed to git; a token with no matching key refuses the apply with a 400 naming every missing key, and nothing is created (#696): on 2026-11-19 two cores applied without their RIP password ran with the literal placeholder as it, and lost their routes. `GET /v1/deployments/{name}` always shows the raw, unsubstituted text.

**Re-applying a deployment updates its container in place, and its secrets are typed once ([ADR-0392](../adr/0392-a-deployment-is-re-applied-in-place-and-keeps-its-secrets.md), #724).** The `secrets` an apply is given are kept for that deployment, in a 0600 state file that no read returns, and a later apply takes every `{{SECRET:KEY}}` it is not given from them. When the container already exists, the apply compares the render (plus the image version and isolation mode the container was created with) with its stored definition: `200 {"state": "unchanged"}` when equal; `202 {"state": "restarting"}` when changed, restarting it through the rolling restart so a roll group is held apart and its volumes stay; `200 {"state": "updated"}` when the container is stopped, and also when the only difference is in `category`, `roll_group` or `roll_order`, which every reader takes from the stored definition when it uses them: they are stored and nothing restarts (ADR-0399). A `category`, `roll_group` or `roll_order` the create would refuse is a 400 and nothing is stored. A change to `restart`, `restart_delay_seconds`, `depends_on`, `follow_rolling` or `follow_rolling_jitter_seconds` is a 409, since only a create reads them: remove the container and apply again, which no longer needs a secret typed. Kept secrets are removed with the deployment (`DELETE /v1/deployments/{name}`). A changed definition is first put through the create's own checks (#775): one the create would refuse is answered with the create's own status and reason, and nothing is stored or stopped -- the container keeps running. Only what that check cannot see, a reference that disappears before the restart, still leaves the container down, retried with its reason (ADR-0346).

**Applying a deployment whose image is not built yet waits for the image, rather than refusing (ADR-0270).** Installing a package into an image already builds it from its recipe when no artifact exists — the composition edge from image down to package forks by itself. The edge from deployment down to image did not, so an operator naming an unbuilt image got a `400 image rootfs does not exist` and had to go realize the image by hand and come back. It now returns **`202 Accepted`**:

```json
{"name": "dns-1", "state": "awaiting-image", "awaiting_image": "dnsimg"}
```

The apply declares that image's own image recipe into its manifest if the manifest is still empty, queues the image on the same rebuild queue a rolling package publish uses, persists the deployment as waiting, and returns immediately — it never holds the connection open across a package build. The container is created automatically the moment the image is realized, and the wait survives a daemon restart. Track it at `GET /v1/pipeline`, where the deployment reports stage `acquire`, status `blocked`, and `blocked_on: {"kind": "image", "name": "dnsimg"}`; if the image builds but the create then fails for an unrelated reason (a name taken since, a network deleted), it reports `failed` at the same stage with that error rather than sitting silently.

A waiting deployment is also visible as an ordinary container: since [ADR-0181](../adr/0181-persist-all-containers-restart-decoupled-from-existence.md) every definition is persisted, so `GET /v1/containers/{name}` answers from it and reports `"status": "stopped"` — a defined container that is not running. On its own that reads as "somebody stopped it", which for something that has never started once is true and tells nobody anything, so the same object carries **`awaiting_image`** naming what it is waiting for. Empty on every ordinary container. (The status stays `stopped` rather than becoming a new enum value, because every client already switches on that field; the pipeline view is the authoritative place to see *where* it is stuck.)

Three things are deliberately *not* covered by this:

- **A direct `POST /v1/containers` naming an unbuilt image still fails fast with 400.** That path is also the boot-time autostart replay and the crash-restart replay; making a primitive wait would turn a fast, honest failure into a silent hang in callers that never asked for one.
- **An image with no manifest entries and no image recipe is still a 400.** There is nothing to converge toward, so there is no honest way to wait — the error names both absences.
- **An image existing is not the same question as an image having content.** Every image is born with a valid current version — the hash of its own empty manifest — and a real, empty rootfs directory. The readiness test compares against that version rather than merely checking one exists, because conflating the two is how an empty image once passed as ready for every later build ([issue #109](https://git.home.arpa/itdlabs/cix/issues/109)).

**A restart the daemon cannot make is retried, and says why ([ADR-0346](../adr/0346-a-restart-that-cannot-be-made-is-a-failure-and-is-retried.md)).** The crash-restart and boot-autostart replays above still call the same create as `POST /v1/containers`, but a refusal there no longer ends the story. When the refusal is that the image cannot run, the definition joins the wait above: `awaiting_image` is set and the image's build is queued. Any other refusal is retried on the crash backoff, at most every 30 seconds. That covers a device mapping that is absent, a network deleted, an address another container holds, or a volume or LDAP group that no longer exists. While it is refused, `GET /v1/containers/{name}` reports `"status": "stopped"` with **`restart_refused`** carrying the sentence the create was refused with. It is set when the reason first appears or changes, and only then announced. The log says it once, and says so again when the restart finally succeeds. A `stop` ends the retries and clears the field; a `DELETE` removes the definition.

**A create answers `201` only once the container's process has exec'd (#622).** A process that dies in its setup before exec, such as a volume mounted under a regular file, makes the create a `500` that names the step and the reason (`child: volume mkdir: Not a directory`), and leaves no container registered. On a crash restart or boot autostart, that is a refusal like any other, so it is retried as described above and shown in `restart_refused`.

**A running container can opt in to auto-following its own rolling image's version drift (ADR-0124)** — set `"follow_rolling": true` on `POST /v1/containers` (requires `restart` other than `"no"`; silently ignored otherwise, same as `restart_delay_seconds`). Whenever the pinned image's `current_version` moves — a rolling auto-rebuild, a manual `pkg install`, or a Part 4 artifact-tier apply, checked after every one of those job completions — the container's own persisted `image_version` pin is patched to match and, if it's currently running, it's live-restarted onto the new version after an independent, uniformly-random delay so many containers following the same image don't all restart in the same instant. That delay window is a daemon-wide default, `GET`/`PUT /v1/system/rolling-config` (`jitter_window_seconds`, default 60, range 0-3600 — `0` disables jitter and restarts immediately) — a single container can override it for itself with `"follow_rolling_jitter_seconds": N` (same 0-3600 range) on its own `POST /v1/containers`, without changing the default every other `follow_rolling` container still uses. A container that never sets `follow_rolling` behaves exactly as before: its pin never moves on its own.

**A roll group restarts one member at a time ([ADR-0385](../adr/0385-a-roll-group-restarts-one-member-at-a-time.md)).** Containers that declare the same `roll_group` (a redundant pair: two routers, two DNS servers) are never restarted together by the daemon. When a member's image roll or DHCP-driven restart is due, it waits until every other member is running and ready, checking every few seconds, and its log says once which peer it waits for. A member that is down holds the group, so a healthy member is never taken down after a broken one; a member an operator stopped, or one with `restart: "no"` that is not running, does not. Operator actions through the API are not held.

**A roll group rolls in declared order, and its first member is the canary ([ADR-0401](../adr/0401-a-roll-group-rolls-in-declared-order-and-its-first-member-is-the-canary.md), #776).** A member may declare `roll_order` (0-999, lower first). When an image roll is pending for several members of a group, a member waits while any member with a lower `roll_order` has a roll that is not yet confirmed: pending, or inside its rollback window (ADR-0323). So the second router moves only after the first has run the new version for the whole window and stayed ready. Members without `roll_order`, or with equal values, are not ordered against each other, and DHCP-driven restarts are not ordered. **A roll onto a version marked bad is withdrawn:** before any member is stopped for an image roll, the version it would roll to is checked against the bad marks; if it carries one, the member is re-pinned to the version it runs and nothing restarts. Every container read returns `roll_order` (null when none) and `roll_held`: why the daemon is holding its restart, or "". A re-apply that changes only `roll_order`, `roll_group` or `category` stores it with no restart.

**A container is shown in its category and its group ([ADR-0399](../adr/0399-a-container-is-shown-in-its-category-and-its-group.md)).** Every container read (`GET /v1/containers`, `GET /v1/containers/{name}`) returns `roll_group` and `category` from the stored definition, `null` when it declares none. `roll_group` is the only source of a redundant group: no client infers one from names. `category` is an optional path of 1-4 `/`-separated segments (`network/core`), so clients draw a tree: each category path and its prefixes, the roll groups in it with their members, then its ungrouped containers, and containers with no category last. There is no category registry; a category exists while a container names it. It is the site's choice, so it belongs in a deployment. Changing either in a deployment and re-applying it is `200 updated` with no restart. `cixctl container ls --tree` and the dashboard's Containers branch and page draw the same tree.

**A roll that fails at runtime goes back (ADR-0323 answer 4).** After a roll, the container has `rollback_window_seconds` (rolling-config, default 300) to be ready. If it is not ready by then, exits three times within 30 s of starting before then, or cannot be created on the new version, it returns to the image version it ran before. Every package that differed between the two versions is then listed in `GET /v1/pkg/bad-versions`, and later rolling passes skip any image version that carries one, until that package has a newer recipe or an operator clears the mark.

**That live restart REBUILDS the container's rootfs from the new version** ([ADR-0277](../adr/0277-a-container-rootfs-is-derived-from-its-image.md)). Until that ADR it did not, and the omission made this whole feature inert: the rootfs was seeded once on first start and reused forever, so the pin moved, the container restarted, and it came back on the old tree with the API reporting the new version (#401). A container's rootfs is derived from its image — anything that must outlive an image version belongs on a **volume**, because everything else written inside the container is discarded when the version moves. The rootfs records which version it was seeded from in `<base>/rootfs.version` and is kept only while that matches the pin; a rootfs predating that marker is adopted rather than rebuilt, and corrects itself the next time its version moves.

Install it:

```
POST /v1/pkg/install
{"name": "hello"}
```

Response (`202`):

```json
{"name": "hello", "image": "base", "version": "2.12.1-1", "state": "fetching", "error": null, "files": [],
 "phase": null, "failed_command": null, "current_phase": null, "phases": null}
```

Poll `GET /v1/pkg/hello` until `state` leaves `fetching`/`building`:

```json
{"name": "hello", "image": "base", "version": "2.12.1-1", "state": "installed", "error": null, "files": ["usr/bin/hello", "..."],
 "phase": null, "failed_command": null, "current_phase": null, "phases": null}
```

`state: "failed"` populates `error` (checksum mismatch, build failure, etc.) — the package stays visible via `GET` so the failure is diagnosable, not silently dropped. `DELETE /v1/pkg/hello` unlinks every file in its manifest from the base image, not just the registry entry.

Up to `max_concurrent_jobs` installs may be in flight at once (ADR-0157, default 10; see [Package manager](#package-manager-source-based-asynchronous-installs) above) — a `POST /v1/pkg/install` while every chain slot is already busy is `409`. Hostbuild jobs (below) share this exact same pool of slots.

### Dependencies

A recipe's runtime requirements (`requires { runtime { package "…" } }`) are resolved automatically and recursively. Given a `top` recipe that requires `leaf`:

```
POST /v1/pkg/install
{"name": "top"}
```

Installs `leaf` first (skipped entirely if already installed), then `top` — one `POST`, both packages end up `installed`, visible individually via `GET /v1/pkg`. **The `202` response describes whichever package actually started fetching first** — here, `leaf`, not `top`, since `top` can't start until its dependency is done. Poll by name (`GET /v1/pkg/leaf`, then `GET /v1/pkg/top`) to follow the whole chain. A dependency with no matching recipe, or a circular dependency (`A` needs `B` needs `A`), is a `400` — nothing is fetched. A diamond (`top` needs both `mid1` and `mid2`, both need `leaf`) installs `leaf` exactly once, not twice.

### Upgrades

Re-`POST`ing an already-installed package is always `409`, even after its recipe's version has changed — explicit intent is required:

```
POST /v1/pkg/install
{"name": "leaf"}
```
→ `409` (still installed at the old version; add `"upgrade": true` to proceed).

```
POST /v1/pkg/install
{"name": "leaf", "upgrade": true}
```
→ `202` if the recipe's version genuinely differs from what's installed (still `409`, "nothing to do," if it doesn't). The old version's manifested files are removed only once the new version's build actually succeeds — a failed upgrade attempt leaves the working old install untouched, not half-removed.

**A failed upgrade leaves the package installed at the version it already had** — the rule `POST /pkg/cancel` already documented for a cancelled one, and it applies to any failure. So `version` on the entry answers "what is installed", and the version that failed is on the run (`GET /pipeline/runs`, ADR-0272), which is the surface asking the other question. The entry still carries the `stage`, `status` and `error` of the attempt, so a row reads `installed:install/failed`: the old version works, and here is why the new one did not arrive.

The install stage did not honour this until 0.2.57-463 ([#570](https://git.home.arpa/itdlabs/cix/issues/570)). Every build-stage failure passed the rule through; every install-stage failure passed a literal `0` instead, in the same function with the same variable in scope. Measured on 192.168.15.95: the [#389](https://git.home.arpa/itdlabs/cix/issues/389) gate refused `gcc@16.2.0-18` into `cix-builder`, and `pkg ls` then named a version the image did not contain, as the image's gcc, in a failed state — while a working `16.2.0-13` sat there pinned. Two failures keep reporting `failed`, deliberately: a merge that fails part-way has already disturbed the entry's own file list, and a tree whose files are missing from the image's current version is exactly the split that check exists to catch.

The other half of that rule is that `version` is **never empty on an entry reporting `installed`** — an entry that says installed names what is installed. Since 0.2.57-464 the one funnel every failure reaches records `failed` instead when a caller asks to keep an install the entry cannot name, and logs the ask ([#326](https://git.home.arpa/itdlabs/cix/issues/326), [#572](https://git.home.arpa/itdlabs/cix/issues/572)). A first install that never reached the point where the version moves has nothing to keep, so `installed` there is a claim about an image holding none of that package's files. Measured on 192.168.15.95 at 0.2.57-461: a vanished build container was reaped, the reap asked to keep the install unconditionally, and `pkgconf` in a just-created `iso-builder` read `installed:build/failed` with no version at all.

`GET /v1/pkg/{name}` shows `"available_version"` (`null`, or the recipe's current version) for any installed package whose recipe has since changed — the concrete "is this out of date" answer, checked live against the recipe on disk every time, not cached.

`GET /v1/pkg/{name}` also shows `"depends"` — what the recipe declared this entry needs in order to *run*, as captured once when the job fetched (ADR-0302), not re-read from whatever recipe revision is highest now. Empty string when the recipe declared nothing. For a hostbuild entry the declaration is carried and never resolved: a hostbuild has no image to merge a dependency closure into, so it describes the artifact rather than anything that was installed ([ADR-0303](../adr/0303-a-hostbuild-carries-pkg-depends-it-does-not-resolve-it.md), issue #465).

### Pinning a specific recipe version

A bare install/hostbuild always resolves `name` to its highest published recipe version. An explicit `"version"` field pins it to exactly that one instead (ADR-0107):

```
POST /v1/pkg/install
{"name": "curl", "version": "8.21.0-7"}
```

404/400 if no such `(name, version)` recipe is published. This pin applies only to the single package actually being installed — every dependency it pulls in via its runtime requirements still always resolves to *its own* highest available version, regardless of what the top-level target is pinned to.

### Per-image installs

Install into something other than the default `base` image with `"image"`. The image has to exist first — `POST /v1/images` is the one way to make one:

```
POST /v1/images
{"name": "router"}

POST /v1/pkg/install
{"name": "bird", "image": "router"}
```

`bird` (and its dependencies, resolved the same way as always) builds into a new version of `router` (`/var/lib/cix/rebuildable/images/router/<version>/rootfs`, below) — containers created with `"image": "base"` never see it. The same package name is tracked independently per image: `bash` installed into both `base` and `router` are two separate entries, each independently upgradable/removable. An install naming an image that does not exist is a **400** that names the fix (`cixctl image create --name=router`) and creates nothing (#500); it used to create the image implicitly, which is how a typo (`--image=jump` for `jumpbox`) became a new image. A new image is empty — not even a C library — so an image that will run something gets `glibc` installed like any other package.

**A path in an image belongs to one installed package** ([ADR-0319](../adr/0319-a-path-belongs-to-one-package.md), #553). An install whose staged files include a path another installed package in that image already owns fails before anything is staged. The entry goes to `failed`, with an `error` naming this package, the path, and the owner, e.g. `sharedb@1.0-1 installs "usr/share/x", which shareda@1.0-1 already owns in image "base"`. The package's own previous version does not count, so an ordinary upgrade is unaffected. A package whose recipe declares `replaces { package "NAME" }` (cbs v0.1.99) may install paths that NAME owns; they then belong to it, so `GET /v1/pkg/NAME` stops listing them and deleting NAME leaves them in place.

**An image can also carry a real, persisted manifest** (ADR-0107) — declared package intent, distinct from whatever's actually installed right now:

```
POST /v1/images/router/manifest
{"package": "bird", "mode": "pinned", "version": "2.19.1-1"}
```

`mode: "pinned"` means exactly that version, never auto-advancing; `mode: "rolling"` means `version` is a floor, resolving to the highest available recipe version `>=` it. Re-`POST`ing the same `package` updates its mode/version in place (upsert), never duplicates. `GET /v1/images/router` echoes the full manifest alongside the bare `name` it always returned. `DELETE /v1/images/router/manifest/bird` removes one entry. This only records intent — it does not itself install anything.

**Every install/upgrade/uninstall against an image produces a new, immutable version** (ADR-0108) — `/var/lib/cix/rebuildable/images/router/<version>/rootfs`, where `<version>` is a hash of the image's full installed-package manifest (`name@version` pairs, sorted). Prior versions are never mutated or deleted; a version whose content hash already exists in the image's history is deduplicated (no new directory, `current_version` just repoints). New containers created against `router` are pinned to whatever `current_version` resolves to at creation time (`registry.json`'s own `image_version` field) — they keep running against that exact rootfs even if `router` moves on to a newer version later; only a fresh create or explicit restart-with-replay re-resolves. `GET /v1/images/router` reports both:

```json
{
  "name": "router",
  "manifest": [{"package": "bird", "mode": "pinned", "version": "2.19.1-1"}],
  "current_version": "3f9c2a...",
  "versions": [
    {"version": "3f9c2a...", "created_at": 1786292454},
    {"version": "a01de8...", "created_at": 1786290011}
  ]
}
```

`versions` is newest-first.

A **fresh image already has a version**: `POST /v1/images` records the hash of its own empty package manifest, so `current_version` is non-empty from creation. "Has a current version" is therefore not the same question as "has anything been installed into it" — a distinction that matters, because treating the two as one is how a created-but-never-composed build-environment image was once accepted as ready, and the build then died at `execve(/usr/bin/bash)` with nothing in the image at all.

**A `rolling`-mode manifest entry auto-rebuilds** the moment a matching recipe with a higher version is published via `POST /v1/pkg/recipes` — no manual re-install needed. The daemon re-derives what's satisfied on every attempt (pinned: exact version match; rolling: currently-installed version must equal the current highest recipe version `>=` the manifest's floor), queues at most one rebuild per image at a time, and re-checks the queue as each job completes.

`GET`/`DELETE` on a non-default image use the compound `{name}@{image}` path form:

```
GET /v1/pkg/bird@router
DELETE /v1/pkg/bird@router
```

A bare `GET /v1/pkg/bird` still means `bird@base`. `GET /v1/pkg` (the list) includes every `(name, image)` entry, each with its own `"image"` field. Note this compound form applies to `/pkg/{name}` only, not `/pkg/recipes/{name}` — a recipe isn't tracked per-image, so its own name parameter never accepts an `@` suffix.

Note: no C runtime is seeded into an image ([ADR-0333](../adr/0333-an-images-content-comes-only-from-packages.md)); `glibc` is an ordinary package. The one automatic install is the default `base` image's: at daemon start, a `base` with no C library has `glibc` installed into it like any other package.

### Hostbuild: standalone artifacts instead of merging into an image

Most installs merge their build output into a target image's rootfs. A hostbuild job is the second mode of the exact same pipeline: it harvests the output as a standalone artifact on the host instead — used to build the Linux kernel `cixd` boots. `cix` itself is never hostbuilt and its hostbuild is a `400`: a release reaches the root as `cix-root`'s rolling `cixd`, deployed by a root-only roll ([ADR-0380](../adr/0380-cix-is-followed-in-cix-root-and-a-release-is-a-publish.md)) (see [`docs/guides/kernel-build-and-ab-updates.md`](../guides/kernel-build-and-ab-updates.md) and [`docs/guides/building-cix.md`](../guides/building-cix.md) for the full operator runbooks).

```
POST /v1/pkg/hostbuild
{"name": "kernel"}
```

An optional `"version"` field pins the hostbuild to a specific published recipe version exactly like `/pkg/install`'s own (omitted resolves to the highest available). There is no `build_image` field: the build container is composed from the recipe's own declared build tools, exactly as it is for an ordinary install ([ADR-0304](../adr/0304-a-hostbuild-composes-its-build-environment-like-every-other-build.md), issue #482) — so a hostbuild's environment is what its recipe declares rather than whatever a named image happens to contain. A hostbuild recipe *may* also declare runtime requirements, and they are recorded on the entry and returned in `PkgEntry.depends`, but it is never resolved or installed here — resolution means "install the closure into an image" and a hostbuild has no image to merge into (ADR-0303, issue #465). `202`, polled via `GET /pkg/hostbuild/{name}` (a thin wrapper over the same `GET /pkg/{name}` lookup, scoped to a reserved internal image name) exactly like an ordinary install. Once `state: "installed"`, the artifact lives on the host at a fixed, well-known path per recipe (`kernel.recipe` → a `bzImage`; `cix.recipe` → `cixd`/`cixctl`/`web/`/`cix-install`/`mkinstalleriso` plus a server-side-assembled `cixd-root.squashfs`) — never merged into any container image's rootfs. `PkgEntry`'s own `files[]` stays empty for a hostbuild entry always, by design (nothing to `pkg_delete()` for a plain host artifact) — `artifact_path`'s own directory listing is the real answer to what a hostbuild produced. A hostbuild already in `state: "installed"` is a bare 409 on a repeat call unless `"upgrade": true` is given and the recipe's own version has actually moved on (ADR-0094, mirrors `/pkg/install`'s own `upgrade` field exactly). `cixctl pkg hostbuild <name> [--version=<v>] [--wait] [--deploy] [--upgrade]` is the CLI surface; `--deploy` reads the finished artifact and calls the existing, unmodified `/system/update` for you.

### Debugging a failed build: `keep_on_failure` (ADR-0175, issue #35)

A build container that fails is normally torn down immediately, like any other exited container — there's nothing left to inspect afterward. Set `"keep_on_failure": true` on `POST /pkg/install`, `POST /pkg/hostbuild`, or `POST /system/kmod/build` to change that: on a build failure (any failure of the recipe's CPDL build), the exited build container is left registered with its rootfs snapshot instead of being removed. The preserved container's own name comes back as `PkgEntry`'s new `kept_build_container` field:

```
POST /v1/pkg/install
{"name": "gcc", "keep_on_failure": true}

# ... poll GET /v1/pkg/gcc until state leaves fetching/building ...

GET /v1/pkg/gcc
{"name": "gcc", "state": "failed", "kept_build_container": "__pkgbuild-0", ...}
```

From there, the preserved container is a completely ordinary, addressable exited container — no new mechanism, reusing two endpoints that already exist:

- `GET /v1/containers/__pkgbuild-0/files?path=/build/cbsws/build/...` (ADR-0055) reads a crashing binary, a core dump, or any partially-built object tree straight out of the failed build's own rootfs (the snapshot of its build environment, with everything the build wrote into it) for real, offline debugging — the same endpoint already used for reading any exited container's files.
- `DELETE /v1/containers/__pkgbuild-0` tears it down once you're done — an ordinary container delete, nothing preservation-specific about cleanup.

Only ever applies to the single package actually being installed/hostbuilt — an incidental dependency that fails mid-chain is never preserved, matching the existing (and much more common) "just a normal failure" case. `cixctl pkg install --name=NAME --keep-on-failure`, `cixctl pkg hostbuild NAME --keep-on-failure`, and `cixctl kmod build --keep-on-failure` are the CLI surface.

### Continuing a kept build in place: `POST /pkg/resume` (ADR-0177, issue #46)

A preserved build container (above) is useful for inspection, but iterating on a recipe fixup by re-running the whole install from scratch still pays for a full fetch, re-extract, and build restart every time — a real, repeated cost on a long build (a multi-hour compiler bootstrap, restarted after every one-line recipe change). `POST /pkg/resume` continues a `failed` entry's own preserved build container in place instead: no fetch subprocess runs, and the already-extracted source tree inside its rootfs is left completely untouched — only the recipe staged inside it (optionally a newly-published, fixed version) and the previous attempt's partial install destination are refreshed.

```
POST /v1/pkg/install
{"name": "gcc", "keep_on_failure": true}

# ... poll GET /v1/pkg/gcc until state leaves fetching/building ...

GET /v1/pkg/gcc
{"name": "gcc", "state": "failed", "kept_build_container": "__pkgbuild-0", ...}

# fix gcc's recipe, publish it as a new version (POST /pkg/recipes), then:

POST /v1/pkg/resume
{"name": "gcc", "version": "12.5.0-5"}

# ... poll GET /v1/pkg/gcc again -- resumes inside __pkgbuild-0's own rootfs,
# picking up from its own already-extracted, already-partially-built source tree ...
```

`name`/`image` must address an entry currently `failed` with a non-null `kept_build_container` — `404` otherwise (nothing to resume). `version` is optional and independent of the version the failed attempt originally used: omitting it resolves to the highest available recipe version, same as every other version-optional field in this API (ADR-0107). `409` if the original build's own chain slot has since been claimed by a different, unrelated job (a real, if narrow, possibility once a failed attempt's slot goes idle) — retry once that job finishes. A successful resume tears its build container down automatically afterward, exactly like any other clean build exit — `keep_on_failure` on the resume request itself controls only what happens if *this* attempt also fails. `cixctl pkg resume --name=NAME [--image=IMAGE] [--version=VERSION] [--keep-on-failure]` is the CLI surface.

### Building a fresh installer ISO server-side

`POST /system/iso` closes the one gap the hostbuild mechanism above deliberately left open: assembling those artifacts into a bootable, Secure-Boot-signed installer `.iso` used to be a dev-machine-only tool (`image/src/mkinstalleriso.c`) an operator had to run by hand. It's now a real daemon capability, non-blocking and pidfd-tracked exactly like `POST /pkg/hostbuild`'s own async jobs:

```
POST /v1/system/iso
{"disk": "/dev/sda", "ip": "10.0.0.5", "prefix": "24", "gateway": "10.0.0.1", "interface": "eth0"}
```

Every field is optional, and an empty body is now the *recommended* way to build a shippable ISO: the installer is passed no arguments at all and asks for the disk and the network on the console, listing the machine's own disks and NICs. Supplying fields builds an unattended-install ISO for one specific machine instead. (Unset fields used to become the literal `CHANGEME`, with the documented workflow being to edit the kernel command line at the GRUB menu — typed blind against placeholders, with no feedback until the installer refused to start.) `202`, polled via `GET /system/iso` (`state`: `none`/`building`/`ready`/`failed`, `iso_path` once ready). Reuses whatever the most recent `cix`/`kernel` hostbuild rounds already harvested and the ISO toolchain the `iso-builder` image holds (ADR-0358) — it does not trigger any of them itself, and fails fast (`400`) naming exactly which one is missing rather than a background failure the caller has to poll for to discover. Requires a real Secure Boot signing key pair at `<data-dir>/keys/cix-signing.{key,crt,cer}`, installed via `PUT /system/signing-keys` (ADR-0212 — see below; it was an out-of-band-only precondition until then, which no real Cix host had any way to satisfy) — deliberately never generated, fetched, or copied there by `cixd` itself (see ADR-0064: a release-signing private key must never propagate onto every deployed box, only whichever specific instance is actually cutting installer media). `cixctl iso build [--disk=... --ip=... --prefix=... --gateway=... --interface=...] [--wait]` / `cixctl iso status` is the CLI surface. When a release key is installed (`PUT /system/release-key`, ADR-0220) the finished ISO is also minisign-signed and `signature_path` names the `.minisig` beside it; without one the build still succeeds and that field stays `null`.

When the host has no `iso-builder` image, the image that holds the ISO toolchain, the request makes it (#780): the image is created following its recipe from the configured sources (recipe `follow`, apply `converge`), and an existing one with no current version has its recipe applied and is converged. The answer is then 202 with `state: "preparing"`, and the build starts by itself, with the request as posted, once the image has settled; if it cannot (no source offers the recipe, or an entry would not install), `state` becomes `failed` naming why. A host with no source offering the recipe is a 400.

**Where cix's own tools come from** ([ADR-0380](../adr/0380-cix-is-followed-in-cix-root-and-a-release-is-a-publish.md)). `mkinstalleriso`, `cix-install`, `cix-recover`, `cix-boot.efi` and `cix-xorriso` are the `cix-installer-tools` output, installed in the `iso-builder` image under `usr/libexec/cix/`, beside the ISO toolchain it already holds. The installer writes the root, so they must be the release `cix-root`'s `cixd` is: when the two differ, or either is not installed, the call answers `409` naming both, and it resolves once both images have settled. That release is also what the ISO's signature stamps and what its disk GUID derives from.

### Which version of a seeded package ships, and where its bytes come from

Three packages go on the media as artifacts — `glibc`, `zlib` and `dnsmasq` — and until [#495](https://git.home.arpa/itdlabs/cix/issues/495) the daemon took *whichever entry the package table held first*, which is whichever image happened to sort first. On a host running glibc 2.44-16 in five images, the media was offered `cix-builder`'s 2.44-14. For zlib the arbitrary pick was worse than arbitrary: `cix-builder`'s 1.3.2-10 has neither a cached artifact nor an approved checksum, while `jumpbox`'s 1.3.2-14 has both.

The rule now: the **newest installed version across every image** whose bytes this host can actually produce — one already in the local artifact cache, or one whose recipe carries an approved `artifact_sha256`, which is fetched from the configured artifact cache and checked against that approval before it reaches the media. A version with neither is not a candidate, because seeding it means shipping media that names an artifact nothing can supply. `pkg_version_compare()` orders them — the same comparator the drift report and `recipe_latest_version()` use, not a second answer to "which is newer".

A fetched artifact is written straight into the seed directory, not into the shared local cache: the seed is rebuilt on every ISO build, and a build child writing the cache would race the eviction the disk snapshot's child runs in the same directory (ADR-0377).

**This also changes what a `400` from `POST /system/iso` means.** What the daemon can settle from its own tables — a seed package installed nowhere, or no installed version of one with either a cached artifact or an approved checksum — is still answered synchronously, because retrying will not change it. The staging work itself (copying the 12.8 MB recipe tree, copying or fetching the three artifacts) now runs in the forked build child and a failure there fails the build, reported by `GET /system/iso`. Staging ran in cixd's own event loop until #495, with every other request waiting on it; putting a network fetch there would have made a round trip part of the control plane's latency.

One of those inputs is checked more strictly than the rest (#481). The control-plane root — `cixd-root.squashfs`, the payload this ISO installs — must carry squashfs's own on-disk magic, not merely be a readable path. Every other input here is a binary or a directory, whose presence is all the check can usefully establish; the root is the one that another process is periodically rewriting. Testing only `access(R_OK)` meant the *media* path validated less than `POST /system/update`, which refuses exactly those bytes — so an assembly interrupted part-way could be baked into an installer image, signed, published, and first noticed as a machine that does not boot. The `400` now says which of the two it is: an assembly writing the file right now (poll `GET /system/assembly`), or one that was interrupted while writing it (`POST /system/assembly` to build it again).

## Approving a published recipe's artifact

A published `(name, version)` recipe is immutable (ADR-0107) — `POST /v1/pkg/recipes` answers `409` for one that already exists, and that includes a republish whose only change is an added artifact checksum. An approval reaches a published recipe in exactly two ways, and neither is a publish:

- **After a build on this host** (#492): once a Cix host has built the version and pushed its `.cixpkg`, `approve_cbs_artifact()` writes `"artifact_sha256"` into the stored recipe's `metadata { }` block, naming those exact bytes.
- **From git, at a sync** (ADR-0324): a source whose copy of the version differs from the stored one only by carrying an approval the store lacks refreshes the stored text with no rebuild. The reverse — an approval this host holds and git lacks — is written back to a source the host may write.

The asymmetry is the point. A recipe's build instructions must not change under a version already installed somewhere — that is the drift immutability prevents. But the artifact checksum is not an instruction, it is an *approval of the bytes those instructions produced*, and it cannot be known until after the version has been built and published — strictly later than the recipe has to exist.

Only absent → present is accepted. Two approvals naming different bytes are a divergence and are refused, because one version naming two different byte sequences is exactly what immutability protects against — and it is the failure [#145](https://git.home.arpa/itdlabs/cix/issues/145) documents, where an edited checksum silently stops matching and every install falls back to source with an error that never mentions checksums.

An `artifact_sha256` still approves one specific byte sequence, and still may only be computed over something a Cix host actually produced (see the Build Provenance Mandate).

## Trust anchors: the operator's own CAs (ADR-0350)

```
GET    /v1/system/trust-anchors
POST   /v1/system/trust-anchors                 {"pem": "-----BEGIN CERTIFICATE-----..."}
DELETE /v1/system/trust-anchors/{fingerprint}
```

Every HTTPS fetch the daemon makes (recipe sources, package repositories, upstream projects, forge commits) verifies against the control-plane root's public roots plus the CAs registered here. Register a CA when a server you run is certified by a CA of your own, such as a site forge. A fresh install registers none, and the public catalogue and cache need none.

- **What is accepted:** exactly one certificate with `basicConstraints CA:TRUE`, not expired. A private key alongside it, a second certificate, a server certificate and an unparseable PEM are each `400` with the reason. Register the CA's root, and also its intermediate when the server sends only its own certificate: `git.home.arpa` does, and the root alone does not verify it (measured 2026-10-23). An intermediate works as an anchor because libcurl on OpenSSL accepts a partial chain. A duplicate, or a seventeenth anchor, is `409`.
- **The fingerprint** is the SHA-256 of the certificate's DER as 64 lowercase hex characters. It names the anchor in the list, in `DELETE` and in the config document.
- **`name`** is the subject's commonName, or the whole subject when it has none. A site's root and intermediate share every other subject field, so the name is what tells them apart in a list.
- **Takes effect for the next fetch.** The daemon writes the public roots followed by every anchor to a bundle in the state directory and hands it to libcurl, so there is no reassembly and no reboot. With no anchors, or when the root's public roots cannot be read, no bundle is written and fetches use libcurl's default, the root's own trust store.
- **Never in the root.** The control-plane root is published inside the installer ISO, so a registered CA stays in this host's state directory. It travels in the system backup (`trust_anchors`) and in the config document (`trust_anchors`, applied by reconcile), and a factory reset removes it.
- **An anchor that expires after it was registered** stays listed with `expired: true` until it is removed; it verifies nothing.
- **Sensitive.** A registered CA lets whoever holds its key impersonate any server to this host, recipe sync included. Both changes need `system:write`, and both are audited.

## The Secure Boot signing key pair

```
GET /v1/system/signing-keys
PUT /v1/system/signing-keys
{"key": "-----BEGIN PRIVATE KEY-----\n...", "cert": "-----BEGIN CERTIFICATE-----\n..."}
DELETE /v1/system/signing-keys
```

`POST /system/iso` above needs this pair, and until ADR-0212 there was no way to put it on a box. ADR-0064 called it an operator-populated-out-of-band precondition and compared it to a file already `scp`'d onto the machine — but a real Cix host runs no sshd, exposes no host-side exec, and has no console, so **that endpoint has never been servable on any real installed host.** Not a bug in it: a required input with no supported way to supply it.

So the pair is pasted in as two PEM blocks. The DER `.cer` that `mokutil` needs for MOK enrolment is **derived here from the certificate** rather than accepted as a third input — accepting it separately would only create a way for the two to disagree, and that disagreement means an enrolled identity that does not match what actually signed the image.

The certificate is checked against the private key **before anything is written**, and the write is atomic. A mismatched paste is the realistic mistake here — both blobs are individually valid, so nothing else would catch it, and the consequence surfaces much later as an image that signs cleanly and then refuses to boot. A rejected `PUT` leaves the previous pair exactly as it was, which matters on a host actively cutting media. `400` distinguishes an unparseable key, an unparseable certificate, and a well-formed pair that simply is not a pair.

**The private key goes in and never comes back.** `GET` returns `key_set`/`cert_set` booleans plus the certificate's own public identity (`subject`, `not_after`, `fingerprint_sha256` — the fingerprint being what an operator compares against the certificate they enrolled as a MOK). No endpoint, error, or log line ever emits key material. That is the same shape `GET /pkg/sources` has for each source's git token, which it reports as `token_set`.

ADR-0064's security property is unchanged: `cixd` still never generates, fetches, or copies this key on its own initiative, and only the public DER `.cer` is ever staged onto an installed target. **Install it on the one host that cuts media, not on every box** — a release-signing private key present fleet-wide means any single machine's compromise leaks the fleet's Secure Boot identity. `DELETE` exists so a host being decommissioned or repurposed can drop signing material it no longer needs without being reinstalled.

One caveat worth stating plainly: on a host with `https_enabled: false` and no authentication configured, the pasted key crosses the management network in clear text and anyone on that network can replace it. Enable HTTPS and host auth before treating a host that holds signing material as production.

`cixctl signing-keys [show]` / `cixctl signing-keys set --key=PATH --cert=PATH` / `cixctl signing-keys clear` is the CLI surface — it takes **paths**, not the PEM text, so a private key never lands in shell history or this host's process list. The dashboard's Host → Signing Keys tab is the paste box.

### Publishing the ISO

```
POST /v1/system/iso/publish
```

Signing was necessary but not sufficient. A signed ISO still had no route off the box: `POST /system/iso` writes to local disk and reports a *filesystem path*, the automatic artifact publisher covers packages only, and no endpoint returns an ISO's bytes — so the artifact existed, correctly signed, and nothing could move it.

**The signature uploads first, and that ordering is required.** The cache refuses an ISO with no signature beside it (`409`), which is the right refusal — an unsigned installer is precisely the artifact that must not be downloadable. Publishing in this order means a failure between the two leaves a signature with no ISO (harmless, overwritten by the next attempt) rather than a bootable image nobody can verify. An ISO built with no release key is refused *here*, naming the missing key, instead of letting the cache's 409 describe the symptom while hiding the cause.

Published as `cix-installer-{version}-{release}-{arch}.iso` — the cache's own canonical naming, with the architecture in the name because a checksum cannot tell an aarch64 image from an x86_64 one. The leading `v` is stripped from the version so the cache's own name/version/release split agrees with every package published from the same tag. **`{version}` is the `cix` *artifact's* version, not the running daemon's (#434).** The ISO is assembled from `ARTIFACTS_DIR/cix` (its `mkinstalleriso` and `web`/`cixd` bytes) and `ARTIFACTS_DIR/kernel` — hostbuild output that is routinely *newer* than the running daemon on a box that has built a release it has not yet deployed. Stamping the daemon's own `CIX_BUILD_VERSION` there labelled the ISO — its signed `built_version` and its published name both — with a version it did not contain, publishable straight over a name already in the cache. Both now come from `pkg_hostbuild_artifact_info("cix")`, the version those artifacts were harvested at, and the published name follows the signed `built_version`.

This is deliberately **not** routed through the package push queue. That queue publishes freshly built packages keyed by `name@version`; an ISO has neither, since no recipe stands behind it and nothing resolves it by version — which is exactly why the cache counts installers separately from packages. `publish_state`, `published_name` and `publish_error` are reported apart from `state` for a similar reason: a built-but-unpublished ISO is a usable local artifact, and folding the two together would make a perfectly good ISO look broken.

`cixctl iso publish [--wait]` is the CLI surface.

## The release-signing key (ADR-0220)

```
GET /v1/system/release-key
PUT /v1/system/release-key
{"key": "-----BEGIN PRIVATE KEY-----\n..."}
DELETE /v1/system/release-key
```

A **second, separate** key, and the separation is the design rather than an accident of implementation. The pair above is RSA because UEFI mandates RSA, and it answers *may this firmware boot this image?* This one is Ed25519 because minisign mandates Ed25519, and it answers *did Cix publish these bytes?* They are not two encodings of one secret. Sharing a key between those questions would mean whoever can sign a download can also sign a bootloader — and the blast radii are nothing alike: recovering from a leaked release key is republishing a public key, recovering from a leaked Secure Boot key is re-enrolling firmware on every host in the fleet.

This is also why issue #197 could not be built as it was written. It asked for the existing platform key *and* Ed25519 signatures; those are mutually exclusive, and the mismatch would not have surfaced until the first signing call on a real release.

`POST /system/iso` signs its finished ISO with this key when one is installed, writing `cix-install.iso.minisig` beside it and reporting it as `signature_path`. **A missing key does not fail the build** — an unsigned ISO still installs, and most hosts able to build one are not the designated release host and should hold no signing material at all. The absence is reported honestly (`signature_path` stays `null`) rather than being inferred from a successful build. A signing failure *with* a key present is a different thing and is logged as an error: the key is there and did not work, which an operator needs to know before shipping the result as signed.

The signature is plain [minisign](https://jedisct1.github.io/minisign/) in legacy `Ed` mode — Ed25519 over the ISO's own bytes, not over a hash of them, because OpenSSL's Ed25519 is PureEdDSA and signs the message directly, so `cixd` needs no BLAKE2b of its own. Stock minisign verifies both modes. Anyone who downloads a Cix ISO checks it with:

```
minisign -Vm cix-install.iso -p cix-release.pub
```

with no Cix software involved on their side, which is the point: the last check between a substituted ISO and a machine should not be code from the project that produced the ISO. Cix's own test for this uses stock minisign as its oracle, never a verifier written here.

Two format details are load-bearing. The **key id** is the first 8 bytes of `SHA-256(public key)` rather than minisign's random one — the daemon holds a bare PEM key with nowhere to keep a random id, and deriving it means the public key file and every signature agree by construction, with no stored id to drift. The **global signature** covers `signature ‖ trusted comment`, not just the file; omitting it is the usual mistake in hand-rolled minisign writers, and upstream rejects the result. That second signature is what makes the trusted comment a real claim about the artifact — it names the build that produced the ISO, so a verifier learns *which release* these bytes are, not merely that Cix signed something.

**The private key goes in and never comes back**, the same rule the pair above follows. The public key is the deliberate exception: `GET` returns it in minisign's own public-key-file format, verbatim and publishable, because a signature nobody can check is not a signature. `PUT` validates by deriving the public half before writing anything, so an **RSA key is refused here** — the realistic mistake, given the Secure Boot key sitting right beside it — rather than at signing time on a real release. `DELETE` is for a host being decommissioned; signatures it already published stay verifiable, since they are checked against the published public key and not against anything still held on the box.

Generate one with `openssl genpkey -algorithm ed25519`. `cixctl release-key [show]` / `cixctl release-key set --key=PATH` / `cixctl release-key clear` is the CLI surface, taking a **path** rather than PEM text for the same reason as `signing-keys`. The dashboard's Host → Signing Keys tab carries the paste box, below the Secure Boot pair. The same clear-text caveat above applies: enable HTTPS and host auth before a host holds this key.

## Liveness vs. boot identity (ADR-0077)

```
GET /v1/health
{"status": "ok"}

GET /v1/system/boot
{"build_version": "0.2.57-358", "build_time": "2026-08-08T00:52:00Z", "slot": "b", "kernel_version": "6.18.40",
 "platform_devices": {"root_disk": "vda", "esp": "/dev/vda1", "root_a": "/dev/vda2", "root_b": "/dev/vda3", "config": "/dev/vda4", "containers": "/dev/vda5"}}

GET /v1/system/assembly
{"running": false, "started_generation": 3, "completed_generation": 3, "image_path": "/var/lib/cix/rebuildable/bootroot/cixd-root.squashfs",
 "image_present": true, "image_complete": true, "image_bytes": 20434944, "image_mtime": 1789644673}
```

`GET /health` is deliberately minimal -- both `cixctl` and the web dashboard poll it every few seconds purely for a status dot, and it's excluded from the audit trail (see [A consolidated log](#a-consolidated-log) above) as low-value polling noise. Build/slot/kernel identity is a separate, lower-frequency check: `GET /system/boot` reports `build_version` (the release the recipe passed as `CIX_VERSION`, e.g. `0.2.57-358`, ADR-0312; without one, `git describe --tags --always --dirty` at build time), `build_time`, `slot` (`"a"`/`"b"`, or `null` for a dev/test daemon started without `--slot=`), and `kernel_version` (the running `uname(2)` release string). This is the deploy/reboot verification signal referenced throughout [`docs/guides/kernel-build-and-ab-updates.md`](../guides/kernel-build-and-ab-updates.md) -- a `200` from `health` alone only proves *some* daemon answered, not that it's the one you just wrote; `slot`/`kernel_version` from `boot` are the direct answer to "did I actually boot into what I just wrote."

`boot` also carries **`platform_devices`** (#305) -- `esp`, `root_a`, `root_b`, `config`, `containers`, each the block device that partition resolved to **this boot**, read from the GPT partition labels `cix-install.c` writes rather than assumed from a device name. An empty string means no partition carrying that label was found on any disk, which is the normal answer for a dev/test daemon that is not an installed system and the thing to look at on one that is.

A sixth field, **`root_disk`** (#427), names the whole disk those five were resolved *on* -- `vdb`, say, or `""` when the running root is not on a block device. A GPT label is not unique: attach a second Cix disk, or a clone of this one, and two partitions carry `cix-config`, with nothing in the label to say which belongs to the running platform. So the lookup searches the disk the kernel mounted `/` from first (all five platform partitions are on one disk by construction, and the kernel has already decided which disk that is), and falls back to scanning every disk only when there is no root disk to scope to -- which is the normal case for `cix-recover`, whose `/` is the ISO it booted from. Read `root_disk` alongside the five devices rather than instead of them: five device paths read off the wrong disk look exactly like five off the right one, and this is the field that tells them apart.

It is reported here because it was otherwise visible only on stderr -- the serial console on an installed box -- and the failure it guards against is a disk coming back under a different name, which is exactly the situation in which nobody has a serial console to hand. A fully-installed host used to panic in a reboot loop when its disk enumerated as `sda` instead of `vda`; the labels never changed, and now nothing downstream assumes the name. The log store is not an option for these: they are resolved before anything is mounted, and the store lives on the very partition being resolved. `cixctl boot` prints one line per partition.

**`GET /system/assembly` is where control-plane assembly reports itself ([ADR-0230](../adr/0230-the-five-lifecycle-domains.md), issue #182).** These fields used to sit on `/system/boot`, whose subject is *what booted* — reporting there on *what is being built* meant an operator watching a deploy had to know that assembly is a side effect of a hostbuild named `cix` and is observed somewhere else. ADR-0230's rule is that status belongs to the thing that is happening, never to a neighbour that happens to know about it; this is its first application, and the fields moved rather than being duplicated.

`started_generation`/`completed_generation`/`running` (ADR-0105) are a real freshness signal for the server-side assembly every successful `cix` hostbuild starts by itself, with or without `--deploy` (ADR-0057) — `cixd-root.squashfs` existing at the hostbuild's `artifact_path` is not the same as it being *this* round's own fresh build, since that file is a leftover from whichever assembly last succeeded. `completed_generation` only ever advances on a real, confirmed success; `--deploy` captures it as a baseline before triggering anything and waits for it to advance past that baseline (`running` distinguishes "still working" from "gave up, that attempt failed") rather than trusting file-exists.

The four `image_*` fields (#481) are what is *actually at that path*, `stat()`ed on every request rather than remembered — and they exist because the three counters above are not. All three live in the daemon's memory, and deploying an assembled root ends in a reboot, so the normal state of a host that has just booted the thing it assembled is `{"running": false, "started_generation": 0, "completed_generation": 0}` — byte-identical to a host that has never assembled anything in its life. Both readings are honest about what *this daemon process* has done; neither says anything about the file, which is the thing the operator's next command stages. That gap is how a possibly-half-written root came within one expired auth token of being staged and booted.

So the file answers for itself. `image_present` and `image_bytes` are its `stat()`. `image_mtime` is the freshness fact that outlives the reboot: an operator who knows when they started a build can tell this root from an older one without needing the daemon to remember. `image_complete` asks the same question `POST /system/update` asks before staging — squashfs's own on-disk magic — so a client learns here whether that call can succeed, instead of discovering it from a `409`. None of the four is persisted, for the reason [`GET /system/iso`](#building-a-fresh-installer-iso-server-side)'s `built_version` is not: a stored claim about a file is a second source of truth able to disagree with the file.

Since #481 an assembly writes to `cixd-root.squashfs.partial` and `rename(2)`s onto the final name only once `mksquashfs` has exited successfully, so `image_present` implies `image_complete` on a current build, and a failed or interrupted assembly leaves the *previous* root in place — untouched, whole, and the one the machine is currently running from. `image_complete` stays reported anyway, because a host upgraded from an older build can still be carrying a fragment an interrupted assembly left at that path.

`refused` says why the last assembly asked for never started, or is `null` ([ADR-0367](../adr/0367-a-recipes-outputs-are-packages.md)). A root's `/usr/bin/cixctl` comes from the `cixctl` package the same `cix` build produced, which that build caches beside itself; a host whose installed `cix` hostbuild left no such package cannot assemble from it, and `completed_generation` will not move. Without this field a deploy waiting on that counter would see only that nothing happened. `POST /system/assembly` answers the same case with `409` and the same sentence, and the host roll stops naming it.

`image_path` is where that assembled image actually is, so a client never has to compose the path itself. It used to sit inside the `cix` hostbuild's own artifact directory, and `--deploy` built the path from `artifact_path` — which meant the published artifact carried a ~10 MB squashfs and a ~12 MB staging tree on top of ~1.5 MB of real package content, taking `cix` from 561 KB to 22.8 MB (issue #178). The assembly output lives beside the artifacts now rather than inside one, and the daemon reports where.

**`POST /system/assembly` asks for one (issue #308).** The GET above reported on something no operator could request. Assembly happened only as a side effect of a hostbuild named `cix` completing, so re-assembling a root — after building an image one of its staging arguments reads from, say — meant inventing a new `cix` version whose code had not changed, because `POST /pkg/hostbuild` answers an already-installed version with `409 {"error":"package is already installed"}`. That cost is not theoretical: staging kernel modules into the root ([ADR-0266](../adr/0266-the-module-tools-are-an-image-the-module-tree-is-the-kernels.md), issue #347) needs one assembly to run under a daemon that knows how to stage them, and reaching it consumed a version number that existed for no other reason.

It runs the same assembly the hostbuild path runs, from the same `cix` artifact directory, with the same arguments — nothing about how a root is assembled changes, it simply becomes reachable. `202` and returns immediately; poll the GET and wait for `completed_generation` to pass the value you captured beforehand, exactly as `--deploy` already does. `409` if an assembly is already running (refused rather than queued: two `mkbootroot` processes writing the same output squashfs produce a root that is neither). `404` if this host has never completed a hostbuild of `cix`, since ADR-0057 assembles with that round's own freshly built `mkbootroot` and there is none.

## User namespaces: secure by default (ADR-0207)

Every container created without an explicit `userns` field gets its own user namespace — its root mapped onto a dedicated host subordinate-ID range, so a namespace-boundary escape lands as an unprivileged host user, not host uid 0. This is the platform default on a fresh install; `"userns": false` on the create opts a container out, and `PUT /system/daemon-config {"userns_default": false}` restores opt-in platform-wide for operators who need it.

Three rules keep this predictable rather than surprising:

- **The per-container field always beats the default, in both directions.** The platform itself uses the opt-out for its own build/hostbuild containers — trusted internal infrastructure running this project's own checksummed recipes, with no security case for isolating them from the host they build on.
- **A container's mode is pinned at creation.** The resolved value is written into its persisted definition exactly as `image_version` is, so flipping the platform default never changes an existing container on its next restart — a restart that silently swapped a container's isolation mode (and with it its whole storage layout) is precisely the failure the pin exists to prevent. The container object reports its actual mode in its own `userns` field.
- **A host whose kernel or LSM cannot do user namespaces fails loudly at create**, not silently downgraded — a security default that quietly turns itself off is not a default.

## Rolling back: boot a slot once

```
POST /v1/system/boot/next
{"slot": "b"}
```

Before this existed, the answer to "this update is bad, go back" was to wait for the boot counter to exhaust over three reboots, or reinstall (#154).

**The obvious workaround is worse than the problem, which is why this is an endpoint rather than advice.** Repointing the loader `default` at a slot looks like the way to force it — but `default` is *sticky*, so the **next** update stages the *other* slot, matches nothing, and silently never boots. That mistake was made on a real host during this project's own deploy and had to be reverted.

A one-shot has the property that matters for rollback: it **self-clears**. A machine that fails to come back falls back to ordinary selection on its own rather than staying pinned to a broken slot.

- Sets the same `LoaderEntryOneShot` EFI variable systemd-boot itself defines. The value is the entry id in the same spelling — `.conf` kept, any boot counter stripped, so a file named `cix-b+3.conf` is armed as `cix-b.conf`.
- **A slot with no loader entry is refused (`409`), not armed.** Booting into an entry that does not exist needs a console to recover from — precisely the situation this endpoint exists to avoid.
- `DELETE` is idempotent: disarming an already-disarmed machine is the desired state, so it is safe to call blindly.
- Needs a real EFI system. Where `efivarfs` is absent or read-only — including a dev sandbox, which mounts `/sys` read-only — arming returns `409` saying so rather than failing obscurely.
- Distinct from `PUT /system/esp`, which sets the *persistent* default. Use that to fix a wrong pattern; use this to steer one boot.
- `GET /system/esp` reports an armed one-shot in `boot_next`, and its `selected_entry` follows it. It has to: a one-shot overrides the default pattern entirely, so reporting the pattern's choice while one is armed would name the wrong entry.

**This endpoint's own boot manager support has a real history worth knowing before trusting it.** It was written and tested against real systemd-boot, which does read `LoaderEntryOneShot`. Two days later, ADR-0215 replaced systemd-boot with this project's own freestanding `cix-boot.efi` (`image/src/cix-boot.c`) — a from-scratch UEFI boot manager that imitates systemd-boot's on-disk *entry* format but, until issue #469, imitated none of its EFI-variable interface. The daemon side kept writing a real, correctly-formed NVRAM variable; nothing on the machine ever read it back. Confirmed dead end to end on 192.168.15.95, 2026-09-14: armed `cix-b.conf`, rebooted (a genuinely fresh boot, not a stale response — `kmsg` showed the reset), and the machine came back on the slot it was already running. #469 fixed `cix-boot.c` to read and consume the variable, matching what this section always documented. `PUT /system/esp {"default": ...}` had the same problem for the same root cause -- `cix-boot.c` had never parsed `loader.conf` at all -- and #467 fixed that separately: a minimal freestanding glob matcher and a small `loader.conf` reader, proven live the same way boot-next was -- a pattern naming only the non-running slot genuinely steered a real reboot there. `timeout` stays a deliberate no-op: it bounds an interactive menu's countdown, and this bootloader has no menu at all, so there is nothing for it to bound.

`cixctl boot next [a|b|clear]` is the CLI surface; with no argument it reports what is armed.

## Replacing the boot manager itself

```
POST /v1/system/boot/manager
{"path": "/var/lib/cix/rebuildable/artifacts/cix/cix-boot.efi"}
```

or `{"url": "...", "sha256": "..."}` for the daemon to fetch it instead — the same shape as `update`'s own `image_url`/`image_sha256`.

This is the one file every future boot depends on, for **both** A/B slots at once — unlike the root squashfs and kernel, there is no per-slot fallback if a bad binary lands here. So it is never touched by `update`, and the write itself is staged (written to a temp file on the ESP, fsync'd) then swapped in with two renames rather than truncated in place; the outgoing binary is kept as `\EFI\BOOT\BOOTX64.EFI.bak` (not restorable through this API — that needs the ESP mounted outside the running host, the same recovery path #469 itself needed once).

Refused (`400`) unless the resolved file starts with the PE `MZ` magic and falls in a plausible size range — a shallow check, not a real PE parse, matching the same gate `cix`'s own recipe already applies to its own build output. Deliberately does **not** reboot, same as `update`: `GET /system/boot/manager` reports what is now installed (size, sha256, whether a backup exists) so an operator can verify before committing to a reboot that actually exercises it.

The fetch and the install run off the daemon's event loop (#633): a `url` fetch is bounded only by the shared curl guards, which is minutes in the worst case, and it used to hold the whole control plane for that long. The request waits in a helper child and is answered when the binary is installed. One install runs at a time, so a second is `409`; a `503` with `Retry-After` means no helper could start, and nothing was written.

`cixctl boot manager [--path=FILE | --url=URL --sha256=HEX]` is the CLI surface; with no argument it reports what is currently installed.

## Host + package updates

```
POST /v1/system/update
{"image_path": "/var/tmp/new-root.squashfs", "kernel_path": "/var/tmp/new-bzImage"}

POST /v1/system/update
{"image_url": "http://192.168.15.31:8080/cix-root-2.0.2.squashfs",
 "image_sha256": "3f7a...c1"}
```

- **`image_url` is how a real installed host actually updates itself (#141).** The `image_path` form assumes someone can already put a multi-megabyte file on the box — but an installed Cix host has no shell and no `scp` target, and the API's own 1 MiB request cap rules out sending a squashfs as a request body. That left `/system/update` unable to update the control plane of the machine it runs on, and every deploy in this project's history routed around it instead. With `image_url` the daemon fetches the image itself, writes it to its own staging path, and from there the existing `image_path` logic runs unchanged — one staging code path, not two. `image_sha256` is **required** alongside it and verified before the image is used anywhere: this call writes a boot slot, so an unverified image would only be caught at the next reboot, which is the worst possible moment to catch it. The daemon resolves the URL itself, so on a host with no working upstream resolver (see [`/system/resolv`](#the-hosts-own-outbound-dns-resolver-adr-0076)) only a literal IP will work. `image_url` and `image_path` are alternatives — give one, not both.
- `image_path`/`kernel_path` are local paths the operator has already transferred onto the box (e.g. `scp`, or a hostbuild artifact already sitting on this same host — see [Hostbuild](#hostbuild-standalone-artifacts-instead-of-merging-into-an-image) above) — there is no upload endpoint; see ADR-0031 for why. Both are optional, but at least one is required — update just the root, just the kernel, or both together in one call. Writes whatever's given onto this daemon's own **inactive** A/B slot (the other one from whichever it's currently running as — `--slot=a` or `--slot=b`) and stages a fresh loader entry with a fresh boot-counter. The kernel is per-slot too (`cix-bzImage-a`/`cix-bzImage-b` on the ESP, both pre-staged identically at install time, ADR-0032). Omitting one of `image_path`/`kernel_path` no longer leaves the inactive slot's own existing copy stale (ADR-0095) — the omitted half is auto-filled from the **active** slot's own currently-running copy instead, so a root-only update still pairs with a kernel that's known-good (already booted), never a leftover from an earlier cycle; the response's own `updated` array is always `["root", "kernel"]` for exactly this reason — both genuinely are fresh in the inactive slot after the call. `400` if this daemon has no `--slot=` (not a real installed system), neither path is given, either path doesn't exist/isn't readable, or either file fails its own on-disk magic check (squashfs's `"hsqs"`, or a bzImage's boot-sector/`setup_header` magic) — checked for both before either is written, so a bad `kernel_path` never leaves a good `image_path` half-applied.
- **A root is staged with the kernel its modules are for (cix#568).** The control-plane root carries the kernel's modules, and a kernel loads only modules built for its own release. An assembly records those releases beside its root as `<image>.kernel-releases`. When the kernel this call would stage reports another release (in its bzImage setup header, which is what `uname -r` will say), the kernel hostbuild's `bzImage` is staged instead when it is that release. Otherwise the answer is `409`, naming both releases, and nothing is written. Before this, a hand deploy of cix made after a kernel hostbuild, but before rebooting onto it, paired the new modules with the running kernel. That host boots and confirms, since cixd loads no module, and then cannot load a driver. A root with no record (built elsewhere, or by an older assembly) pairs as before. A kernel given alone is refused (`409`) when the running root carries modules and none are for its release. Staged alone, it takes the running root forward (ADR-0095), whose modules are for the running kernel. `POST /system/iso` checks the same pairing between the root and the kernel artifact it puts on the installer.
- Response includes `"updated"`, always `["root", "kernel"]` (see above).
- **The slot is written off the daemon's event loop (#631).** The fetch, the checks and the writes run in a helper child while the request waits, so the answer still comes when the slot is written, and the daemon serves everything else meanwhile. Measured before it on 192.168.15.95: 946 ms of event loop for a 13 MB root, and an `image_url` fetch held it for as long as the peer did. One slot is written at a time: a second update, or one that arrives while the nightly host roll stages, is a `409`. A `503` with `Retry-After` means no helper could start, and nothing was written. Every boot entry for the slot is removed before the first write and the new one is written after the last, so a reboot part way through boots the running slot.
- Deliberately does **not** reboot — call `POST /system/reboot` separately once ready to cut over; the existing boot-counter/`confirm_boot()` machinery, entirely unchanged, decides whether the fresh slot sticks.

See [`docs/guides/kernel-build-and-ab-updates.md`](../guides/kernel-build-and-ab-updates.md) for the full build → write → reboot → confirm runbook, and [`docs/guides/staying-updated.md`](../guides/staying-updated.md) for the day-to-day operational picture (this endpoint plus package updates below, together).

```
POST /v1/pkg/update-all
```

- Finds the first installed package (across every image) whose recipe's version has drifted and starts an upgrade for it, reusing `POST /pkg/install {"upgrade": true}`'s entire existing mechanism — `202` with the started package's state, or `200 {"status": "nothing to update"}` if everything's already current. Starts at most one job per call (a deliberate, still-current design choice, independent of ADR-0157's own concurrency ceiling — each call finds and starts exactly one drifted package, `409` only if every pkg-build chain slot happens to already be busy); call again to find and start the next drifted package, repeating until the whole backlog drains.

## This install's identity (site config)

```
GET /v1/system/site
```

A real, operator-configurable `instance_name`/`site_name`/`domain_suffix` triple (ADR-0046). `instance_name` labels this specific install (dashboard header, CLI, backup bundle) and is always non-empty (defaults to `"cix"`); `site_name`/`domain_suffix` are client tooling's own suggested-FQDN pair (`<name>.<site_name>.<domain_suffix>`, or `<name>.<domain_suffix>` when `site_name` is empty) offered by default when creating a DNS record or issuing a PKI cert with a bare (dot-free) name — a convenience only, never enforced: DNS records and PKI SANs remain plain operator-supplied strings, unaffected by this endpoint's own value once explicitly given with a `.`. Always `200`s — defaults (`"cix"`/`""`/`"internal"`) apply until the first `PUT`.

```
PUT /v1/system/site
{"instance_name": "cix1", "site_name": "lab1", "domain_suffix": "internal"}
```

`instance_name`/`domain_suffix` are required; `site_name` is optional (omitting it entirely is equivalent to `""`, meaning no site tier — a single-site deployment). On success, also best-effort reissues this install's own `"host"` PKI leaf if a root CA is already bootstrapped, and reconciles a single auto-maintained DNS record for the same FQDN if this daemon was started with a real, specific `--bind=` address (not `"0.0.0.0"`/`"127.0.0.1"`, neither of which has one single correct address to publish) — both never fail this request even if they themselves fail. The DNS record is also reconciled once at every daemon startup, so it exists without needing a `PUT` after every restart.

## Backup and restore

```
GET /v1/system/backup
```

Bundles platform *configuration* state — container definitions, networks, DNS records, package install state and recipes, the volume registry, and site config — as one response. **Read this carefully before relying on it for disaster recovery:**

- **Does NOT include workload data.** Each container's own persistent data (a git host's repos, a resolver's zone files, a metrics database) is that container's own concern, backed up with its own native tooling. This endpoint has no way to reach into another container's filesystem and never tries to.
- **Includes the volume registry, but not volume contents.** Which volumes exist and where they are placed is configuration and is in the bundle — it has to be, because container definitions reference volumes by name and an unknown name is a hard `400` ([ADR-0183](../adr/0183-persistent-volumes.md)), so a bundle without it restores onto a box where every container with a volume fails to start. What a volume *holds* is workload data and falls under the previous bullet: a restore recreates the volumes empty, and refilling them is yours to do, the same as image content below.
- **Does NOT include image rootfs content.** Since everything is compiled from source, an image's content is reproducible by re-running `pkg install` for whatever `pkg_installed` records — this bundle is the "shopping list" (what should be installed, where), not the built bytes. Getting all the way back to a fully-populated system after a restore means re-running those installs, not something this endpoint does for you automatically.
- **Carries only the recipes no source can give back** ([ADR-0351](../adr/0351-a-backup-carries-only-the-recipes-no-source-gives-back.md)). A package a recipe source owns is left to that source, since git is authoritative for it ([ADR-0324](../adr/0324-many-recipe-sources-and-many-package-repositories.md)); `source_recipes_included` is always `false` and says so. What is carried is every version of a package no source owns, one published with `pkg recipe add` or on a host with no source. A restore starts a recipe sync for the rest and reports it in `recipe_sync`. Until 0.2.57-581 the bundle carried every stored recipe, 13.2 MB of 18.5 MB on 192.168.15.95.
- **Made off the event loop** (#630). The bundle walks the whole recipe store, so it is built in a helper child while the request waits, one backup at a time with up to 4 more waiting, shared with `snapshot-now`; beyond that the answer is `503` with `Retry-After`.
- **Never touches PKI, at all**, and says so: `pki_included` is always `false`. The CA private key (and every issued leaf certificate's own key) is never returned in the clear (see [PKI](#pki-a-ca-chain-and-issued-leaf-certificates) above) — that rule isn't bent or partially relaxed here. The PKI store is carried separately by `POST /v1/pki/export`, encrypted under a passphrase ([ADR-0281](../adr/0281-the-ca-leaves-the-box-encrypted-or-it-is-lost.md)).

```
POST /v1/system/restore
{"container_defs": "...", "networks": "...", "dns_records": "...", "pkg_installed": "...", "pkg_recipes": {"hello": "..."}, "site_config": "..."}
```

The reverse of `GET /system/backup` — same shape, every field optional and independent (at least one required), so you can restore just container definitions, just networks, or the whole bundle. Every field is validated (must itself parse as JSON, or for `pkg_recipes`, must be an object of strings) *before* anything is written, so one bad field can't leave the others half-applied — but a real disk-write failure partway through (checked separately, after validation) can: fields already written before a failing one are not rolled back.

The `200` is `{"status": "restored", "recipe_sync": "..."}`: the one thing a restore starts is a recipe sync, so the recipes the bundle left to their sources come back without waiting for the schedule. `recipe_sync` says whether it started, was already running, or found no source configured, and is never a failure of the restore.

**Does not reboot or take effect immediately.** Restored files only get picked up on the next boot — the same startup sequence (including container autostart) that already runs every time. Call the existing `POST /system/reboot` once you're ready to actually cut over. A typical disaster-recovery sequence: boot a fresh install once (normal empty first boot) → `POST /system/restore` with your saved bundle → `POST /system/reboot` → the second boot comes up with your restored state.

`cixctl backup --output=PATH` saves the bundle verbatim (byte-for-byte, not re-serialized) for later use with `cixctl restore --input=PATH` — the same file round-trips exactly. A scheduled backup job (a container with network reachability to `cixd`, or a simple host-level cron entry — either is equally valid, this is a plain REST client either way) can run `cixctl backup` on a schedule and ship the result off-host.

### Automatic backup snapshots (ADR-0141 Phase 5)

```
GET /v1/system/backup/config
{"disk": null, "enabled": false}
```

Turns the `backup` disk role (present since multi-disk management Phase B, but until this phase a pure inert label nothing ever acted on) into a real, working mechanism. `disk: null` means no automatic snapshots are possible regardless of `enabled` — a disk carrying the `backup` role must be configured first (`POST /storage/roles`).

```
PUT /v1/system/backup/config
{"enabled": true}
```

Mirrors `PUT /system/daemon-config`'s own "only the fields given are changed" convention — set just `disk`, just `enabled`, or both. `disk` is *not* validated at PUT time (it doesn't need to already be mounted, or even exist yet) — real validation happens at snapshot time, the same "pure bookkeeping vs. real action" split every other storage-placement endpoint here already uses; check `GET .../status` for what actually happened. When automatic snapshots run is a schedule with action `system.backup` (`/v1/schedules`, [ADR-0257](../adr/0257-one-scheduler-structured-schedules.md)); `interval_hours` here is refused with a `400` saying so. With no such schedule, `POST .../snapshot-now` is the only trigger.

```
POST /v1/system/backup/config/snapshot-now
GET  /v1/system/backup/config/status
{"state": "ok", "last_attempt_unixtime": 1786600000}
```

Writes **exactly the same bundle `GET /system/backup` itself produces** — container definitions, networks, DNS records, installed-package state, the recipes no source owns (ADR-0351), site config, and (unchanged from `GET /system/backup`'s own long-standing, deliberate design) **never PKI keys/certs** — to `<mount_path>/backup.json` on the configured disk. A single, always-current snapshot, not a timestamped history: this mechanism exists to guarantee a real, fresh disaster-recovery copy always exists somewhere off the OS disk, not to be a backup-retention system in its own right. The request waits while a helper child makes and writes the bundle (#630), so `POST .../snapshot-now`'s own response *is* the resulting status object — no separate poll needed, though `GET .../status` reports the identical thing for checking after the fact or after an automatic run. `state: "never"` if no attempt (manual or automatic) has ever run this daemon lifetime.

`DELETE /v1/storage/roles/{name}` and `POST /v1/storage/{name}/format` both refuse (`409`) against the currently configured backup-config disk, the same safety net every storage-placement kind already has — reconfigure `backup-config` (a different disk, or `disk: null`) first.

## Current scope boundaries (v1, deliberate — see ADR-0007)

> **Four entries in this list were stale and are corrected below** (audited 2026-10-08). The list
> records what v1 deliberately does not do, so an entry that has since been built is worse than no
> list at all — two of these described the daemon as having no authentication and no way to build an
> image, both of which a reader could act on.

- ~~No image build/pull endpoint yet.~~ **Built.** `POST /v1/images` creates one, `pkg install`
  fills it, image recipes declare it and `image materialize` applies one end to end
  ([ADR-0311](../adr/0311-an-image-recipe-is-json.md),
  [ADR-0320](../adr/0320-an-image-policy-decides-how-its-three-copies-agree.md)). Nothing is
  provisioned onto disk out of band.
- ~~No authentication yet — loopback only.~~ **Built, and it is mandatory.** Every operation carries
  an `x-cix-permission` the contract declares, `authorize_route()` in `dispatch()` is the single
  enforcement point, and **every read needs a login** — the public set is login, logout, whoami,
  health and the dashboard's static files
  ([ADR-0317](../adr/0317-permissions-are-declared-by-the-api-contract.md)). The daemon binds a real
  management address, not loopback.
- HTTP: no keep-alive/pipelining (`Connection: close` on every response), no chunked bodies.
- Routes are set-once at creation and not echoed back or introspectable afterward; modifying them on a running container would need a new "enter another netns from outside" primitive, not built yet. See `docs/roadmap/ROADMAP.md`.
- DNS and LDAP server bindings are both persisted (ADR-0091 fixed this for DNS; LDAP's own binding table, task #725, was built with persistence from the start). DNS: only one hosts-format record type; no CNAME/MX/TXT/etc.
- PKI: no certificate revocation/CRL, no CSR-submission flow (the daemon always generates both the keypair and the cert itself). CA regeneration/rotation **is** built (`POST /pki/reset`, above) — that gap has closed since this list was first written.
- Package manager: up to `max_concurrent_jobs` (default/max 10, ADR-0157) install/hostbuild chains may run at once, but each individual dependency chain still resolves and builds serially within itself (a chain's own dependencies-then-target order never parallelizes), and `POST /pkg/update-all`'s own successive calls still compete for that same shared pool of slots — see [Package manager](#package-manager-source-based-asynchronous-installs) above; no version-constrained dependencies (any installed version satisfies a dependency).
- ~~No scheduled/periodic trigger, and no "update then reboot" chaining.~~ **Both built.** The daemon
  has its own scheduler (`cixctl schedule`), a fresh host gets a `pkg.sync` every 6 hours
  ([ADR-0316](../adr/0316-a-fresh-host-syncs-recipes-on-a-schedule.md)), and `system.roll` hostbuilds
  the kernel and cix, assembles, stages and **reboots** inside a nightly 03:00 window
  ([ADR-0327](../adr/0327-the-host-follows-its-rolling-packages-in-a-nightly-window.md)). The
  chaining this entry said did not exist is the whole of that ADR.
- Volumes ([above](#persistent-volumes-issue-88-adr-0183)) closed the "no bind-mount concept" gap this list used to record, but have no coordination for concurrent sharing between containers, and their contents are not part of the backup bundle (the volume registry is; contents have their own snapshots, [above](#backing-up-what-a-volume-holds)). (A per-volume quota WAS in this list and is built: `volume_set_quota()`, an ext4 project quota or a btrfs qgroup, with the intent persisted so it survives a restart.) Injecting a *large* binary asset or directory tree at creation time still has no home — creation-time `files` are content-inlined and bounded at 64KiB each.
- Per-connection log lines elsewhere in this daemon (the audit trail, container lifecycle events) still don't carry a peer IP the way `log_tls_error()` now does (ADR-0134) — closed for the one case that was actually flooding a real deployment's logs, not generalized to every log line this daemon writes.

## Why this file exists alongside `openapi.yaml`

One Source of Truth means the *schema* lives in exactly one place (`openapi.yaml`). This page exists only so a human (or a future CLI/web implementer) can get oriented quickly without parsing YAML first — if the two ever disagree, `openapi.yaml` wins and this page is out of date and should be fixed. Per `CLAUDE.md`'s Documentation Map, this file is updated in the same change as any `openapi.yaml` edit, never after.

A note for anyone re-auditing endpoint parity against the daemon's own source: `daemon/src/main.c`'s `dispatch()` is *not* the complete ground truth by itself. [`GET /containers/{name}/console`](#interactive-container-console-docker-exec--it-style) and [`GET /pkg/build/log`](#live-tailing-an-in-flight-package-build-task-676-adr-0101) are both real, correctly-documented endpoints, but — being WebSocket upgrades rather than ordinary request/response calls — they're handled by dedicated upgrade-detection code in the connection read loop (`try_console_upgrade()`/`try_pkg_build_log_upgrade()`) that runs *before* `dispatch()` is ever reached, not by a case inside it. A `dispatch()`-only diff will misreport both as "documented but not implemented."
