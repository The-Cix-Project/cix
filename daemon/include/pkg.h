#ifndef PKG_H
#define PKG_H

#include "container.h"
#include "json.h"
#include "pipeline.h"

#include <sys/types.h>

/*
 * Phase 10 part 1: a source-based package manager. Our own tooling
 * (this module, the CLI, the REST layer) is hand-rolled C per the
 * mission's TCC mandate -- but each package's own build step is free
 * to use whatever toolchain it actually needs (gcc/make/autotools),
 * confirmed with the user: "package wrappers... written in C" is
 * about our platform code, not about forcing arbitrary upstream C
 * projects through TCC, the same "our code hand-rolled, real
 * software as workloads" split ADR-0007/DNS/PKI already established.
 *
 * Two more decisions, confirmed with the user, then verified against
 * real environment constraints before any code was written:
 *
 * - Builds run inside this project's own container runtime (reuse,
 *   not a second isolation mechanism) -- but the build container gets
 *   NO network access. This project's networking plane has no
 *   outbound NAT/masquerade (a whole new kernel subsystem, netfilter,
 *   never touched here), so fetching happens on the HOST instead
 *   (`curl`, real software, same precedent as `openssl`/`dig`) before
 *   the container ever starts -- a stronger isolation boundary for
 *   untrusted build scripts, and it needs no NAT at all.
 * - Installs are asynchronous. The daemon's reactor is single-
 *   threaded and non-blocking (ADR-0009); a network fetch or a real
 *   compile can take anywhere from seconds to minutes, and blocking a
 *   request handler for that long would freeze every other API
 *   request. Both the fetch subprocess and the build container are
 *   tracked via pidfd+epoll, the same non-blocking shape containers
 *   already get -- POST /v1/pkg/install returns immediately.
 *
 * Recipes are shell scripts (a proven format -- Gentoo ebuilds/Arch
 * PKGBUILDs/CRUX Pkgfiles all work this way) but the daemon NEVER
 * sources or executes one on the host: metadata (pkg_name=/pkg_version=/
 * pkg_source=/pkg_sha256=/pkg_depends=) is read with a strict,
 * non-executing line scanner. The recipe's real shell code
 * (pkg_build()/pkg_install() bodies) is only ever invoked inside the
 * isolated, network-less build container -- the only place running a
 * recipe's actual logic is safe.
 *
 * pkg_source=/pkg_sha256= are each a space-separated list of one or
 * more entries, positionally paired (ADR-0036) -- a real, verified
 * need, not speculative: lldap's own web frontend build fetches
 * several small external CDN assets (CSS/JS/fonts) alongside its main
 * source tarball, and the isolated build container has no network
 * access to fetch them itself.
 *
 * Full recipe format (every field, the multi-source mechanics above,
 * the pkg_build()/pkg_install() environment contract, and a complete
 * worked example) is documented once, for humans, at
 * docs/guides/writing-recipes.md -- not repeated here.
 */

/*
 * One entry per package per image, across every image on the host.
 * 256 was reached on 192.168.15.95 on 2026-10-02 (jumpbox and
 * cix-builder alone hold 48 each), and from then every new install
 * failed: an explicit one with "package table full", a dependency step
 * silently. Static storage, so an unused slot costs no memory; the
 * stack arrays sized by this hold two pointers per slot.
 */
#define PKG_MAX_PACKAGES 1024
#define PKG_NAME_MAX 64
/* Same charset/length rules as a package name (simple_name_is_valid()),
 * for the same reason CONTAINER/NETWORK names share one bound -- an
 * image name is not a distinct kind of identifier, just a directory
 * under images_dir. Not "base"-specific: any name a container's own
 * "image" field could reference is valid here too. */
#define PKG_IMAGE_NAME_MAX 64
#define PKG_DEFAULT_IMAGE "base"

/*
 * The CA trust bundle every CONTAINER is given (ADR-0051), as its own
 * filesystem sees it. Written by stage_container_platform_files(); it
 * used to be staged into every image by pkg_seed_image_baseline(),
 * which ADR-0333 removed -- the bundle is this host's own PEM, so it
 * was never image content. Named here rather
 * than spelled twice because a second consumer arrived: the nslcd.conf
 * the daemon renders for an ldap_client container points at this exact
 * file for tls_cacertfile (#414), and a path that is written in one
 * place and read in another is the kind of pair that drifts silently --
 * the reader simply finds no file and fails closed.
 */
#define PKG_IMAGE_CA_BUNDLE_PATH "/etc/ssl/certs/cix-ca-bundle.pem"

/*
 * The C library every composed build environment gets, whether or not a
 * recipe names it (#186).
 *
 * Every binary in every package links against libc, and nothing in an
 * environment can exec at all without the loader -- so this is a
 * property of an environment being usable, not of any one recipe. Named
 * once here rather than repeated across sixty recipes, where sixty
 * chances to omit it would each fail only at exec time with a bare
 * ENOENT that names nothing.
 *
 * A recipe may still name it explicitly to pin a version
 * ("glibc@2.44-6"); declared tools are resolved first and
 * buildenv_add_tool() dedups by name, so an explicit pin always wins.
 *
 * Until #186 these files were COPIED into every image off whatever
 * distribution the build host ran (ADR-0209's "glibc floor") -- the
 * last bytes in the system this project did not build.
 */
#define PKG_BASE_LIBC "glibc"

/*
 * The one file that proves an image can run anything: the dynamic
 * loader every binary in it needs before its first instruction.
 *
 * Named once because three separate places ask the same question and
 * must not drift on the answer -- whether a composed build environment
 * still carries the C library it was given, whether a container can be
 * created from an image at all, and whether the default image has been
 * given a runtime yet. Deliberately a path and not a package name: the
 * requirement is a working runtime, and which package provides it is
 * the catalogue's business, not the daemon's.
 */
#define PKG_IMAGE_LOADER_REL "lib64/ld-linux-x86-64.so.2"
#define PKG_VERSION_MAX 64
#define PKG_URL_MAX 512
#define PKG_SHA256_MAX 65
/*
 * The artifact format a package's recipe declares (ADR-0307). CPDL
 * has two legal values and only "cixpkg" is built or installed
 * (cix#569); a recipe declaring the other is refused. Sized with room
 * to spare, since a further value would come from CBS's grammar and
 * not from us.
 */
#define PKG_ARTIFACT_FORMAT_MAX 16
#define PKG_ARTIFACT_FORMAT_CIXPKG "cixpkg"
/*
 * Stall guards every fetch this daemon performs carries (#285, #410).
 *
 * A connection can be accepted and then never answered, so a peer that
 * accepts the TCP connection and then says nothing hangs the fetch
 * indefinitely. That is not hypothetical here: ftp.gnu.org did exactly
 * it to this site's egress for several days -- connected on both 443
 * and 80, then answered nothing -- and a package job stuck in
 * `state: building` that neither completed nor failed has been seen on
 * 192.168.15.95.
 *
 * SPEED rather than a blanket max-time, which is the important choice.
 * A hard total-time ceiling is wrong for the transfers that matter most
 * here: a 1.4 GB toolchain over a slow link is legitimate and would be
 * killed by any ceiling short enough to be useful against a silent
 * peer. The low-speed guards abort only when throughput STAYS below
 * the floor, so a transfer that is genuinely progressing is never
 * interrupted no matter how long it takes, while one that has stopped
 * is cut off promptly. It is the precise shape of the failure.
 *
 * 512 bytes/sec sustained for 60s is far under any real link and far
 * over "nothing", so it cannot fire on a slow-but-alive transfer. The
 * connect timeout bounds the handshake separately, since a peer that
 * never completes TLS never reaches the speed check at all.
 *
 * Every curlfetch_opts a call site builds sets connect_timeout to this
 * and, unless it has its own reason not to (kernel_releases_fetch_start
 * uses a flat max_time instead -- a release index is a few KB, so any
 * long duration is pathological rather than merely slow), low_speed_
 * limit/low_speed_time too. A caller that also sets retry_count
 * multiplies these: the guards bound one attempt, not the retry loop.
 */
#define PKG_CURL_CONNECT_TIMEOUT_SECS 20L
#define PKG_CURL_LOW_SPEED_LIMIT 512L
#define PKG_CURL_LOW_SPEED_TIME_SECS 60L
/* Space-separated capability names a recipe may request for its build
 * container (#224) -- room for a handful, not a policy surface. */
#define PKG_BUILD_CAPS_MAX 128

#define PKG_DEPENDS_MAX 256
/* ADR-0176: an optional one-line summary of what changed in this
 * published version, read from a CPDL recipe's metadata { "changelog" }
 * (cix-build-system#161). A value longer than this is refused at publish
 * with both limits named (#493), never truncated. Empty when a recipe
 * declares none. */
#define PKG_CHANGELOG_MAX 512
#define PKG_ERROR_MAX 256
/* ADR-0159 Phase B: a space-joined string of bare CONFIG_* symbol
 * names, room for a genuinely useful number of extra modules per
 * kmod-build call without being unbounded. */
#define PKG_HOSTBUILD_EXTRA_SYMBOLS_MAX 256
/* Max total packages in one resolved install chain (the target plus
 * every transitive dependency) -- a real cap, not an unbounded queue. */
#define PKG_MAX_DEP_CHAIN 32
/* Max sources (main plus extras) in one recipe. A Rust application
 * declares every crate in its Cargo.lock as a source, since a build
 * container is sealed: measured 2026-11-28, vaultwarden's lock names
 * 638 registry crates, tuwunel's 566 plus 25 git dependencies, granian's
 * 185 plus 3. 4096 until ADR-0404: Grafana's Go server declares 5,916
 * module files (1,565 zips, 4,351 go.mod) across its 38-module workspace,
 * measured 2026-11-29. So the ceiling is sized for that, with room, and
 * is a refusal at publish, not a size anything is allocated at.
 * It was 32 before ADR-0400 (16 before #684), because the sources were two
 * fixed arrays inside struct pkg_recipe, which lives on the stack of
 * about 25 functions: 577 bytes a source. They are no longer in the
 * struct: pkg.c's pkg_recipe_source() reads them from the recipe's
 * explain document, through a small cache of heap lists. */
#define PKG_MAX_SOURCES 8192

/*
 * Fallback URLs, pooled across every source of one recipe (#507).
 *
 * CPDL lets a source declare several urls that are ordered mirrors for
 * one source identity sharing its one paired checksum, and the daemon
 * used to keep only the first -- so a mirror list validated, published,
 * and then did nothing. freetype@2.13.3-7 declared three urls and
 * failed at fetch naming only the first.
 *
 * Pooled rather than a per-source array because mirrors are rare and a
 * [PKG_MAX_SOURCES][N][PKG_URL_MAX] block would add tens of kilobytes
 * to a struct that lives on the stack of a dozen functions. Each entry
 * records which source it belongs to; document order within one source
 * is the array order, which is the order the fetch tries them in.
 */
#define PKG_MAX_MIRRORS 12

/* ADR-0157: the hard compile-time ceiling on build/install/hostbuild
 * chains that may exist at once -- sizes g_chains[]/g_build_output_
 * entries[] (pkg.c) and bounds main.c's own per-chain WS conn tracking
 * (g_build_log_ws_conns[]). Declared here, not pkg.c, because main.c
 * needs it too -- one source of truth for both translation units,
 * never redefined independently in pkg.c. This is the array size, not
 * the *operator-configured* limit -- see PKG_BUILD_MAX_JOBS_DEFAULT
 * and pkg_build_get_max_jobs()/pkg_build_set_max_jobs() (Phase 3) for
 * the actual, runtime-adjustable ceiling within [1, this]. Raised from
 * Phase 2's placeholder 2 to the task's own real target of 10. */
#define PKG_MAX_CONCURRENT_JOBS 10

/* ADR-0157 Phase 3: the operator-configured concurrency ceiling
 * (GET/PUT /v1/system/pkg-build-config's own `max_concurrent_jobs`)
 * defaults to this -- the task's own explicit ask ("configurable
 * limit, default 10"), and not coincidentally equal to the compile-
 * time ceiling above: out of the box, every array slot this daemon
 * ever allocates for a build chain is actually usable. */
#define PKG_BUILD_MAX_JOBS_DEFAULT PKG_MAX_CONCURRENT_JOBS

/* Reserved container name prefix for an in-flight build. The real,
 * per-chain container name is "<PKG_BUILD_CONTAINER_NAME>-<chain_idx>"
 * (pkg_build_container_name()) -- ADR-0157 Phase 2 moved this off a
 * single fixed name once concurrent builds became possible, since
 * registry_create() rejects a duplicate container name outright. Each
 * per-chain name still shows up in the normal GET /v1/containers
 * listing, deliberately -- one source of truth for "what's running,"
 * not a second hidden tracking path. */
#define PKG_BUILD_CONTAINER_NAME "__pkgbuild"

/*
 * Reserved-by-convention sentinel "image" a hostbuild job's own
 * struct pkg_entry is filed under (pkg_find(name, PKG_HOSTBUILD_IMAGE))
 * -- the same soft-reservation precedent PKG_BUILD_CONTAINER_NAME
 * above already relies on for container names (simple_name_is_valid()
 * has no notion of "reserved," so nothing stops an operator naming a
 * real image "__hostbuild" too; this is a convention, not a structural
 * guarantee). Lets a hostbuild job reuse every existing pkg_entry/
 * state/error/fetch/build code path completely unmodified; the only
 * place that actually branches on it is the one lowerdir-selection
 * line in pkg_fetch_completed() and the one merge-vs-harvest line in
 * pkg_build_completed() (see pkg_hostbuild_start()'s own doc comment
 * below, ADR-0056).
 */
