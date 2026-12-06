#ifndef DNS_H
#define DNS_H

#include "json.h"

#include <stdint.h>
#include <sys/types.h>

/*
 * Phase 8 part 1: DNS as a REST resource (name -> IP records), with
 * actual resolution done by a real DNS server (dnsmasq) running as a
 * normal containerized workload -- not hand-rolled, per the same
 * reasoning BIRD wasn't hand-rolled for routing in Phase 7 (ADR-0007's
 * "hand-rolled, no external libraries" rule is about this project's
 * own platform components, not about workloads a container runs).
 */

#define DNS_MAX_RECORDS 256
#define DNS_NAME_MAX 254 /* RFC 1035 */
#define DNS_OWNER_NAME_MAX 64 /* matches REGISTRY_NAME_MAX by value, no header dependency */

struct dns_record {
	char name[DNS_NAME_MAX];
	uint32_t ip_be; /* network byte order */
	/* Empty string: created directly via POST /v1/dns/records, not
	 * tied to any container's lifecycle. Non-empty: this container's
	 * name -- the record is auto-deleted when it's deleted (see
	 * dns_record_forget_owner()). */
	char owner_container[DNS_OWNER_NAME_MAX];
	/* #760: this record's name is what its address's PTR answers with.
	 * At most one record per address; the hosts file writes it first,
	 * since dnsmasq answers a PTR with the first name it read. */
	int ptr;
};

enum dns_error {
	DNS_OK = 0,
	DNS_ERR_INVALID_NAME,
	DNS_ERR_INVALID_IP,
	DNS_ERR_DUPLICATE,
	DNS_ERR_FULL,
	DNS_ERR_NOT_FOUND,
	DNS_ERR_PERSIST_FAILED,
	DNS_ERR_PTR_TAKEN /* #760: another record is already its address's PTR */
};

/* Loads persisted records (if any) at startup. Unlike networks, there
 * is no kernel state to recreate here -- just the in-memory table.
 * servers_state_path is the sibling persisted state for dns_server_
 * register()'s own bindings (see below) -- loaded here too so both
 * come back in one call, but they're independent record sets with
 * independent files. */
int dns_init(const char *state_path, const char *servers_state_path);

/* ADR-0141 Phase 2: repoints where future saves write to, without
 * reloading/discarding already-live in-memory records/bindings -- see
 * network_repoint()'s own doc comment for the full reasoning, shared
 * verbatim by every STATE_DIR-backed module. */
void dns_repoint(const char *new_state_path, const char *new_servers_state_path);

/*
 * Hostname validation (dot-separated labels of [A-Za-z0-9-], each
 * 1-63 chars, <=DNS_NAME_MAX-1 total -- RFC 1035). Exported so other
 * modules whose own resources are conceptually hostnames (e.g. a PKI
 * certificate's CN/SANs) can reuse this instead of re-implementing
 * the same label/charset/length rules a second time.
 */
int dns_name_is_valid(const char *name);

enum dns_error dns_record_create(const char *name, uint32_t ip_be, const char *owner_container,
                                  struct dns_record **out);
/* Full field replacement (task #749) -- name is authoritative from the
 * URL path, ip is the only other field a plain (non-owner-tracked)
 * record has; owner_container is never editable via this path. */
enum dns_error dns_record_update(const char *name, uint32_t ip_be, struct dns_record **out);
enum dns_error dns_record_delete(const char *name);
/* #760: the record holding address ip_be's PTR other than except (NULL
 * for none), or NULL. */
const struct dns_record *dns_ptr_holder(uint32_t ip_be, const char *except);
/* #760: marks (ptr 1) or unmarks name as its address's PTR name;
 * DNS_ERR_PTR_TAKEN when another record already is. */
enum dns_error dns_record_set_ptr(const char *name, int ptr);
struct dns_record *dns_record_find(const char *name);

/* Best-effort cleanup on container deletion: deletes name's record iff
 * it exists and its owner_container is name itself. Safe no-op for
 * every container that never had an auto-registered record, so this
 * is called unconditionally from the container-delete handler. */
void dns_record_forget_owner(const char *container_name);

void dns_write_json_one(const struct dns_record *rec, struct json_writer *w);
void dns_write_json_list(struct json_writer *w);

/*
 * Serializes every current record as "<ip> <name>" lines (dnsmasq's
 * --addn-hosts format) and writes them to abs_path, only when that
 * differs from what is there (#697): 1 written, 0 already identical,
 * -1 failed. A caller reloads the server only on 1.
 */
