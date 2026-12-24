#ifndef PKI_H
#define PKI_H

#include "json.h"

#include <sys/types.h>

/*
 * Phase 9 part 1: a single internal root CA plus REST-managed leaf
 * certificate issuance. The cryptography (key generation, signing,
 * reading certificates back, the export cipher) is done in the
 * libcrypto cixd already links for its HTTPS listener (ADR-0059), by
 * daemon/src/pkicrypto.c -- never hand-rolled, and since #351 never by
 * forking the `openssl` binary, which is how it was first built
 * (ADR-0321).
 *
 * The CA private key is never returned over the API, in any endpoint,
 * ever -- it is the root of trust and must never leave the host. Leaf
 * certificate private keys ARE returned, but exactly once, in the
 * POST /v1/pki/certs response at the moment of issuance -- neither
 * the list nor the single-get endpoint ever includes one again
 * afterward, matching the "credential shown once" pattern most real
 * ACME-shaped systems use.
 */

#define PKI_MAX_CERTS 256
/*
 * 24: a container's own name and its qualified form, its addresses, and
 * up to PKI_NAMES_MAX extra names each with its qualified form (#778).
 * It was 8, which pki_names could not fit.
 */
#define PKI_MAX_SANS 24
/* #778: extra names one container definition may ask its certificate for. */
#define PKI_NAMES_MAX 8
#define PKI_SERIAL_MAX 64
#define PKI_DATE_MAX 32
#define PKI_SUBJECT_MAX 128 /* CA common_name only -- a free-form display label, not a hostname */

enum pki_error {
	PKI_OK = 0,
	PKI_ERR_INVALID_NAME,
	PKI_ERR_NOT_BOOTSTRAPPED,
	PKI_ERR_ALREADY_BOOTSTRAPPED,
	PKI_ERR_DUPLICATE,
	PKI_ERR_FULL,
	PKI_ERR_NOT_FOUND,
	PKI_ERR_OPENSSL_FAILED,
	PKI_ERR_PERSIST_FAILED,
	PKI_ERR_ALREADY_CURRENT /* ADR-0395: the root already carries keyUsage */
};

/*
 * pki_dir is the root of the on-disk layout (ca.key, ca.crt,
 * certs/<name>.{key,crt}); certs_state_path is the persisted leaf-cert
 * metadata index (name/serial/not_after/sans -- a fast-listing cache,
 * not the source of truth for correctness; the key/cert files on disk
 * are authoritative). Loads that index, if any, at startup.
 */

int pki_init(const char *pki_dir, const char *certs_state_path);

/* ADR-0141 Phase 2: repoints without reloading g_certs[] -- see
 * network_repoint()'s own doc comment for the shared reasoning.
 * Returns -1 on a path-too-long error, 0 otherwise. */
int pki_repoint(const char *new_pki_dir, const char *new_certs_state_path);

int pki_ca_bootstrapped(void);

/*
 * ADR-0353: where a new private key comes from. take() hands over one
 * PEM key, malloc'd, that pki writes, clears and frees, and returns 0;
 * or returns -1 when it has none, and pki generates the key in place,
 * which is all it does with no source set (every test binary). Each of
 * the three keys pki makes -- root, intermediate, leaf -- asks it.
 */
void pki_set_key_source(int (*take)(char **pem, size_t *len));

/* common_name must not contain '/' or control characters -- see
 * common_name_is_valid() in pki.c for why the rule outlived the
 * `-subj` argument it was written for. */
enum pki_error pki_ca_create(const char *common_name, int days);

/* Writes CA info (subject, serial, not_before, not_after, cert_pem --
 * never the key) straight into w, read fresh from ca.crt on disk every
 * call -- no in-memory cache to keep in sync, One Source of Truth. */
enum pki_error pki_ca_get(struct json_writer *w);

int pki_intermediate_bootstrapped(void);

