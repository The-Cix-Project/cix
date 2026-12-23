#ifndef CIX_CBSRECIPE_H
#define CIX_CBSRECIPE_H

#include <stddef.h>

/*
 * Reading a CBS recipe's identity (ADR-0305).
 *
 * A CBS recipe is a CPDL 0.1 document in a `build.cbs` file, and this
 * daemon does not parse CPDL -- `cbs explain --json` does, and this
 * module reads that JSON. A second CPDL parser in cixd would be a
 * parallel implementation of the language being adopted, and the two
 * would diverge on exactly the documents where the grammar is subtle.
 *
 * The split in this file is deliberate and is about what can be
 * TESTED. Everything below the exec boundary is pure: it takes JSON
 * text and answers questions about it, with no filesystem, no child
 * process and no package state. That matters because the daemon's own
 * package test (test_pkg) cannot run on a Cix host at all -- it needs
 * the ADR-0209 floor artifacts, a hand-fetched input that is not in
 * the source tarball (#485) -- so a mapping written inside pkg.c
 * would be gated by nothing. test_cbsrecipe drives these functions
 * from literal JSON strings and runs anywhere.
 *
 * The accessors are getters rather than one struct-filling call so
 * that no second copy of `struct pkg_recipe`'s shape exists here.
 * pkg.c owns that struct and maps onto it; this module owns the
 * document.
 */

/* Opaque handle over one parsed `cbs explain --json` document. */
struct cbs_explain;

/*
 * Parses explain-JSON. Returns NULL and fills err on malformed input
 * or on a document missing a field CPDL guarantees (name, version,
 * release), which is the signal that the JSON did not come from
 * `cbs explain --json` at all.
 */
struct cbs_explain *cbs_explain_parse(const char *text, size_t len, char *err, size_t err_size);

void cbs_explain_free(struct cbs_explain *ex);

/* The package name, exactly as the CPDL document declares it. */
const char *cbs_explain_name(const struct cbs_explain *ex);

/*
 * cixd's own version string, which is CPDL's `version` and `release`
 * joined as "<version>-<release>" (ADR-0305).
 *
 * The join is not a convention invented here: cixd publishes an
 * artifact as <name>-<version>-<arch>.tar.gz using this single fused
 * string, and the cache splits the trailing -N back off as the
 * release -- which is why `kernel 7.2.3-15` is stored there as
 * version 7.2.3, release 15. So the join reproduces every existing
 * name for every package whose version already carries a -N suffix.
 *
 * Returns 0 on success, -1 if the result would not fit.
 */
int cbs_explain_version(const struct cbs_explain *ex, char *out, size_t out_size);

/*
 * The SAME two fields, unjoined: CPDL's `version` into out_version,
 * CPDL's `release` into out_release.
 *
 * Read from the explain document, never by splitting what
 * cbs_explain_version() produced. That distinction is the whole
 * reason this exists: the trailing `-N` of the fused string is not
 * reliably the release. `v2.2.0-rc1` is a real published cix version
 * whose last hyphen introduces a pre-release tag, and `0.2.57-361`
 * is one whose last hyphen introduces a release, and nothing in the
 * string tells them apart. The cache guesses (a trailing run of
 * digits, absent meaning 1) and is right often enough for a
 * filename; a caller that must hand `--version` and `--release` to
 * `cbs package` separately cannot guess at all, because the guess
 * would be written INTO the artifact's own metadata.
 *
 * Returns 0 on success, -1 if the version would not fit.
 */
int cbs_explain_version_parts(const struct cbs_explain *ex, char *out_version,
                              size_t out_version_size, long long *out_release);

/* How many sources the document declares (ADR-0036's positional list). */
int cbs_explain_source_count(const struct cbs_explain *ex);

