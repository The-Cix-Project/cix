# Security: PKI, HTTPS, and LDAP-backed accounts

Bootstrapping and operating this platform's internal certificate authority, turning on HTTPS for the daemon itself, issuing certs to containers, and syncing real Unix/SSH accounts from LDAP-managed users. Task-oriented — field-by-field detail lives in [`docs/api/README.md`](../api/README.md); CLI flag syntax in [`cli-reference.md`](cli-reference.md).

## Bootstrapping the CA

```sh
cixctl pki ca bootstrap --common-name="Cix Root CA" --days=3650
```

One-shot — a second call is refused (`409`); see [Rotating the whole chain](#rotating-the-whole-chain) below for the real "start over" operation. **The CA private key is never returned in the clear** — the only endpoint that carries it off the box is `pki export`, as a passphrase-encrypted bundle (see [Carrying the CA across a reinstall](#carrying-the-ca-across-a-reinstall)). Real cryptography (key generation, certificate signing) runs in the real, unmodified OpenSSL library `cixd` links, not a hand-rolled implementation and not a forked `openssl` program ([ADR-0321](../adr/0321-cryptography-is-done-in-the-linked-libcrypto.md)).

Optionally add a second, intermediate tier — requires the root to already exist:

```sh
cixctl pki intermediate bootstrap --common-name="Cix Intermediate CA" --days=1825
```

Once bootstrapped, every future leaf certificate is signed by the intermediate instead of the root automatically, transparent to the issuing call — no separate opt-in, and every fetched cert then carries the full chain (leaf + intermediate).

## Issuing certificates

```sh
cixctl pki cert create --name=svc.internal --sans=svc.internal,svc --days=365
```

`name` becomes the cert's CN and this resource's identifier — a bare name (no `.`) gets this install's own site suffix appended automatically, the same rule DNS records use. The response is the **only** place the leaf's private key is returned in the clear — `cixctl pki cert ls`/`pki cert rm NAME` never include it, and `pki export` carries it only encrypted — so save it now if you're issuing by hand. `pki cert rm` deletes the key and cert files from disk, not just the index entry.

**Automatic issuance straight into a container**, instead of issuing separately and figuring out delivery:

```sh
cixctl container run --name=web --image=myapp --pki-issue --pki-cert-dir=/etc/cix-tls --pki-days=365 --service=main=/usr/bin/some-binary
```

Issues a cert named after the container and writes `tls.crt` (mode `0644`) and `tls.key` (mode `0600`) directly into its filesystem at creation time — one-time delivery, no live resync, since a cert doesn't change after a container starts (a chain rotation, below, explicitly redelivers). Deleting the container automatically removes its cert too. Requires the CA to already be bootstrapped.

### LDAP over TLS

The directory servers run glauth (`ldap-1`/`ldap-2` below). Turning on TLS is two independent steps, and they are independent on purpose — the servers can serve TLS long before any client is told to use it, so nothing is cut over blind.

**1. The servers serve it.** Their deployments set `pki_issue: true` and enable glauth's `[ldaps]` listener on 636 against the delivered `/etc/cix-tls/tls.{crt,key}`. The certificate is staged before the container starts, so glauth never starts without an identity. Turning off the plaintext listener on 3893 (`[ldap] enabled = false`) comes last; step 4 says what has to be true before you do that.

Prove it before going further, from any container that has the CA bundle:

```sh
openssl s_client -connect 192.0.2.103:636 \
    -CAfile /etc/ssl/certs/cix-ca-bundle.pem </dev/null
```

`Verify return code: 0 (ok)` is the gate. The certificate's SANs should list the container's **IP** as well as its name — see [`docs/api/README.md`](../api/README.md#sans-a-cert-is-verified-against-the-name-you-dialled) for why the IP is what matters here.

**2. The clients use it.**

```sh
cixctl ldap config set --server-tls --server-tls-port=636 --client-tls
```

That one call configures both halves (#419, [ADR-0282](../adr/0282-glauths-listeners-are-configuration.md)): `--server-tls` is rendered into each registered glauth's own config as `[ldaps] enabled`, and `--client-tls` points the clients at it. glauth binds its listeners at startup and its config watcher reloads only records, so a **running** server adopts a listener change when it restarts — add `--restart-servers`, which restarts each registered server one at a time with the previous one back first. Off by default on purpose: a plain config PUT should never disrupt the directory that authenticates the control plane. `effective_client_uri` then reads `ldaps://<ip>:636/` instead of `ldap://<ip>:3893/`, and every consumer picks it up from that one derivation: the `nslcd.conf` the daemon renders for an `ldap_client` container (which also gains a `tls_cacertfile` line, since nslcd runs `tls_reqcert demand` and refuses everything without a trust anchor), and the `{{LDAP:URI}}` recipe token. Containers are restaged on their next create.

**3. The daemon uses it too — a separate switch, because it is a separate client.**

```sh
cixctl hostauth config set --ldap-tls --ldap-port=636
```

`cixd` is itself an LDAP client: `POST /login` with `ldap_enabled: true` binds against each entry in `ldap_servers`. With `--ldap-tls` that bind is LDAPS, verified against **this host's own CA** — read from the PKI store at the moment it dials, so a CA reset or an [ADR-0281](../adr/0281-the-ca-leaves-the-box-encrypted-or-it-is-lost.md) import takes effect without a restart (#416).

The two switches stay separate on purpose. `client_tls` configures the clients inside containers; `--ldap-tls` configures the daemon. They can point at different ports, and a single flag could never correctly serve both — see [`docs/api/README.md`](../api/README.md#ldap-over-tls-two-switches-two-different-clients).

Two guards worth knowing:

- `--ldap-tls` together with `ldap_enabled` on a host with no root CA is refused **409** — there would be nothing to verify against, and a saved config where every login silently fails its handshake is worse than a refused one. The flag alone, without `ldap_enabled`, is accepted, so you can set it first and enable the backend after bootstrapping the CA.
- If the CA is reset out from under an already-saved `ldap_tls` config, the daemon does **not** quietly fall back to a plaintext bind. It declines to bind at all, logs why, and `POST /login` falls through to the local user records — a configuration that asked for TLS never becomes a cleartext credential on the wire.

A failed handshake is a connect-class failure, so the next configured server is tried and, if none answers, local authentication applies. The OpenSSL error text goes to the log store (`GET /system/logs`, source `ldap`), because an unexplained fallback looks exactly like a wrong password.

**4. Then, and only then, the plaintext listener comes down.** With every client population on LDAPS — the containers via `effective_client_uri`, the daemon via `ldap_tls` — the deployments set `[ldap] enabled = false` and keep only `[ldaps]` on 636. Check it on each server by its own address: an `ldapsearch` bind over `ldaps://…:636` succeeds, the same bind over `ldap://…:3893` is refused, a wrong password over 636 gets 49, and `id <user>` inside an `ldap_client` container still resolves through nslcd. Order matters in one direction only: turning 3893 off before the clients move breaks authentication, while leaving it on after they move only leaves an unused door open.

Applying a new deployment version re-applies it in place and restarts the container through the rolling restart ([ADR-0392](../adr/0392-a-deployment-is-re-applied-in-place-and-keeps-its-secrets.md)); give the two servers a common `roll_group` so they never restart together. The restarted server comes back with the record set already rendered into its config (#418).

### An identity that must outlive the container: `--pki-cert`

`--pki-issue` is right for a leaf TLS certificate, because a cert identifying a service *should* stop working once that service is gone — and a TLS client verifies the CA rather than the specific leaf, so the cert being reissued on every rebuild costs it nothing.

An **SSH host key is the opposite case.** SSH is trust-on-first-use: the client pins the exact key bytes in `known_hosts` and reports any change as a possible attack. A cert owned by the container is deleted along with it, and a `--follow-rolling` rebuild is a delete-and-recreate, so an SSH host key delivered via `--pki-issue` changes on every image update and warns every operator who connects.

Create the identity once, then hand it to the container without giving it ownership:

```sh
cixctl pki cert create --name=jump-ssh --sans=jump-ssh --days=730
cixctl container run --name=jump --image=jumpbox --pki-cert=jump-ssh --pki-cert-dir=/etc/cix-tls ...
```

The delivered files are identical to `--pki-issue`'s, so a service config written for one works unchanged with the other. Nothing deletes the cert when the container goes — which is the point, and also means retiring the service means `pki cert rm` deliberately. The named cert must already exist and the two flags are mutually exclusive; both are refused with a `400` before the container is created. See [ADR-0280](../adr/0280-a-certificates-identity-and-its-lifetime-are-separate-concerns.md).

This install also always keeps its own `"host"` leaf current, auto-reissued whenever site identity or the CA chain changes — nothing to request separately.

### Renewal

Certificates renew themselves in the last third of their life, with the same key and names, and the containers that use them restart onto the new one, one member of a roll group at a time ([ADR-0431](../adr/0431-certificates-renew-themselves.md)). There is nothing to schedule. The CA and the intermediate are not renewed.

## Carrying the CA across a reinstall

PKI state lives at `/config/state/pki`, on the `cix-config` partition. That means the CA survives a reboot, an A/B update and a rolling rebuild — but **`cix-install` formats that partition** unless it finds a CA there (below), and the host is shell-less, so there is no host-level copy to fall back on.

Two independent protections, because they cover different failures.

**Export it, before you need it.** This is the one that survives a dead disk or a move to new hardware:

```sh
cixctl pki export --out=cix-ca-backup.enc
```

It prompts for a passphrase (twice — a mistyped one produces a bundle nobody can ever open, and you would not find out until the reinstall you needed it for). The bundle is the **whole store** — root, intermediate if you have one, and every leaf with its private key — AES-256-CBC encrypted. The daemon never stores the passphrase, so **losing it loses the bundle**. Keep the file off the box; `cixctl` writes it `0600` for you.

The whole store rather than just the CA is deliberate: the certificates [`--pki-cert`](#an-identity-that-must-outlive-the-container---pki-cert) exists for are exactly the ones nothing would reissue. An SSH host key is a durable identity, so restoring only the CA would rotate precisely the key that mechanism exists to keep stable. Owned leaves come too, which is what makes a restore hold for `--pki-issue` containers as well — when one is recreated, its issuance finds the restored cert and keeps it.

Restore into a **fresh** install, before anything bootstraps a CA:

```sh
cixctl pki import --in=cix-ca-backup.enc
```

**Order matters, and there is no way round it.** Import is refused with `409` once a CA exists, the same one-shot posture `pki ca bootstrap` has — replacing a live trust root would invalidate every certificate the install has issued. `pki reset` regenerates rather than deletes, so there is **no path from a bootstrapped CA back to an imported one**. Import first, then `cixctl restore --input=PATH` for the rest.

Since the passphrase travels in the request body, make that call over **HTTPS**.

Containers still holding certs delivered from the previous store are not restaged by an import — recreate them, or reboot.

**And if you forgot to export**, the installer covers the common case on its own: it mounts `cix-config` read-only, and if it finds a CA there it **keeps the partition rather than formatting it**, saying so on the console. That only helps when the disk is intact and the layout unchanged, which is why it is not a substitute for an export. `--wipe-config` forces the format.

## Turning on HTTPS for the daemon itself

Requires a bootstrapped root CA first (`cixctl pki ca bootstrap`, above) — the daemon reuses its own already-issued `"host"` leaf rather than a separate certificate:

```sh
cixctl daemon-config set --https-enabled=true
```

Starts a second, independent listener on `--https-port=` (default `443`), live immediately. `daemon-config` owns only the ports and HTTP/HTTPS exposure; *where* `cixd` listens off-box is the management address ([`networking.md`](networking.md#the-management-network)). Full contract: [`docs/api/README.md`](../api/README.md#http-https-and-the-listen-port).

## Letting this host trust your own CA

The section below is about your devices trusting this host. This is the other direction: this host reaching servers of yours that a CA of your own certifies, such as a site forge serving recipes over HTTPS ([ADR-0350](../adr/0350-a-host-trusts-its-operators-ca-by-registration.md)). Out of the box the host trusts public roots only, which is all the public catalogue and cache need.

```sh
cixctl trust-anchors add --file=site-root-ca.pem   # the CA's certificate, never its key
cixctl trust-anchors ls                            # fingerprint, kind, expiry, subject
cixctl trust-anchors rm <fingerprint>
```

or **Host › Configuration › Trust Anchors** on the dashboard. Register the CA's root and, unless the server sends its intermediate itself, the intermediate as well, one certificate per `add`. A server that sends only its own certificate cannot be verified from the root alone: measured against a forge on 2026-10-23, the root alone failed with curl exit 60 and the intermediate made it verify. It takes effect for the next fetch, with no reboot, and stays on this host: it never enters the installer image. A registered CA can vouch for any server to this host, so register only CAs you control. It is kept in the system backup and the config document, and a factory reset removes it.

## Trusting the CA on your own device

This install's root CA is private and self-signed — nothing trusts it by default, so a browser or OS hitting `https://<box>:<https-port>/` (the web dashboard, or a direct API call) shows a certificate warning until you trust it once, on each device you connect from. This is expected, not a bug: it's the same reason `curl` needs `--cacert` for a self-signed endpoint. An untrusted browser doesn't just show a warning once — every poll the dashboard's own JavaScript makes (every 2 seconds, and this daemon never does HTTP keep-alive, so each one is a fresh TLS handshake) fails the same way, which can flood `GET /system/logs` and the physical console with `https handshake failed` warnings fast enough to crowd out everything else (ADR-0134 rate-limits the logging itself, but trusting the cert is what actually stops the failures).

**Get the certificate**: web dashboard's System > PKI > Root CA page has a "Download certificate (.crt)" button once the CA is bootstrapped — or fetch it directly:

```sh
cixctl --json pki ca show | python3 -c 'import json,sys; print(json.load(sys.stdin)["cert_pem"])' > cix-root-ca.crt
```

Trusting the **root** is enough even if you've also bootstrapped an intermediate CA (System > PKI > Intermediate CA has its own download button too, but you don't need to separately trust it) — the HTTPS listener sends the full leaf+intermediate chain on every handshake (ADR-0136), so a client that trusts only the root can validate the whole path.

**Trust it** — steps differ by platform, since there's no single OS-wide trust store:

- **Windows**: double-click the downloaded `.crt` file → **Install Certificate** → **Local Machine** (needs admin, trusts it for every user) or **Current User** → **Place all certificates in the following store** → **Trusted Root Certification Authorities**.
- **macOS**: open **Keychain Access** → **File > Import Items** → select the file (imports to the login keychain by default) → find it in the list, double-click it → expand **Trust** → set **When using this certificate** to **Always Trust** → close (prompts for your password).
- **Linux, system-wide** (curl, most non-browser tools): `sudo cp cix-root-ca.crt /usr/local/share/ca-certificates/ && sudo update-ca-certificates` (Debian/Ubuntu); `sudo cp cix-root-ca.crt /etc/pki/ca-trust/source/anchors/ && sudo update-ca-trust` (Fedora/RHEL).
- **Firefox** (any OS — it keeps its own trust store, independent of the OS one above): **Settings > Privacy & Security > Certificates > View Certificates > Authorities tab > Import** → select the file → check **Trust this CA to identify websites**.
- **Chrome/Edge**: uses the OS-level trust store on Windows/macOS (the steps above cover it) and, on Linux, typically the same NSS database Firefox uses — the Linux system-wide step above is usually enough, but if it still isn't trusted, import it the same way as the Firefox step, into Chrome's own **Settings > Privacy and security > Security > Manage certificates**.

**If a browser still shows a warning after trusting the root**, and you're connecting by bare IP address (`https://192.0.2.10/`) rather than a hostname: the daemon's own auto-issued `"host"` leaf certificate only carries this install's DNS FQDN as its Subject Alternative Name (`GET /pki/certs/host`'s own `sans` field), not the raw IP — a browser doing strict hostname verification will flag that as a *different* warning (hostname mismatch, not "untrusted") even with the chain fully trusted. Reach the box by its FQDN instead (whatever your own DNS setup resolves it through), or accept the mismatch warning if IP access is what you need. The `"host"` leaf is reissued automatically with the FQDN as its only SAN (`reissue_host_pki_cert()`, `daemon/src/api_pki.c`), so an IP SAN cannot be added to it; `pki cert create` does accept IP SANs for certificates you issue yourself.

Once trusted, no further action is needed — the same cert (or its successor after a [chain rotation](#rotating-the-whole-chain), which requires re-trusting) is presented on every future connection to this install.

## Rotating the whole chain

`pki ca bootstrap`/`pki intermediate bootstrap` are deliberately one-shot and refuse a second call — this is the real, explicit "start over":

```sh
cixctl pki reset --root-common-name="Cix Root CA - lab.internal" --intermediate-common-name="Cix Intermediate CA - lab.internal"
```

Destructive: deletes the root (and intermediate, if any) and every leaf's on-disk key/cert, re-bootstraps them fresh, then reissues every leaf that was tracked beforehand — same name/SANs/owner, a genuinely new keypair and validity period each. Any leaf owned by a still-live, auto-delivered container is automatically redelivered afterward so a running service's `tls.crt`/`tls.key` don't go stale.

**To fix a root's extensions, reissue it rather than reset it.** A root CA carries `keyUsage=critical,keyCertSign,cRLSign`; a strict verifier (Python 3.13, for one) refuses every chain under an older root without it. `cixctl pki ca reissue` re-issues the root with the same key, subject and expiry, so nothing it signed changes and nothing that trusts it has to trust a new root ([ADR-0395](../adr/0395-a-root-ca-carries-key-usage-and-is-reissued-with-its-key.md)). `pki reset` makes new keys, and every machine that trusts the old root would have to trust the new one.

## LDAP-backed accounts

Register a running LDAP server container (`glauth`, this platform's standard integrable provider — real `fsnotify` config-watching, no signal needed on every write) so the user/group CRUD below has somewhere to render into:

```sh
cixctl ldap server register --container=ldap1 --config-path=/etc/glauth/glauth.cfg
```

Cix itself stays the source of truth for every user and group — a create/update/delete re-renders the full current set into every currently-registered, currently-running server's config file, preserving everything above the managed section (the operator's own backend/TLS settings) byte-for-byte.

```sh
cixctl ldap group add --name=superheros --gidnumber=5501
cixctl ldap user add --name=j_doe --primarygroup=5501 --mail=j.doe@cix.internal --password=dogood
```

`uidnumber`/`gidnumber` are optional — auto-allocated from a configurable floor (`cixctl ldap config show`/`set --start-uid=N --start-gid=N`, default `10000`, changing it only affects future allocations). A password, if given, is bcrypt-hashed on the daemon side (ADR-0144) — never stored or returned in plaintext, only a `password_set` boolean is exposed.

### Real SSH accounts on a jump box (ADR-0144 task #838)

`sshd` queries LDAP live at connection time — real password auth via `pam_ldap.so`'s own bind-as-user check, real pubkey auth via a live `AuthorizedKeysCommand` `ldapsearch` for the user's `sshPublicKey` attribute. Not a `cixctl` one-liner: the target container needs `openssh` built `--with-pam` plus `linux-pam`/`nss-pam-ldapd` already installed, and real per-container config (`/etc/nslcd.conf`, `/etc/nsswitch.conf`, `/etc/pam.d/sshd`, `UsePAM yes`/`AuthorizedKeysCommand` in `sshd_config`) staged via `files[]` at creation time — see [`docs/api/README.md`'s "Real, live-LDAP SSH login"](../api/README.md#real-live-ldap-ssh-login-adr-0144-task-838) for the full field-by-field setup, and [ADR-0144](../adr/0144-host-authentication-and-real-ldap.md)/[ADR-0145](../adr/0145-retire-file-rendered-ssh-target-sync.md) for why it's built this way.

**Which users may log into which container has host defaults and per-container overrides** ([ADR-0414](../adr/0414-who-may-log-in-has-host-defaults-and-container-overrides.md)). The host's defaults are `cixctl ldap config set --login-allow-group=NAME --login-deny-group=NAME` (`--no-login-allow-groups` / `--no-login-deny-groups` clear them); a container that declares `--ldap-allow-group=` or `--ldap-deny-group=` replaces them, and a deny always wins. With neither, a container created with `ldap_client` accepts every account in the directory. The decision is enforced by `nslcd` itself via a `pam_authz_search` in `/etc/nslcd.conf`, which is rendered only when the container starts, so a changed default reaches a running container at its next start (`ldap_login.applied` in its read says whether it has). A group a login list names cannot be renamed or deleted (409). The login shell and home follow the same order: the container's `--ldap-login-shell=` / `--ldap-login-home=`, then the user's own record, then the host's `--login-shell=` / `--login-home=` ([ADR-0415](../adr/0415-a-login-shell-and-home-have-host-defaults-and-container-overrides.md)):

```sh
cixctl container run --name=jumpbox1 --image=jumpbox \
  --ldap-client --ldap-allow-group=jumpusers --ldap-allow-group=admins \
  --service="sshd=/usr/sbin/sshd -D -e"
```

Every named group must already exist, or creation is refused naming the offending one — a typo there would otherwise render a filter matching nobody and lock the container out completely. See [`docs/api/README.md`'s "Who may log in here"](../api/README.md#who-may-log-in-here-ldap_allow_groups-issue-76) for the rendered filter and the full rule set.

`nslcd` and the `AuthorizedKeysCommand` script both need a real bind identity with search capability — grant one via `--can-search` on a dedicated service account, never a human login account:

```sh
cixctl ldap group add --name=service-accounts --gidnumber=10001
cixctl ldap user add --name=svc-nslcd --primarygroup=10001 --password=<a-real-secret> --can-search
cixctl ldap user add --name=j_doe --primarygroup=5501 --ssh-key="ssh-ed25519 AAAA..." --password=dogood --loginshell=/usr/bin/bash
```

`--ssh-key=` is rendered as glauth's own real `sshkeys` LDAP attribute, queried live rather than copied to a file. A user with no `--loginshell=` gets the directory default `login_shell` (`cixctl ldap config set --login-shell=`), which cixd writes into glauth's configuration; glauth's own default, `/bin/bash`, does not exist on Cix images (`/usr/bin/bash` is the real path), and `sshd` rejects a login whose shell it cannot find. A user with only app passwords cannot bind with any password: cixd renders such a user with a password nothing matches (#784). Check a directory change with a wrong-password bind as well as a right one.

Two further requirements:

- **`pam_authc_ppolicy no` in `nslcd.conf`.** glauth's `config` backend does not recognise the password-policy control `nslcd` sends by default and answers "Invalid credentials". The `nslcd.conf` the daemon renders for an `ldap_client` container already carries the line (`daemon/src/main.c`).
- **The privsep chroot must share a filesystem with `nslcd`'s socket.** With `UsePAM yes`, the PAM conversation runs in `sshd`'s privsep pre-auth child, which has already `chroot()`ed to `--with-privsep-path`, so `pam_ldap.so` can reach `nslcd` only through a socket inside that chroot. The `openssh` recipe builds with `--with-privsep-path=/run/sshd-empty` (`openssh@10.4p1-12.cbs`), next to `/run/nslcd/socket`. The `jump` deployment hard-links the socket into the chroot with a oneshot that runs after `nslcd` is ready:

  ```json
  {"name": "linksock", "type": "oneshot",
   "cmd": ["/usr/bin/ln", "/run/nslcd/socket", "/run/sshd-empty/run/nslcd/socket"],
   "after": ["nslcd"]}
  ```

### Service accounts for containers themselves

A container can provision its own LDAP bind account at creation time, separate from the human accounts above:

```sh
cixctl container run --name=svc1 --image=myapp --ldap-provision --ldap-group=svcaccts --service=main=/usr/bin/some-binary
```

Delivers a freshly-generated `bind.secret` (never persisted in plaintext anywhere in Cix's own state — only its hash survives) into `/etc/cix-ldap/` inside the container by default. `--ldap-group=` must already exist; `--ldap-user=` defaults to the container's own name. The account is removed automatically when the container is.

### Break-glass recovery (ADR-0146)

Host-auth gating (`GET`/`PUT /system/hostauth/config` and `/system/hostauth/permissions`, [`docs/api/README.md`'s "Host authentication"](../api/README.md#host-authentication-adr-0144)) has no in-band bypass once active, by design — nothing reachable over the REST API can turn it off from the outside. If every login genuinely stops working (every user holding `identity:write` has had their credential rejected, or the LDAP backend serving stale/empty config after a reboot — see [ADR-0146](../adr/0146-ldap-startup-resync-and-break-glass-recovery.md) for the real incident that motivated this tool), the only way back in is physical or hypervisor console access to the machine itself:

1. Attach the same installer ISO used to originally install this system (`docs/guides/installing.md`) as boot media, and force a reboot.
2. At the GRUB menu, select **"Cix Recovery"** instead of the normal install entry.
3. The tool mounts the installed system's `cix-config` partition, where `state/hostauth_config.json` lives (falling back to `cix-containers` for a system whose daemon has not yet moved its state there, `image/src/cix-recover.c`), shows the current host-auth config for confirmation, and requires typing `RESET` (all capitals) before changing anything.
4. Confirming resets `admin_groups` back to empty and, with it, the permission mapping ([ADR-0317](../adr/0317-permissions-are-declared-by-the-api-contract.md)): the file is rewritten without it, so the next start finds no group granted anything. That is the same state a fresh install starts in, where nobody holds `identity:write` and every API request is answered with no login. Every other setting (LDAP backend config, session idle timeout, every container, every LDAP user/group record) is left completely untouched.
5. Remove the recovery media and reboot into the normal installed system. Every API request is open again — reconfigure a real admin group (`cixctl hostauth config set --admin-group=...`), or grant groups their permissions (`PUT /v1/system/hostauth/permissions/{group}`), before anyone relies on gating again.

This is deliberately **not** a network-reachable escape hatch: reaching this tool at all requires the same level of access needed to attach different boot media and power-cycle the machine, which a remote attacker manipulating the REST API alone can never do. The typed confirmation is a second, independent gate on top of that physical-access requirement — a stray or accidental boot into this entry can't silently disable write-gating.

## Verifying a downloaded installer ISO

An installer ISO is the one artifact with no host on the far side to
check it — that is the whole reason it is stored and served rather than
composed locally. So it is signed, and the check happens on a machine
you already trust, before the stick is written:

```
minisign -Vm cix-installer-<version>-<release>-<arch>.iso -p cix-release-2026-11.pub
```

Use **stock `minisign`**, not a Cix tool: an installer verifying its own
signature is the code being checked doing the checking, and a
substituted ISO either reports success or never implements the check at
all. A stranger with no Cix software must be able to tell a genuine
installer from a fabricated one — the last step deliberately is not
ours.

The current key is committed at [`docs/keys/cix-release-2026-11.pub`](../keys/cix-release-2026-11.pub) (key id `d5bcc1724f77a9fa`). An ISO published before 2026-11-22 verifies against the retired [`cix-release-2026-09.pub`](../keys/cix-release-2026-09.pub), and one before 2026-09-06 against [`cix-release.pub`](../keys/cix-release.pub), which stays in git;
pin a copy once rather than re-fetching it, and see
[`docs/keys/README.md`](../keys/README.md) for why it lives in git and
not beside the ISO.

**This is a different key from the Secure Boot signing pair** ([`installing.md`](installing.md#secure-boot), `cixctl signing-keys`, [ADR-0212](../adr/0212-signing-keys-over-rest.md)). That one is
RSA, because UEFI requires it, and it decides whether firmware will boot
an image. This one is Ed25519, because minisign requires it, and it
tells a downloader the bytes really came from us. One key doing both
jobs would mean whoever can sign a download can also sign a bootloader,
and the recovery costs are nothing alike: republishing a public key,
versus re-enrolling firmware on every host in the fleet
([ADR-0220](../adr/0220-a-separate-release-signing-key.md)).
