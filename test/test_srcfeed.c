/*
 * ADR-0323, ADR-0428: the per-package discovery kinds, with no daemon and
 * no network.
 *
 * The Gitea listing used here has the shape Gitea 1.25 returns from
 * GET /api/v1/repos/<owner>/<repo>/tags (an array of objects with
 * "name", newest first), trimmed to the fields this module reads.
 */
#include "srcfeed.h"

#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures;

static void check(int cond, const char *what)
{
	if (!cond) {
		printf("  FAIL: %s\n", what);
		failures++;
	}
}

static void test_tags_url(void)
{
	char out[512];

	check(srcfeed_listing_url("gitea-tags", "https://osakka:{{REPO_TOKEN}}@git.home.arpa/api/v1/repos/itdlabs/"
	                        "hibr/archive/v{version}.tar.gz",
	                        out, sizeof(out)) == 0 &&
	          strcmp(out, "https://osakka:{{REPO_TOKEN}}@git.home.arpa/api/v1/repos/itdlabs/"
	                      "hibr/tags?limit=50&page=1") == 0,
	      "the tags listing sits beside the archive route, credentials kept");
	check(srcfeed_listing_url("gitea-tags", "http://127.0.0.1:8080/api/v1/repos/o/r/archive/{version}.tar.gz", out,
	                        sizeof(out)) == 0 &&
	          strcmp(out, "http://127.0.0.1:8080/api/v1/repos/o/r/tags?limit=50&page=1") == 0,
	      "a port and a bare {version} tag are fine");
	check(srcfeed_listing_url("gitea-tags", "https://git.home.arpa/itdlabs/hibr/archive/v{version}.tar.gz", out,
	                        sizeof(out)) != 0,
	      "the web archive route is not this kind's shape");
	check(srcfeed_listing_url("gitea-tags", "https://example.org/api/v1/repos/o/archive/x.tar.gz", out,
	                        sizeof(out)) != 0,
	      "a repository path missing its repo is refused");
	check(srcfeed_listing_url("gitea-tags", "ftp://h/api/v1/repos/o/r/archive/x.tar.gz", out, sizeof(out)) != 0,
	      "only http(s)");
	check(srcfeed_listing_url("gitea-tags", "https://h/api/v1/repos/o/r/archive/x", out, 20) != 0 && out[0] == '\0',
	      "a url that does not fit is refused, not truncated");
}

static void test_version_of_tag(void)
{
	char v[SRCUPSTREAM_VERSION_MAX];

	check(srcfeed_version_of("v0.99.4", "v{version}", v, sizeof(v)) == 0 &&
	          strcmp(v, "0.99.4") == 0,
	      "v{version} strips the v");
	check(srcfeed_version_of("v0.1.102", "{version}", v, sizeof(v)) == 0 &&
	          strcmp(v, "v0.1.102") == 0,
	      "{version} keeps the whole tag -- cbs's own versions carry the v");
	check(srcfeed_version_of("release-2.1-final", "release-{version}-final", v,
	                              sizeof(v)) == 0 &&
	          strcmp(v, "2.1") == 0,
	      "fixed text on both sides");
	check(srcfeed_version_of("nightly", "v{version}", v, sizeof(v)) != 0,
	      "a tag the template does not match is skipped");
	check(srcfeed_version_of("v", "v{version}", v, sizeof(v)) != 0, "an empty version is not one");
	check(srcfeed_version_of("vfoo/bar", "v{version}", v, sizeof(v)) != 0,
	      "a version with a slash is refused");
	check(srcfeed_version_of("v1", "v{major}", v, sizeof(v)) != 0,
	      "a template without {version} names nothing");
}

