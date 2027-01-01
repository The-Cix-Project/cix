/*
 * ADR-0255's source catalogue: given the policy in force, has upstream
 * published a release this platform has no recipe for?
 *
 * The property worth guarding is that the verdict is "do we HAVE it",
 * not "is upstream NEWER". Those come apart, and the case where they do
 * is live on this platform right now: recipes exist for both 6.18.40-24
 * and 7.2.3-2, so a longterm policy resolving to 6.18.46 needs a recipe
 * written even though the highest recipe on disk (7.2.3) is numerically
 * greater. A "newer available" boolean says no. The test below asserts
 * `missing` for exactly that shape, because it is the one a naive
 * comparison gets wrong.
 *
 * The other property is that a failure is a ROW WITH A REASON, never an
 * absence -- and that "never fetched" and "this channel publishes
 * nothing" stay distinguishable, since they need opposite responses
 * from an operator and both arrive as zero candidates.
 *
 * TEST DOUBLES: srcresolve.c reads recipes through four pkg.c entry
 * points. pkg.c does not link outside the full daemon, so they are
 * stubbed here. Only pkg_version_compare() is reached by the code under
 * test; the fixtures below are chosen so its ordering is unambiguous
 * (6.x before 7.x), and ADR-0107's real natural-sort ordering is
 * covered by the daemon's own package tests rather than asserted
 * through a double.
 */
#include "srcresolve.h"

#include "kernelpolicy.h"
#include "pkg.h"
#include "pkgbad.h"
#include "srcfeed.h"
#include "srcrecord.h"
#include "srcpolicy.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int pkg_version_compare(const char *a, const char *b)
{
	return strcmp(a, b);
}

int pkg_recipe_list_names(char names[][PKG_IMAGE_NAME_MAX], int max)
{
	(void)names;
	(void)max;
	return 0;
}

int pkg_recipe_upstream(const char *name, char *out, size_t out_size, char *line, size_t line_size)
{
	(void)name;
	(void)out;
	(void)out_size;
	(void)line;
	(void)line_size;
	return -1;
}

/*
 * The store srcresolve_package() lists, as the real one answers:
 * writes at most max and returns how many there are.
 */
static const char *const *g_store_versions;
static int g_store_count;

int pkg_recipe_list_versions(const char *name, char versions[][PKG_VERSION_MAX], int max)
{
	int i;

	(void)name;
	for (i = 0; i < g_store_count && i < max; i++)
		snprintf(versions[i], PKG_VERSION_MAX, "%s", g_store_versions[i]);
	return g_store_count;
}

static const char *g_commit_version;

const char *pkg_recipe_commit_version(const char *name)
{
	return strcmp(name, "hibr") == 0 ? g_commit_version : NULL;
}

static int g_failures;
static const char *g_line; /* the line the recipe under test names */
static char g_pol_path[256];
static char g_kern_path[256];
static char g_rel_path[256];
static char g_bad_path[256];
static char g_git_dir[256];
static char g_rec_dir[300];

static void fail(const char *fmt, const char *a, const char *b)
{
	fprintf(stderr, "  FAIL: ");
	fprintf(stderr, fmt, a, b);
	fprintf(stderr, "\n");
	g_failures++;
}

static void check_upstream_of(const char *in, const char *want)
{
	char got[64];

	srcresolve_upstream_of(in, got, sizeof(got));
	if (strcmp(got, want) != 0)
		fail("upstream_of(%s) = \"%s\"", in, got);
	else
		printf("  upstream_of %-14s -> %s\n", in, got);
}

/* The two recipe versions this platform really has for the kernel. */
static const char *const KERNEL_RECIPES[] = { "6.18.40-24", "7.2.3-2" };