/*
 * Source index's FIRST URL and its sha256.
 *
 * A source may declare several urls, which CPDL defines as ordered
 * mirrors for one source identity sharing this one checksum. This
 * accessor returns the first; cbs_explain_source_url() below reaches
 * the rest, and parse_cbs_recipe() records them so the fetch can fall
 * back through the list.
 *
 * The comment here used to say the rest were "deliberately ignored",
 * and that was a real defect rather than a design note: a recipe could
 * declare three mirrors, validate, publish, and fetch only ever tried
 * one. freetype@2.13.3-7 did exactly that and failed naming only
 * download.savannah.gnu.org while two working mirrors sat unused
 * (#507).
 *
 * Returns 0 on success, -1 if index is out of range or either value
 * would not fit.
 */
int cbs_explain_source(const struct cbs_explain *ex, int index, char *url, size_t url_size,
                        char *sha256, size_t sha256_size);

/*
 * How many urls source `index` declares. 0 for an absent source, so a
 * caller may loop without checking the index separately.
 */
int cbs_explain_source_url_count(const struct cbs_explain *ex, int index);

/*
 * Source `index`'s url at `url_index`, in document order -- which is
 * mirror precedence order. url_index 0 is the same string
 * cbs_explain_source() returns.
 *
 * Returns 0 on success, -1 if either index is out of range or the
 * value would not fit.
 */
int cbs_explain_source_url(const struct cbs_explain *ex, int index, int url_index, char *url,
                            size_t url_size);

/*
 * Space-joined values of one `requires { <role> { <kind> "..." } }`
 * list, in document order. Writes an empty string when the role or
 * kind is absent, which is not an error -- a package with no runtime
 * dependencies is ordinary.
 *
 * kind is the CPDL item keyword and is deliberately a parameter
 * rather than a fixed set: CPDL 0.1 puts no allow-list on it
 * (validate_requires checks only the item's VALUE), and dependency.c
 * hands it to an embedder verbatim. cixd asks for the keywords it
 * understands and ignores the rest, so a recipe using a keyword this
 * daemon does not know loses that declaration rather than failing --
 * see the note in pkg.c's mapping about why that is reported.
 *
 * Returns 0 on success, -1 if the joined list would not fit.
 */
int cbs_explain_requires(const struct cbs_explain *ex, const char *role, const char *kind,
                          char *out, size_t out_size);

/*
 * ADR-0367: the recipe's outputs (cbs v0.1.119, cix-build-system
 * ADR-0038). `outputs` lists every package one build emits, the main
 * package first with "main": true. A document derived by an older
 * engine has no `outputs`, which reads as count 0 and no output found.
 *
 * cbs_explain_output_find(): the index of the OUTPUT named name, never
 * the main package; -1 when the recipe declares no such output.
 * cbs_explain_output_name(): the name at index, with *is_main set when
 * is_main is not NULL; NULL out of range.
 * cbs_explain_output_requires(): cbs_explain_requires() for one
 * output's own `requires`.
 */
int cbs_explain_output_find(const struct cbs_explain *ex, const char *name);

/*
 * ADR-0381: output `index`'s `files` selectors, as explain reports them
 * ({"pattern": ..., "glob": ...}), each passed to fn. The count passed,
 * 0 for none, -1 for no such output.
 */
int cbs_explain_output_files(const struct cbs_explain *ex, int index,
                             void (*fn)(const char *pattern, int glob, void *ctx), void *ctx);

/*
 * Does a selector claim path (staging-relative, no leading '/')? CBS's
 * own rule, ported from its src/fs.c and src/manifest.c at v0.1.133: in
 * a glob '*' matches within one component, a whole "**" component any
 * number of them, '?' one byte, and [...] a class; an exact selector
 * names that path and the subtree of a directory it names. 1 or 0.
 */
int cbs_selector_matches(const char *pattern, int glob, const char *path);
int cbs_explain_output_count(const struct cbs_explain *ex);
const char *cbs_explain_output_name(const struct cbs_explain *ex, int index, int *is_main);
int cbs_explain_output_requires(const struct cbs_explain *ex, int index, const char *role,
                                const char *kind, char *out, size_t out_size);

/*
 * ADR-0373: the ABI the package named `name` offers its dependents
 * (cbs v0.1.129, cix-build-system#312) -- the recipe's own top-level
 * `abi` when name is the recipe's package, an output's own `abi` when
 * name is one of its outputs. An output never inherits the package's
 * value, so reading the exact entry a build composed cannot return
 * another entry's. NULL when that entry declares none, when the name is
 * neither, and for a document from an older engine.
 */