static void test_listing_and_cache(void)
{
	static const char listing[] =
	    "[{\"name\":\"v0.99.5\",\"id\":\"a\"},{\"name\":\"nightly\"},"
	    "{\"name\":\"v0.99.4\",\"commit\":{\"sha\":\"b\"}},{\"name\":\"v0.49.1\"}]";
	char out[SRCUPSTREAM_MAX_CANDIDATES][SRCUPSTREAM_VERSION_MAX];
	char tmpl[] = "/tmp/cix_srcfeed_XXXXXX";
	char cmd[PATH_MAX + 16];
	size_t n;

	check(srcfeed_versions_from_listing("gitea-tags", listing, strlen(listing), "v{version}", out, 32) == 3 &&
	          strcmp(out[0], "0.99.5") == 0 && strcmp(out[2], "0.49.1") == 0,
	      "the listing maps to the versions its tags name, nightly skipped");
	check(srcfeed_versions_from_listing("gitea-tags", listing, strlen(listing), "v{version}", out, 2) == 2,
	      "never more than max");
	check(srcfeed_versions_from_listing("gitea-tags", "{\"message\":\"not found\"}", 24, "v{version}", out,
	                                     32) == -1,
	      "a Gitea error document is not an empty listing");

	if (mkdtemp(tmpl) == NULL) {
		printf("  FAIL: mkdtemp: %s\n", strerror(errno));
		failures++;
		return;
	}
	check(srcfeed_init(tmpl) == 0, "the cache directory is usable");
	check(srcfeed_fetched_at("hibr") == 0 && srcfeed_candidates("hibr", out, 32) == 0,
	      "never fetched reads as 0 and no candidates");
	check(srcfeed_store_listing("hibr", "gitea-tags", listing, strlen(listing), "v{version}", 1790000000L) == 0,
	      "a listing is stored");
	n = srcfeed_candidates("hibr", out, 32);
	check(n == 3 && strcmp(out[1], "0.99.4") == 0 && srcfeed_fetched_at("hibr") == 1790000000L,
	      "and read back with its time");
	check(srcfeed_store_listing("hibr", "gitea-tags", "{}", 2, "v{version}", 1790000001L) != 0 &&
	          srcfeed_fetched_at("hibr") == 1790000000L,
	      "a bad listing does not replace a good one");
	{
		char why[128];

		check(srcfeed_store_error("hibr", "tags listing answered 404", 1790000500L) == 0 &&
		          srcfeed_error("hibr", why, sizeof(why)) == 0 &&
		          strcmp(why, "tags listing answered 404") == 0,
		      "a failed refresh records why");
		check(srcfeed_candidates("hibr", out, 32) == 3 &&
		          srcfeed_fetched_at("hibr") == 1790000000L,
		      "and keeps what the last good refresh found");
		check(srcfeed_store_listing("hibr", "gitea-tags", listing, strlen(listing), "v{version}",
		                             1790000600L) == 0 &&
		          srcfeed_error("hibr", why, sizeof(why)) == 0 && why[0] == '\0',
		      "a good refresh clears it");
		check(srcfeed_store_error("cbs", "no source template", 1L) == 0 &&
		          srcfeed_fetched_at("cbs") == 0,
		      "an error for a package never fetched leaves it never fetched");
	}
	check(srcfeed_store_listing("../x", "gitea-tags", listing, strlen(listing), "v{version}", 1L) != 0,
	      "a package name is never a path");
	snprintf(cmd, sizeof(cmd), "rm -rf %s", tmpl);
	if (system(cmd) != 0)
		printf("  (could not remove %s)\n", tmpl);
}

/* git's own ref advertisement, as github.com answers it. */
static void test_github(void)
{
	static const char refs[] =
	    "001e# service=git-upload-pack\n"
	    "0000014e1111111111111111111111111111111111111111 HEAD\n"
	    "003f2222222222222222222222222222222222222222 refs/heads/main\n"
	    "003f3333333333333333333333333333333333333333 refs/tags/v1.9.0\n"
	    "00423333333333333333333333333333333333333334 refs/tags/v1.9.0^{}\n"
	    "00403333333333333333333333333333333333333335 refs/tags/v1.10.0\n"
	    "00443333333333333333333333333333333333333336 refs/tags/v1.11.0-rc1\n"
	    "003f3333333333333333333333333333333333333337 refs/tags/nightly\n0000";
	char out[SRCUPSTREAM_MAX_CANDIDATES][SRCUPSTREAM_VERSION_MAX], url[256];

	check(srcfeed_listing_url("github-tags",
	                          "https://github.com/o/r/releases/download/v{version}/r.tar.gz", url,
	                          sizeof(url)) == 0 &&
	          strcmp(url, "https://github.com/o/r.git/info/refs?service=git-upload-pack") == 0,
	      "a release asset names its repository");
	check(srcfeed_listing_url("github-tags", "https://example.org/o/r/{version}.tar.gz", url,
	                          sizeof(url)) != 0,
	      "another host is not GitHub");
	check(srcfeed_versions_from_listing("github-tags", refs, sizeof(refs) - 1, "v{version}", out,
	                                    32) == 2 &&
	          strcmp(out[0], "1.9.0") == 0 && strcmp(out[1], "1.10.0") == 0,
	      "each tag once, and no release candidate");
	check(srcfeed_versions_from_listing("github-tags", "<html>", 6, "v{version}", out, 32) == -1,
	      "a web page is not a ref listing");
}