/*
 * Reads the intermediate CA's own cert PEM straight off disk, if one
 * is bootstrapped -- for a caller (main.c's TLS listener setup,
 * ADR-0136) that needs to add it as an *extra* chain certificate
 * alongside an already-loaded leaf, distinct from pki_cert_deliver()'s
 * own chain_pem (which builds a full leaf+intermediate file for a
 * container to receive) and the trust bundle's own
 * root+intermediate trust bundle (a different concern -- what this
 * host trusts outbound, not what it presents inbound). Returns 1 and
 * fills *out_pem (malloc'd, caller frees)/*out_len if bootstrapped, 0
 * (leaving *out_pem untouched) if not, -1 on a real read failure.
 */
int pki_intermediate_cert_pem(char **out_pem, size_t *out_len);

/*
 * Creates a second CA tier (ADR-0046) -- a real intermediate keypair
 * and cert, signed BY the root (not self-signed), with
 * basicConstraints=CA:TRUE and keyUsage=keyCertSign,cRLSign baked in
 * via -addext at CSR-creation time, the same -addext-then-
 * -copy_extensions-at-signing pattern pki_cert_create()'s own leaf
 * issuance already established. Requires the root to already be
 * bootstrapped (PKI_ERR_NOT_BOOTSTRAPPED otherwise);
 * PKI_ERR_ALREADY_BOOTSTRAPPED if an intermediate already exists --
 * there is no rotate/replace operation in v1, matching pki_ca_create()'s
 * own one-shot-only precedent for the root. Once this succeeds,
 * pki_cert_create() signs every future leaf with the intermediate
 * instead of the root automatically -- no separate opt-in, and no
 * change to pki_cert_create()'s own call signature or callers. The
 * root key's own exposure is unchanged by any of this: it signs
 * exactly one thing, this intermediate, once.
 */
enum pki_error pki_intermediate_create(const char *common_name, int days);

/* Same shape as pki_ca_get(), for the intermediate instead of the
 * root -- PKI_ERR_NOT_BOOTSTRAPPED if no intermediate exists yet. */
enum pki_error pki_intermediate_get(struct json_writer *w);

/*
 * Issues a leaf certificate named after `name` (used verbatim as its
 * CN), with the given SANs (san_count must be >=1; every entry,
 * including name itself if the caller wants it in the SAN list too,
 * is validated with dns_name_is_valid() -- a leaf cert's identity is
 * conceptually a hostname, exactly like a DNS record's name).
 * Writes the full response -- including cert_pem AND key_pem, the
 * only place the leaf private key is ever returned -- straight into
 * w on success. Signed by the intermediate CA if one has been
 * bootstrapped (pki_intermediate_create()), by the root directly
 * otherwise -- transparent to every existing caller, no API change.
 */
enum pki_error pki_cert_create(const char *name, const char *const *sans, int san_count, int days,
                                const char *owner_container, struct json_writer *w);

/* #778: reissue an existing cert in place with these SANs. The new key
 * and cert replace the old only once both are made, so a failure leaves
 * the old ones as they were; if the pair could only be left mismatched,
 * the cert is removed instead. PKI_ERR_NOT_FOUND when there is no cert
 * by that name. */
enum pki_error pki_cert_reissue(const char *name, const char *const *sans, int san_count, int days,
                                 const char *owner_container, struct json_writer *w);

/*
 * ADR-0431: certificates renew themselves. pki_renewal_due() is 1 in the
 * last third of a certificate's life (unix seconds). pki_renew_due() makes
 * a new certificate, for the same key, names, owner and length, for every
 * cert that is due at `now`, and calls done() for each one it renewed or
 * could not. It returns how many it renewed. The intermediate CA is renewed
 * first, by the root, the same way (#844). The root is
 * not renewed: what trusts it is outside this host.
 */
int pki_renewal_due(long long not_before, long long not_after, long long now);
int pki_renew_due(long long now, void (*done)(const char *name, enum pki_error perr));