#define PKG_HOSTBUILD_IMAGE "__hostbuild"

enum pkg_state { PKG_STATE_FETCHING, PKG_STATE_BUILDING, PKG_STATE_INSTALLED, PKG_STATE_FAILED };

/*
 * Issue #101's rule, now expressed in ADR-0256's vocabulary: WHY a
 * package failed is a field, never prose.
 *
 * "failed" alone cannot be acted on. A source that could not be reached
 * is usually transient and the right response is to try again; a build
 * that did not work is a real defect in a recipe or a toolchain and
 * retrying changes nothing; a missing or unparseable recipe is a
 * catalogue problem and neither. The only thing separating them used to
 * be an error string, so every caller -- `pkg ls`, the dashboard,
 * update-all's own summary -- had to string-match to tell them apart,
 * and none of them did. `enum pkg_failure_kind` fixed that with five
 * names of its own; ADR-0256 replaced those with the platform's one
 * (stage, status) pair, see pipeline.h.
 */

/*
 * ADR-0256: where each of a package's installs stands, one entry per
 * image it is installed into or being built for.
 *
 * The pipeline view needs this per (package, image) because that is the
 * grain builds actually have, while the source catalogue is per package
 * because that is the grain recipes have. Joining them is the whole job
 * of GET /v1/pipeline, and it needs the halves in a shape it can read
 * rather than a rendered JSON list to parse back.
 */
struct pkg_position {
	char image[PKG_IMAGE_NAME_MAX];
	char version[PKG_VERSION_MAX];
	enum pkg_state state;
	enum pipeline_stage stage;   /* meaningful only when status != PIPELINE_OK */
	enum pipeline_status status;
	char error[PKG_ERROR_MAX];
};

/* Returns how many were written. */
int pkg_positions(const char *name, struct pkg_position *out, int max);

/*
 * Issue #213: stop an in-flight build for (name, image).
 *
 * PKG_ERR_NOT_FOUND when no such entry exists; PKG_ERR_NOT_BUILDING when
 * the entry has no build in flight (installed, or already failed) --
 * refused rather than half-acted on, so a cancel racing a build that
 * has just finished cannot mark a completed install as cancelled.
 *
 * Does NOT record the failure, and does NOT kill anything. It marks the
 * entry and writes its build container's name to out_container (empty
 * when the entry is still FETCHING and no container exists yet); the
 * CALLER calls registry_remove() on it. pkg.c has never linked against
 * registry.h -- main.c alone owns every registry_* call -- and
 * pkg_resume() already hands work back the same way.
 *
 * The exit is then observed by pkg_build_completed() exactly as any
 * other build death, which records the outcome through the single
 * pkg_fail() path. Recording it here as well would mean two writers for
 * one outcome, racing over which description survives.
 */
/*
 * How pkg.c asks whether a build container is still live (#339).
 *
 * A chain slot is held by a job, and chain_reap_stale() decided whether
 * a job was over by reading the ENTRY's own state -- so an entry stuck
 * in BUILDING pinned its slot forever, and the reap trusted exactly the
 * field that was wrong. Ten such slots blocked every install and
 * hostbuild on 192.168.15.95 with no recovery but a reboot.
 *
 * The real question is not what the entry says, it is whether any
 * completion path is still coming. main.c owns every registry_* call
 * and every pidfd, so it owns the answer; pkg.c is given the means to
 * ask rather than the registry itself, which keeps the ownership the
 * cancel path's own comment describes.
 *
 * Registered once at startup. NULL is the safe default and means "do
 * not judge liveness", i.e. exactly the pre-#339 behaviour -- which is
 * what a binary linking pkg.c without main.c gets.
 */
void pkg_set_build_container_live_fn(int (*fn)(const char *container_name));

enum pkg_error pkg_cancel(const char *name, const char *image,
                          char *out_container, size_t out_container_size);

enum pkg_error {
	PKG_OK = 0,
	PKG_ERR_INVALID_NAME,
	PKG_ERR_NOT_FOUND,
	PKG_ERR_INVALID_RECIPE,
	PKG_ERR_DUPLICATE,
	PKG_ERR_BUSY, /* another install already in flight (v1: one at a time) */
	PKG_ERR_FULL,
	PKG_ERR_SPAWN_FAILED,
	PKG_ERR_PERSIST_FAILED,
	/*
	 * Issue #213: pkg_cancel() found the entry, but it has no build in
	 * flight. Its own code rather than reusing PKG_ERR_BUSY, which
	 * means the opposite ("something IS running"), or NOT_FOUND, which
	 * would say the package does not exist when it plainly does.
	 */
	PKG_ERR_NOT_BUILDING,
	/*
	 * #318: a DEPENDENCY could not be resolved. The package asked for
	 * is fine, and reporting PKG_ERR_INVALID_RECIPE said "no such
	 * recipe, or it failed to parse" about a recipe that parses --
	 * sending the reader to inspect the wrong file. resolve_chain()
	 * already builds a precise message naming what it could not
	 * resolve; that message was being discarded at the return. It now
	 * reaches the log store, and this code makes the API answer point
	 * at the dependency rather than at the package.
	 */
	PKG_ERR_DEP_UNRESOLVABLE,
	PKG_ERR_TARGET_IMAGE_NOT_FOUND /* pkg_image_recipe_apply(): the recipe itself parsed
	                                 * fine, but the image it names doesn't exist yet -- distinct
	                                 * from PKG_ERR_INVALID_RECIPE (a genuine parse failure) and
	                                 * from PKG_ERR_NOT_FOUND (the recipe itself missing), which
	                                 * this used to collapse into, misleadingly reporting a real
	                                 * "create the image first" situation as if the recipe's own
	                                 * content were malformed. */,
	PKG_ERR_NOT_INSTALLED, /* the package row exists but is not INSTALLED -- a failed or
	                        * in-flight build. Distinct from PKG_ERR_NOT_FOUND (no such
	                        * package at all) for the same reason
	                        * PKG_ERR_TARGET_IMAGE_NOT_FOUND is: collapsing the two reports
	                        * "no such thing" for something the operator can plainly see. */
	/*
	 * ADR-0320: applying an image recipe would move a pinned package to
	 * an older version than the image has, and neither the request nor
	 * the image's policy allows a downgrade. Nothing was changed.
	 */
	PKG_ERR_DOWNGRADE_REFUSED,
	/*
	 * cix#558: the recipe declares more build memory (CPDL
	 * `resources { memory }`) than memory_max_ceiling allows. Refused
	 * before the build starts; the log names both numbers.
	 */
	PKG_ERR_BUILD_MEMORY_OVER_CEILING,
	/*
	 * ADR-0324: this version is already published with DIFFERENT
	 * content -- not the identical republish PKG_ERR_DUPLICATE names,
	 * but two places disagreeing about what one immutable version is.
	 * Refused, kept as it was, and reported rather than skipped.
	 */
	PKG_ERR_DIVERGENT,
	/*
	 * #362, #627: a hostbuild is already running, and only one runs at
	 * a time. Its own code rather than PKG_ERR_BUSY, which means every
	 * job slot is taken -- a different cause with a different remedy.
	 */
	PKG_ERR_HOSTBUILD_RUNNING,
	/*
	 * ADR-0373 decision 3, ADR-0374: installing this package, or a
	 * dependency it brings, would leave a provider and a consumer built
	 * against another of its ABIs in one image's target set. Nothing
	 * was started; the message names both packages and both ABIs.
	 */
	PKG_ERR_ABI_HOLD,
	/*
	 * #680, ADR-0372: uninstalling this package would leave it, an
	 * output of a recipe whose main package is installed at that
	 * version, installed nowhere, so no build declaring the main package
	 * as a tool could be composed. Nothing was started; the message names
	 * the output, its main package and where that is installed.
	 */
	PKG_ERR_OUTPUT_STRANDED
};

/* ADR-0416: discards pending build trees an earlier process left; once per
 * start, after the rootfs discard sweep. */
void pkg_pending_sweep(void);

/*
 * pkg_dir is the root of pkg.c's own on-disk layout (recipes/,
 * sources/); installed_state_path is the persisted installed-package
 * registry (only PKG_STATE_INSTALLED entries persist -- an in-flight
 * job lost to a daemon restart is a stated v1 boundary, mirroring
 * containers themselves not surviving a restart). containers_dir and
 * images_dir let pkg.c independently derive the build container's own
 * paths and the two images it owns (images_dir/pkgbuild/rootfs, the
 * sandboxed toolchain; images_dir/base/rootfs, the one canonical
 * image every installed package's files land in -- the thing that
 * makes "the same 100% for host and containers" true: every container
 * built on image "base" gets everything installed, no separate path).
 * artifacts_dir is where a hostbuild job's own harvested output lands
 * (artifacts_dir/<name>/..., ADR-0056) -- a plain host directory, never
 * a container-visible path (a bare bzImage or cixd/cixctl/web/
 * has no business inside a normal container image's rootfs).
 */
int pkg_init(const char *pkg_dir, const char *installed_state_path, const char *containers_dir,
              const char *images_dir, const char *artifacts_dir);

/*
 * ADR-0141 Phase 4: repoints every REBUILDABLE_DIR-derived path this
 * module caches (and image_recipe_init()'s own, via image_recipe_
 * repoint()) without touching in-memory package state or any
 * in-flight job -- see network_repoint()'s own doc comment (daemon/
 * src/network.c) for the shared reasoning. containers_dir is
 * deliberately not a parameter -- it never moves as part of this
 * migration.
 */
/*
 * Called periodically: reports any in-flight build that has produced no
 * output for a long time, with what every process in its build
 * container is blocked on. Reports only -- never kills.
 */
void pkg_check_build_stalls(void);

/* Seconds between pkg_check_build_stalls() runs -- derived from the
 * configured stall threshold so the two cannot drift apart. */
long pkg_build_stall_check_interval(void);

void pkg_repoint(const char *pkg_dir, const char *installed_state_path, const char *images_dir,
                  const char *artifacts_dir);

/*
 * Real sha256 of a real on-disk file, computed in-process against the
 * already-linked libcrypto (EVP_sha256(), #352 -- no forked sha256sum
 * any more) -- exported so every file the daemon verifies against a
 * declared checksum is hashed the way pkg_fetch_completed() hashes a
 * recipe source, one real implementation, not a second copy of it.
 * out_size must be at least 65 (64 hex chars + NUL); returns 0 with
 * out null-terminated on success, -1 on any failure (open, read,
 * digest).
 */
int pkg_run_capture_sha256(const char *path, char *out, size_t out_size);

/*
 * ADR-0381 release 3: each lib/firmware files selector of each non-main
 * output of every recipe's current version, from the explain.json beside
 * it, passed to fn with the output, its recipe and that version. Skips a
 * recipe whose explain.json never mentions lib/firmware without parsing
 * it. How many outputs were read, or -1 when the store cannot be opened.
 * Walks the whole store, so only in a helper child.
 */
/* Called whenever the recipe store changes (a publish, a git refresh, an
 * approval written in, a removal), after its announcements. The daemon
 * sets ADR-0381's firmware scan here: the provider index is read from the
 * store. NULL for none. */
void pkg_set_recipes_changed_hook(void (*fn)(void));

int pkg_firmware_providers_walk(void (*fn)(const char *output, const char *recipe,
                                           const char *version, const char *pattern, int glob,
                                           void *ctx),
                                void *ctx);

/*
 * Issue #40: folds a pre-existing flat <images_dir>/pkgbuild/rootfs
 * into the build-sandbox image, once, and sets the old directory aside
 * rather than deleting it. Must be called AFTER image_init(), since it
 * goes through the ordinary image versioning path; a no-op on any box
 * that has already migrated or never had a flat sandbox.
 */
void pkg_migrate_build_sandbox(void);

/*
 * Natural-sort/dpkg-style version comparison (ADR-0107): walks both
 * strings left to right, alternating between runs of digits (compared
 * numerically) and runs of non-digits (compared byte-wise). Handles
 * every pkg_version= actually in use across this project's own
 * recipes, including a leading non-digit prefix ("v1.4.0") and a
 * non-numeric trailing component ("1.5.8.pl02") -- a naive
 * per-component atoi() split silently mis-orders both. No semver-
 * specific concepts (pre-release precedence, build metadata). Returns
 * <0/0/>0 like strcmp(): a < b, a == b, a > b.
 */
int pkg_version_compare(const char *a, const char *b);

/*
 * ADR-0255: the discovery kind package `name` declares (pkg_upstream=),
 * or "" when it declares none and is therefore pinned, and the release
 * line it names in `line`, "" when it names none (ADR-0428). Returns 0 when a
 * recipe was found and parsed, -1 otherwise -- and -1 is not an error
 * condition for a caller, it simply means the package does not roll.
 */
int pkg_recipe_upstream(const char *name, char *out, size_t out_size, char *line, size_t line_size);