static void test_index(void)
{
	static const char files[] =
	    "<a href=\"../\">up</a><a href=\"openssh-10.0p1.tar.gz\">x</a>"
	    "<a href='/pub/openssh-10.6p2.tar.gz?C=M'>x</a>"
	    "<a href=\"openssh-10.6p2.tar.gz.asc\">x</a><a href=\"openssh-9.9p2.tar.gz\">x</a>";
	static const char dirs[] = "<a href=\"3.13.18/\">x</a><a href=\"3.13.5/\">x</a>"
	                           "<a href=\"doc/\">x</a>";
	static const char file_source[] = "https://h.example/pub/openssh-{version}.tar.gz";
	static const char dir_source[] = "https://h.example/py/{version}/Python-{version}.tgz";
	char out[SRCUPSTREAM_MAX_CANDIDATES][SRCUPSTREAM_VERSION_MAX], url[256], pattern[128];

	check(srcfeed_listing_url("http-index", file_source, url, sizeof(url)) == 0 &&
	          strcmp(url, "https://h.example/pub/") == 0 &&
	          srcfeed_pattern("http-index", file_source, "", pattern, sizeof(pattern)) == 0 &&
	          strcmp(pattern, "openssh-{version}.tar.gz") == 0,
	      "a file's directory is listed, and its name is the pattern");
	check(srcfeed_versions_from_listing("http-index", files, sizeof(files) - 1, pattern, out,
	                                    32) == 3 &&
	          strcmp(out[1], "10.6p2") == 0,
	      "files matching the pattern, whatever the link looks like, signatures not");
	check(srcfeed_versions_from_listing("http-index", files, sizeof(files) - 1, pattern, out,
	                                    2) == 2 &&
	          strcmp(out[0], "10.0p1") == 0 && strcmp(out[1], "10.6p2") == 0,
	      "with room for two, the two newest and not the last two listed");
	check(srcfeed_listing_url("http-index", dir_source, url, sizeof(url)) == 0 &&
	          strcmp(url, "https://h.example/py/") == 0 &&
	          srcfeed_pattern("http-index", dir_source, "", pattern, sizeof(pattern)) == 0 &&
	          srcfeed_versions_from_listing("http-index", dirs, sizeof(dirs) - 1, pattern, out,
	                                        32) == 2 &&
	          strcmp(out[0], "3.13.18") == 0,
	      "a directory per release is listed from the one above");
	check(srcfeed_listing_url("http-index", "https://{version}.example/x", url, sizeof(url)) != 0,
	      "a host is not a directory");
	check(srcfeed_listing_url("http-index", "https://h.example/v{major}.x/a-{version}.tgz", url,
	                          sizeof(url)) != 0,
	      "a directory that varies by something else cannot be listed");
	check(srcfeed_versions_from_listing("http-index", "sorry", 5, pattern, out, 32) == -1,
	      "a page with no link is not a listing");
	check(srcfeed_serves("http-index") && !srcfeed_serves("kernel.org"),
	      "kernel.org's one feed is not a package's");
}

int main(void)
{
	printf("test_srcfeed\n");
	test_tags_url();
	test_version_of_tag();
	test_listing_and_cache();
	test_github();
	test_index();
	printf("SRCFEED RESULT: %s (%d failure(s))\n", failures == 0 ? "PASS" : "FAIL", failures);
	return failures == 0 ? 0 : 1;
}