/*
 * Which certificates a server of that cert presents now: its own serial,
 * and after a '.' the intermediate's when there is one (#844). 0, or -1
 * when there is no such cert. pki_chain_differs() is 1 when `held`, an
 * earlier answer, names others than there are now; one without a '.' was
 * recorded before the intermediate counted, and is compared without it.
 */
#define PKI_CHAIN_SERIAL_MAX (2 * PKI_SERIAL_MAX)
int pki_chain_serial(const char *name, char *out, size_t out_size);
int pki_chain_differs(const char *name, const char *held);

enum pki_error pki_cert_delete(const char *name);

/* 1 if a cert named `name` exists and its owner_container is exactly
 * `owner`, 0 otherwise (including "no such cert" -- not itself an
 * error here, just "nothing owned"). For callers deciding whether to
 * redeliver into a specific live container without needing the full
 * JSON-serialized metadata shape. */
int pki_cert_owned_by(const char *name, const char *owner);

/* #778: 1 when cert `name` carries exactly these SANs (any order), 0 when
 * it carries another set or does not exist. */
int pki_cert_sans_equal(const char *name, const char *const *sans, int san_count);

/* 1 if a cert named `name` is in the index, 0 otherwise. Says nothing
 * about ownership -- deliberately, since a cert's identity (its name
 * and SANs) and its lifetime (owner_container) are separate concerns
 * (ADR-0280). Exists so a caller can validate "deliver the cert called
 * X into this container" up-front and refuse with a 400 naming the
 * missing cert, rather than creating the container and discovering at
 * delivery time that there is nothing to deliver. */
int pki_cert_exists(const char *name);

/* How many certs the in-memory index holds. Reported by POST /pki/import
 * so an operator sees what a restore actually put back, read from the
 * index AFTER it was reloaded from disk rather than counted from the
 * bundle -- the bundle says what was asked for, the index says what is
 * now being served. */
int pki_cert_count(void);

/* Best-effort cleanup on container deletion: deletes name's cert iff
 * it exists and its owner_container is name itself (via
 * pki_cert_delete() -- one deletion code path, not two). Safe no-op
 * for every container that never had an auto-issued cert, so this is
 * called unconditionally from the container-delete handler. Mirrors
 * dns_record_forget_owner()'s exact shape. */
void pki_cert_forget_owner(const char *container_name);

/*
 * Delivers an already-issued cert (name must already exist, i.e.
 * pki_cert_create() succeeded first -- this is a separate step, not
 * part of issuance itself) into a running container's own filesystem:
 * writes <dest_dir>/tls.crt and <dest_dir>/tls.key (chmod 0600 on the
 * key) through the container's HOST-side tree. NOT /proc/<pid>/root/ --
 * that is what this did until #269, and it fails on a btrfs-backed
 * userns container whose rootfs is an id-mapped mount the daemon has no
 * mapped identity in. The pid parameter went unused from that point and
 * was removed in #414.
 *
 * This is the narrow case now. A container being CREATED has its cert
 * STAGED into its tree before clone3() (pki_cert_read_pem() below), so
 * the only caller left is the post-CA-reset redelivery, where the
 * container is by definition already running and there is no staging
 * directory to write into.
 * `name` identifies the CERTIFICATE; `container_name` identifies the
 * container whose tree is written into. They are separate because
 * ADR-0280 lets a container be handed a cert named something else
 * entirely -- they were equal for every caller before that, which is
 * exactly why this function used to take one parameter for both and
 * silently wrote to a nonexistent container's path when they differed
 * (#397).
 *
 * tls.crt is the real, complete chain a TLS server needs to present
 * (leaf + intermediate, in that order -- the standard fullchain.pem
 * convention) if an intermediate has been bootstrapped, the leaf
 * alone otherwise -- transparent to every existing caller.
 */
enum pki_error pki_cert_deliver(const char *name, const char *container_name,
                                 const char *dest_dir);