static void expect(const char *label, const char *name, const char *kind,
                    const char *const *recipes, size_t recipe_count,
                    enum pipeline_stage want_stage, enum pipeline_status want_status,
                    const char *want_version, const char *must_mention)
{
	struct srcresolve_entry e;

	srcresolve_one(name, kind, g_line, recipes, recipe_count, &e);
	if (e.stage != want_stage || e.status != want_status) {
		fail("%s: reported %s", label, pipeline_stage_name(e.stage));
		fprintf(stderr, "         status: %s  reason: %s\n", pipeline_status_name(e.status),
		        e.reason);
		return;
	}
	if (want_version != NULL && strcmp(e.resolved_version, want_version) != 0) {
		fail("%s: resolved \"%s\"", label, e.resolved_version);
		return;
	}
	if (e.reason[0] == '\0') {
		fail("%s: no reason given%s", label, "");
		return;
	}
	if (must_mention != NULL && strstr(e.reason, must_mention) == NULL) {
		fail("%s: reason did not mention \"%s\"", label, must_mention);
		fprintf(stderr, "         reason: %s\n", e.reason);
		return;
	}
	printf("  %-26s %-8s/%-15s resolved=%-9s newest_recipe=%-11s\n", label,
	        pipeline_stage_name(e.stage), pipeline_status_name(e.status),
	        e.resolved_version[0] != '\0' ? e.resolved_version : "-",
	        e.newest_recipe_version[0] != '\0' ? e.newest_recipe_version : "-");
	return;
}

static int write_releases(void)
{
	FILE *f = fopen(g_rel_path, "w");

	if (f == NULL)
		return -1;
	/*
	 * kernel.org's real shape: the newest release of each line and
	 * nothing else. Three longterm lines, one stable, one mainline --
	 * which is precisely why a depth reaching back WITHIN a line
	 * cannot resolve against this feed.
	 */
	fprintf(f,
	        "{\"releases\":["
	        "{\"moniker\":\"mainline\",\"version\":\"7.3\",\"source\":\"https://k/7.3.tar.xz\"},"
	        "{\"moniker\":\"stable\",\"version\":\"7.2.3\",\"source\":\"https://k/7.2.3.tar.xz\"},"
	        "{\"moniker\":\"longterm\",\"version\":\"6.18.46\",\"source\":\"https://k/a.tar.xz\"},"
	        "{\"moniker\":\"longterm\",\"version\":\"6.12.60\",\"source\":\"https://k/b.tar.xz\"},"
	        "{\"moniker\":\"longterm\",\"version\":\"6.6.120\",\"source\":\"https://k/c.tar.xz\"}"
	        "]}\n");
	fclose(f);
	return 0;
}

