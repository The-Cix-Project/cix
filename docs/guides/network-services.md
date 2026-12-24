# Network services: DNS, DHCP, NTP and syslog

Cix does not implement these protocols itself. Each one is served by an ordinary container — dnsmasq for DNS and DHCP relaying, ISC dhcpd for DHCP, chrony for NTP, sysklogd for syslog — and the daemon owns the configuration those containers serve: the records, the forwarders, the ranges and reservations, the upstream time sources, the forward targets. You declare intent over the API; the daemon writes it into every registered server and keeps it there.

This guide covers standing each service up, feeding it, and taking a server out of service. The exact request and response shapes are in [`docs/api/README.md`](../api/README.md); every command below is `cixctl` against a real host (`--host=` implied).

## The shape every service shares

1. **A container runs the server.** It is created from a deployment ([ADR-0151](../adr/0151-container-recipes.md)) — `dns-1`/`dns-2`, `ntp-1`/`ntp-2`, `syslog-1`/`syslog-2` in the examples below, kept in the site's own repository ([ADR-0396](../adr/0396-a-sites-deployments-live-in-the-sites-own-repository.md)) — and runs from an image (`dns`, `chrony`, `syslog`) that must already hold its packages. Running containers and deployments is covered in [`containers-and-services.md`](containers-and-services.md); building an image is covered in [`images.md`](images.md).
2. **The container is registered** as a server of its kind. Registration is what makes the daemon write configuration into it and track its health. Deleting a container forgets its registration.
3. **Health is probed**, and a server can be drained by hand. See [Health, drain and undrain](#health-drain-and-undrain).

A deployment can declare its own registration, so recreating the container from its recipe restores the server and not only the process: `dns_server` (`{"hosts_path": ...}`), `ntp_server: true`, `syslog_target: true` and `ldap_server` in the recipe are each equivalent to the matching register call after creation (see the `ContainerCreateRequest` schema in [`openapi.yaml`](../api/openapi.yaml)). A deployment that declares its role is registered when it is applied. DHCP registration needs no recipe field: deleting a DHCP server's or relay's container keeps its registration and its place in ranges, so recreating it from its deployment restores it ([ADR-0386](../adr/0386-dhcp-is-served-by-an-isc-dhcpd-failover-pair.md)).

Package and image recipes come from the public catalogue, and deployments from the site's own repository added as a further source; one recipe sync (`cixctl pkg sync`, configured with `cixctl pkg source`, ADR-0324) brings in all of them.

## DNS

Records are daemon state; dnsmasq containers serve them. Every record change rewrites each registered server's hosts file and has it reload, through the service's declared `reload_signal` ([ADR-0384](../adr/0384-a-service-declares-how-it-reloads.md)), so a change is live on every replica at once. The files are also staged at create, so a restarted server starts with the current records. Each server answers the `localhost` zone itself and never forwards it.

### Standing up DNS in one call

```sh
cixctl dns provision
```

This creates each replica from its deployment, registers it as a DNS server, and points the host's own resolver at the addresses the replicas actually got. With no flags it provisions `dns-1` and `dns-2`; name others with `--replica=NAME` (repeatable). Each name needs a deployment of that name on the host, which comes from the site's own repository: the public catalogue carries no deployments. `--no-resolver` leaves the host resolver alone.

- The replicas are created directly from their deployments, so the `dns` image must already be built: `cixctl image materialize dns` ([`images.md`](images.md)).
- It is safe to re-run. A replica that already exists counts as success, which is what makes it the right command to repeat after fixing whatever failed.
- The output reports each replica separately — created or not, registered or not, its address. The command exits nonzero if any replica had a problem, and in that case the host resolver is not changed.

The dashboard's **Services > DNS > Servers** tab has the same action as **Provision DNS**. The full semantics are in [Provisioning DNS in one call](../api/README.md#provisioning-dns-in-one-call).

### Registering a DNS server by hand

For a DNS container that is not one of the provisioned replicas:

```sh
cixctl dns server register --container=dns-3 --hosts-path=/etc/dnsmasq-hosts
cixctl dns server ls
cixctl dns server unregister dns-3
```

`--hosts-path` is the path, as the container sees it, that dnsmasq reads with `-H`/`--addn-hosts`. Registration writes the current record set there immediately. Unregistering stops the updates; it touches neither the file nor the container. The dnsmasq flags a minimal Cix image needs are explained in [DNS: records + a real dnsmasq container](../api/README.md#dns-records--a-real-dnsmasq-container).

### Records

```sh
cixctl dns record create --name=db --ip=192.0.2.20
cixctl dns record update --name=db --ip=192.0.2.21
cixctl dns record ls
cixctl dns record rm db
```

A name with no dot is qualified with this install's site suffix (`db` becomes `db.<site_name>.<domain_suffix>`, [ADR-0052](../adr/0052-server-side-default-name-qualification.md)); a name containing a dot is stored as given. `update` and `rm` qualify a bare name the same way, so the short name works for all three ([ADR-0117](../adr/0117-dns-record-qualify-on-read.md)). Set the suffix with `cixctl site set --site-name=NAME --domain-suffix=NAME` ([ADR-0046](../adr/0046-site-scoped-dns-pki-naming.md)).

A container can register its own record at creation: `cixctl container run ... --dns-register`, or `"dns_register": true` in a deployment. The record is removed with the container, and a manually created record is never touched by a container's deletion ([Automatic registration](../api/README.md#automatic-registration-dns_register)). The host's own FQDN record is maintained automatically ([ADR-0053](../adr/0053-auto-maintained-instance-dns-record.md)).

### Upstream forwarders

On its own a registered server answers only for this platform's records. Forwarders give it recursion for everything else:

```sh
cixctl dns forwarders set --forwarder=1.1.1.1 --forwarder=9.9.9.9
cixctl dns forwarders show
cixctl dns forwarders set          # no flags: authoritative-only, no recursion
```

`set` replaces the whole list (at most 8 IPv4 addresses) and applies it live to every registered server; a server registered later picks up the current list at registration ([ADR-0203](../adr/0203-dns-forwarders-are-daemon-owned-config.md)).

### Who resolves through what

Three separate settings, often confused:

| Setting | Who it affects | Command |
|---|---|---|
| Forwarders | What the DNS containers ask for names they are not authoritative for | `cixctl dns forwarders set` |
| Host resolver | What the host itself (package fetches, git, `curl`) resolves through — up to 3 addresses | `cixctl resolv set --nameservers=A.B.C.D,...` ([ADR-0076](../adr/0076-host-dns-resolver-config.md)); `dns provision` sets it for you |
| Container resolver | What a container's own `/etc/resolv.conf` names | Default: the registered DNS servers that share a network with it, up to 3 ([ADR-0295](../adr/0295-a-container-in-the-directory-can-read-it.md)); override with `--dns-server=A.B.C.D` on `container run` or `dns_servers` in a deployment ([ADR-0143](../adr/0143-container-dns-servers-field.md)) |

The usual arrangement: forwarders at real upstream resolvers, the host resolver at the DNS containers, and containers left on the default. Then the host and every container resolve both internal names and the internet through one path.

## DHCP

DHCP is served by ISC dhcpd, in containers of its own, and it is its own service with its own registry ([ADR-0197](../adr/0197-dhcp-served-by-the-dns-server.md), [ADR-0386](../adr/0386-dhcp-is-served-by-an-isc-dhcpd-failover-pair.md)). A range is served by one server, or by two forming a failover pair in load-balancing mode: both serve the whole range and share its leases, and if one is down the other renews every lease and, after ten minutes, hands out the whole pool by itself. cixd writes each server's `/etc/dhcpd.conf` and writes the leases' names into the DNS servers, so a lease resolves.

### Servers

A server container runs `/usr/sbin/dhcpd -f -cf /etc/dhcpd.conf -lf /var/lib/dhcp/dhcpd.leases --no-pid` from an image with the `isc-dhcp` package, with a volume at `/var/lib/dhcp` and, for a pair, a common `roll_group`.

```sh
cixctl deployment apply dhcp-1
cixctl dhcp server add dhcp-1          # accepted while it is down; its next start has its configuration
cixctl dhcp server add dhcp-2
cixctl dhcp server ls
cixctl dhcp server rm dhcp-2
```

dhcpd will not start until its container is registered: before that it has no configuration and no lease file, so registration accepts a container that is down. Start it with `cixctl container start` if it is stopped; every start from then on stages `/etc/dhcpd.conf` and creates an empty lease file on the volume if there is none. `dhcp server ls` shows each server's partner and failover state; `normal` means both are serving. Removing a server also drops it from every range that named it, and disables any range left with no server.

### A range on a network

```sh
cixctl dhcp enable --network=lan --range=198.51.100.100-198.51.100.200 \
    --server=dhcp-1 --server=dhcp-2 --relay=rtr-1 --relay=rtr-2 \
    --lease-seconds=3600 --router=198.51.100.254 --dns=192.0.2.101 --dns=192.0.2.102
cixctl dhcp show
```

- `--server=` names one server, or two for a failover pair. The name that sorts first is the primary. A server pairs with one partner only, and the two must share a network for their failover channel.
- Each named server must be registered and attached to that network, unless the range names relays (below).
- The range must sit inside the network's subnet, must not cover the network's own address or a reservation. Lease time is 60 seconds to 30 days.
- `--router=` is the default route handed to clients, and `--dns=` (repeatable, up to four) the DNS servers. The update is partial, so omitting either keeps the stored value; pass `--router=0.0.0.0` or `--dns=none` to hand out none.
- **Changing a range restarts the servers that serve it**, because dhcpd reads its configuration only at start. Only servers whose rendered configuration changed are restarted, and a pair's roll group restarts them one at a time.
- A network that reaches a real LAN will answer DHCP requests from machines that are not part of this platform.

### A range relayed to servers on another network

A relay serves a network the DHCP servers have no interface on: a container on that network (here the routers `rtr-1` and `rtr-2`) runs dnsmasq as a relay and carries the requests to the servers ([ADR-0383](../adr/0383-a-dhcp-range-may-be-relayed.md)). The relay container declares a `dhcp-relay` service running `/usr/sbin/dnsmasq -k -u root --pid-file= --conf-file=/etc/dnsmasq-relay.conf` with `on_exit: restart`; the daemon writes that file, with one line per server, so a pair is two.

```sh
cixctl dhcp relay add rtr-1           # --service=NAME if the service is not called dhcp-relay
cixctl dhcp relay add rtr-2
cixctl dhcp relay ls
```

- Each relay must be attached to the range's network and share a network with each server it reaches. Each such server needs a route back to the relay's address on the relayed network; a default route counts, including the one a container gets automatically via its first network's address.
- Changing the range rewrites the relays' file and restarts only their relay service, never the relay container, so a router's routing stays up.
- A container is a DHCP server or a relay, never both. `cixctl dhcp relay rm rtr-1` drops it from every range; a range left with no way to reach a server is disabled.
- A client renews by unicast to the server that leased it, through its default route, so the range's `--router=` must route to the servers' network.

```sh
cixctl dhcp disable --network=lan   # stop serving, keep the range
cixctl dhcp remove --network=lan    # delete the range entirely
```

### Reservations and leases

```sh
cixctl dhcp static add --mac=aa:bb:cc:dd:ee:01 --ip=198.51.100.50 --hostname=printer
cixctl dhcp static rm aa:bb:cc:dd:ee:01
cixctl dhcp leases
```

A reservation's address lies outside every range's pool, since dhcpd gives it without a lease. Adding or removing one restarts the servers whose configuration it changes, one at a time. The MAC must be lower-case `aa:bb:cc:dd:ee:ff`, and the hostname lower-case letters, digits and hyphens, not starting or ending with one; a MAC or address already reserved is refused. `dhcp leases` reports the leases from cixd's last scan of the servers' lease files, at most 15 seconds old. A lease is not a DNS record, but its name resolves: cixd writes current leases' names, and named reservations, into the DNS servers' `/etc/dnsmasq-leases`, leaving out any name a record or container already has.

The dashboard's **Services > DHCP** page has the same tabs (Servers, Relays, Ranges, Reservations, Leases), and a network's own **DHCP** tab lists the leases on that network. Full contract: [DHCP: a self-contained service](../api/README.md#dhcp-a-self-contained-service-adr-0197-adr-0386).

## NTP

The host clock is synced by the daemon itself over SNTP a few seconds after every start, every minute until that works, then hourly, and on demand ([ADR-0110](../adr/0110-ntp-host-clock-sync.md)), from the configured upstream addresses only. A registered NTP container serves the network and is never a source for the host it runs on, since its own clock is the host's ([ADR-0391](../adr/0391-the-hosts-clock-comes-from-outside-the-box.md)). The hardware clock is kept up to date from it, so a reboot starts from the right time.

```sh
cixctl ntp set --upstream=192.0.2.123,198.51.100.123   # up to 3, tried in order
cixctl ntp show
cixctl ntp sync       # start one attempt now
cixctl ntp status show  # outcome of the most recent attempt
```

`ntp set --upstream=` clears the upstream list, and the host clock is then not synced. `ntp sync` is refused when there is nothing to sync from, and while an attempt is already in flight; a failed attempt says why in `ntp status show`.

To serve time to containers and the LAN, run `ntp-1`/`ntp-2` (chrony, from the `chrony` image); their deployments register them. `register` is for an NTP container whose definition does not:

```sh
cixctl deployment apply ntp-1
cixctl ntp server add --container=ntp-3
cixctl ntp server ls
cixctl ntp server rm ntp-1
```

Registration is bookkeeping only, and nothing is written into the container. An NTP deployment carries chrony's own configuration as a staged file and grants it `CAP_SYS_TIME` with `cap_add`.

The clock can be set by hand with `cixctl time set --unixtime=N` (`cixctl time show` shows it); the next sync overwrites it. Full contract: [NTP: host clock sync](../api/README.md#ntp-host-clock-sync-adr-0110).

## Syslog

Every container's stdout/stderr already lands in the consolidated log store (`cixctl logs`). A syslog target receives a copy: every container-sourced line is also sent to each registered target as an RFC 3164 UDP datagram ([ADR-0127](../adr/0127-syslog-forward-targets.md)).

The `syslog-*` deployments register themselves; `register` is for a container whose definition does not:

```sh
cixctl deployment apply syslog-1
cixctl syslog target add --container=syslog-3
cixctl syslog target ls
cixctl syslog target rm syslog-1
```

Forwarding is in addition to the log store, never instead of it, and a failed send is dropped — UDP syslog has no delivery guarantee. Only container-sourced lines are forwarded. Full contract: [Syslog forward targets](../api/README.md#syslog-forward-targets-adr-0127).

## Health, drain and undrain

The daemon probes every registered LDAP, DNS, NTP and syslog server on an interval ([ADR-0182](../adr/0182-registered-server-health-probing.md)). DHCP servers are not part of this view.

```sh
cixctl server-health
```

Each line gives the kind, container, `state` (`healthy`, `unhealthy`, or `unknown` before the first probe), whether it is `in_service`, whether it is drained, how it was probed, and consecutive failures with the last error. Warnings print first; a warning means the daemon is holding state it has no server to deliver to.

- `probe=tcp:PORT` is a real service check — DNS on 53, LDAP on the port its clients are given. `probe=process` means only that the container is running; it is used for NTP and syslog, where a TCP connect would prove nothing.
- One good probe makes a server healthy at once; it takes several consecutive failures to mark it unhealthy.
- A server that is not in service is withheld from the client configuration the daemon generates. If that would leave none, the full list is used instead.

To take a server out of service on purpose — for maintenance, or to test a replica's absence:

```sh
cixctl server-health drain dns dns-2
cixctl server-health undrain dns dns-2
```

`KIND` is one of `ldap`, `dns`, `ntp`, `syslog`. Unlike the probed state, a drain is persisted across daemon restarts. The dashboard's **Services** page shows the same table with a Drain/Undrain button per row. Full contract: [Registered-server health](../api/README.md#registered-server-health-issue-81).

## Where the decisions live

| Topic | ADR |
|---|---|
| Deployments | [ADR-0151](../adr/0151-container-recipes.md) |
| Site-scoped names, default qualification | [ADR-0046](../adr/0046-site-scoped-dns-pki-naming.md), [ADR-0052](../adr/0052-server-side-default-name-qualification.md), [ADR-0117](../adr/0117-dns-record-qualify-on-read.md) |
| Forwarders are daemon-owned | [ADR-0203](../adr/0203-dns-forwarders-are-daemon-owned-config.md) |
| Host resolver | [ADR-0076](../adr/0076-host-dns-resolver-config.md) |
| Container resolver | [ADR-0143](../adr/0143-container-dns-servers-field.md), [ADR-0295](../adr/0295-a-container-in-the-directory-can-read-it.md) |
| DHCP | [ADR-0197](../adr/0197-dhcp-served-by-the-dns-server.md), [ADR-0386](../adr/0386-dhcp-is-served-by-an-isc-dhcpd-failover-pair.md), [ADR-0383](../adr/0383-a-dhcp-range-may-be-relayed.md) |
| NTP and the host clock | [ADR-0110](../adr/0110-ntp-host-clock-sync.md), [ADR-0391](../adr/0391-the-hosts-clock-comes-from-outside-the-box.md) |
| Syslog forwarding | [ADR-0127](../adr/0127-syslog-forward-targets.md) |
| Server health | [ADR-0182](../adr/0182-registered-server-health-probing.md) |