/*
 * Reads an already-issued cert out of the store: *out_key_pem is the
 * private key, *out_chain_pem the leaf plus intermediate (standard
 * fullchain.pem order) when an intermediate is bootstrapped, the leaf
 * alone otherwise. Both are malloc'd NUL-terminated strings the caller
 * frees; both are left NULL on any error.
 *
 * Exists because a cert reaches a container two different ways and only
 * the PEM building is common (#414). A container being CREATED gets it
 * STAGED into its tree before clone3(), like every other file the
 * daemon writes for it -- there is no race to lose and no running
 * process to reach into. A container already RUNNING when the CA is
 * reset gets it written through pki_cert_deliver() instead. Two writers,
 * two real reasons, one builder.
 */
enum pki_error pki_cert_read_pem(const char *name, char **out_key_pem, char **out_chain_pem);

/*
 * Wipes and regenerates the entire CA chain (root, plus the
 * intermediate too if one already existed) with new common names,
 * then reissues every leaf cert currently tracked -- same name/SANs/
 * owner, a fresh keypair and validity period for each. This is the
 * only way to change an already-bootstrapped CA's subject:
 * pki_ca_create()/pki_intermediate_create() are one-shot by design and
 * refuse a second call outright (PKI_ERR_ALREADY_BOOTSTRAPPED) -- this
 * is the explicit, real "start over" operation that design
 * deliberately doesn't provide implicitly (see ADR for this).
 *
 * Requires the root to already be bootstrapped (PKI_ERR_NOT_BOOTSTRAPPED
 * otherwise -- use pki_ca_create() directly for a genuinely first-ever
 * bootstrap). Re-creates the intermediate only if one existed before
 * this call; an install that never bootstrapped one doesn't gain one
 * just by resetting the root.
 *
 * Writes {"root": <same shape as pki_ca_get()>, "intermediate":
 * <same shape as pki_intermediate_get(), or null>, "reissued": [
 * <same shape as pki_cert_create()'s own response, one per
 * successfully reissued leaf> ]} into w. Every reissued leaf's
 * cert_pem AND key_pem are included -- this is a genuine new issuance
 * moment for each (a brand-new keypair, signed by the new chain), so
 * it gets the identical "returned exactly once, right now" treatment
 * pki_cert_create()'s own response already gives a leaf at first
 * issuance; there is no second chance to retrieve a reissued leaf's
 * private key after this call returns. A leaf whose reissue itself
 * fails (logged to stderr, non-fatal to the rest of the batch) is
 * simply gone afterward, not left in its old state -- its old
 * key/cert are already unlinked before any reissue is attempted, since
 * they're signed by a CA that no longer exists the moment this
 * proceeds.
 *
 * Does NOT redeliver a reissued leaf into any live container that
 * owns it -- pki.c has no dependency on containerdef.c/registry.c to
 * look up a live pid or that container's own --pki-cert-dir. The REST
 * handler layer already does exactly this kind of orchestration for
 * --pki-issue at container-create time and is where it belongs here
 * too (replay the same check for every currently-live container after
 * a successful reset).
 */
/*
 * ADR-0395: re-signs the existing root with its own key, adding the
 * keyUsage extension RFC 5280 requires of a CA and Python 3.13 enforces.
 * The same key, subject and expiry; nothing it signed changes. Writes
 * the new root as pki_ca_get() does. PKI_ERR_NOT_BOOTSTRAPPED with no
 * root, PKI_ERR_ALREADY_CURRENT when it already carries keyUsage.
 */
enum pki_error pki_ca_reissue(struct json_writer *w);

enum pki_error pki_ca_reset(const char *root_common_name, const char *intermediate_common_name,
                             int root_days, int intermediate_days, int leaf_days,
                             struct json_writer *w);