/*
 * ADR-0323: one discovery run. Each gitea-tags package has its own
 * repository's tags listed and cached (srcfeed.h); then every package
 * with an upstream, of the run's kind, has a newer release authenticated
 * the way its recipe says -- origin trust (rung 4) or a signed checksum
 * list (rung 2) -- and recorded as a candidate (srcrecord.h). begin
 * refuses when one is running; the caller then runs work in a helper
 * process (network I/O) and done in the parent; abort clears a run
 * whose helper never started. A package that cannot be read or
 * authenticated records why, and the source catalogue shows it.
 */
int pkg_upstream_refresh_begin(char *err, size_t err_size);
/* What one run covers: kind "" for every kind, and refresh 0 to authenticate
 * against what is already held without fetching any feed. */
struct pkg_discover_params {
	char kind[32];
	int refresh;
};

/* params: a struct pkg_discover_params *, as helper_run passes it. */
int pkg_upstream_refresh_work(void *params);
void pkg_upstream_refresh_done(int exit_status, void *unused);
void pkg_upstream_refresh_abort(void);
/* 1 while a discovery run's helper is running. */
int pkg_upstream_refresh_running(void);

/*
 * ADR-0323: after a refresh, the author stage for the first
 * authenticated candidate -- written, committed and published through
 * pkg_recipe_revise_start(). One per run (a recipe commit is one at a
 * time). 1 when a commit was staged and the caller must run its helper,
 * 0 when nothing was. A refusal is recorded in that package's catalogue
 * row and the candidate kept for the next run.
 */
int pkg_discover_author_next(void);

/*
 * ADR-0373 decision 4: authors one rebuild revision of a consumer whose
 * newest revision was built against an ABI its provider's newest
 * installed version no longer offers. 1 when a recipe commit was
 * staged, and the caller then runs pkg_recipe_commit_work() in a helper,
 * as for pkg_discover_author_next(); 0 when none. Wanted is 1 once a
 * package declaring an ABI has installed, until a pass has run.
 */
int pkg_abi_author_next(void);
int pkg_abi_author_wanted(void);

/* Scans pkg_dir/recipes/<name>/<version>/build.cbs (ADR-0107's
 * version-keyed layout) and writes one {name,version,depends} object
 * per (name,version) pair that parses -- metadata only, never
 * sourced/executed. Multiple entries may share the same name at
 * different versions. */
void pkg_write_json_recipes(struct json_writer *w);

/*
 * One recipe version's own {name,version,depends,content} -- the raw
 * shell script text too, unlike pkg_write_json_recipes()'s list-view
 * metadata-only shape, for the web dashboard's per-package Recipe tab.
 * version NULL or "" resolves to the highest available version for
 * name (pkg_version_compare()-ordered), matching every other
 * "no explicit version given" caller in this module. Still never
 * sourced/executed here, same as every other recipe read in this
 * module -- content is only ever actually run inside the isolated
 * build container.
 * PKG_ERR_INVALID_NAME / PKG_ERR_NOT_FOUND (missing or fails to parse).
 */
/*
 * Queues an already-built, installed artifact for publication to the
 * configured artifact cache, exactly as a fresh build would (issue
 * #171). Returns PKG_OK if queued, PKG_ERR_NOT_FOUND if no installed
 * package of that name exists, PKG_ERR_INVALID_RECIPE if publishing is
 * not configured.
 *
 * Publishing used to be reachable only as a side effect of building,
 * so an artifact that failed to push, or was built before push was
 * configured, or predates a rule change, could never be published
 * again without rebuilding it -- which for `cix` or `kernel` is the
 * most expensive thing this platform does.
 *
 * A package name is not unique -- it names one entry per image the
 * package is installed in. Given only a name, these publish the
 * HOSTBUILD entry when there is one, because that is the artifact this
 * host produced and the only kind whose tarball can be rebuilt from
 * the installed tree; any other entry's artifact came from the cache
 * and is published there already. They used to publish whichever entry
 * the package array happened to hold first, which for `kernel` is its
 * `base` install and meant no host-built kernel was ever published
 * (#520). pkg_artifact_publish_in() names one image explicitly.
 */
enum pkg_error pkg_artifact_publish(const char *name);
enum pkg_error pkg_artifact_publish_in(const char *name, const char *image);
void pkg_artifact_cache_path(const char *name, const char *version, char *out, size_t out_size);
/*
 * The same path for a WRITER, which must say which format it is about
 * to create. The reader above falls back to `.tar.gz` when no file
 * exists -- correct for "where is it", and the whole of cix#528 when
 * used for "where shall I put it", since the hostbuild publisher only
 * ever calls it when nothing exists.
 */
void pkg_artifact_cache_path_for(const char *name, const char *version, const char *format,
                                  char *out, size_t out_size);
/* The filename suffix a format is written with (".cixpkg"/".tar.gz"),
 * so a caller naming an artifact outside the cache maps format to
 * suffix through this rather than a second time of its own. */
const char *pkg_artifact_suffix(const char *format);

/* The architecture this host stamps into artifact names, exported so
 * the hostbuild exporter passes `cbs package --arch` the same value
 * the artifact name already carries rather than asking uname itself
 * (cix#528). */
const char *pkg_artifact_arch(void);

/*
 * The CPDL engine (ADR-0305). In the control-plane root because the
 * cix-root image installs cbs (ADR-0371); mkbootroot's program seal
 * refuses a root without it, but a host still running a root sealed
 * before that check can have no engine. So every use of
 * this path checks it is there first and says what to install when it
 * is not, rather than failing at execve() with ENOENT.
 *
 * In the header rather than pkg.c since cix#528: the hostbuild
 * exporter in main.c execs it too, to write a CIXPKG from a staged
 * tree, and two spellings of one path is how they drift apart.
 */
#define PKG_CBS_BIN "/usr/bin/cbs"
/*
 * For an installed hostbuild: CPDL's `version`/`release` unjoined,
 * which is what `cbs package --version X --release N` requires and what
 * the fused version string cannot be split back into (`v2.2.0-rc1`
 * versus `0.2.57-361`). Read from the version's recipe when the store
 * still has it, and split by the artifact cache's own convention when it
 * does not. No format: a hostbuild exports as a CIXPKG whatever built it
 * (ADR-0328).
 */
enum pkg_error pkg_hostbuild_package_info(const char *name, const char *version,
                                           char *out_bare_version, size_t out_bare_version_size,
                                           long long *out_release);
int pkg_artifact_cache_has(const char *name, const char *version);

/* The version of name installed in image, or -1 when it is not
 * installed there. */
int pkg_installed_version(const char *name, const char *image, char *out, size_t out_size);

/*
 * Stages the package seed an installer ISO carries into dest_dir, as
 * <dest>/recipes and <dest>/artifacts (#135).
 *
 * Breaks the fresh-install bootstrap cycle: no recipes without a forge,
 * no forge without DNS, no DNS without a recipe. Both halves of the
 * delivery already existed (mkinstalleriso stages the seed, cix-install
 * consumes it) and nothing produced one.
 *
 * Fails rather than staging a partial seed: media that claims to carry
 * one and cannot bring up DNS is worse than media that carries none,
 * because the failure only shows on the installed box.
 */
enum pkg_error pkg_seed_stage(const char *dest_dir, char *err, size_t err_size);

/*
 * Whether pkg_seed_stage() can succeed, without doing any of its work
 * (#495).
 *
 * Runs the same per-package selection and answers only the questions a
 * table scan, a stat and a recipe read can settle: is this package
 * installed anywhere, and is there an installed version of it with
 * either a cached artifact or an approved pkg_artifact_sha256 to fetch
 * one with. POST /v1/system/iso calls this in the request handler so
 * the cases nothing can fix still refuse with 400 and their own
 * reason; everything that costs real time -- the recipe tree copy, the
 * artifact copies, a fetch -- happens in pkg_seed_stage() inside the
 * forked build child.
 */
enum pkg_error pkg_seed_preflight(char *err, size_t err_size);

/*
 * Reports what pkg_init()'s explain sweep did (ADR-0307 clause 7).
 *
 * Separate from the sweep itself because pkg_init() runs before
 * logstore_init(), and until #638 anything the sweep logged directly
 * was dropped by the store's own not-initialised guard -- measured,
 * and the fourth time this project hit that. Call this
 * from main() after logstore_init(), beside log_degraded_placements()
 * and iso_recover_state(), which exist for exactly the same reason.
 * A no-op when no sweep ran.
 */
void pkg_log_explain_sweep(void);
/* cix#569: what retire_shell_recipes() and the cache sweep removed at
 * startup, logged once the log store is up. Silent when nothing was. */
void pkg_log_shell_retirement(void);

/*
 * The image rebuilds this host has queued but not started (#236).
 *
 * In memory and deliberately not persisted: a rebuild is re-derivable
 * from the manifests at any time, so a restart drops pending work
 * rather than resuming a stale intention.
 */
/*
 * Re-derives the rolling-rebuild queue from the images that are
 * actually behind a rolling package (#373). Called once at startup: the
 * queue is in-memory, so a restart between a publish and the drain lost
 * it entirely. Derived rather than persisted -- an image that is behind
 * is discoverable, so this is recoverable state, and deriving it also
 * repairs a queue lost to a crash.
 */
/*
 * Closes every still-open run as failed, because the daemon is stopping
 * (#375). Called once on the shutdown path. ADR-0272 compliant: the
 * daemon stopping is a real outcome, written once and never amended --
 * not a half-record. Does not cover a panic or power cut, where nothing
 * can be written at the time.
 */
void pkg_runs_close_open_at_shutdown(void);

void pkg_rebuild_queue_rederive(void);

void pkg_rebuild_queue_write_json(struct json_writer *w);

/*
 * ADR-0272: the pipeline run store -- what has HAPPENED to an atom, as
 * opposed to where it stands now (which GET /v1/pipeline still derives
 * at read time and stores nothing for).
 *
 * pkg_runs_write_json() renders the whole object for
 * GET /v1/pipeline/runs: newest first, optionally narrowed to one
 * package and/or one image, capped at `limit` (<= 0 means the store's
 * own ceiling). Each run reports both the build log it wrote and
 * whether that log still exists -- build logs are pruned at
 * PKG_BUILD_LOG_KEEP and runs outlive them by design, so naming a
 * pruned file is the normal case and is said rather than hidden.
 *
 * Retention is a count and is settable at runtime through
 * /v1/system/pipeline-config. pkg_run_retention_set() returns -1 and
 * changes nothing for a value outside 1..2000.
 */
void pkg_runs_write_json(struct json_writer *w, const char *name, const char *image, int limit);
int pkg_run_retention_get(void);
int pkg_run_retention_set(int keep);

/*
 * ADR-0273: the three gates, and the approvals that let one held change
 * through.
 *
 * A gate holds automation at a point where a change escapes its own
 * blast radius -- an artifact reaching the shared cache ("publish"), an
 * image rolling to a version nobody asked for ("roll"), a boot slot
 * being written ("deploy"). All three default OFF, and a host with them
 * off behaves exactly as it did before: the hold is one test at the
 * head of each drain and one refusal in the update handler.
 *
 * A held item is reported as PIPELINE_BLOCKED with blocked_on
 * {kind:"approval", name:<gate>}. There is deliberately no sixth
 * pipeline_status -- "blocked" already means "waiting on something
 * outside this stage, or a person".
 *
 * pkg_target_is_queued() answers "is this actually held" from the live
 * queues and nothing stored, which is what lets the pending list have
 * no persistent state. "deploy" always answers 1 while its gate is on:
 * an update is one synchronous request with no queue to be in.
 */
#define PKG_APPROVE_OK 0
#define PKG_APPROVE_UNKNOWN_GATE (-1)
#define PKG_APPROVE_NOT_HELD (-2)
#define PKG_APPROVE_ALREADY (-3)
#define PKG_APPROVE_FULL (-4)
#define PKG_APPROVE_NOT_GRANTED (-5)

int pkg_gate_enabled(const char *gate);
int pkg_gate_set(const char *gate, int on);
int pkg_target_is_queued(const char *gate, const char *target);
int pkg_approval_grant(const char *gate, const char *target, const char *who);
int pkg_approval_take_deploy(const char *target);
int pkg_approval_has_deploy(const char *target);
/*
 * #381: drops an outstanding grant, so its target is held again. Works
 * with the gate on or off -- a grant outlives a gate toggle. On success
 * copies who had granted it into granted_by (for the audit line) and
 * returns PKG_APPROVE_OK; PKG_APPROVE_UNKNOWN_GATE for a bad gate or an
 * empty target; PKG_APPROVE_NOT_GRANTED when no grant is outstanding.
 */
int pkg_approval_revoke(const char *gate, const char *target, char *granted_by,
                        size_t granted_by_size);
void pkg_approvals_write_json(struct json_writer *w);
enum pkg_error pkg_artifact_publish_resolve(const char *name, char *out_version,
                                             size_t out_version_size, int *out_is_hostbuild);
/* The same resolve restricted to one image; NULL image is the call
 * above. See pkg_artifact_publish_in() for why an image matters. */
enum pkg_error pkg_artifact_publish_resolve_in(const char *name, const char *image,
                                                char *out_version, size_t out_version_size,
                                                int *out_is_hostbuild);

enum pkg_error pkg_recipe_get(const char *name, const char *version, struct json_writer *w);