int dns_write_hosts_file(const char *abs_path);

/*
 * #697: the two files a DNS server reads, rendered to a buffer so the
 * create path stages them before the server starts -- as ADR-0197 does
 * for the DHCP files -- and a restart never depends on a reload
 * reaching it. Bytes, or -1 when it did not fit (the hosts render
 * truncates at a record boundary instead, as it always has).
 */
#define DNS_HOSTS_RENDER_MAX 131072
int dns_render_hosts(char *out, size_t out_size);
int dns_render_servers(char *out, size_t out_size);
/* The hosts path a registered DNS server reads, or NULL. */
const char *dns_server_hosts_path(const char *container_name);

#define DNS_SERVER_MAX 32
#define DNS_SERVER_NAME_MAX 64   /* matches REGISTRY_NAME_MAX */
#define DNS_SERVER_PATH_MAX 256

struct dns_server_binding {
	char container_name[DNS_SERVER_NAME_MAX];
	char hosts_path[DNS_SERVER_PATH_MAX]; /* relative, as the container itself sees it */
};

enum dns_server_error {
	DNS_SERVER_OK = 0,
	DNS_SERVER_ERR_INVALID_PATH,
	DNS_SERVER_ERR_DUPLICATE,
	DNS_SERVER_ERR_FULL,
	DNS_SERVER_ERR_WRITE_FAILED,
	DNS_SERVER_ERR_NOT_FOUND
};

/*
 * Registers container_name as a DNS-serving target: writes the
 * current full record set to /proc/<pid>/root/<hosts_path> (the
 * container's own view of that path, reached through the magic procfs
 * symlink -- writing directly to the container's raw upperdir does
 * NOT work: the kernel does not guarantee an already-mounted overlay
 * notices changes made to the upper layer from outside it; verified
 * empirically before this was built, see docs/roadmap/ROADMAP.md Phase 8),
 * then asks the container to reload (container_reload(), ADR-0384) so
 * an already-running dnsmasq picks up this write. That used to be a
 * SIGHUP to the container's pidfd, which since ADR-0260 reaches cix-init
 * and is discarded (#697). hosts_path is rejected
 * (DNS_SERVER_ERR_INVALID_PATH) unless it's an absolute path (starts
 * with '/') containing no "..". DNS_SERVER_ERR_DUPLICATE if
 * container_name is already registered -- unregister first to change
 * its hosts_path.
 */
/*
 * Issue #134: upstream forwarders, owned here rather than frozen into
 * a container's command line. Applied to every registered DNS server
 * through the same write-into-the-container + reload path records
 * already use (dnsmasq re-reads --servers-file= on its reload_signal, ADR-0384), so a
 * change reaches every replica live and identically.
 */
#define DNS_FORWARDERS_MAX 8
#define DNS_FORWARDER_LEN 64
#define DNS_SERVERS_FILE_PATH "/etc/dnsmasq-servers"
/* What dns_render_servers() can write: the localhost line, then one
 * "server=<ip>" per forwarder. The one size for every buffer it fills. */
#define DNS_SERVERS_RENDER_MAX (64 + DNS_FORWARDERS_MAX * (DNS_FORWARDER_LEN + 16))

/*
 * #760: CNAME records, `name` an alias of `target`. dnsmasq reads them
 * only from its configuration (`cname=`), and a SIGHUP does not re-read
 * that, so they are rendered into DNS_CNAMES_FILE_PATH, which a server's
 * dnsmasq config names with `conf-file=`. The file is staged at create
 * and at registration, so it always exists, empty when there are none;
 * a change restarts the servers through the rolling-restart timer, one
 * member of a roll group at a time (main.c, dns_cnames_apply()).
 *
 * A name is a record or an alias, never both: dnsmasq refuses a cname=
 * whose alias also has an address.
 */
#define DNS_MAX_CNAMES 64
#define DNS_CNAMES_FILE_PATH "/etc/dnsmasq-cnames"
#define DNS_CNAMES_RENDER_MAX (DNS_MAX_CNAMES * (2 * DNS_NAME_MAX + 8) + 1)

struct dns_cname {
	char name[DNS_NAME_MAX];
	char target[DNS_NAME_MAX];
};

const struct dns_cname *dns_cname_find(const char *name);
/* DNS_ERR_DUPLICATE when name is already an alias or a record, and
 * DNS_ERR_INVALID_NAME for an invalid name or target, or an alias of
 * itself. */