/*
 * The current CA trust chain -- root alone, or root+intermediate if one
 * is bootstrapped (order does not matter for a pure trust-anchor bundle
 * the way it does for pki_cert_deliver()'s leaf-first fullchain.pem).
 * *out_pem is a malloc'd, NUL-terminated PEM the caller frees, and
 * *out_len (optional) its length. PKI_ERR_NOT_BOOTSTRAPPED if no root
 * exists yet.
 *
 * There was a pki_write_trust_bundle_file() beside this that wrote the
 * same chain straight to a path, for staging into an image's trust
 * store (ADR-0051). ADR-0333 removed the image baseline that was its
 * only caller -- the bundle is per-container state now, staged with an
 * ownership offset like every other container file, which this
 * in-memory form serves and a path-writer cannot.
 *
 * This exists for a caller that needs the current anchor *at the
 * moment it dials* rather than a copy on disk: #416's LDAPS bind in
 * hostauth.c, which verifies a directory server against this host's
 * own CA. A file staged once at startup would go stale the next time
 * the chain changed (a CA reset, an intermediate bootstrap, ADR-0281's
 * import), and a stale trust anchor fails as a refused connection with
 * a correct certificate on the wire -- so the chain is read fresh, and
 * a login is rare enough that the read costs nothing worth saving.
 *
 * PKI_ERR_NOT_BOOTSTRAPPED if no root exists yet.
 */
enum pki_error pki_trust_bundle_pem(char **out_pem, size_t *out_len);

/*
 * Where a container's own delivered leaf lands by default, inside that
 * container: `pki_cert_dir` on POST /containers overrides it per
 * container. One definition because three places read it -- the create
 * parser's default, the console PKI bootstrap, and #419's glauth
 * [ldaps] render, which has to name a cert path when it creates that
 * section and must not invent a second convention for it.
 */
#define PKI_CONTAINER_CERT_DIR "/etc/cix-tls"

/*
 * #415 / ADR-0281: carries the whole store off the box and back.
 *
 * PKI_DIR is on the cix-config partition, which cix-install formats --
 * so before this existed a reinstall destroyed the CA and every
 * certificate under it, and "back it up at the host level" was not an
 * answer on a host that is shell-less by charter.
 *
 * pki_export() writes {"bundle": <base64>, "cipher": <description>}
 * into w. The bundle is the entire store -- root, intermediate if one
 * exists, and every leaf with its private key -- AES-256-CBC encrypted
 * under passphrase, which the daemon never stores. The whole store and
 * not just the CA, because the certs ADR-0280 exists for are exactly
 * the ones nothing would reissue: an unowned cert is a durable identity
 * and restoring only the CA would rotate the very key #397 was filed to
 * stop rotating.
 *
 * This is a deliberate, narrow supersession of "the CA private key is
 * never returned over the API, on any endpoint, ever" -- see ADR-0281.
 * It leaves only here, only encrypted, only to a caller who supplies a
 * passphrase. PKI_ERR_NOT_BOOTSTRAPPED if there is no CA to export;
 * PKI_ERR_INVALID_NAME on an empty passphrase.
 *
 * pki_import() is the reverse and is refused with
 * PKI_ERR_ALREADY_BOOTSTRAPPED when a CA already exists -- replacing a
 * live trust root would invalidate every certificate this install has
 * issued, and nothing about "import a backup" says an operator meant
 * that. It validates what it decrypts rather than trusting that it
 * decrypted (CBC carries no integrity tag, so a wrong passphrase yields
 * garbage rather than an error), and writes the CA key LAST so any
 * failure leaves an install that still reads as not-bootstrapped and a
 * corrected retry still gets through.
 */
enum pki_error pki_export(const char *passphrase, struct json_writer *w);
enum pki_error pki_import(const char *passphrase, const char *bundle);

/* Metadata only (name/serial/not_after/sans/owner) -- no cert_pem, no key_pem. */
void pki_write_json_list(struct json_writer *w);

/* Metadata + cert_pem (read fresh from the .crt file on disk) -- still no key_pem. */
enum pki_error pki_cert_get_one(const char *name, struct json_writer *w);

#endif /* PKI_H */