/*
 * Adds a new recipe version at pkg_dir/recipes/<name>/<version>/build.cbs,
 * where <name>/<version> both come from content's own pkg_name=/
 * pkg_version= fields (the same "filename and pkg_name= agree"
 * invariant this always enforced, now extended to the version
 * directory too). content is written to a staging file first and
 * validated with the same parse_recipe() every install-time lookup
 * already uses; only on success is it atomically renamed into place.
 *
 * Recipe versions are immutable once added (ADR-0107) -- unlike the
 * old flat-file upsert-by-name behavior, adding a (name,version) pair
 * that already exists is PKG_ERR_DUPLICATE, not a silent overwrite.
 * Fixing a mistake in an already-published version means publishing a
 * new version.
 * PKG_ERR_INVALID_NAME / PKG_ERR_INVALID_RECIPE / PKG_ERR_DUPLICATE /
 * PKG_ERR_PERSIST_FAILED on failure.
 *
 * content is CPDL: validated with `cbs explain --json`, whose output
 * is persisted as explain.json beside the build.cbs (ADR-0305). Shell
 * recipes do not exist (cix#569).
 */
/*
 * The recipe file inside one published version directory: its
 * build.cbs (ADR-0305). Fills out_path; out_created (the file's
 * mtime, which ADR-0107 immutability makes a real "first published"
 * timestamp) and out_filename (the bare "build.cbs") are both
 * optional. Returns -1 when the directory holds no build.cbs: shell
 * recipes do not exist (cix#569).
 *
 * Exported rather than kept private to pkg.c because the system backup
 * walks the same directories, and a second copy of this rule in main.c
 * is exactly the parallel implementation that would let a backup and a
 * build disagree about what a package's recipe is.
 */
int pkg_recipe_file_in(const char *version_dir, char *out_path, size_t out_path_size,
                        long *out_created, const char **out_filename);

enum pkg_error pkg_recipe_add(const char *name, const char *content);

/*
 * ADR-0324: records every package name in the recipe store as offered
 * by `source` -- the source a legacy repo config was just migrated into
 * (pkgsource_migrated()), which is where all of them came from or were
 * added for. The first sync then replaces this with what git carries.
 */
int pkg_recipe_seed_source_offers(const char *source);

/*
 * Why the last pkg_recipe_add() refused, when it knows something the
 * error code cannot carry. "" when it has nothing to add, in which
 * case the caller's generic message for that code is the right one.
 *
 * The same shape as treecopy_last_error() and for the same reason.
 * PKG_ERR_INVALID_RECIPE covers a dozen different refusals, and the
 * caller's one message for it -- "recipe content failed to parse, or
 * its pkg_name= doesn't match name" -- is actively wrong for most of
 * them: a recipe refused for declaring `format "tar.gz"` (ADR-0307
 * clause 1) parsed perfectly, and telling its author it did not sends
 * them to re-read syntax that is fine. Measured on 192.168.15.95 with
 * a deliberately-refused probe: the daemon log named the real cause
 * and the HTTP body did not.
 *
 * Valid until the next pkg_recipe_add() call.
 */
const char *pkg_recipe_add_last_error(void);

/*
 * What a pkg_error means: its HTTP status (the return value), its phrase,
 * and the sentence an operator reads, written into msg. One mapping for
 * every caller -- a request handler, the host roll, the rolling drain.
 */
int pkg_error_describe(enum pkg_error err, const char **phrase, char *msg, size_t msg_size);

/*
 * Removes recipe version(s) for name. version NULL or "" removes every
 * version of name (the whole pkg_dir/recipes/<name>/ directory);
 * a specific version removes only that one version's subdirectory,
 * leaving any other published versions of name intact. Does not touch
 * anything already installed via that recipe (a build's output is
 * merged into an image at install time -- nothing about a package
 * that's already installed depends on its own recipe file continuing
 * to exist); only affects future `pkg install`/update-all lookups.
 * PKG_ERR_INVALID_NAME / PKG_ERR_NOT_FOUND / PKG_ERR_PERSIST_FAILED.
 */
/*
 * Re-derives the explain.json beside an already-written build.cbs
 * (ADR-0305). For a system restore: a CBS recipe's identity is
 * derived state, deliberately absent from a backup, and re-deriving
 * also proves the restored document is readable by the cbs this host
 * actually has. PKG_ERR_INVALID_RECIPE if it is not.
 */
enum pkg_error pkg_recipe_rederive_identity(const char *recipe_path);

enum pkg_error pkg_recipe_delete(const char *name, const char *version);

/*
 * Validates name + its recipe, refuses if any install is already in
 * flight (PKG_ERR_BUSY). If name is already PKG_STATE_INSTALLED, this
 * is PKG_ERR_DUPLICATE unless upgrade is true AND the recipe's current
 * version differs from what's installed (still PKG_ERR_DUPLICATE if
 * upgrade is true but the version already matches -- nothing to do).
 * Otherwise resolves the full dependency chain (pkg_depends, recursive,
 * cycle-checked, already-installed dependencies skipped) via local
 * recipe files only -- no async needed for this part, it's all
 * on-disk. PKG_ERR_INVALID_RECIPE covers a missing/unparseable recipe
 * for name OR any dependency it names, including a circular one.
 * Forks+execve's `curl` to fetch the first package in the resolved
 * chain's source on the host (no container yet -- nothing to isolate
 * for a plain network fetch of a URL the operator's own recipe
 * named) -- which may be a dependency, not name itself, if name
 * needed something installed first. *out_started_name (a caller-
 * owned buffer of size out_started_name_size) is filled with whatever
 * that first package actually is, so the caller can build an accurate
 * response describing what's really happening right now rather than
 * assuming it's always name. On success, *out_pid/*out_pidfd are the
 * running curl subprocess, ready for the caller (main.c, which owns
 * epoll) to track via EPOLLIN on *out_pidfd exactly like a
 * container's own pidfd.
 *
 * image is the target every package in the resolved chain (name and
 * every dependency it pulls in) merges into once built -- NULL or ""
 * means PKG_DEFAULT_IMAGE ("base"). A package name is tracked
 * independently per image: installing "bash" into both "base" and
 * "router" are two separate, independently-upgradable/removable
 * entries, not a collision (a container using one image never sees
 * what another image has installed -- the whole point of having more
 * than one).
 *
 * version (ADR-0107) is NULL or "" for every pre-existing, non-
 * manifest-aware caller (direct CLI/REST install, tests) -- resolves
 * to the highest available version for name, matching the "rolling"
 * default posture. A non-empty version pins name itself to exactly
 * that published recipe version (used by manifest-driven image
 * builds); every one of name's own dependencies still always resolves
 * to ITS OWN highest available version regardless -- pinning only
 * ever applies to the single top-level package actually being
 * installed, never transitively to its build-time prerequisites.
 * PKG_ERR_INVALID_RECIPE if version is given but no such (name,version)
 * recipe exists.
 *
 * out_chain_idx (ADR-0157 Phase 2): only meaningful on PKG_OK, the
 * index into pkg.c's own small g_chains[] table this job was assigned
 * -- the caller must thread it through register_pkg_fetch_pidfd() so
 * the corresponding fetch-exit event routes back to the right chain
 * (see that function's own doc comment, daemon/src/main.c).
 *
 * keep_on_failure (ADR-0175/issue #35): 0 for every pre-existing
 * caller's unchanged behavior. When true, a build-container failure
 * (any nonzero exit_status reaching pkg_build_completed()) leaves the
 * exited build container registered and its overlay mounted instead
 * of tearing it down -- readable afterward via the already-existing
 * GET /v1/containers/{name}/files?path=... (ADR-0055, which already
 * supports an exited-but-registered container's upperdir) for pulling
 * out whatever the failed build actually produced (a core dump, a
 * partially-built object tree, a crashing binary) for real,
 * off-daemon debugging. The container's own name is reported back as
 * this entry's kept_build_container (write_pkg_json()) once failed.
 * Never applies to a *successful* build (nothing to preserve) or to a
 * dependency mid-chain (only the chain's own final job -- the one the
 * caller actually asked to install/hostbuild -- honors this flag; an
 * unrelated prerequisite failing is a normal, uninteresting failure).
 * Cleanup is the existing, ordinary container-delete path: DELETE
 * /v1/containers/{name} (or POST .../stop) on the preserved name
 * removes it exactly like any other exited container, no new
 * mechanism needed (see pkg_build_completed()'s own comment).
 */
/*
 * Gives the default image a C library, once, if it has none and one can
 * be installed without building anything (#189).
 *
 * A freshly installed host materializes "base" at first boot with the
 * ordinary image baseline, which -- since ADR-0216 closed the glibc
 * floor -- no longer includes a runtime borrowed from the build host.
 * Correct, but it leaves the one image a fresh box actually has unable
 * to run a container until an operator installs a libc into it.
 *
 * This installs one through the ordinary pipeline, so the image ends up
 * with a real manifest entry, a version and an upgrade path -- never a
 * copy, which is the distinction ADR-0216 exists to hold.
 *
 * Deliberately refuses unless it would be a cache hit: a recipe alone is
 * not enough, because building glibc on a box that has no toolchain yet
 * is a long failure, not a fix. Returns PKG_OK with the child's pid and
 * pidfd for the caller to register (asynchronous, like every other
 * install), or PKG_ERR_NOT_FOUND when there is nothing to do -- already
 * has a runtime, no recipe, or no cached artifact -- which is the
 * ordinary case on every boot after the first.
 */
enum pkg_error pkg_seed_default_image_libc(pid_t *out_pid, int *out_pidfd, int *out_chain_idx);

/*
 * 1 if that install has finished and FAILED, with its own error text
 * copied into out_error. Lets a first boot say why the default image is
 * still unusable instead of appearing to hang: the install is
 * asynchronous, so without this the only observable difference between
 * "still working" and "gave up" is that nothing ever happens.
 */
int pkg_default_image_libc_failed(char *out_error, size_t out_error_size);

enum pkg_error pkg_install_start(const char *name, const char *image, const char *version,
                                  int upgrade, int keep_on_failure, char *out_started_name,
                                  size_t out_started_name_size, pid_t *out_pid, int *out_pidfd,
                                  int *out_chain_idx);

/*
 * A second mode of the same fetch/build pipeline pkg_install_start()
 * drives, for building a standalone HOST artifact (a kernel bzImage, a
 * fresh cixd/cixctl/web/ control-plane) rather than installing
 * into a container image's rootfs (ADR-0056). Reuses fetch/verify/
 * stage/build completely unmodified -- the build container gets the
 * exact same offline, no-network isolation every ordinary install
 * already gets. Two real differences from pkg_install_start():
 *
 *   - The build container is composed from the recipe's own
 *     pkg_build_depends, exactly like an ordinary install's
 *     (ADR-0199). It used to be rooted on a named build image's
 *     rootfs instead, chosen by the caller or by the recipe's
 *     pkg_build_image=; ADR-0304 (#482) retired that field and every
 *     error it had, because testing it FIRST meant a hostbuild never
 *     reached the composition arm and so read its own declared build
 *     tools not at all.
 *   - On success the build's $PKG_DESTDIR contents are copied
 *     (recursively, verbatim, no manifest) to a plain host directory
 *     under BASE_DIR/artifacts/<name>/ instead of being merged into
 *     any image -- readable back via GET /v1/pkg/hostbuild/<name>'s
 *     own artifact_path field, then handed to /system/update as an
 *     ordinary local path (no new deploy mechanism -- that endpoint
 *     already accepts any local image_path/kernel_path).
 *
 * name's own recipe MAY declare pkg_depends, and it is carried onto
 * the entry without being resolved (ADR-0303, #465): resolving means
 * installing a closure into an image, and a hostbuild has none. It
 * used to be refused outright with PKG_ERR_INVALID_RECIPE. Same
 * PKG_ERR_BUSY serialization as every other install -- a hostbuild
 * job occupies the one v1 in-flight slot exactly like an ordinary one.
 * PKG_ERR_DUPLICATE if name is already a hostbuild entry in
 * PKG_STATE_INSTALLED and either upgrade is false, or the recipe's
 * current pkg_version= matches what's already installed (ADR-0094 --
 * same semantics as pkg_install_start()'s own upgrade parameter: a
 * genuinely unchanged version is still a no-op duplicate even with
 * upgrade=1, since nothing would actually differ; bump pkg_version=
 * to force a real rebuild).
 *
 * version (ADR-0107): same meaning as pkg_install_start()'s own --
 * NULL or "" resolves to name's highest available recipe version;
 * a non-empty value hostbuilds that exact published version instead
 * (e.g. rebuilding an older cix.recipe release on demand).
 *
 * extra_config_symbols (ADR-0159 Phase B): NULL or "" for every caller
 * except POST /v1/system/kmod/build -- a pre-validated, space-joined
 * string of bare CONFIG_* symbol names. Written by cixd itself, as
 * "<SYMBOL>=m" lines, to /build/extra/kmod-extra.config (#412 --
 * previously passed through as the build container's own
 * CIX_KMOD_EXTRA_SYMBOLS environment variable for the recipe to
 * re-derive the same file from; cixd already owns /build/extra,
 * ADR-0036, so it writes the file directly now). Recipe-agnostic at
 * this layer (pkg.c has no notion of "the kernel recipe" specifically)
 * -- only kernel.recipe's own pkg_build() actually reads that file;
 * any other recipe simply never looks for it. PKG_ERR_INVALID_NAME if it doesn't fit
 * PKG_HOSTBUILD_EXTRA_SYMBOLS_MAX.
 *
 * out_chain_idx (ADR-0157 Phase 2): same contract as pkg_install_
 * start()'s own out_chain_idx -- only meaningful on PKG_OK.
 *
 * keep_on_failure (ADR-0175/issue #35): same contract as
 * pkg_install_start()'s own keep_on_failure -- see its doc comment.
 * The primary motivating use case for this flag existing at all: a
 * hostbuild is exactly the shape a kernel/toolchain-bootstrap failure
 * (e.g. issue #32's own gcc stage2 segfault) takes, and this is the
 * only way to get the crashing binary/object files off the box for
 * real inspection afterward.
 */