const char *cbs_explain_abi(const struct cbs_explain *ex, const char *name);

/*
 * The artifact format the recipe declares (ADR-0307): "cixpkg" or
 * "tar.gz", CPDL's only two legal values, exactly one of which every
 * package must declare (cix-build-system `src/validate.c:698`).
 *
 * "" means the ENGINE did not report it, not that the recipe declared
 * nothing -- a document derived by a cbs older than v0.1.26 has no
 * `format` key at all (cix-build-system#173). Telling those two apart
 * is not possible from here and does not need to be: ADR-0307 clause 7
 * re-derives a document whose engine has changed, so a "" reaching a
 * caller means the sweep has not run or the engine is older than the
 * daemon requires, and both are refusals rather than defaults.
 */
const char *cbs_explain_format(const struct cbs_explain *ex);

/* upstream.provider, the discovery kind (cbs v0.1.102 reports upstream as
 * an object). "" when the document declares none. Never NULL. */
const char *cbs_explain_upstream(const struct cbs_explain *ex);

/* upstream.tag or upstream.source, the block's string parameters
 * (ADR-0323): "" when absent, null, or no upstream. Never NULL. */
const char *cbs_explain_upstream_param(const struct cbs_explain *ex, const char *key);

/* upstream.verify.<key> (ADR-0323): "method" ("origin", "checksums",
 * "signature", "signed-tag"), and for the signed rungs "format", "url"
 * (a template) and "key" (the pinned fingerprint). "" when
 * absent. Never NULL. */
const char *cbs_explain_upstream_verify(const struct cbs_explain *ex, const char *key);

/*
 * The packages this recipe may take over files from (cbs#275, cix#553):
 * the top-level `replaces` array of `cbs explain --json`, written into out
 * space-separated, "" when it declares none. -1 if it does not fit.
 */
int cbs_explain_replaces(const struct cbs_explain *ex, char *out, size_t out_size);

/*
 * The same for output `index` (cbs_explain_output_find()): its own
 * `replaces`, which cix-build-system#314 asks explain to emit. "" when the
 * output declares none or the engine does not emit it; -1 if the index
 * is out of range or the list does not fit. gcc-libs takes libgcc_s.so.1
 * from squashfs-tools this way (cix#680).
 */
int cbs_explain_output_replaces(const struct cbs_explain *ex, int index, char *out,
                                size_t out_size);

/*
 * The aggregate memory this recipe's whole build needs, in bytes (cbs#276,
 * cix#558): `resources.memory` of `cbs explain --json`, which cbs reports
 * already normalized from the recipe's `resources { memory "4GiB" }`.
 * *out is 0 when the recipe declares none (`resources` is null or absent,
 * as it is from any cbs before v0.1.100). -1 if the field is present but
 * is not a positive whole number, which cbs itself never emits.
 */
int cbs_explain_resources_memory(const struct cbs_explain *ex, long long *out);

const char *cbs_explain_toolchain(const struct cbs_explain *ex);
const char *cbs_explain_toolchain_reason(const struct cbs_explain *ex);

/*
 * The build capabilities the document declares, space-separated, in the
 * same shape `pkg_build_caps=` gives the shell path -- so both formats
 * reach pkg_build_container_spec()'s one caps argument and neither owns
 * a second spelling of the same list.
 *
 * `cbs explain --json` reported a capability COUNT until
 * cix-build-system#162, which is why this accessor once existed only to
 * REFUSE a publish (a count of 1 does not say whether the recipe asked
 * for CAP_SYS_ADMIN or CAP_NET_ADMIN, and granting by count would be
 * worse than not supporting the field). That is fixed upstream and
 * verified here: cbs 0.1.25-6 is built from cix-build-system main at
 * 170dc744d, and its own `cli-contract-test.sh` -- which asserts
 * `"capabilities":["CAP_ONE","CAP_TWO"]` out of explain --json -- passes
 * in a Cix build container on 192.168.15.95.
 *
 * Returns:
 *   0   names written to out (an empty string when none are declared)
 *  -1   bad argument, or the names do not fit
 *   1   the document reports a NUMBER, not an array -- an older cbs
 *
 * The 1 is not a compatibility path and must never become one. cixd
 * execs whichever `cbs` is installed, so an older one silently turns a
 * declared CAP_SYS_ADMIN into no capability at all -- the build then
 * fails somewhere unrelated, or worse, succeeds having done less than
 * the recipe asked. The caller refuses the publish and says to upgrade
 * cbs. Guessing is the one thing that is not allowed here.
 */
