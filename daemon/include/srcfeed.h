#ifndef SRCFEED_H
#define SRCFEED_H

#include <stddef.h>

#include "srcupstream.h"

/*
 * ADR-0323 and ADR-0428: the discovery kinds whose release list belongs
 * to ONE package, unlike kernel.org, whose one feed serves every package
 * that follows it.
 *
 *   gitea-tags   the tags of a repository on a Gitea forge
 *   github-tags  the tags of a repository on GitHub
 *   http-index   the names in a web directory listing
 *
 * Each package's list is read from the CPDL upstream block's `source`
 * template, the same one the author stage writes the next revision's url
 * from. cbs checks that it expands to the recipe's own main source url.
 * So where releases are found and how the next url is spelled are one
 * fact, never a url string-edited from the previous one.
 *
 * WHERE EACH KIND LOOKS, AND WHAT A RELEASE IS CALLED THERE.
 *
 * gitea-tags needs Gitea's API archive route, <base>/api/v1/repos/
 * <owner>/<repo>/archive/<tag>.tar.gz -- the one route that serves a tag
 * archive to a token (the web route answers 404 without one: hibr@0.21-1,
 * probe-cix-tarball@302-1, 2026-10-02). Its listing is beside it, at
 * .../<repo>/tags, newest first, 50 to a page (measured the same day).
 *
 * github-tags takes any url under https://github.com/<owner>/<repo>/ and
 * lists the repository the way git does, from <repo>.git/info/refs. That
 * is every tag in one answer: the REST API pages them in no useful order
 * and allows 60 requests an hour to a caller with no account. openssl's,
 * a large one, was 1.8 MB on 2026-12-23.
 *
 * For both, `tag` spells a release ("v{version}"); absent, the tag is
 * the version.
 *
 * http-index lists the directory that holds the first path element with
 * {version} in it, and that element is the pattern:
 *
 *   .../portable/openssh-{version}.tar.gz   the files in .../portable/
 *   .../python/{version}/Python-{version}.tgz
 *                                           the directories in .../python/
 *
 * A directory named for something else, such as util-linux's v2.42/, is
 * written out in `source`, and so moves when the recipe's line does.
 *
 * Pure apart from the cache: no network. The fetch is the refresh
 * path's, in a helper process (pkg.c), which hands the listing to
 * srcfeed_store_listing().
 */

/* Whether `kind` is one of the three. */
int srcfeed_serves(const char *kind);

/* What a `source` of this kind has to look like, for a refusal. */
const char *srcfeed_shape(const char *kind);

/*
 * The url of the listing for a `source` template of `kind`, any
 * {{REPO_TOKEN}} kept. 0, or -1 when the template is not of the kind's
 * shape or the url does not fit.
 */
int srcfeed_listing_url(const char *kind, const char *source, char *out, size_t out_size);

/*
 * What one release is called in that listing: `tag`, or "{version}" when
 * it is "", for the tag kinds; the path element of `source` for
 * http-index. 0, or -1.
 */
int srcfeed_pattern(const char *kind, const char *source, const char *tag, char *out,
                    size_t out_size);

/*
 * The version a name spells under `pattern` ("v{version}" maps "v0.99.4"
 * to "0.99.4"). 0, or -1 when the name does not match the pattern's
 * fixed text, or the version would be empty or contain a '/', a space or
 * a quote.
 */
int srcfeed_version_of(const char *name, const char *pattern, char *out, size_t out_size);

/*
 * The releases a listing names, through `pattern`. Names that do not
 * match, and versions srcdepth.h does not read as a release (a "-rc1"),
 * are passed over. At most `max`, and when there are more it is the
 * NEWEST that are kept, whatever order the listing is in: a directory is
 * sorted by name, where 10.0 comes before 9.9. How many, or -1 when the
 * document is not a listing of this kind.
 */
int srcfeed_versions_from_listing(const char *kind, const char *doc, size_t len,
                                  const char *pattern, char out[][SRCUPSTREAM_VERSION_MAX],
                                  size_t max);

/* The directory the per-package cache lives in (<dir>/<package>.json). */
int srcfeed_init(const char *dir);

/*
 * Stores what a refresh found for `package`, and the time. 0, or -1 when
 * the document is not a listing or the cache cannot be written; what an
 * earlier refresh stored then stays.
 */
int srcfeed_store_listing(const char *package, const char *kind, const char *doc, size_t len,
                          const char *pattern, long now);

/* The cached versions for `package`; 0 when it was never fetched. */
size_t srcfeed_candidates(const char *package, char out[][SRCUPSTREAM_VERSION_MAX], size_t max);

/* When `package`'s listing was last stored; 0 means never. */
long srcfeed_fetched_at(const char *package);

/*
 * Records why `package`'s listing could not be read this time -- no
 * source template, a fetch that failed, a document that is not a
 * listing -- keeping what an earlier refresh stored. A later successful
 * store clears it. 0, or -1.
 */
int srcfeed_store_error(const char *package, const char *why, long now);

/* The last recorded error for `package`, "" when none. 0, or -1. */
int srcfeed_error(const char *package, char *out, size_t out_size);

#endif /* SRCFEED_H */