enum pkg_error pkg_hostbuild_start(const char *name, const char *version,
                                    int upgrade, const char *extra_config_symbols,
                                    int keep_on_failure, pid_t *out_pid, int *out_pidfd,
                                    int *out_chain_idx);

/*
 * ADR-0177/issue #46: resumes a build container a prior FAILED attempt
 * left preserved (keep_on_failure above) instead of paying for a full
 * fetch+extract+build restart from scratch -- the real, repeated cost
 * this exists to eliminate (see the ADR's own motivating case: a multi-
 * hour gcc bootstrap, restarted from zero after every single one-line
 * recipe fixup). No fetch subprocess is involved at all (unlike pkg_
 * install_start()/pkg_hostbuild_start() above) -- this call is
 * synchronous and, on PKG_OK, immediately fills *spec_out exactly like
 * pkg_fetch_completed() does, ready for the caller to registry_create()
 * the (reused-name) build container right away.
 *
 * (name, image) must resolve to a real entry currently PKG_STATE_FAILED
 * with a non-empty kept_build_container (PKG_ERR_NOT_FOUND otherwise --
 * nothing to resume; GET the entry first to check). version: same
 * ADR-0107 meaning as every other entry point here -- NULL/"" resolves
 * to the highest available recipe version, letting a caller resume
 * under a newly-published, fixed recipe version without that fix ever
 * needing to reuse the failed attempt's own exact version string.
 * extra_config_symbols: same ADR-0159 Phase B meaning/validation as
 * pkg_hostbuild_start()'s own parameter (NULL/"" for every caller except
 * a kmod-build resume). keep_on_failure: same ADR-0175 meaning, applies
 * to this resumed attempt's own outcome, independent of whether the
 * original attempt asked for it.
 *
 * PKG_ERR_BUSY if the original chain slot (parsed back out of
 * kept_build_container itself via pkg_build_container_chain_index() --
 * never a freshly allocated one, see this function's own definition for
 * why) has since been reclaimed by a different, unrelated job.
 *
 * Deliberately does not touch the registry -- pkg.c has no dependency
 * on registry.h and this preserves that; the caller is responsible for
 * a registry_remove() on the exact same container name (derivable via
 * pkg_build_container_name(*out_chain_idx, ...)) before its own
 * registry_create() call, mirroring handle_pkg_fetch_event()'s existing
 * sequence with one extra registry_remove() first since this name is a
 * reuse, not a fresh one.
 */
enum pkg_error pkg_resume_build(const char *name, const char *image, const char *version,
                                 const char *extra_config_symbols, int keep_on_failure,
                                 struct container_spec *spec_out, int *out_chain_idx,
                                 int *out_stdio_write_fd);
/* #763: the step a resume failed at and its errno, after
 * pkg_resume_build() returned PKG_ERR_PERSIST_FAILED; "" otherwise. */
const char *pkg_resume_last_error(void);

/*
 * Called once the tracked fetch subprocess's pidfd fires (caller has
 * already waitpid()'d it and passes the raw exit status). On a clean
 * exit, verifies the download against the recipe's pkg_sha256 (via
 * the real `sha256sum`, never hand-rolled crypto), extracts it, and
 * fills *spec_out (pointers into pkg.c's own static storage, valid
 * until the next pkg_* call -- safe given v1's one-job-at-a-time
 * serialization) ready for the caller to registry_create() the build
 * container itself, including a pipe wired up to capture its real
 * stdout/stderr (struct container_spec's capture_output field) --
 * pkg_build_completed() reads it back once the container exits, so a
 * build failure's actual diagnostic output reaches the log store
 * even though this project has no SSH/console access to a real
 * remote box's own inherited stdout (ADR-0034). *out_stdio_write_fd
 * is set to the pipe's write end; only meaningful when this function
 * returns 1 (same conditional validity as *spec_out itself) -- the
 * caller must close it right after registry_create() (the child
 * already inherited its own copy via clone3, so closing the parent's
 * copy is safe and necessary hygiene). Returns 1 if the caller should
 * registry_create() the build container, 0 if the job already ended
 * (FAILED -- bad exit status or checksum mismatch) and there is
 * nothing to build.
 *
 * chain_idx (ADR-0157 Phase 2): identifies which chain this fetch
 * completion belongs to -- the caller's own conn already knows this
 * (register_pkg_fetch_pidfd()'s own chain_idx parameter, threaded
 * through struct conn), so it's passed straight in rather than
 * re-derived. Every "the" build this function's own comments still
 * refer to below is that specific chain's build, not a singular
 * daemon-wide one.
 */
int pkg_fetch_completed(int chain_idx, int exit_status, struct container_spec *spec_out,
                         int *out_stdio_write_fd, pid_t *out_compose_pid, int *out_compose_pidfd);

/*
 * Continues an install whose build environment was being composed in a
 * forked child (#238), once that child has exited. Same return contract
 * as pkg_fetch_completed(): 1 to start the build described in spec_out,
 * 0 if the install is over, 2 if another composition child was forked
 * and out_compose_pid/out_compose_pidfd name it.
 */
int pkg_buildenv_completed(int chain_idx, int exit_status, struct container_spec *spec_out,
                            int *out_stdio_write_fd, pid_t *out_compose_pid,
                            int *out_compose_pidfd);

/*
 * Reaps the forked `cbs extract` that unpacks a cached .cixpkg, and
 * resumes the install it suspended (ADR-0307 clause 3).
 *
 * Same contract as pkg_buildenv_completed() above -- same return
 * values, same out-parameters, dispatched by the caller the same way
 * -- because it is the same kind of step: one that had to run in a
 * child so the reactor would keep answering, and whose completion
 * continues a chain.
 *
 * Only a .cixpkg takes this path. A tarball is unpacked in process by
 * libarchive, which has no child to wait on and so nothing to make
 * asynchronous.
 */
int pkg_unpack_completed(int chain_idx, int exit_status, struct container_spec *spec_out,
                          int *out_stdio_write_fd, pid_t *out_compose_pid,
                          int *out_compose_pidfd);

/* Called if registry_create() itself fails for the build container
 * pkg_fetch_completed() just prepared -- transitions the in-flight
 * job to FAILED (there is no container to wait for in this case). */
void pkg_build_spawn_failed(int chain_idx);

/*
 * Called from main.c's container-exit path unconditionally, after
 * registry_mark_exited() -- no-ops (returns 0) unless container_name
 * is PKG_BUILD_CONTAINER_NAME, mirroring exactly how
 * dns_record_forget_owner()/pki_cert_forget_owner() are already
 * called unconditionally on every container delete. On a clean exit of
 * an ordinary install, starts producing the target image's next
 * version in a helper child (ADR-0356): the staged tree is merged into a
 * snapshot of the current version there -- for an upgrade of an
 * already-installed package, the OLD manifest's files are unlinked
 * first, so a version that renamed/dropped files doesn't leave the old
 * ones behind -- and returns 2 with that child in *out_pid/*out_pidfd
 * and its chain in *out_chain_idx. The caller registers it, and its exit
 * is handed to pkg_produce_completed(), which records the version and
 * every copied file's path in the package's manifest and finishes the
 * install. A hostbuild is harvested here instead, and finishes here.
 *
 * If this completion advances the dependency chain (there's a next
 * queued package to install), forks+execve's `curl` for it exactly
 * like pkg_install_start() does for the first one, and returns 1 with
 * *out_pid/*out_pidfd filled in -- the caller must
 * register_pkg_fetch_pidfd() them, the same reaction it already has
 * to pkg_fetch_completed() returning 1 to start a build. Returns 0 if
 * there's nothing more to chain (queue exhausted, this container
 * wasn't the tracked job, or the build failed).
 *
 * out_hostbuild_done_name (a caller-owned buffer of at least
 * PKG_NAME_MAX bytes) is written with the completed package's own
 * name if -- and only if -- this specific completion was a hostbuild
 * job (ADR-0056) that just reached PKG_STATE_INSTALLED; left as an
 * empty string otherwise (ordinary install, mid-chain, or a failure).
 * This is pkg.c's only hostbuild-completion signal to the rest of the
 * daemon -- deliberately just a name, not a dispatch decision: pkg.c
 * itself stays completely agnostic to what any particular package
 * *means* (ADR-0057's own ARTIFACTS_DIR/<name>/cixd-root.squashfs
 * assembly for name=="cix" specifically is main.c's business, not
 * this module's).
 *
 * out_chain_idx (ADR-0157 Phase 2): only meaningful when this
 * function returns 1 or 2 -- the same chain the just-completed build
 * belonged to (a dependency chain always advances within its own
 * chain slot, never migrates), for the caller to thread into
 * register_pkg_fetch_pidfd() for the newly-started next fetch.
 *
 * out_kept (ADR-0175/issue #35): set to 1 exactly when this
 * completion was a failure (exit_status != 0) of the chain's own
 * final job with keep_on_failure requested (pkg_install_start()'s/
 * pkg_hostbuild_start()'s own parameter) -- 0 in every other case
 * (success, a mid-chain dependency failure, or keep_on_failure not
 * requested). The caller (main.c's handle_container_event()) must
 * skip its own registry_remove() of container_name when this is 1,
 * leaving the exited build container's registry entry and overlay
 * mount in place instead of tearing them down. No special "kept"
 * registry state is needed for this: the container is left as an
 * entirely ordinary exited, registered container, so an operator can
 * remove it later through the completely ordinary DELETE
 * /v1/containers/{name} path (a plain registry_remove(), no call back
 * into this function at all -- pkg.c's own chain state for this job
 * is already fully settled by the time *out_kept was set) exactly
 * like any other exited container. ADR-0055's GET .../files endpoint
 * already reads an exited-but-registered container's upperdir, which
 * is the actual point of preserving it at all.
 */
int pkg_build_completed(const char *container_name, int exit_status, pid_t *out_pid, int *out_pidfd,
                         int *out_chain_idx, char *out_hostbuild_done_name, int *out_kept);

/*
 * ADR-0356 (#617): the image producer pkg_build_completed() started for
 * chain_idx has exited. Records the version it built and the files it
 * merged, then finishes the install exactly as pkg_build_completed()
 * would have, with the same returns: 0, 1 for the chain's next fetch,
 * or 2 for another producer -- when this one was a waiter on another
 * chain's producer for the same image, which has now finished.
 *
 * ADR-0357 (#642): an uninstall's producer (pkg_delete_start()) comes
 * here too. When the uninstall is over, *out_deleted_chain is its chain
 * and *out_delete_result its outcome, for the request waiting on it;
 * otherwise *out_deleted_chain is -1. The return is then 0, or 2 when a
 * waiter's exit let its producer start.
 */
int pkg_produce_completed(int chain_idx, int exit_status, pid_t *out_pid, int *out_pidfd,
                          int *out_chain_idx, char *out_hostbuild_done_name,
                          int *out_deleted_chain, enum pkg_error *out_delete_result);

/*
 * ADR-0157 Phase 2: computes this chain's own real, distinct build
 * container name ("__pkgbuild-<chain_idx>") -- exported so main.c's
 * own registry_create() call (handle_pkg_fetch_event()) can pass the
 * same name pkg_fetch_completed() already put in spec_out->ns.
 * hostname/cg.name. out must be at least PKG_NAME_MAX bytes.
 */
void pkg_build_container_name(int chain_idx, char *out, size_t out_size);

/*
 * ADR-0157 Phase 2: the inverse of pkg_build_container_name() -- given
 * a real container name (e.g. from a registry_remove()/handle_stop()
 * event), returns which chain it belongs to, or -1 if container_name
 * doesn't match the "<PKG_BUILD_CONTAINER_NAME>-<chain_idx>" shape at
 * all (the overwhelming majority of real container names, since a
 * build container is never the only kind that can be stopped).
 */
int pkg_build_container_chain_index(const char *container_name);

/*
 * ADR-0157 Phase 2: resolves a caller-supplied name+image pair (e.g.
 * GET /v1/pkg/build/log's own ?name=&image= query params) to the
 * concrete chain_idx currently building that target, now that a fixed
 * single build no longer exists to attach to implicitly. image may be
 * NULL/"" (defaults exactly like every other image-optional entry
 * point in this file). Returns -1 if no chain is currently building
 * that target.
 */
int pkg_chain_index_for_target(const char *name, const char *image);

/*
 * The same resolution when the caller named a package and no image
 * (#476). A chain is filed under the image it builds for, and a
 * hostbuild's is PKG_HOSTBUILD_IMAGE, which an operator never types --
 * so pkg_chain_index_for_target()'s default-to-"base" normalisation
 * could never match one, and `?name=cix` 404'd during a running cix
 * hostbuild. Returns the index when exactly one in-flight chain
 * carries that name, -1 otherwise, and writes how many matched to
 * out_match_count (may be NULL) so the caller can tell "nothing is
 * building that" from "several images are, say which".
 */