int main(void)
{
	char err[256];

	snprintf(g_pol_path, sizeof(g_pol_path), "/tmp/cix_srcresolve_pol_%d.json", (int)getpid());
	snprintf(g_kern_path, sizeof(g_kern_path), "/tmp/cix_srcresolve_kern_%d.json", (int)getpid());
	snprintf(g_rel_path, sizeof(g_rel_path), "/tmp/cix_srcresolve_rel_%d.json", (int)getpid());
	unlink(g_pol_path);
	unlink(g_kern_path);
	printf("test_srcresolve\n");

	if (srcpolicy_init(g_pol_path) != 0 || kernelpolicy_init(g_kern_path) != 0) {
		fprintf(stderr, "  FAIL: init\n");
		return 1;
	}

	check_upstream_of("7.2.3-2", "7.2.3");
	check_upstream_of("6.18.40-24", "6.18.40");
	check_upstream_of("1.0.8", "1.0.8");
	check_upstream_of("v2.53.82", "v2.53.82");
	/* A trailing component that is not all digits belongs to upstream. */
	check_upstream_of("1.4.20-rc1", "1.4.20-rc1");

	/* A package declaring no upstream is pinned -- an answer, not a gap. */
	expect("pinned (no upstream)", "bash", "", KERNEL_RECIPES, 0, PIPELINE_DISCOVER,
	        PIPELINE_NOT_IMPLEMENTED, NULL, "pinned");

	/* A kind nothing implements says so, naming the kind. */
	expect("unknown kind", "somepkg", "sourceforge", NULL, 0, PIPELINE_DISCOVER, PIPELINE_FAILED,
	        NULL, "sourceforge");

	/* #814: a pinned kernel policy chooses no channel, so the kernel cannot roll. */
	expect("kernel policy pinned", "kernel", "kernel.org", KERNEL_RECIPES, 2, PIPELINE_RESOLVE,
	        PIPELINE_FAILED, NULL, "pinned");

	/* #814: the pipeline's channel is the kernel policy's, with no setting of its own. */
	if (kernelpolicy_set_channel(KERNEL_CHANNEL_STABLE) != 0) {
		fprintf(stderr, "  FAIL: kernel policy set stable\n");
		return 1;
	}

	/*
	 * BEFORE any fetch. Zero candidates because nothing has ever been
	 * downloaded -- which must not read as "stable publishes nothing".
	 */
	expect("never fetched", "kernel", "kernel.org", KERNEL_RECIPES, 2, PIPELINE_DISCOVER,
	        PIPELINE_FAILED, NULL, "never been fetched");

	if (write_releases() != 0 || kernelpolicy_ingest_releases(g_rel_path, 1757000000L) != 0) {
		fprintf(stderr, "  FAIL: could not ingest release fixture\n");
		return 1;
	}

	/* stable/n resolves 7.2.3, and recipe 7.2.3-2 builds it. */
	expect("stable n", "kernel", "kernel.org", KERNEL_RECIPES, 2, PIPELINE_AUTHOR, PIPELINE_OK,
	        "7.2.3", "7.2.3-2");

	/*
	 * THE CASE A "NEWER AVAILABLE" BOOLEAN GETS WRONG. longterm/n
	 * resolves 6.18.46; the highest recipe on disk is 7.2.3-2, which is
	 * GREATER -- and a recipe for 6.18.46 still needs writing.
	 */
	if (kernelpolicy_set_channel(KERNEL_CHANNEL_LONGTERM) != 0) {
		fprintf(stderr, "  FAIL: kernel policy set longterm\n");
		return 1;
	}
	expect("longterm n (recipe ahead)", "kernel", "kernel.org", KERNEL_RECIPES, 2,
	        PIPELINE_AUTHOR, PIPELINE_BLOCKED, "6.18.46", "6.18.46");

	/* One release LINE back is a different question, and resolves. */
	if (srcpolicy_set("kernel", "kernel.org", "", "n-1", err, sizeof(err)) != 0) {
		fprintf(stderr, "  FAIL: set longterm n-1: %s\n", err);
		return 1;
	}
	expect("longterm n-1", "kernel", "kernel.org", KERNEL_RECIPES, 2, PIPELINE_AUTHOR,
	        PIPELINE_BLOCKED, "6.12.60", NULL);

	/*
	 * One RELEASE back within a line cannot resolve against this feed,
	 * and the reason has to name the feed's own limitation -- otherwise
	 * an operator reads "not found" and has nowhere to go.
	 */
	if (kernelpolicy_set_channel(KERNEL_CHANNEL_STABLE) != 0 ||
	    srcpolicy_set("kernel", "kernel.org", "", "n-0.1", err, sizeof(err)) != 0) {
		fprintf(stderr, "  FAIL: set stable n-0.1: %s\n", err);
		return 1;
	}
	expect("stable n-0.1 (feed limit)", "kernel", "kernel.org", KERNEL_RECIPES, 2,
	        PIPELINE_RESOLVE, PIPELINE_FAILED, NULL, "newest release of each line");

	/*
	 * ADR-0323: gitea-tags, a feed that belongs to ONE package. Never
	 * fetched is per package; once its listing is stored, the newest
	 * tag the template matches resolves, and a recipe for it is "ok".
	 */
	{
		static const char listing[] =
		    "[{\"name\":\"v0.99.5\"},{\"name\":\"nightly\"},{\"name\":\"v0.99.4\"},"
		    "{\"name\":\"v0.49.1\"}]";
		static const char *const OLD[] = { "0.49.1-2" };
		static const char *const CURRENT[] = { "0.49.1-2", "0.99.5-1" };

		snprintf(g_git_dir, sizeof(g_git_dir), "/tmp/cix_srcresolve_git_%d", (int)getpid());
		snprintf(g_rec_dir, sizeof(g_rec_dir), "%s/discovery", g_git_dir);
		if (srcfeed_init(g_git_dir) != 0 || srcrecord_init(g_rec_dir) != 0) {
			fprintf(stderr, "  FAIL: srcfeed_init or srcrecord_init\n");
			return 1;
		}
		expect("gitea-tags never fetched", "hibr", "gitea-tags", OLD, 1, PIPELINE_DISCOVER,
		        PIPELINE_FAILED, NULL, "never been fetched");
		if (srcfeed_store_listing("hibr", "gitea-tags", listing, strlen(listing), "v{version}",
		                           1790000000L) != 0) {
			fprintf(stderr, "  FAIL: could not store the hibr listing\n");
			return 1;
		}
		expect("gitea-tags newer", "hibr", "gitea-tags", OLD, 1, PIPELINE_AUTHOR,
		        PIPELINE_BLOCKED, "0.99.5", NULL);
		expect("gitea-tags current", "hibr", "gitea-tags", CURRENT, 2, PIPELINE_AUTHOR,
		        PIPELINE_OK, "0.99.5", NULL);
		{
			struct srcrecord_note note;

			memset(&note, 0, sizeof(note));
			snprintf(note.version, sizeof(note.version), "0.99.5");
			snprintf(note.stage, sizeof(note.stage), "authenticate");
			snprintf(note.status, sizeof(note.status), "failed");
			snprintf(note.reason, sizeof(note.reason),
			         "origin https://git.example is not trusted on this host");
			if (srcrecord_store_note("hibr", &note) != 0) {
				fprintf(stderr, "  FAIL: could not store the hibr note\n");
				return 1;
			}
			expect("gitea-tags stage note", "hibr", "gitea-tags", OLD, 1, PIPELINE_AUTHENTICATE,
			        PIPELINE_FAILED, "0.99.5", "not trusted");
			expect("note ignored once built", "hibr", "gitea-tags", CURRENT, 2, PIPELINE_AUTHOR,
			        PIPELINE_OK, "0.99.5", NULL);
			snprintf(note.version, sizeof(note.version), "0.99.4");
			if (srcrecord_store_note("hibr", &note) != 0) {
				fprintf(stderr, "  FAIL: could not store the old note\n");
				return 1;
			}
			expect("note for another version", "hibr", "gitea-tags", OLD, 1, PIPELINE_AUTHOR,
			        PIPELINE_BLOCKED, "0.99.5", NULL);
			/*
			 * cix#863: author/ok for the release counts only while its
			 * commit runs, or once a recipe of it exists. A withdrawn
			 * revision has neither, and the row goes back to blocked.
			 */
			snprintf(note.version, sizeof(note.version), "0.99.5");
			snprintf(note.stage, sizeof(note.stage), "author");
			snprintf(note.status, sizeof(note.status), "ok");
			snprintf(note.reason, sizeof(note.reason),
			         "the next revision was written and is being committed");
			if (srcrecord_store_note("hibr", &note) != 0) {
				fprintf(stderr, "FAIL: could not store the author note\n");
				return 1;
			}
			g_commit_version = "0.99.5-2";
			expect("author ok, commit running", "hibr", "gitea-tags", OLD, 1, PIPELINE_AUTHOR,
			        PIPELINE_OK, "0.99.5", "being committed");
			g_commit_version = "0.99.4-2";
			expect("author ok, other release committing", "hibr", "gitea-tags", OLD, 1,
			        PIPELINE_AUTHOR, PIPELINE_BLOCKED, "0.99.5", "no recipe builds it");
			g_commit_version = NULL;
			expect("author ok, withdrawn", "hibr", "gitea-tags", OLD, 1, PIPELINE_AUTHOR,
			        PIPELINE_BLOCKED, "0.99.5", "no recipe builds it");
			expect("author ok, recipe exists", "hibr", "gitea-tags", CURRENT, 2, PIPELINE_AUTHOR,
			        PIPELINE_OK, "0.99.5", "already builds");
			/* #565: a held package reports the release and leaves it alone. */
			if (srcpolicy_set_pinned("hibr", 1, err, sizeof(err)) != 0) {
				fprintf(stderr, "  FAIL: could not hold hibr: %s\n", err);
				return 1;
			}
			expect("held by the operator", "hibr", "gitea-tags", OLD, 1, PIPELINE_AUTHOR,
			        PIPELINE_NOT_IMPLEMENTED, "0.99.5", "held by the operator");
			if (srcpolicy_set_pinned("hibr", 0, err, sizeof(err)) != 0) {
				fprintf(stderr, "  FAIL: could not lift the hold: %s\n", err);
				return 1;
			}
			/*
			 * ADR-0323 answer 4: the version built, and a container
			 * rolled onto it failed. The row says verify/failed with the
			 * container and the reason, until the mark is cleared.
			 */
			{
				struct pkgbad_entry bad;

				snprintf(g_bad_path, sizeof(g_bad_path), "/tmp/cix_srcresolve_bad_%d.json",
				         (int)getpid());
				unlink(g_bad_path);
				memset(&bad, 0, sizeof(bad));
				snprintf(bad.package, sizeof(bad.package), "hibr");
				snprintf(bad.version, sizeof(bad.version), "0.99.5-1");
				snprintf(bad.container, sizeof(bad.container), "jump");
				snprintf(bad.reason, sizeof(bad.reason), "not ready 300 s after rolling");
				if (pkgbad_init(g_bad_path) != 0 || pkgbad_add(&bad) != 0) {
					fprintf(stderr, "  FAIL: could not mark hibr bad\n");
					return 1;
				}
				expect("failed after a roll", "hibr", "gitea-tags", CURRENT, 2, PIPELINE_VERIFY,
				        PIPELINE_FAILED, "0.99.5", "failed in jump and was rolled back");
				pkgbad_remove("hibr", "0.99.5-1");
				expect("mark cleared", "hibr", "gitea-tags", CURRENT, 2, PIPELINE_AUTHOR,
				        PIPELINE_OK, "0.99.5", NULL);
				unlink(g_bad_path);
			}
			/*
			 * More recipe versions than any first guess: the one that
			 * builds the resolved release is the 100th the store
			 * lists. A capped list missed it, and called the release
			 * unwritten (192.168.15.95, 2026-10-03: cix had 94).
			 */
			{
				static char many[100][16];
				static const char *manyp[100];
				struct srcresolve_entry pe;
				int m;

				for (m = 0; m < 99; m++) {
					snprintf(many[m], sizeof(many[m]), "0.49.%d-1", m);
					manyp[m] = many[m];
				}
				snprintf(many[99], sizeof(many[99]), "0.99.5-1");
				manyp[99] = many[99];
				g_store_versions = manyp;
				g_store_count = 100;
				srcresolve_package("hibr", "gitea-tags", NULL, &pe);
				if (pe.stage != PIPELINE_AUTHOR || pe.status != PIPELINE_OK)
					fail("100 recipe versions: reported %s -- %s", pipeline_stage_name(pe.stage),
					     pe.reason);
				else
					printf("  %-26s %-8s/%-15s the 100th version found\n", "100 recipe versions",
					       pipeline_stage_name(pe.stage), pipeline_status_name(pe.status));
				g_store_count = 0;
			}
			expect("hold lifted", "hibr", "gitea-tags", OLD, 1, PIPELINE_AUTHOR,
			        PIPELINE_BLOCKED, "0.99.5", NULL);
		}
		expect("gitea-tags other package", "cbs", "gitea-tags", OLD, 1, PIPELINE_DISCOVER,
		        PIPELINE_FAILED, NULL, "never been fetched");
		if (srcfeed_store_error("cbs", "the recipe declares no upstream source template",
		                         1790000100L) != 0) {
			fprintf(stderr, "  FAIL: could not record the cbs error\n");
			return 1;
		}
		expect("gitea-tags unreadable", "cbs", "gitea-tags", OLD, 1, PIPELINE_DISCOVER,
		        PIPELINE_FAILED, NULL, "no upstream source template");
	}

	/* ADR-0428: a package stays on its release line. */
	{
		static const char index[] =
		    "<a href=\"p-3.13.5.tgz\">x</a><a href=\"p-3.14.2.tgz\">x</a>"
		    "<a href=\"p-3.13.18.tgz\">x</a><a href=\"p-4.0.tgz\">x</a>";
		static const char *const OLD[] = { "3.13.5-15" };
		static const char *const NOW[] = { "3.13.18-1" };
		struct srcresolve_entry e;

		if (srcfeed_store_listing("py", "http-index", index, sizeof(index) - 1,
		                          "p-{version}.tgz", 1790000000L) != 0) {
			fprintf(stderr, "  FAIL: could not store the index\n");
			return 1;
		}
		g_line = "3.13";
		expect("held on its line", "py", "http-index", OLD, 1, PIPELINE_AUTHOR, PIPELINE_BLOCKED,
		        "3.13.18", NULL);
		expect("newest on its line", "py", "http-index", NOW, 1, PIPELINE_AUTHOR, PIPELINE_OK,
		        "3.13.18", "4.0 is out on a later line");
		g_line = "3.12";
		expect("nothing on the line", "py", "http-index", OLD, 1, PIPELINE_RESOLVE,
		        PIPELINE_FAILED, NULL, "no release on line 3.12");
		g_line = "any";
		expect("any line", "py", "http-index", OLD, 1, PIPELINE_AUTHOR, PIPELINE_BLOCKED, "4.0",
		        NULL);
		g_line = NULL;
		expect("the first number by default", "py", "http-index", OLD, 1, PIPELINE_AUTHOR,
		        PIPELINE_BLOCKED, "3.14.2", NULL);
		srcresolve_one("py", "http-index", NULL, OLD, 1, &e);
		if (strcmp(e.line, "3") != 0 || strcmp(e.newer_line_version, "4.0") != 0)
			fail("the default line is \"%s\" and the newer release \"%s\"", e.line,
			     e.newer_line_version);
		/* A later fetch that failed: the row is still resolved, and says so. */
		srcfeed_store_error("py", "the listing could not be fetched", 1790003600L);
		srcresolve_one("py", "http-index", "3.13", NOW, 1, &e);
		if (e.status != PIPELINE_OK || strstr(e.refresh_error, "could not be fetched") == NULL ||
		    e.fetched_at != 1790000000L)
			fail("after a failed refresh the row reads \"%s\", error \"%s\"", e.reason,
			     e.refresh_error);
	}

	unlink(g_pol_path);
	unlink(g_kern_path);
	unlink(g_rel_path);
	{
		char cmd[PATH_MAX + 16];

		snprintf(cmd, sizeof(cmd), "rm -rf %s", g_git_dir);
		if (system(cmd) != 0)
			fprintf(stderr, "  (could not remove %s)\n", g_git_dir);
	}
	if (g_failures > 0) {
		printf("test_srcresolve: %d failure(s)\n", g_failures);
		return 1;
	}
	printf("test_srcresolve: all checks passed\n");
	return 0;
}
