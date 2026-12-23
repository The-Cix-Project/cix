#ifndef CBSTEXT_H
#define CBSTEXT_H

#include "pkg.h"

/*
 * How two copies of one recipe version relate, read from their text
 * (ADR-0324). Asked of the TEXT, because `cbs explain --json` does not
 * carry a phase's operations: two recipes that install different files
 * explain identically (measured by test_pkg, 0.2.57-434).
 *
 * Pure: no files, no daemon.
 */

/*
 * ADR-0373 decision 2: what one build was built against, as
 * "name=abi" words, one per composed entry that declares an ABI, in
 * the composer's sorted order. A build whose record would not fit is
 * refused rather than recorded short: a record missing a provider
 * reads as "not built against it", which the hold would trust.
 */
#define PKG_BUILT_AGAINST_MAX 1024
#define PKG_BUILT_AGAINST_KEY "built_against"
/* A recipe's outputs beside its main package (ADR-0367). */
#define PKG_RECIPE_OUTPUTS_MAX 8

/*
 * A recipe's approval lines (ADR-0367 decision 4): the main package's
 * `"artifact_sha256"` and each output's `"artifact_sha256.<output>"`,
 * plus, since ADR-0373, the build's `"built_against"` record written
 * beside them. Each is kept under its whole metadata key. One build
 * writes one line per artifact it produced and one record, so every
 * comparison of two copies of a recipe sets all of them aside, never
 * only the main one: an output's line read as content made a copy that
 * differed only by it look divergent, and the write-back of
 * cix@0.2.57-639 refused itself so. The bound is every line one build
 * can write; a line past it would be read as content.
 */
#define APPROVE_KEYS_MAX (PKG_RECIPE_OUTPUTS_MAX + 2)
struct cbs_approvals {
	int n;
	char key[APPROVE_KEYS_MAX][PKG_NAME_MAX + 32];
	char sha[APPROVE_KEYS_MAX][PKG_BUILT_AGAINST_MAX];
};

/* key's approval in set, or NULL. */
const char *cbs_approval_of(const struct cbs_approvals *set, const char *key);

/* 1 when some key in `a` is missing from `b`. */
int cbs_approvals_missing(const struct cbs_approvals *a, const struct cbs_approvals *b);

/* 1 when a key both hold names different bytes on each side. */
int cbs_approvals_conflict(const struct cbs_approvals *a, const struct cbs_approvals *b);

/*
 * 1 when the two texts are the same, approval lines set aside and
 * collected into each side's set, the first value of a key winning.
 */
int cbs_texts_same(const char *a, const char *b, struct cbs_approvals *a_set,
                   struct cbs_approvals *b_set);

/*
 * 1 when the two texts, both of upstream release `version`, build the
 * same package. Beyond the approvals, three things may differ (ADR-0428):
 *
 *   - comment and blank lines;
 *   - the `upstream` block, which says where releases come from and not
 *     how this one is built;
 *   - `${version}` where the other spells the version out, which is what
 *     a recipe has to change before it can roll.
 *
 * None of them applies inside a """ block, whose lines are a file's own
 * bytes: a "#define" there is not a comment, and nothing is interpolated.
 */
int cbs_texts_build_alike(const char *a, const char *b, const char *version,
                          struct cbs_approvals *a_set, struct cbs_approvals *b_set);

#endif /* CBSTEXT_H */