int pkg_chain_index_for_name(const char *name, int *out_match_count);

/*
 * ADR-0157 Phase 2: fills out_indices (room for at least
 * PKG_MAX_CONCURRENT_JOBS ints) with every currently-busy chain's
 * index, returning how many. Used by main.c's own GET /v1/pkg/build/
 * log handler to fall back to "the one build in progress" when a
 * caller supplies no ?name= -- unambiguous exactly when this returns
 * 1, matching the old single-build behavior.
 */
/*
 * Names the chains currently holding a job slot ("name@image, ..."),
 * comma-separated, and returns how many there are (#246). Empty string
 * when none. Lets an operator see what is occupying the concurrency
 * budget instead of inferring it from a refusal.
 */
int pkg_active_chain_names(char *out, size_t out_size);

int pkg_active_chain_indices(int *out_indices);

/*
 * ADR-0107: publishing a new recipe version (pkg_recipe_add()) queues a
 * rebuild for every image whose own manifest tracks that package as
 * "rolling" with a floor at or below the new version -- but the single-
 * job-in-flight constraint (PKG_ERR_BUSY) every install/hostbuild
 * already shares means that rebuild can't start immediately if a job is
 * already running. This is pkg.c's own drain step for that queue,
 * called by main.c at every point a job's completion might free the
 * single in-flight slot (pkg_build_completed()/pkg_fetch_completed()
 * returning "nothing more to chain", and pkg_build_spawn_failed()) --
 * mirrors pkg_build_completed()'s own out-param/return shape exactly,
 * so the caller reacts identically ("nonzero: register *out_pid/
 * *out_pidfd via register_pkg_fetch_pidfd(), same as any other started
 * job"). Internally walks the queue front-to-back: an image whose
 * manifest is already fully satisfied (every pinned entry installed at
 * its exact version, every rolling entry installed at its own current
 * highest available version) is dropped with no job started, and the
 * next queued image is tried instead -- so one call can both start a
 * real job AND drain any number of already-satisfied entries ahead of
 * it. Returns 0 if a job is already in flight or the queue is (now)
 * empty.
 *
 * ADR-0357 (#642): returns 2 instead when the job it started is an
 * uninstall of a stray (ADR-0330), whose child is an image producer:
 * the caller registers it as it registers pkg_build_completed()'s 2.
 *
 * out_chain_idx (ADR-0157 Phase 2): same contract as pkg_install_
 * start()'s own out_chain_idx -- only meaningful when this function
 * returns nonzero.
 */
/* Images waiting for a rolling rebuild. Lets the event loop check
 * whether there is work before calling the expensive drain (#236). */
int pkg_rebuild_queue_depth(void);

/* ADR-0374: 1 when no package job is in flight for image and it is not
 * queued for a rebuild, so its follower containers may roll onto it. */
int pkg_image_settled(const char *image);
/* #686: how many package jobs, of any kind, are in flight (0 for none);
 * a pure read. */
int pkg_any_job_in_flight(void);

/*
 * ADR-0270: enqueue an image for convergence from outside pkg.c, which
 * is what a deployment applied against an unrealized image needs.
 * Idempotent -- an image already queued is left alone.
 */
void pkg_rebuild_queue_add(const char *image);

/*
 * An image no longer exists: drop anything the package layer still
 * holds for it (#382). Today that is its place in the rebuild queue
 * and any approval granted against it -- a grant outlives its target
 * otherwise, and GET /v1/pipeline/approvals goes on reporting a
 * deleted image as approved forever.
 */
void pkg_image_forgotten(const char *image);

int pkg_try_start_queued_rebuild(pid_t *out_pid, int *out_pidfd, int *out_chain_idx);

/*
 * The build-output capture pipe's read end (see pkg_fetch_completed()'s
 * doc comment), for the caller to register with its own epoll loop
 * right after a successful registry_create() -- ADR-0087: draining
 * this only once, after the container has already exited, deadlocks
 * any build whose combined stdout+stderr exceeds the pipe's 64KB
 * kernel buffer, since nothing would read from it while the build is
 * still running. Returns -1 if no build is in flight for chain_idx or
 * the pipe2() call itself failed (capture is a diagnostic nicety,
 * never a reason to fail the build).
 */
int pkg_build_output_fd(int chain_idx);

/*
 * Called whenever pkg_build_output_fd()'s fd reports EPOLLIN --
 * drains everything currently available (the fd is non-blocking) into
 * pkg.c's own bounded, sliding-window capture buffer, the same one
 * pkg_build_completed() logs from on a build failure. If new_data is
 * non-NULL, also copies up to new_data_cap of the raw bytes read this
 * call into it (*new_data_len set to how many) -- for a caller that
 * wants to relay newly-arrived output live (see
 * try_pkg_build_log_upgrade(), daemon/src/main.c) without waiting for
 * a failure. Pass NULL/0/NULL when only draining matters (e.g.
 * pkg_build_completed()'s own internal call). Returns 1 if the pipe
 * reached EOF or a real read error (every write end has been closed
 * -- the caller should now tear down its own epoll registration and
 * call pkg_build_output_close()), 0 if there may still be more to
 * come later.
 */
int pkg_build_output_readable(int chain_idx, char *new_data, int new_data_cap, int *new_data_len);

/*
 * #388, #489 (ADR-0275): reads every in-flight CPDL build's event file,
 * announcing any phase that moved. Returns how many builds are in
 * flight, so main.c's timer re-arms only while there is one.
 */
int pkg_build_events_poll_all(void);

/*
 * Copies the current sliding-window tail (up to out_cap bytes) into
 * out, for a live-log client attaching mid-build to see everything
 * captured so far before streaming further chunks. Returns the number
 * of bytes copied.
 */
int pkg_build_output_snapshot(int chain_idx, char *out, int out_cap);

/* Closes pkg_build_output_fd()'s fd and clears it -- called by the
 * caller once pkg_build_output_readable() returns 1, or directly by
 * pkg_build_spawn_failed()'s own caller path when registry_create()
 * never actually spawned a container to produce any output at all
 * (no epoll registration ever existed to drive the EOF path in that
 * case). Safe to call when already closed (no-op). */
void pkg_build_output_close(int chain_idx);

/*
 * Issue #57: every build's COMPLETE output, teed to a file as it
 * streams. The in-memory capture is a ~4KB tail and `pkg build-log` is
 * live-only, so a finished build's full output used to survive nowhere
 * -- which cost two multi-hour round trips on gcc: once when a verbose
 * configure swamped the tail and hid the real error, once when the
 * workaround silenced the live stream and a healthy 71-minute build was
 * misread as hung and killed. Both were the same missing primitive.
 */
struct pkg_build_log_entry {
	char file[256];
	long long size_bytes;
	long long modified_at;
	/*
	 * #550: whose log this is, from what the daemon recorded when it
	 * wrote it -- the live entry for a build still in flight, else the run
	 * record naming this file. Empty when neither accounts for it; never
	 * parsed out of the filename, where "cix-" also matches "cix-tests-".
	 */
	char name[PKG_NAME_MAX];
	char version[PKG_VERSION_MAX];
	char image[PKG_IMAGE_NAME_MAX];
	int in_flight;
};

int pkg_build_log_list(struct pkg_build_log_entry *out, int max);
/* Returns bytes written into buf (tail-first if the log is larger than
 * cap -- the end is where the failure is), or -1 for no such log.
 * out_total, when non-NULL, receives the log's real full size. */
long long pkg_build_log_read(const char *file, char *buf, long long cap, long long *out_total);

/* Metadata for every known package (installed or in-flight): name,
 * image, version, state, error (null unless FAILED), files (manifest,
 * empty until INSTALLED), available_version (null if up to date or
 * not yet installed, else the recipe's current version -- re-read
 * from disk on every call, One Source of Truth). */
void pkg_write_json_list(struct json_writer *w);

/* The same packages as CONFIGURATION: name, image, version, state, and
 * nothing transient. The full form above is 97% files[] manifests by
 * volume, which is the right answer for GET /pkg and the wrong one for
 * a document meant to be read and diffed (ADR-0206). */
void pkg_write_json_config(struct json_writer *w);

/*
 * Finds the first PKG_STATE_INSTALLED entry whose recipe's own current
 * pkg_version= differs from what's installed -- the exact same
 * available_version drift check pkg_write_json_list()'s own per-entry
 * write_pkg_json() already performs, extracted here so both share one
 * comparison. Returns 1 with out_name/out_image filled in if one was
 * found, 0 if every installed package is already up to date. Does NOT
 * itself start an upgrade -- the caller (handle_pkg_update_all())
 * passes the result straight to pkg_install_start(..., upgrade=1, ...),
 * the same v1 single-job-in-flight constraint every other install path
 * already has (PKG_ERR_BUSY if one is already running).
 */
/*
 * GET /pkg/drift (issue #217): how many packages are installed, how
 * many are behind the recipe on disk, and which ones. Shares
 * pkg_entry_drift() with available_version and update-all, so there is
 * one comparison rule rather than three.
 */
void pkg_write_drift_json(struct json_writer *w);

/*
 * Issues #281 and #289: {"packages":[...], "checked":N, "incomplete":N}
 * -- every INSTALLED package whose own recorded files are not present
 * in its image's current rootfs, or whose installed headers make
 * unconditional includes that do not resolve in that image. Empty
 * `packages` is the healthy answer.
 *
 * On demand only. It stats every file of every installed package, which
 * is why it is its own endpoint rather than a field on GET /v1/pkg --
 * that one is polled every two seconds and is already this daemon's
 * largest source of event-loop stalls.
 *
 * Measured on 192.168.15.95 with 202 installed packages: 2.66 s, and
 * stallwatch attributes the boot's worst loop pass to this endpoint by
 * name. Below the 5 s stall threshold, above the 750 ms slow-pass one.
 * Stated rather than estimated, because "on demand" without a number
 * is how a polled path acquires one by accident later.
 */
void pkg_write_verify_json(struct json_writer *w);

int pkg_find_update_candidate(char *out_name, size_t out_name_size, char *out_image,
                               size_t out_image_size);
/* image NULL or "" means PKG_DEFAULT_IMAGE, matching pkg_install_start(). */
/*
 * Issue #144: whether this chain's in-flight job is a cache/artifact
 * hit -- i.e. its content is already on disk and there is nothing to
 * build. main.c uses it to skip creating a build container entirely.
 */
int pkg_chain_is_cache_hit(int chain_idx);

enum pkg_error pkg_get_one(const char *name, const char *image, struct json_writer *w);

/*
 * Issue #129: where a hostbuild package's harvested artifact lives, so
 * it can be exported. out_dir is ADR-0056's artifacts_dir/<name>/.
 * PKG_ERR_NOT_FOUND if there is no such hostbuild package,
 * PKG_ERR_NOT_INSTALLED if one exists but has no artifact to export.
 */
enum pkg_error pkg_hostbuild_artifact_info(const char *name, char *out_version,
                                           size_t out_version_size, char *out_dir,
                                           size_t out_dir_size);

/* Forgets a package entry in either of the two terminal states.
 * PKG_STATE_FAILED (a permanently-failed fetch/build attempt that never
 * merged anything into any image) is cleared at once, and
 * *out_chain_idx is -1. PKG_STATE_INSTALLED is uninstalled by a chain
 * job (ADR-0357, #642): every manifested file is unlinked from a new
 * immutable version of its image (ADR-0107/0108), produced in a helper
 * child, which this starts in *out_pid/*out_pidfd under *out_chain_idx.
 * The caller registers it as it registers an install's producer, and
 * pkg_produce_completed() reports the outcome; the entry is cleared
 * when its version is recorded. PKG_ERR_NOT_FOUND if unknown or still
 * FETCHING/BUILDING; PKG_ERR_BUSY if a job for this exact (name, image)
 * is in flight, or every job slot is taken; PKG_ERR_SPAWN_FAILED if no
 * child could be started. image NULL or "" means PKG_DEFAULT_IMAGE. */
enum pkg_error pkg_delete_start(const char *name, const char *image, pid_t *out_pid,
                                int *out_pidfd, int *out_chain_idx);

/*
 * True if any package (installed or in-flight) is currently tracked
 * against image -- used by image_delete() (daemon/src/image.c) to
 * refuse removing an image with packages still tracked against it,
 * avoiding orphaned pkg.c state referencing a deleted rootfs. image
 * NULL or "" means PKG_DEFAULT_IMAGE, matching every other image
 * parameter in this header.
 */
int pkg_image_has_packages(const char *image);
int pkg_image_drop_refused(const char *image, char *err, size_t err_size);
int pkg_image_drop_packages(const char *image);

/* Issue #124: repoint every package row recorded against old_image to
 * new_image, persisting the result. Returns the number of rows moved,
 * or -1 if the state could not be saved. Called by image_rename(). */
int pkg_rename_image(const char *old_image, const char *new_image);

/* ---- recipe commit (ADR-0323), and pkg sync over every source (ADR-0324, pkgsource.h) ---- */

/*
 * ADR-0323: commit a recipe to the recipe repository, then publish it
 * here. start validates it with every test a publish applies and stages
 * the commit, refusing with a reason in err: PKG_ERR_BUSY (one is
 * running), PKG_ERR_NOT_FOUND (committing is off, or the repository is
 * not a gitea one with a token), PKG_ERR_DUPLICATE, or what a publish
 * refuses with. The caller then runs work in a helper process (it is
 * network I/O) and done in the parent, which publishes once the commit
 * exists; abort records a helper that could not start. write_json is
 * the last commit's state for GET /v1/pkg/recipes/commit.
 */