enum dns_error dns_cname_create(const char *name, const char *target);
enum dns_error dns_cname_delete(const char *name);
void dns_cname_write_json_one(const struct dns_cname *c, struct json_writer *w);
void dns_cnames_write_json_list(struct json_writer *w);
int dns_render_cnames(char *out, size_t out_size);
/* Writes the rendered file at abs_path when it differs: 1 written, 0
 * unchanged, -1 on failure. */
int dns_write_cnames_file(const char *abs_path);
/* Brings every registered, running server's cnames file up to date and
 * names the servers whose file changed, for the caller to restart. */
void dns_cnames_sync_all(char names[][DNS_SERVER_NAME_MAX], int max, int *count);

/*
 * Where a DNS server container reads its records from. The path is
 * still per-binding (POST /v1/dns/servers carries its own hosts_path,
 * since nothing forces a container to use this layout), but the value
 * this platform's own recipes and provisioning use lives here rather
 * than being spelled out again at each call site -- it was previously
 * a bare string literal in the CLI, which is precisely the sort of
 * quiet second copy that drifts.
 */
#define DNS_DEFAULT_HOSTS_PATH "/etc/dnsmasq-hosts"

/*
 * ADR-0386: the names DHCP has handed out, in a file of their own that
 * a DNS server reads with --addn-hosts and re-reads on its reload
 * signal. Never the records file: a lease is not a record (ADR-0197).
 * cixd's main loop gives this module the names (from the DHCP lease
 * snapshot and the reservations), so DNS reads no other service's state.
 *
 * A name a record already resolves is left out, so an operator record
 * or a container name always wins; a name that is not one DNS label
 * (a client's own claim, untrusted) is left out; a name given twice is
 * kept once, for the first address.
 */
#define DNS_LEASES_FILE_PATH "/etc/dnsmasq-leases"
#define DNS_LEASE_NAMES_MAX 1152
struct dns_lease_name {
	uint32_t ip_be;
	char name[64];
};
/* Replaces the names, and writes and reloads every running DNS server
 * whose leases file changed. */
void dns_lease_names_set(const struct dns_lease_name *v, int n);
/* The leases file, rendered (the create path stages it). Bytes, or -1. */
int dns_render_leases(char *out, size_t out_size);
/* Writes the leases file into every running DNS server that differs,
 * and reloads those. */
void dns_leases_sync_all(void);

/* Fills out[] with the configured forwarders; returns how many. */
int dns_forwarders_get(char out[][DNS_FORWARDER_LEN], int max);

/*
 * Replaces the list wholesale and pushes it to every registered server
 * immediately. Wholesale rather than incremental because this is a
 * single operator decision -- "resolve upstream through these" -- and
 * merging half-states is how two replicas drift apart. Every entry
 * must be a valid IPv4 address; an empty list is legitimate and means
 * "no recursion".
 */
enum dns_server_error dns_forwarders_set(const char list[][DNS_FORWARDER_LEN], int count);

/* Re-push the current list to every registered, running server --
 * called after autostart, exactly like dns_server_sync_all(). */
void dns_forwarders_sync_all(void);

enum dns_server_error dns_server_register(const char *container_name,
                                           const char *hosts_path);
enum dns_server_error dns_server_unregister(const char *container_name);

/* Called after every record create/delete: rewrites the hosts file
 * and, where it changed, asks every registered binding to reload (ADR-0384). Also
 * the right call to make once, after boot-time container autostart
 * completes, so freshly-live containers (fresh pid, per ADR-0091)
 * actually receive the bindings dns_init() just loaded from disk --
 * at load time no container has started yet, so any earlier sync
 * attempt would find nothing running to write to. */
void dns_server_sync_all(void);

/* Called when a container is removed, so a stale binding never
 * lingers referencing a name (and pidfd) that no longer exists. */
void dns_server_forget(const char *container_name);

void dns_server_write_json_one(const struct dns_server_binding *binding, struct json_writer *w);
void dns_server_write_json_list(struct json_writer *w);

/* Issue #81: uniform enumerator for the shared server-health prober. */
int dns_server_list_containers(char out[][DNS_SERVER_NAME_MAX], int max);

/* Whether this container is a registered DNS server. Exists so another
 * service can REPORT the pairing (a DHCP server that is also this is a
 * DHCP server whose leases resolve) without reaching into this one's
 * table or depending on it. */
int dns_server_is_registered(const char *container);

/* Issue #83: number of records currently managed -- used to detect the
 * silent state where records exist with no registered server to receive
 * them. */
int dns_record_count(void);

#endif /* DNS_H */