int cbs_explain_capabilities(const struct cbs_explain *ex, char *out, size_t out_size);

/*
 * One value out of the recipe's opaque `metadata { }` block
 * (cix-build-system#161), or "" written to out when the key is absent.
 *
 * CBS assigns these keys no meaning; the platform does. Two matter, and
 * they are the two that kept a CBS recipe from expressing everything a
 * shell recipe can:
 *
 *   artifact_sha256   the platform's approval of one published byte
 *                     sequence. Without a home for it, a converted
 *                     recipe rebuilds from source on every install on
 *                     every host, forever -- 88 of 148 current recipes
 *                     carry one.
 *   changelog         the revision's own note on why it exists.
 *
 * Deliberately a getter per key rather than a whole-block accessor: the
 * daemon has exactly two keys it understands, and enumerating the rest
 * would invite reading a key nothing acts on, which is the state
 * ADR-0304 settled against.
 *
 * Returns 0 on success (including "absent"), -1 on a bad argument or a
 * value that does not fit.
 */
int cbs_explain_metadata(const struct cbs_explain *ex, const char *key, char *out,
                          size_t out_size);

/* How many phases the document declares (1..5). */
int cbs_explain_phase_count(const struct cbs_explain *ex);

/* The name of declared phase `index` ("prepare" .. "install"), or NULL
 * when there is no such entry. #388: the plan a build's phases are
 * reported against (ADR-0275). */
const char *cbs_explain_phase_name(const struct cbs_explain *ex, int index);

/*
 * ---- lockfiles (ADR-0430, cix-build-system ADR-0041) ----
 *
 * A recipe may name a project's own lockfile, inside one of its sources,
 * instead of repeating what the lockfile lists. explain reports that, so
 * cixd knows before any fetch that a second list follows the first. The
 * list itself is cbs's answer to `cbs lock`, given the verified archive:
 * cbs is the one reader of a lockfile's format, and cixd only fetches
 * what it is told to.
 */

/* How many lockfiles the recipe names; 0 for a document from before the
 * field. */
int cbs_explain_lock_count(const struct cbs_explain *ex);
/* The source lock `index` is in, as an index into the sources, or -1 when
 * the document names none there is. */
int cbs_explain_lock_source(const struct cbs_explain *ex, int index);
/* Source `index`'s own name, or "". */
const char *cbs_explain_source_name(const struct cbs_explain *ex, int index);

/* `cbs lock --json`'s answer. */
struct cbs_lock;

/*
 * NULL with the reason in err, when the text is not that answer, or when
 * any entry in it is not one cixd can fetch and check: no usable https
 * url, or a checksum that is not a sha256. Every entry is checked here,
 * so nothing is fetched on the strength of half a list.
 */
struct cbs_lock *cbs_lock_parse(const char *text, size_t len, char *err, size_t err_size);
void cbs_lock_free(struct cbs_lock *lk);
/* Every lock's entries, one after another. */
int cbs_lock_entry_count(const struct cbs_lock *lk);
const char *cbs_lock_entry_name(const struct cbs_lock *lk, int index);
const char *cbs_lock_entry_sha256(const struct cbs_lock *lk, int index);
/* Entry `index`'s urls, in the order they are tried. NULL past the last. */
const char *cbs_lock_entry_url(const struct cbs_lock *lk, int index, int url_index);

#endif /* CIX_CBSRECIPE_H */