enum pkg_error pkg_recipe_commit_start(const char *name, const char *content, const char *source,
                                       char *err, size_t err_size);
int pkg_recipe_commit_work(void *unused);
void pkg_recipe_commit_done(int exit_status, void *unused);
void pkg_recipe_commit_abort(const char *why);
void pkg_recipe_commit_write_json(struct json_writer *w);
/* ADR-0396 (#740): a deployment committed as
 * recipes/deployment/<name>@<version>.json to its owning writable
 * source, then stored here. The same one job, helper and status as a
 * recipe commit; the version must be above the one this host holds. */
enum pkg_error pkg_deployment_commit_start(const char *name, const char *version,
                                           const char *content, const char *source, char *err,
                                           size_t err_size);
/* #781: 1 while a commit of deployment `name` runs, with its version
 * written; the commit stores the deployment before it stops running, so
 * an apply refused here and retried renders what was committed. */
int pkg_deployment_commit_in_flight(const char *name, char *version, size_t version_size);

/*
 * ADR-0323's author stage: writes the next revision of name's newest
 * recipe with `cbs revise` -- version, release 1, the main source's
 * url and sha256, the artifact approval removed, a changelog naming the
 * digest and the verification -- and stages it through
 * pkg_recipe_commit_start(), whose helper and outcome are then the
 * caller's as for a commit. PKG_ERR_NOT_FOUND when name has no recipe
 * or no writable source owns it (err says which), PKG_ERR_DUPLICATE
 * when version-1 is not newer than the newest revision,
 * PKG_ERR_INVALID_RECIPE for a bad argument or a revision cbs refuses.
 */
enum pkg_error pkg_recipe_revise_start(const char *name, const char *version, const char *url,
                                       const char *sha256, const char *verification,
                                       const char *source, char *err, size_t err_size);

/*
 * ADR-0324: an approval this host writes into a recipe writes back to
 * git, through a helper of its own (one at a time, one commit per batch
 * of one source). ready() is 1 when a batch was taken and the caller
 * must run work() in a helper and done() in the parent after it -- or
 * abort() when the helper could not start. Held while a recipe commit
 * runs. write_json() is GET /v1/pkg/sync's `writeback`.
 */
int pkg_approval_writeback_ready(void);
void pkg_approval_writeback_abort(const char *why);
int pkg_approval_writeback_work(void *unused);
void pkg_approval_writeback_done(int exit_status, void *unused);
void pkg_approval_writeback_write_json(struct json_writer *w);

/*
 * Starts an async fetch of the configured repo's own archive (forge-
 * specific URL/auth, see pkg.c's build_sync_fetch_request()) --
 * PKG_ERR_BUSY if a sync is already running, PKG_ERR_NOT_FOUND if no
 * repo is configured. out_pid/out_pidfd are registered with epoll by
 * the caller exactly like every other async pkg.c job (pkg_install_
 * start(), ...).
 */
/*
 * Issue #59: arms a one-shot re-fetch of a single name@version for the
 * next sync, so a recipe under active development can be corrected in
 * place instead of burning a new version number per iteration (the
 * catalogue really did collect five dead kernel pins and four dead gcc
 * pins from one investigation). Immutability stays the default for
 * everything else. Returns -1 if version is missing.
 */
int pkg_sync_set_refetch(const char *name, const char *version);

enum pkg_error pkg_sync_start(pid_t *out_pid, int *out_pidfd);

/*
 * Called once the curl child from pkg_sync_start() exits. A non-zero
 * exit_status is a fetch failure, recorded and nothing else happens.
 * On success: extracts the archive, walks recipes/package/
 * <name>@<version>.cbs within it, and publishes every one -- an
 * already-published (name,version) comes back PKG_ERR_DUPLICATE and is
 * silently skipped (merge semantics: sync only ever adds, never
 * deletes or overwrites, so a locally-added-only recipe is always
 * safe). Also walks recipes/image/<name>@<version>.json (ADR-0311)
 * and recipes/deployment/<name>@<version>.json (ADR-0151),
 * each picking the highest version per name and add()ing it via its
 * own image_recipe_add()/deployment_add() -- both always
 * overwrite (no version-keying at the daemon layer, ADR-0123/ADR-0151),
 * so neither ever comes back PKG_ERR_DUPLICATE the way a package
 * recipe can. Records combined added/skipped counts and any error for
 * pkg_sync_write_json_status().
 */
/*
 * ADR-0278: a sync is now three steps rather than one, so the heavy one
 * can run in a helper process instead of on the event loop (#367).
 *
 * pkg_sync_fetch_done() records the fetch's outcome and returns 1 when
 * there is an archive to unpack, 0 when the sync is already over.
 *
 * pkg_sync_extract() is the forkable half -- filesystem effects only,
 * so it is identical run in a child or inline in the parent. Returns 0,
 * -1 (could not create the extraction directory) or -2 (extraction
 * failed).
 *
 * pkg_sync_completed() takes that return and does the rest: merging
 * every recipe found, which touches in-memory state and must run on the
 * loop.
 */
int pkg_sync_fetch_done(int exit_status);
/*
 * Where a sync deposits the release-signing public keys it finds in the
 * repository's docs/keys/ (ADR-0279). Set once at startup; unset means
 * a sync adopts nothing and no artifact signature can be verified.
 */
void pkg_trusted_keys_init(const char *dir);

int pkg_sync_extract(void);
/*
 * The merge -- every recipe in the extracted tree, added to the
 * catalogue. Forkable like pkg_sync_extract() and for the same reason,
 * with one caveat that is the whole of ADR-0278's rule: it queues
 * rolling rebuilds into an in-memory queue a child cannot hand back, so
 * pkg_sync_completed() rebuilds that queue with
 * pkg_rebuild_queue_rederive() instead. Tallies travel through a file.
 */
int pkg_sync_merge(void);
void pkg_sync_completed(int exit_status);

/* {"state":"never"|"running"|"success"|"failed","last_attempt":
 * <epoch or null>,"added":N,"skipped":N,"error":<string or null>}. */
void pkg_sync_write_json_status(struct json_writer *w);

int pkg_sync_in_progress(void);

/* ADR-0375: 1 while an artifact push's child runs, so a handover waits. */
int pkg_push_in_flight(void);

/* ---- pkg/ redesign Part 3 (ADR-0122): local build-artifact cache + LRU eviction ---- */

/* 2 GiB -- a real, always-enforced cap (no "unlimited" mode), the same
 * "bounded, not silently unbounded" posture logstore's own max_bytes
 * cap already established for this project. */
#define PKG_CACHE_DEFAULT_MAX_BYTES (2LL * 1024 * 1024 * 1024)
/* ADR-0382: the source cache's own budget, source_max_bytes. */
#define PKG_SOURCE_CACHE_DEFAULT_MAX_BYTES (8LL * 1024 * 1024 * 1024)

/* Loads any persisted cache config (default: PKG_CACHE_DEFAULT_MAX_BYTES,
 * same "missing file = first-ever startup, not an error" tolerance
 * every other *_init() here already has). cache_dir is where built-
 * package artifact tarballs are stored, one file per (name,version). */
int pkg_cache_init(const char *cache_dir, const char *config_path);

/* ADR-0141 Phase 4: path-only repoint -- see pkg_repoint()'s own doc comment. */
void pkg_cache_repoint(const char *new_cache_dir, const char *new_config_path);

long long pkg_cache_get_max_bytes(void);

/* max_bytes must be > 0 -- there is no "unlimited" mode. */
enum pkg_error pkg_cache_set_max_bytes(long long max_bytes);

/* ADR-0382: the source cache's budget, source_max_bytes, saved beside
 * max_bytes; > 0, and a lower one evicts at the next walk. */
long long pkg_source_cache_get_max_bytes(void);
enum pkg_error pkg_source_cache_set_max_bytes(long long max_bytes);

/* {"max_bytes":N,"current_bytes":N,"entry_count":N}. */
void pkg_cache_write_json_status(struct json_writer *w);

/* Removes every cached artifact -- an explicit operator reset; nothing
 * else in this module ever calls this itself. */
void pkg_cache_clear(void);
/* #808: drops one source's files, by recipe name and version or by sha256;
 * writes {"removed":[...]} to w. 0, or 400 / 404 / 409 with the reason in
 * err. Never touches the rest of either cache. */
int pkg_source_cache_drop(const char *name, const char *version, const char *sha256,
                          struct json_writer *w, char *err, size_t err_size);
/* ADR-0339: announces a change to the artifact cache's contents, for a
 * writer outside pkg.c (an artifact export lands there directly).
 * ADR-0377: asks the disk snapshot's child to walk the cache; the
 * announcement follows once that walk is installed. */
void pkg_announce_cache(void);

/*
 * ADR-0377 part 2: the artifact cache's walk, made by the disk
 * snapshot's helper child, and what GET /v1/pkg/cache and each
 * package's artifact_cached answer from. The walk also evicts: when
 * the cache is over max_bytes it unlinks the least recently used files
 * until it fits, and reports what is left. Names are sorted, so two
 * walks of the same set compare equal.
 */
#define PKG_CACHE_WALK_MAX 4096
#define PKG_CACHE_WALK_NAME_MAX (PKG_NAME_MAX + PKG_VERSION_MAX + 16)
struct pkg_cache_walk {
	int ok;
	long long total_bytes;
	int count;
	int evicted;
	char names[PKG_CACHE_WALK_MAX][PKG_CACHE_WALK_NAME_MAX];
	/* ADR-0382: the source cache, walked and evicted in the same pass. */
	long long source_total_bytes;
	int source_count;
	int source_evicted;
};

/* In the helper child, or before the loop serves: walk, evict, report. */
void pkg_cache_walk_evict(struct pkg_cache_walk *out);

/* In the daemon: installs a walk, and announces the reads built from it
 * when anything a client sees changed. */
void pkg_cache_walk_install(const struct pkg_cache_walk *w);

/* ---- ADR-0157 Phase 3: operator-configured concurrent-build limit ---- */

/* Loads any persisted build-concurrency config (default:
 * PKG_BUILD_MAX_JOBS_DEFAULT, same "missing file = first-ever startup,
 * not an error" tolerance every other *_init() here already has). */
int pkg_build_config_init(const char *config_path);

/* ADR-0141 Phase 4: path-only repoint -- see pkg_repoint()'s own doc comment. */
void pkg_build_config_repoint(const char *new_config_path);

int pkg_build_get_max_jobs(void);

/* max_jobs must be in [1, PKG_MAX_CONCURRENT_JOBS] -- the compile-time
 * ceiling above it is a real array bound, not just a soft suggestion.
 * Lowering it below the count of chains already in flight does not
 * disrupt them -- they run to completion in their already-allocated
 * slots; the new, lower ceiling only takes effect for the *next*
 * chain-allocation decision (chain_alloc()). */
enum pkg_error pkg_build_set_max_jobs(int max_jobs);

/* ---- ADR-0165: real cgroup resource ceilings on the pkgbuild sandbox ---- */

/* Bytes; 0 means unlimited. Applied to the ONE parent cgroup every build
 * container lives under (#85), never to a container on its own -- a
 * per-container limit multiplied by concurrency is not a budget. The
 * mechanism is struct cgroup_limits.memory_max, the same one a regular
 * container's run --memory-max= uses. */
long long pkg_build_get_memory_max(void);

/*
 * cix#558: the most a recipe's declared `resources { memory }` may raise
 * the shared build budget to; never below memory_max, 0 meaning no ceiling.
 * Equal to memory_max -- no raise -- until an operator sets it higher.
 *
 * The two are set together because the rule between them belongs to the
 * pair: PKG_ERR_INVALID_NAME, with err saying why, for a negative value
 * or a ceiling below memory_max (memory_max 0 requires ceiling 0). Like
 * memory_max always has, the new values reach the build parent at the
 * next build start.
 */
long long pkg_build_get_memory_max_ceiling(void);
enum pkg_error pkg_build_set_memory(long long memory_max, long long ceiling, char *err,
                                    size_t err_size);

/*
 * What the build parent's memory.max is set to right now: memory_max, or
 * the highest need a running build declared when that is larger. 0 is
 * unlimited. Returns to memory_max once no build is running.
 */
long long pkg_build_effective_memory_max(void);

/* Raw cgroup v2 cpu.max syntax ("QUOTA PERIOD" in microseconds, e.g.
 * "100000 100000" for one full CPU's worth); NULL means unlimited.
 * Same pass-through convention as run --cpu-max=, applied via the
 * identical struct cgroup_limits.cpu_max field. The returned pointer
 * is only valid until the next pkg_build_set_cpu_max()/
 * pkg_build_config_init() call -- copy it if it needs to outlive that. */
const char *pkg_build_get_cpu_max(void);
enum pkg_error pkg_build_set_cpu_max(const char *cpu_max);

/* ---- package repositories (ADR-0122, ADR-0324 step B) ----
 * The artifact servers a host pulls from and pushes to are a list:
 * pkgrepo.h. Nothing here holds a server of its own. */
struct pkg_repository;

/*
 * Issue #129: publishing a freshly built package to the configured
 * artifact server, so the next host pulls it instead of rebuilding it.
 * pkg.c queues the work itself (only ever for a genuine fresh build);
 * main.c owns the event loop, so it drives the child:
 * pkg_artifact_push_try_start() returns 1 with a pid/pidfd to register,
 * and pkg_artifact_push_completed() is called when that pidfd fires.
 */
int pkg_artifact_push_try_start(pid_t *out_pid, int *out_pidfd, char *out_desc, size_t desc_size);
void pkg_artifact_push_completed(int exit_status);

/*
 * #648: the queue is kept on disk and a failure of the moment is
 * retried. A hostbuild's push waits in the queue for the export that
 * makes its artifact, and main.c, which owns the export, asks which one
 * to make: 1 with the hostbuild's name and version, 0 for none. An
 * export that fails drops every push queued for that name@version, with
 * the reason. pkg_artifact_push_next_due() is the soonest wall time a
 * retry waits for, 0 for none, for main.c's retry timer.
 */
int pkg_artifact_push_wanted_export(char *name, size_t name_size, char *version,
                                    size_t version_size);
void pkg_artifact_push_drop(const char *name, const char *version, const char *why);
long long pkg_artifact_push_next_due(void);

/*
 * ADR-0220: the PUT an arbitrary artifact filename needs, for a
 * caller that is not the package push queue above.
 *
 * The installer ISO is the one case. It is deliberately NOT routed
 * through that queue: the queue's whole job is publishing freshly
 * built PACKAGES, keyed by name@version, and an ISO has neither -- no
 * recipe stands behind it and nothing resolves it by version, which
 * is exactly why the cache counts installers separately from packages.
 * Bending the queue to carry one would make its "what to publish"
 * logic mean two different things.
 *
 * Exposed here rather than reimplemented in main.c so the base URL's
 * trailing-slash handling and the bearer header exist in one place.
 * The caller asks once per repository marked push (ADR-0324): an ISO
 * goes wherever packages go. PKG_ERR_NOT_FOUND when the repository has
 * no url; whether any repository pushes at all is
 * pkg_artifact_push_is_enabled(), a separate answer because "none is
 * marked push" is a deliberate choice, not a setup step not yet done.
 */
enum pkg_error pkg_artifact_push_request(const struct pkg_repository *r, const char *remote_name,
                                          char *out_url, size_t url_size,
                                          char *out_auth_header, size_t hdr_size);
int pkg_artifact_push_is_enabled(void);

/*
 * THE name a published artifact has: `<name>-<version>-<arch><suffix>`.
 *
 * `version` is the complete release identity and already carries the
 * release (`0.2.57-359`, ADR-0312), so nothing adds a release
 * component here. `suffix` is given rather than derived from a
 * package format, because an installer ISO and its detached signature
 * go out under this same convention and are not package formats.
 *
 * Exported for exactly one reason: main.c's ISO publisher used to
 * build this name itself, and drifted (a hardcoded release, doubled
 * once #434 changed the version it was handed). Two implementations
 * of one name cannot be gated by asserting either of them, so there
 * is now one. Do not reintroduce a second.
 */
void pkg_artifact_published_name(const char *name, const char *version, const char *suffix,
                                  char *out, size_t out_size);


/*
 * ---- ADR-0221 / issue #112: build-environment reclamation ----
 *
 * Composed environments are reclaimed by LAST USE rather than by
 * reachability over the recipe catalogue. Deleting one that turns out
 * to be wanted costs a recomposition, not a failure -- see the ADR for
 * why that reframing settles the whole design.
 */

/* {"buildenvs":[{name,last_used_seconds_ago,in_use,size_note}]}. */
void pkg_buildenv_write_json(struct json_writer *w);

enum pkg_error pkg_buildenv_delete(const char *name);

/*
 * Reclaims every environment idle beyond the retention window, never
 * touching one an in-flight build holds. Returns how many were removed.
 * Safe to call at any time: being wrong costs a recomposition.
 */
int pkg_buildenv_reclaim(void);

/*
 * ---- pkg/ redesign Part 4 (ADR-0123): image recipes ----
 *
 * An image recipe is the image-layer analog of a package recipe: a
 * JSON document (ADR-0311) declaring an image's intended package set --
 *   {"image": "NAME", "version": "V", "notes": "...",
 *    "packages": [{"package": "P", "mode": "pinned", "version": "X"}, ...]}
 * -- git-syncable, stored one file per image name (no version-keying of
 * its own; the image's own content-addressed versioning, ADR-0108,
 * already tracks distinct resolved states).
 *
 * Applying a recipe (pkg_image_recipe_apply()) is synchronous
 * bulk-declare: image_manifest_set() for every entry, exactly what N
 * manual PUT /v1/images/{name}/manifest calls would do. Packages still
 * need real pkg_install() calls afterward to actually build, same as
 * any other manifest edit.
 *
 * ADR-0209 removed the second path this used to have. A recipe that
 * was entirely "pinned" and carried an image_artifact_sha256 could be
 * applied by fetching one whole-rootfs tarball and extracting it as
 * the image's new version, skipping every per-package build. That
 * mechanism shipped one contaminated capture to every host (#168), and
 * it was a second representation of something a package set plus a
 * manifest already describes completely. Package artifacts are the
 * only published binaries now.
 */

/* name-keyed flat file (<pkg_dir>/image-recipes/<name>.recipe) --
 * called once at startup alongside pkg_init(), no separate init
 * entry point needed since it shares pkg_init()'s own pkg_dir. */
void image_recipe_init(const char *pkg_dir);

/* ADR-0141 Phase 4: path-only repoint, never resets the last-apply-
 * status fields the way image_recipe_init() does -- see pkg_repoint()'s
 * own doc comment. */
void image_recipe_repoint(const char *pkg_dir);

/* Parses content before ever writing it -- an unparseable recipe is
 * rejected outright (PKG_ERR_INVALID_RECIPE), never stored half-valid. */
enum pkg_error image_recipe_add(const char *name, const char *content);

/* Raw file content, for display/edit. Caller frees *out_content. */
enum pkg_error image_recipe_get(const char *name, char **out_content, size_t *out_len);

enum pkg_error image_recipe_rm(const char *name);

/* {"recipes":[{"name":...}, ...]}. */
void image_recipe_write_json_list(struct json_writer *w);

/* One entry per manifest entry: IMAGE_MANIFEST_MAX_PACKAGES, which
 * pkg.c asserts. Spelled here because image.h includes this header. */
#define PKG_IMAGE_APPLY_MAX 128

/* One pinned package an apply would move backwards (ADR-0320). */
struct pkg_image_downgrade {
	char package[PKG_NAME_MAX];
	char from[PKG_VERSION_MAX]; /* installed in the image, else its current pin */
	char to[PKG_VERSION_MAX];   /* what the recipe pins */
};

struct pkg_image_apply_result {
	int declared;   /* manifest entries written */
	int removed;    /* entries the followed recipe dropped, removed (ADR-0330) */
	int converging; /* 1 if the image was queued to install what it declares */
	int downgrade_count;
	struct pkg_image_downgrade downgrades[PKG_IMAGE_APPLY_MAX];
};

/*
 * Applies image's own stored recipe (PKG_ERR_NOT_FOUND if none), under
 * the image's policy (ADR-0320). Synchronous: the manifest is written by
 * the time it returns.
 *
 * Refuses with PKG_ERR_DOWNGRADE_REFUSED, changing nothing, when a
 * pinned entry is older than the version the image has (installed,
 * else its current pin), unless allow_downgrade or the policy's
 * `downgrade: allow` says otherwise; out lists every such entry. Under
 * `apply: converge` the image then goes on the rolling rebuild queue,
 * which installs, upgrades or downgrades each entry to match, one job
 * at a time. out may be NULL.
 *
 * Never returns PKG_ERR_BUSY: declaring a manifest needs no job slot
 * (ADR-0270).
 */
enum pkg_error pkg_image_recipe_apply(const char *image, int allow_downgrade,
                                      struct pkg_image_apply_result *out);

/*
 * Deployments (ADR-0151): a git-syncable, reproducible template
 * for a real POST /v1/containers body -- everything an image recipe
 * deliberately doesn't cover (cmd/files/network/restart-policy/
 * sysctls). name-keyed flat file (<pkg_dir>/deployments/
 * <name>.recipe), content stored and applied as-is (must already be
 * the exact JSON create_container_from_body() would accept, including
 * its own "name" field matching the recipe's own name). See
 * daemon/src/pkg.c's own doc comment above deployment_add() for
 * the full {{SECRET:KEY}} substitution mechanism.
 */
void deployment_init(const char *pkg_dir);
void deployment_repoint(const char *pkg_dir);
enum pkg_error deployment_add(const char *name, const char *content);
/* ADR-0396 (#740): the version a stored deployment was synced or
 * committed at, recorded beside it; 0 when known, -1 when not. */
enum pkg_error deployment_add_versioned(const char *name, const char *content,
                                              const char *version);
int deployment_version(const char *name, char *out, size_t out_size);
enum pkg_error deployment_get(const char *name, char **out_content, size_t *out_len);
enum pkg_error deployment_rm(const char *name);
void deployment_write_json_list(struct json_writer *w);

/*
 * Name-only enumerations for the declared-vs-installed reconciliation
 * (issue #97). Each returns how many names it wrote.
 *
 * They exist because a client cannot compute this reliably: joining
 * "what recipes exist" against "what is installed" across four
 * endpoints is a join two clients would each implement and then drift
 * on, the way disk role and partition label did before #90 folded that
 * join server-side.
 */
int image_recipe_list_names(char names[][PKG_IMAGE_NAME_MAX], int max);
int deployment_list_names(char names[][PKG_IMAGE_NAME_MAX], int max);
int pkg_recipe_list_names(char names[][PKG_IMAGE_NAME_MAX], int max);

/*
 * Every recipe version that exists for one package (ADR-0107's
 * version-keyed layout: the directory names under recipes/<name>/ ARE
 * the versions), unordered. Writes at most max, and returns how many
 * there ARE -- more than max when the list did not fit, so a caller can
 * size a buffer and ask again rather than act on part of the list.
 * The cap used to be silent: on 192.168.15.95 (2026-10-03) cix had 94
 * recipe versions and the source catalogue saw 64 of them, in readdir
 * order, reporting 0.2.57-422 as the newest while 453 was booted.
 *
 * ADR-0255's source catalogue needs all of them, not just the highest:
 * the question it asks is "does a recipe exist for the release the
 * policy resolved to", and the answer can be yes while a *different*
 * line has a higher version. With 6.18.40-24 and 7.2.3-2 both present,
 * a longterm policy resolving to 6.18.46 is missing a recipe even
 * though the highest recipe on disk is numerically greater.
 */
int pkg_recipe_list_versions(const char *name, char versions[][PKG_VERSION_MAX], int max);

/*
 * The highest recipe version for `name` (pkg_version_compare()-ordered),
 * or -1 if the package has no parseable recipe. The daemon has resolved
 * this internally since ADR-0107; ADR-0255's catalogue is the first
 * caller outside this module that needs the same answer, and reaching
 * for a second scan of the same directory would be a parallel
 * implementation of a cached one.
 */
int pkg_recipe_latest_version(const char *name, char *out, size_t out_size);
/* Installed package names, de-duplicated -- the same package in three
 * images is one piece of software, not three. */
/*
 * Admission check for a new job: is one already running for this exact
 * target (hostbuild=0, name+image), or is ANY hostbuild already running
 * (hostbuild=1, name/image ignored)?  #362 and #384.
 *
 * Called from the REST handlers, NOT from pkg_install_start() -- the
 * rolling drain reads a failed start as "this image is caught up", so a
 * refusal there would silently drop a converging image from the queue.
 */
int pkg_job_in_flight_for(const char *name, const char *image, int hostbuild);

/*
 * ADR-0327: one host package (installed into PKG_HOSTBUILD_IMAGE -- cix,
 * the kernel) as the nightly host roll reads it. installed is "" unless
 * the package is installed; available is the newer recipe version
 * pkg_entry_drift() reports (the same answer as available_version and
 * update-all), "" when current. -1 when the package was never hostbuilt.
 */
struct pkg_host_state {
	int building; /* fetching or building now */
	int failed;   /* the last attempt failed; error says why */
	char installed[PKG_VERSION_MAX];
	char available[PKG_VERSION_MAX];
	char error[PKG_ERROR_MAX];
};

int pkg_host_state(const char *name, struct pkg_host_state *out);

int pkg_installed_list_names(char names[][PKG_IMAGE_NAME_MAX], int max);

/*
 * Substitutes every {{SECRET:KEY}} token in the named recipe's own
 * content from secrets (an already-parsed JSON object, NULL for none)
 * and returns the result -- caller frees. NULL + *out_err set on any
 * failure (recipe not found). This is the one step between a stored
 * recipe and a real create_container_from_body() call; main.c's own
 * apply handler does exactly: deployment_render() -> pass the
 * result straight to handle_create()'s own body-handling path.
 */
/*
 * #696: how many {{SECRET:KEY}} tokens a rendered recipe still carries,
 * each key named once in keys ("A, B"). Every caller that creates a
 * container from a render refuses when this is not 0: the placeholder
 * would otherwise be written into the container as literal text.
 */
int deployment_unfilled_secrets(const char *rendered, char *keys, size_t keys_size);

char *deployment_render(const char *name, const struct json_value *secrets,
                               enum pkg_error *out_err);

#endif /* PKG_H */
