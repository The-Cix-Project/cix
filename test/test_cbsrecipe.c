/*
 * Reading a CBS recipe's identity out of `cbs explain --json`
 * (ADR-0305).
 *
 * The fixtures are the REAL output shape, transcribed from CBS's own
 * emitter (its src/main.c explain_file()) at v0.1.24 rather than
 * imagined: keys in that order, `release` a bare number, `sources` an
 * array of {name, urls[], sha256}, `requires` an object of role
 * objects of keyword arrays, and null -- not an absent key -- for an
 * undeclared upstream or toolchain.
 *
 * `capabilities` appears in BOTH shapes here on purpose. It was a
 * COUNT until cix-build-system#162 and is an array of names from
 * cix-build-system main at 170dc744d onward. cixd execs whichever cbs
 * is installed on the host, so both shapes are documents it can really
 * be handed, and the count shape must be REFUSED rather than read as
 * zero -- a downgrade that silently dropped a declared CAP_SYS_ADMIN
 * would be the defect ADR-0304 was written about. The array fixture is
 * transcribed from that tree's own cli-contract-test.sh, which asserts
 * `"capabilities":["CAP_ONE","CAP_TWO"]`.
 *
 * This test exists because the daemon's own package test cannot run on
 * a Cix host at all: test_pkg needs the ADR-0209 floor artifacts, a
 * hand-fetched input that is deliberately not in the source tarball
 * (#485), and it is not in SELFTESTS either. A mapping written inside
 * pkg.c would therefore be gated by nothing. Everything here is pure
 * -- literal JSON in, answers out, no filesystem and no child process
 * -- so it runs in a build container and is a real gate.
 */
#include "cbsrecipe.h"

#include <stdio.h>
#include <string.h>

static int g_failures;

static void fail(const char *what)
{
	fprintf(stderr, "  FAIL: %s\n", what);
	g_failures++;
}

static void expect_str(const char *what, const char *got, const char *want)
{
	if (got == NULL || strcmp(got, want) != 0) {
		fprintf(stderr, "  FAIL: %s: got \"%s\", want \"%s\"\n", what,
		        got == NULL ? "(null)" : got, want);
		g_failures++;
	}
}

static void expect_int(const char *what, int got, int want)
{
	if (got != want) {
		fprintf(stderr, "  FAIL: %s: got %d, want %d\n", what, got, want);
		g_failures++;
	}
}

/* zstd.cbs's real shape, as CBS would explain it. */
static const char *const ZSTD_JSON =
    "{\"name\":\"zstd\",\"version\":\"1.5.4\",\"release\":1,\"architecture\":null,"
    "\"sources\":[{\"name\":\"zstd\",\"urls\":[\"https://github.com/facebook/zstd/archive/"
    "refs/tags/v1.5.4.tar.gz\"],\"sha256\":\"35ad983197f8f8eb0c963877bf8be50490a0b3df54b4"
    "edeb8399ba8a8b2f60a4\"}],"
    "\"requires\":{\"build\":{\"compiler\":[\"tcc\"],\"tool\":[\"make\",\"bash\","
    "\"coreutils\",\"binutils\"]}},"
    "\"build_image\":null,\"upstream\":null,\"toolchain\":null,\"toolchain_reason\":null,"
    "\"capabilities\":[],\"phases\":[{\"name\":\"prepare\",\"operations\":4},"
    "{\"name\":\"build\",\"operations\":1},{\"name\":\"check\",\"operations\":1},"
    "{\"name\":\"install\",\"operations\":1}]}";

static void test_happy_path(void)
{
	char err[256] = {0};
	struct cbs_explain *ex = cbs_explain_parse(ZSTD_JSON, strlen(ZSTD_JSON), err, sizeof(err));
	char buf[512];
	char url[1024];
	char sha[128];

	if (ex == NULL) {
		fail("a real explain document failed to parse");
		fprintf(stderr, "        err: %s\n", err);
		return;
	}

	expect_str("name", cbs_explain_name(ex), "zstd");

	/*
	 * ADR-0307 clause 7: this fixture is a document as a cbs older
	 * than v0.1.26 wrote one -- no `format` key at all. It must read
	 * as "" rather than crash or invent a value, because "" is what
	 * the daemon keys the re-derivation refusal on. A fixture that
	 * carried the key would test the easy half only.
	 */
	expect_str("format absent in an old document", cbs_explain_format(ex), "");

	/*
	 * The fused version, and the whole reason this is worth asserting
	 * rather than trusting: cixd has ONE version string and CPDL has
	 * two fields. A join that silently dropped the release would
	 * publish 1.5.4 over the top of a different revision's directory,
	 * and ADR-0107 immutability would then refuse the real one.
	 */
	if (cbs_explain_version(ex, buf, sizeof(buf)) != 0)
		fail("version fusion failed");
	else
		expect_str("fused version", buf, "1.5.4-1");

	expect_int("source count", cbs_explain_source_count(ex), 1);
	if (cbs_explain_source(ex, 0, url, sizeof(url), sha, sizeof(sha)) != 0) {
		fail("source 0 could not be read");
	} else {
		expect_str("source url", url,
		           "https://github.com/facebook/zstd/archive/refs/tags/v1.5.4.tar.gz");
		expect_str("source sha256", sha,
		           "35ad983197f8f8eb0c963877bf8be50490a0b3df54b4edeb8399ba8a8b2f60a4");
	}

	/* Build tools: compiler and tool are separate CPDL keywords and
	 * both are pkg_build_depends to cixd, so each is asked for
	 * separately and the caller joins them. */
	if (cbs_explain_requires(ex, "build", "compiler", buf, sizeof(buf)) != 0)
		fail("requires build/compiler failed");
	else
		expect_str("build compiler", buf, "tcc");
	if (cbs_explain_requires(ex, "build", "tool", buf, sizeof(buf)) != 0)
		fail("requires build/tool failed");
	else
		expect_str("build tools", buf, "make bash coreutils binutils");

	/*
	 * An absent role is not an error. zstd declares no runtime
	 * dependencies, and a package whose runtime closure is libc is
	 * ordinary -- declared_provided_sonames() adds libc itself.
	 */
	if (cbs_explain_requires(ex, "runtime", "package", buf, sizeof(buf)) != 0)
		fail("an absent runtime role was reported as an error");
	else
		expect_str("absent runtime role", buf, "");

	/* null, not absent: str_or_empty() has to answer "" for both. */
	expect_str("upstream when null", cbs_explain_upstream(ex), "");
	expect_str("upstream tag when no upstream", cbs_explain_upstream_param(ex, "tag"), "");
	expect_str("upstream verify when no upstream", cbs_explain_upstream_verify(ex, "method"), "");
	expect_str("toolchain when null", cbs_explain_toolchain(ex), "");

	if (cbs_explain_capabilities(ex, buf, sizeof(buf)) != 0)
		fail("an empty capability array should read as none, not as an error");
	else
		expect_str("no capabilities declared", buf, "");

	/* No metadata block at all is "absent", not an error -- exactly as
	 * a shell recipe with no pkg_artifact_sha256= line parses fine. */
	if (cbs_explain_metadata(ex, "artifact_sha256", buf, sizeof(buf)) != 0)
		fail("an absent metadata block should not be an error");
	else
		expect_str("absent artifact_sha256", buf, "");

	expect_int("phase count", cbs_explain_phase_count(ex), 4);
	/* #388: the plan a build's phases are reported against. */
	expect_str("phase 0", cbs_explain_phase_name(ex, 0), "prepare");
	expect_str("phase 2", cbs_explain_phase_name(ex, 2), "check");
	expect_str("phase 3", cbs_explain_phase_name(ex, 3), "install");
	if (cbs_explain_phase_name(ex, 4) != NULL || cbs_explain_phase_name(ex, -1) != NULL)
		fail("a phase index outside the document named a phase");

	cbs_explain_free(ex);
}

static void test_release_and_runtime(void)
{
	/* The kernel's shape: a release that is NOT 1, which is the case
	 * that proves the fusion carries it. Plus a runtime package list,
	 * which is the free-form `package` keyword cix-build-system#160
	 * asks upstream to bless -- CPDL puts no allow-list on an item
	 * keyword, so this already validates and reaches an embedder. */
	static const char *const json =
	    "{\"name\":\"kernel\",\"version\":\"7.2.3\",\"release\":15,\"architecture\":null,"
	    "\"sources\":[{\"name\":\"linux\",\"urls\":[\"https://cdn.kernel.org/x.tar.xz\"],"
	    "\"sha256\":\"8ba259e8e7b13ec6ef0941c8a39ad90b24bd4a4d6c0010ba6bafb794550ecd03\"},"
	    "{\"name\":\"config\",\"urls\":[\"https://git.home.arpa/raw/qemu-part1.config\"],"
	    "\"sha256\":\"a3fda92c6313292c48a4ad98728772aa156ea234bd048ae49811f6f5c171bc46\"}],"
	    "\"requires\":{\"build\":{\"compiler\":[\"gcc\"],\"tool\":[\"bash\",\"bc\"]},"
	    "\"runtime\":{\"package\":[\"openssl\",\"libarchive\",\"curl\"]}},"
	    "\"build_image\":null,\"upstream\":{\"provider\":\"kernel.org\",\"tag\":\"v{version}\",\"source\":null,\"verify\":{\"method\":\"origin\"}},\"toolchain\":\"gcc\","
	    "\"toolchain_reason\":\"the kernel does not build with TCC\","
	    "\"license\":\"GPL-2.0-only\","
	    "\"metadata\":{\"artifact_sha256\":\"c09de99506f24a17786da6507775c2fb3e5e3882"
	    "ec25e234f85632ec5f4607a8\",\"changelog\":\"7.2.3-15: real revision note\"},"
	    "\"capabilities\":[\"CAP_SYS_ADMIN\"],"
	    "\"phases\":[{\"name\":\"build\",\"operations\":2}]}";
	char err[256] = {0};
	struct cbs_explain *ex = cbs_explain_parse(json, strlen(json), err, sizeof(err));
	char buf[512];
	char url[1024];
	char sha[128];

	if (ex == NULL) {
		fail("the kernel-shaped document failed to parse");
		return;
	}

	if (cbs_explain_version(ex, buf, sizeof(buf)) != 0)
		fail("version fusion failed for release 15");
	else
		expect_str("fused version carries the release", buf, "7.2.3-15");

	/* Two positional sources (ADR-0036): the second is a plain file
	 * handed to cbs as its own source, not a second mirror of the first. */
	expect_int("two sources", cbs_explain_source_count(ex), 2);
	if (cbs_explain_source(ex, 1, url, sizeof(url), sha, sizeof(sha)) != 0)
		fail("source 1 could not be read");
	else
		expect_str("second source sha", sha,
		           "a3fda92c6313292c48a4ad98728772aa156ea234bd048ae49811f6f5c171bc46");

	if (cbs_explain_requires(ex, "runtime", "package", buf, sizeof(buf)) != 0)
		fail("runtime packages failed");
	else
		expect_str("runtime packages", buf, "openssl libarchive curl");

	expect_str("upstream", cbs_explain_upstream(ex), "kernel.org");
	expect_str("upstream tag", cbs_explain_upstream_param(ex, "tag"), "v{version}");
	expect_str("upstream source when null", cbs_explain_upstream_param(ex, "source"), "");
	expect_str("upstream verify", cbs_explain_upstream_verify(ex, "method"), "origin");
	expect_str("toolchain", cbs_explain_toolchain(ex), "gcc");
	expect_str("toolchain reason", cbs_explain_toolchain_reason(ex),
	           "the kernel does not build with TCC");

	/*
	 * Capabilities by NAME (cix-build-system#162, closed). The name is
	 * the whole point: a count of 1 did not say whether the recipe
	 * asked for CAP_SYS_ADMIN or CAP_NET_ADMIN, which is why a
	 * non-zero count was refused at publish. The shape here matches
	 * `pkg_build_caps=`, so both recipe formats hand
	 * pkg_build_container_spec() the same string.
	 */
	if (cbs_explain_capabilities(ex, buf, sizeof(buf)) != 0)
		fail("named capabilities could not be read");
	else
		expect_str("capability names", buf, "CAP_SYS_ADMIN");

	/* The two embedder-owned facts (cix-build-system#161, closed).
	 * artifact_sha256 is the one that makes a conversion free: without
	 * it a converted recipe rebuilds from source on every install on
	 * every host, and 88 of 148 current recipes carry one. */
	if (cbs_explain_metadata(ex, "artifact_sha256", buf, sizeof(buf)) != 0)
		fail("artifact_sha256 could not be read out of metadata");
	else
		expect_str("artifact_sha256 from metadata", buf,
		           "c09de99506f24a17786da6507775c2fb3e5e3882ec25e234f85632ec5f4607a8");
	if (cbs_explain_metadata(ex, "changelog", buf, sizeof(buf)) != 0)
		fail("changelog could not be read out of metadata");
	else
		expect_str("changelog from metadata", buf, "7.2.3-15: real revision note");

	/* A key the platform does not understand is absent, not an error:
	 * CBS assigns metadata no meaning, so an unknown key is ordinary. */
	if (cbs_explain_metadata(ex, "no_such_key", buf, sizeof(buf)) != 0)
		fail("an unknown metadata key should read as absent");
	else
		expect_str("unknown metadata key", buf, "");

	cbs_explain_free(ex);
}

/*
 * An OLDER cbs, reporting a capability COUNT. This is a document cixd
 * can really be handed -- it execs whichever cbs is installed -- and
 * reading it as zero would drop a declared capability in silence. The
 * accessor answers 1 for it, distinctly from 0-means-none, and both
 * the publish and the build path refuse on that.
 */
static void test_legacy_capability_count(void)
{
	static const char *const json =
	    "{\"name\":\"legacy\",\"version\":\"1\",\"release\":1,\"architecture\":null,"
	    "\"sources\":[{\"name\":\"s\",\"urls\":[\"https://example.invalid/a.tar.gz\"],"
	    "\"sha256\":\"00112233445566778899aabbccddeeff00112233445566778899aabbccddeeff\"}],"
	    "\"requires\":{},\"capabilities\":1,\"phases\":[]}";
	char err[256] = {0};
	struct cbs_explain *ex = cbs_explain_parse(json, strlen(json), err, sizeof(err));
	char buf[256];

	if (ex == NULL) {
		fail("the legacy-shaped document failed to parse");
		return;
	}
	expect_int("a capability COUNT is reported as such, not as none",
	           cbs_explain_capabilities(ex, buf, sizeof(buf)), 1);
	expect_str("and writes no names", buf, "");

	/* A count of ZERO is genuinely none, and must NOT be refused --
	 * an older cbs building a recipe that declares no capability is
	 * fine, and refusing it would break every such recipe. */
	cbs_explain_free(ex);
	{
		static const char *const zero =
		    "{\"name\":\"legacy\",\"version\":\"1\",\"release\":1,"
		    "\"architecture\":null,\"sources\":[{\"name\":\"s\","
		    "\"urls\":[\"https://example.invalid/a.tar.gz\"],\"sha256\":\"00112233445566"
		    "778899aabbccddeeff00112233445566778899aabbccddeeff\"}],"
		    "\"requires\":{},\"capabilities\":[],\"phases\":[]}";
		struct cbs_explain *z = cbs_explain_parse(zero, strlen(zero), err, sizeof(err));

		if (z == NULL) {
			fail("the zero-count document failed to parse");
			return;
		}
		expect_int("a count of zero is none, not a refusal",
		           cbs_explain_capabilities(z, buf, sizeof(buf)), 0);
		expect_str("and writes no names", buf, "");
		cbs_explain_free(z);
	}
}

static void test_first_url_of_several(void)
{
	/* CPDL allows several URLs per source: ordered mirrors for one
	 * source identity, sharing its one checksum. They are read one at
	 * a time and never concatenated, which would produce a URL that
	 * fetches nothing and a checksum failure naming the wrong cause.
	 *
	 * This test used to assert that "the rest are ignored", which was
	 * true and was the bug: a recipe could declare three mirrors,
	 * validate, publish, and have the fetch only ever try one
	 * (#507). The accessors below are what parse_cbs_recipe() uses to
	 * carry the whole list into struct pkg_recipe. */
	static const char *const json =
	    "{\"name\":\"m4\",\"version\":\"1.4.20\",\"release\":2,"
	    "\"sources\":[{\"name\":\"m4\",\"urls\":[\"https://mirrors.kernel.org/m4.tar.gz\","
	    "\"https://ftp.gnu.org/gnu/m4/m4.tar.gz\"],\"sha256\":\"abc\"}],"
	    "\"requires\":{},\"capabilities\":0,\"phases\":[]}";
	char err[256] = {0};
	struct cbs_explain *ex = cbs_explain_parse(json, strlen(json), err, sizeof(err));
	char url[1024];
	char sha[128];

	if (ex == NULL) {
		fail("the multi-URL document failed to parse");
		return;
	}
	if (cbs_explain_source(ex, 0, url, sizeof(url), sha, sizeof(sha)) != 0)
		fail("multi-URL source could not be read");
	else
		expect_str("first URL is taken", url, "https://mirrors.kernel.org/m4.tar.gz");

	/*
	 * Every url, in document order, because document order IS mirror
	 * precedence -- a reader that returned them in any other order
	 * would try the fallback first and the author's stated primary
	 * second, silently.
	 */
	expect_int("url count", cbs_explain_source_url_count(ex, 0), 2);
	if (cbs_explain_source_url(ex, 0, 0, url, sizeof(url)) != 0)
		fail("url 0 could not be read");
	else
		expect_str("url 0", url, "https://mirrors.kernel.org/m4.tar.gz");
	if (cbs_explain_source_url(ex, 0, 1, url, sizeof(url)) != 0)
		fail("url 1 could not be read");
	else
		expect_str("url 1", url, "https://ftp.gnu.org/gnu/m4/m4.tar.gz");

	/*
	 * Past the end is -1, not the last url repeated and not a stale
	 * buffer. parse_cbs_recipe() walks u = 1..count-1 and stops on
	 * the count, so an accessor that answered 0 here would loop
	 * forever or record a duplicate mirror.
	 */
	url[0] = 'x';
	url[1] = '\0';
	expect_int("url past the end is refused",
	           cbs_explain_source_url(ex, 0, 2, url, sizeof(url)), -1);
	expect_int("a negative url index is refused",
	           cbs_explain_source_url(ex, 0, -1, url, sizeof(url)), -1);
	expect_int("a url of an absent source is refused",
	           cbs_explain_source_url(ex, 1, 0, url, sizeof(url)), -1);
	expect_str("a refused read leaves the buffer alone", url, "x");

	/* An absent source answers 0 urls rather than failing, so a
	 * caller may loop on the count without a separate range check. */
	expect_int("url count of an absent source", cbs_explain_source_url_count(ex, 1), 0);
	expect_int("url count of a negative index", cbs_explain_source_url_count(ex, -1), 0);

	/*
	 * A url longer than the caller's buffer is refused, not
	 * truncated. A truncated mirror is a url that fetches nothing,
	 * and it would be tried and fail with a message naming a host
	 * the recipe never wrote.
	 */
	{
		char tiny[8];

		expect_int("a url that does not fit is refused",
		           cbs_explain_source_url(ex, 0, 0, tiny, sizeof(tiny)), -1);
	}

	/* An empty requires object must answer "" for every question,
	 * not fail. */
	{
		char buf[64];

		if (cbs_explain_requires(ex, "build", "tool", buf, sizeof(buf)) != 0)
			fail("empty requires was reported as an error");
		else
			expect_str("empty requires", buf, "");
	}
	cbs_explain_free(ex);
}

static void test_rejections(void)
{
	char err[256];
	struct cbs_explain *ex;

	/* Not JSON at all. The likeliest real cause is cbs writing a
	 * diagnostic to stdout, or the exec failing and leaving an empty
	 * buffer -- both must be refused rather than mapped onto an empty
	 * recipe that fails later on a name mismatch. */
	err[0] = '\0';
	ex = cbs_explain_parse("not json", 8, err, sizeof(err));
	if (ex != NULL) {
		fail("non-JSON input parsed");
		cbs_explain_free(ex);
	} else if (err[0] == '\0') {
		fail("non-JSON input set no error message");
	}

	/* Empty, which is what a failed exec leaves behind. */
	err[0] = '\0';
	ex = cbs_explain_parse("", 0, err, sizeof(err));
	if (ex != NULL) {
		fail("empty input parsed");
		cbs_explain_free(ex);
	} else if (err[0] == '\0') {
		fail("empty input set no error message");
	}

	/*
	 * Valid JSON, but missing `release`. CPDL's validate_package()
	 * requires exactly one release declaration, so a document without
	 * one did not come from `cbs explain --json` -- and accepting it
	 * would fuse a version ending in "-0".
	 */
	{
		static const char *const no_release = "{\"name\":\"x\",\"version\":\"1\"}";

		err[0] = '\0';
		ex = cbs_explain_parse(no_release, strlen(no_release), err, sizeof(err));
		if (ex != NULL) {
			fail("a document with no release parsed");
			cbs_explain_free(ex);
		}
	}

	/* Valid JSON, no name. */
	{
		static const char *const no_name = "{\"version\":\"1\",\"release\":1}";

		err[0] = '\0';
		ex = cbs_explain_parse(no_name, strlen(no_name), err, sizeof(err));
		if (ex != NULL) {
			fail("a document with no name parsed");
			cbs_explain_free(ex);
		}
	}
}

static void test_truncation_is_refused(void)
{
	/* Every accessor must refuse rather than truncate. A truncated
	 * checksum is the dangerous one: it would be compared against a
	 * fetched file and could only ever mismatch, reporting a
	 * corrupt download for a recipe that was fine. */
	char err[256] = {0};
	struct cbs_explain *ex = cbs_explain_parse(ZSTD_JSON, strlen(ZSTD_JSON), err, sizeof(err));
	char tiny[8];
	char url[1024];
	char sha[128];

	if (ex == NULL) {
		fail("fixture failed to parse in the truncation test");
		return;
	}
	if (cbs_explain_version(ex, tiny, 4) == 0)
		fail("a version that does not fit was accepted");
	else if (tiny[0] != '\0')
		fail("a refused version left content in the buffer");

	if (cbs_explain_source(ex, 0, tiny, sizeof(tiny), sha, sizeof(sha)) == 0)
		fail("a URL that does not fit was accepted");
	if (cbs_explain_source(ex, 0, url, sizeof(url), tiny, sizeof(tiny)) == 0)
		fail("a checksum that does not fit was accepted");

	if (cbs_explain_requires(ex, "build", "tool", tiny, sizeof(tiny)) == 0)
		fail("a tool list that does not fit was accepted");
	else if (tiny[0] != '\0')
		fail("a refused tool list left content in the buffer");

	/* Out-of-range index. */
	if (cbs_explain_source(ex, 7, url, sizeof(url), sha, sizeof(sha)) == 0)
		fail("an out-of-range source index was accepted");
	if (cbs_explain_source(ex, -1, url, sizeof(url), sha, sizeof(sha)) == 0)
		fail("a negative source index was accepted");

	cbs_explain_free(ex);
}

static void test_null_safety(void)
{
	char buf[64];

	/* Every accessor is called on a NULL handle somewhere in an error
	 * path; none may crash and none may return NULL for a string. */
	expect_str("name of NULL", cbs_explain_name(NULL), "");
	expect_str("upstream of NULL", cbs_explain_upstream(NULL), "");
	expect_str("toolchain of NULL", cbs_explain_toolchain(NULL), "");
	expect_str("format of NULL", cbs_explain_format(NULL), "");
	expect_str("toolchain reason of NULL", cbs_explain_toolchain_reason(NULL), "");
	expect_int("source count of NULL", cbs_explain_source_count(NULL), 0);
	{
		char buf[64];

		expect_int("capabilities of NULL", cbs_explain_capabilities(NULL, buf, sizeof(buf)),
		           -1);
		expect_int("metadata of NULL", cbs_explain_metadata(NULL, "k", buf, sizeof(buf)), -1);
	}
	expect_int("phase count of NULL", cbs_explain_phase_count(NULL), 0);
	if (cbs_explain_phase_name(NULL, 0) != NULL)
		fail("phase name of NULL was not NULL");
	if (cbs_explain_version(NULL, buf, sizeof(buf)) == 0)
		fail("version of NULL succeeded");
	if (cbs_explain_requires(NULL, "build", "tool", buf, sizeof(buf)) == 0)
		fail("requires of NULL succeeded");
	cbs_explain_free(NULL);
}

/*
 * The declared artifact format (ADR-0307 clause 1).
 *
 * Both legal values and the absent case, because the daemon does three
 * different things with them: cixpkg is published as a .cixpkg,
 * "tar.gz" is REFUSED at publish (cbs build will not execute it), and
 * absent means the document was derived by an engine older than
 * v0.1.26 and has to be re-derived rather than guessed at. A reader
 * that collapsed any two of those would take the wrong branch silently.
 */
static void test_declared_format(void)
{
	static const char *const CIXPKG =
	    "{\"name\":\"p\",\"version\":\"1\",\"release\":1,\"format\":\"cixpkg\","
	    "\"sources\":[{\"name\":\"p\",\"urls\":[\"https://e/p.tar.gz\"],\"sha256\":\"aa\"}]}";
	static const char *const TARGZ =
	    "{\"name\":\"p\",\"version\":\"1\",\"release\":1,\"format\":\"tar.gz\","
	    "\"sources\":[{\"name\":\"p\",\"urls\":[\"https://e/p.tar.gz\"],\"sha256\":\"aa\"}]}";
	static const char *const NULLFMT =
	    "{\"name\":\"p\",\"version\":\"1\",\"release\":1,\"format\":null,"
	    "\"sources\":[{\"name\":\"p\",\"urls\":[\"https://e/p.tar.gz\"],\"sha256\":\"aa\"}]}";
	char err[256];
	struct cbs_explain *ex;

	ex = cbs_explain_parse(CIXPKG, strlen(CIXPKG), err, sizeof(err));
	if (ex == NULL)
		fail("a document declaring cixpkg failed to parse");
	else
		expect_str("declared cixpkg", cbs_explain_format(ex), "cixpkg");
	cbs_explain_free(ex);

	ex = cbs_explain_parse(TARGZ, strlen(TARGZ), err, sizeof(err));
	if (ex == NULL)
		fail("a document declaring tar.gz failed to parse");
	else
		expect_str("declared tar.gz", cbs_explain_format(ex), "tar.gz");
	cbs_explain_free(ex);

	/* A JSON null is not a declaration. It must read the same as an
	 * absent key -- "" -- and not as the string "null", which would
	 * sail past the daemon's cixpkg comparison as an unknown format
	 * rather than being caught as a missing one. */
	ex = cbs_explain_parse(NULLFMT, strlen(NULLFMT), err, sizeof(err));
	if (ex == NULL)
		fail("a document with a null format failed to parse");
	else
		expect_str("format declared null", cbs_explain_format(ex), "");
	cbs_explain_free(ex);
}

/*
 * ADR-0367: a recipe's outputs, in the shape cbs v0.1.122's explain
 * writes (src/main.c, "outputs": main package first, "main": true).
 * The main package is never found as an output, an output's requires
 * are its own, and a document from an engine with no `outputs` reads
 * as none.
 */
static void test_outputs(void)
{
	static const char *const OUTS =
	    "{\"name\":\"cix\",\"version\":\"0.2.57\",\"release\":635,\"format\":\"cixpkg\","
	    "\"requires\":{\"runtime\":{\"package\":[\"glibc\",\"curl\"]}},"
	    "\"outputs\":["
	    "{\"name\":\"cix\",\"main\":true,\"files\":[],"
	    "\"requires\":{\"runtime\":{\"package\":[\"glibc\",\"curl\"]}}},"
	    "{\"name\":\"cixctl\",\"main\":false,"
	    "\"files\":[{\"pattern\":\"usr/bin/cixctl\",\"glob\":false}],"
	    "\"requires\":{\"runtime\":{\"package\":[\"glibc\"]}}}],"
	    "\"sources\":[{\"name\":\"cix\",\"urls\":[\"https://e/c.tar.gz\"],\"sha256\":\"aa\"}]}";
	static const char *const OLD =
	    "{\"name\":\"p\",\"version\":\"1\",\"release\":1,\"format\":\"cixpkg\","
	    "\"sources\":[{\"name\":\"p\",\"urls\":[\"https://e/p.tar.gz\"],\"sha256\":\"aa\"}]}";
	char err[256], deps[128];
	struct cbs_explain *ex;
	int is_main = -1, i;

	ex = cbs_explain_parse(OUTS, strlen(OUTS), err, sizeof(err));
	if (ex == NULL) {
		fail("a document with outputs failed to parse");
		return;
	}
	expect_int("outputs listed, main first", cbs_explain_output_count(ex), 2);
	expect_str("output 0 is the package", cbs_explain_output_name(ex, 0, &is_main), "cix");
	expect_int("output 0 is the main one", is_main, 1);
	expect_int("the main package is never found as an output",
	           cbs_explain_output_find(ex, "cix"), -1);
	i = cbs_explain_output_find(ex, "cixctl");
	expect_int("the cixctl output is found", i, 1);
	expect_str("output 1's name", cbs_explain_output_name(ex, i, &is_main), "cixctl");
	expect_int("output 1 is not the main one", is_main, 0);
	expect_int("an output's runtime requires read",
	           cbs_explain_output_requires(ex, i, "runtime", "package", deps, sizeof(deps)), 0);
	expect_str("an output's requires are its own", deps, "glibc");
	expect_int("no such output", cbs_explain_output_find(ex, "nosuch"), -1);
	expect_int("out of range", cbs_explain_output_name(ex, 9, NULL) == NULL, 1);
	/* cix-build-system#314: this engine emits no replaces on an output,
	 * which reads as none, never as the package's. */
	expect_int("an output with no replaces reads",
	           cbs_explain_output_replaces(ex, i, deps, sizeof(deps)), 0);
	expect_str("and is empty", deps, "");
	expect_int("an output index out of range is refused",
	           cbs_explain_output_replaces(ex, 9, deps, sizeof(deps)), -1);
	cbs_explain_free(ex);

	/* cix#680: gcc-libs' own replaces, in the shape cix-build-system#314
	 * asks explain to write, beside a package-level one it must not
	 * borrow. */
	{
		static const char *const REPL =
		    "{\"name\":\"gcc\",\"version\":\"16.2.0\",\"release\":20,\"format\":\"cixpkg\","
		    "\"replaces\":[\"oldgcc\"],"
		    "\"outputs\":["
		    "{\"name\":\"gcc\",\"main\":true,\"files\":[]},"
		    "{\"name\":\"gcc-libs\",\"main\":false,"
		    "\"files\":[{\"pattern\":\"usr/lib/libgcc_s.so.1\",\"glob\":false}],"
		    "\"replaces\":[\"squashfs-tools\",\"libgcc-s\"]}],"
		    "\"sources\":[{\"name\":\"gcc\",\"urls\":[\"https://e/g.tar.gz\"],\"sha256\":\"aa\"}]}";

		ex = cbs_explain_parse(REPL, strlen(REPL), err, sizeof(err));
		if (ex == NULL) {
			fail("a document with an output's replaces failed to parse");
			return;
		}
		i = cbs_explain_output_find(ex, "gcc-libs");
		expect_int("an output's replaces read",
		           cbs_explain_output_replaces(ex, i, deps, sizeof(deps)), 0);
		expect_str("an output's replaces are its own", deps, "squashfs-tools libgcc-s");
		expect_int("the package's replaces read", cbs_explain_replaces(ex, deps, sizeof(deps)),
		           0);
		expect_str("the package's are separate", deps, "oldgcc");
		cbs_explain_free(ex);
	}

	ex = cbs_explain_parse(OLD, strlen(OLD), err, sizeof(err));
	if (ex == NULL) {
		fail("a document with no outputs failed to parse");
		return;
	}
	expect_int("an older engine's document lists no outputs", cbs_explain_output_count(ex), 0);
	expect_int("and finds none", cbs_explain_output_find(ex, "cixctl"), -1);
	cbs_explain_free(ex);
}

/*
 * ADR-0373: the ABI each entry offers, in the shape cbs v0.1.129's
 * explain writes (cix-build-system#312): the package's own `abi` at the
 * top level and on its main entry, and each output's own or null. The
 * fixture is the one the cbs session used to verify it: the package
 * declares 17, `cixctl` declares 2, `cix-tools` declares none.
 */
static void test_abi(void)
{
	static const char *const ABI =
	    "{\"name\":\"cix\",\"version\":\"0.2.57\",\"release\":1,\"format\":\"cixpkg\","
	    "\"abi\":\"17\","
	    "\"outputs\":["
	    "{\"name\":\"cix\",\"main\":true,\"abi\":\"17\",\"files\":[]},"
	    "{\"name\":\"cixctl\",\"main\":false,\"abi\":\"2\","
	    "\"files\":[{\"pattern\":\"usr/bin/cixctl\",\"glob\":false}]},"
	    "{\"name\":\"cix-tools\",\"main\":false,\"abi\":null,"
	    "\"files\":[{\"pattern\":\"usr/bin/mkbootroot\",\"glob\":false}]}],"
	    "\"sources\":[{\"name\":\"cix\",\"urls\":[\"https://e/c.tar.gz\"],\"sha256\":\"aa\"}]}";
	static const char *const OLD =
	    "{\"name\":\"p\",\"version\":\"1\",\"release\":1,\"format\":\"cixpkg\","
	    "\"sources\":[{\"name\":\"p\",\"urls\":[\"https://e/p.tar.gz\"],\"sha256\":\"aa\"}]}";
	char err[256];
	struct cbs_explain *ex;

	ex = cbs_explain_parse(ABI, strlen(ABI), err, sizeof(err));
	if (ex == NULL) {
		fail("a document with abi failed to parse");
		return;
	}
	expect_str("the package's own abi", cbs_explain_abi(ex, "cix"), "17");
	expect_str("an output's own abi", cbs_explain_abi(ex, "cixctl"), "2");
	expect_int("an output with none does not inherit the package's",
	           cbs_explain_abi(ex, "cix-tools") == NULL, 1);
	expect_int("no such entry", cbs_explain_abi(ex, "nosuch") == NULL, 1);
	cbs_explain_free(ex);

	ex = cbs_explain_parse(OLD, strlen(OLD), err, sizeof(err));
	if (ex == NULL) {
		fail("a document with no abi failed to parse");
		return;
	}
	expect_int("an older engine's document declares none", cbs_explain_abi(ex, "p") == NULL, 1);
	cbs_explain_free(ex);
}

static void count_selector(const char *pattern, int glob, void *ctx)
{
	int *n = ctx;

	if ((*n == 0 && strcmp(pattern, "lib/firmware/amdgpu/**") == 0 && glob) ||
	    (*n == 1 && strcmp(pattern, "usr/share/licenses/amdgpu") == 0 && !glob))
		(*n)++;
	else
		*n = -100;
}

/* ADR-0381: an output's files selectors, and CBS's matching rule. */
static void test_output_files(void)
{
	static const char *const FW =
	    "{\"name\":\"linux-firmware\",\"version\":\"20261019\",\"release\":1,"
	    "\"format\":\"cixpkg\",\"outputs\":["
	    "{\"name\":\"linux-firmware\",\"main\":true,\"files\":[]},"
	    "{\"name\":\"amdgpu-firmware\",\"main\":false,\"files\":["
	    "{\"pattern\":\"lib/firmware/amdgpu/**\",\"glob\":true},"
	    "{\"pattern\":\"usr/share/licenses/amdgpu\",\"glob\":false}]}],"
	    "\"sources\":[{\"name\":\"f\",\"urls\":[\"https://e/f.tar.xz\"],\"sha256\":\"aa\"}]}";
	char err[256];
	struct cbs_explain *ex = cbs_explain_parse(FW, strlen(FW), err, sizeof(err));
	int n = 0, k;

	if (ex == NULL) {
		fail("ADR-0381: parse a recipe with a firmware output");
		return;
	}
	k = cbs_explain_output_find(ex, "amdgpu-firmware");
	if (k < 0 || cbs_explain_output_files(ex, k, count_selector, &n) != 2 || n != 2)
		fail("ADR-0381: an output's two selectors are reported, in order, with their glob flag");
	n = 0;
	if (cbs_explain_output_files(ex, 0, count_selector, &n) != 0 || n != 0)
		fail("ADR-0381: the main package with no selectors reports none");
	if (cbs_explain_output_files(ex, 9, count_selector, &n) != -1)
		fail("ADR-0381: a missing output is -1");
	cbs_explain_free(ex);

	if (!cbs_selector_matches("lib/firmware/amdgpu/**", 1, "lib/firmware/amdgpu/navi10_sos.bin"))
		fail("ADR-0381: ** matches one component");
	if (!cbs_selector_matches("lib/firmware/amdgpu/**", 1, "lib/firmware/amdgpu/a/b.bin"))
		fail("ADR-0381: ** matches several components");
	if (cbs_selector_matches("lib/firmware/amdgpu/**", 1, "lib/firmware/radeon/x.bin"))
		fail("ADR-0381: ** does not leave its prefix");
	if (!cbs_selector_matches("lib/firmware/rtw88/*.bin", 1, "lib/firmware/rtw88/rtw8822b_fw.bin"))
		fail("ADR-0381: * matches within a component");
	if (cbs_selector_matches("lib/firmware/rtw88/*.bin", 1, "lib/firmware/rtw88/sub/x.bin"))
		fail("ADR-0381: * does not cross a component");
	if (!cbs_selector_matches("lib/firmware/**/*.bin", 1, "lib/firmware/a/b/c.bin") ||
	    !cbs_selector_matches("lib/firmware/**/*.bin", 1, "lib/firmware/c.bin"))
		fail("ADR-0381: ** in the middle matches zero or more components");
	if (!cbs_selector_matches("usr/share/licenses/amdgpu", 0, "usr/share/licenses/amdgpu/LICENSE") ||
	    !cbs_selector_matches("usr/share/licenses/amdgpu", 0, "usr/share/licenses/amdgpu"))
		fail("ADR-0381: an exact selector claims its path and the tree beneath it");
	if (cbs_selector_matches("usr/share/licenses/amdgpu", 0, "usr/share/licenses/amdgpu2/x"))
		fail("ADR-0381: an exact selector does not claim a sibling sharing its prefix");
	/* The rest of CBS's syntax, so a port that dropped it would show. */
	if (!cbs_selector_matches("lib/firmware/navi1?_sos.bin", 1, "lib/firmware/navi10_sos.bin") ||
	    cbs_selector_matches("lib/firmware/a?b", 1, "lib/firmware/a/b"))
		fail("ADR-0381: ? matches one byte, never a /");
	if (!cbs_selector_matches("lib/firmware/navi1[0-4]_*.bin", 1, "lib/firmware/navi12_me.bin") ||
	    cbs_selector_matches("lib/firmware/navi1[!0-4]_*.bin", 1, "lib/firmware/navi12_me.bin"))
		fail("ADR-0381: a bracket class, and its negation");
	if (!cbs_selector_matches("lib/firmware/a\\*b", 1, "lib/firmware/a*b") ||
	    cbs_selector_matches("lib/firmware/a\\*b", 1, "lib/firmware/axb"))
		fail("ADR-0381: a backslash escapes a metacharacter");
	if (!cbs_selector_matches("**", 1, "a/b/c") || !cbs_selector_matches("lib/**", 1, "lib/x") ||
	    cbs_selector_matches("lib/**", 1, "lib"))
		fail("ADR-0381: a trailing ** claims everything beneath, and not the directory named "
		     "before its /");
}

/* ADR-0430: which source a lockfile is in, and cbs's answer to `cbs lock`. */
#define LOCK_SHA "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef"

static void lock_refused(const char *what, const char *text, const char *names)
{
	char err[256] = "";
	struct cbs_lock *lk = cbs_lock_parse(text, strlen(text), err, sizeof(err));

	if (lk != NULL || strstr(err, names) == NULL) {
		fprintf(stderr, "  said: %s\n", err);
		fail(what);
	}
	cbs_lock_free(lk);
}

#define LOCK_DOC(entry) \
	"{\"schema\":\"cbs.lock/v1\",\"locks\":[{\"kind\":\"cargo\",\"source\":\"app\"," \
	"\"file\":\"Cargo.lock\",\"into\":\"build/vendor\",\"entries\":[" entry "]}]}"
#define LOCK_SUM "\"checksum\":{\"kind\":\"sha256\",\"value\":\"" LOCK_SHA "\"}"

static void test_locks(void)
{
	static const char EX[] =
	    "{\"name\":\"app\",\"version\":\"1.0\",\"release\":1,"
	    "\"sources\":[{\"name\":\"first\",\"urls\":[\"https://e/x\"],\"sha256\":\"" LOCK_SHA "\"},"
	    "{\"name\":\"app\",\"urls\":[\"https://e/y\"],\"sha256\":\"" LOCK_SHA "\"}],"
	    "\"locks\":[{\"kind\":\"cargo\",\"source\":\"app\",\"file\":\"Cargo.lock\","
	    "\"into\":\"build/vendor\"},{\"kind\":\"cargo\",\"source\":\"gone\",\"file\":\"x\","
	    "\"into\":\"build/other\"}]}";
	static const char OLD[] = "{\"name\":\"app\",\"version\":\"1.0\",\"release\":1}";
	static const char TWO[] =
	    "{\"schema\":\"cbs.lock/v1\",\"locks\":[{\"kind\":\"cargo\",\"source\":\"app\","
	    "\"entries\":[{\"name\":\"a-1.0\",\"origin\":\"registry\","
	    "\"urls\":[\"https://one/a\",\"https://two/a\"]," LOCK_SUM ",\"place\":\"a-1.0\"}]},"
	    "{\"kind\":\"cargo\",\"source\":\"app\",\"entries\":[]},"
	    "{\"kind\":\"cargo\",\"source\":\"app\",\"entries\":[{\"name\":\"b-2.0+c\","
	    "\"urls\":[\"https://one/b\"]," LOCK_SUM "}]}]}";
	char err[256] = "";
	struct cbs_explain *ex = cbs_explain_parse(EX, sizeof(EX) - 1, err, sizeof(err));
	struct cbs_lock *lk;

	expect_int("ADR-0430: two locks", cbs_explain_lock_count(ex), 2);
	expect_int("ADR-0430: the lock's source is found by name", cbs_explain_lock_source(ex, 0), 1);
	expect_int("ADR-0430: a source there is none of", cbs_explain_lock_source(ex, 1), -1);
	expect_int("ADR-0430: past the last lock", cbs_explain_lock_source(ex, 2), -1);
	expect_str("ADR-0430: a source's name", cbs_explain_source_name(ex, 0), "first");
	cbs_explain_free(ex);
	ex = cbs_explain_parse(OLD, sizeof(OLD) - 1, err, sizeof(err));
	expect_int("ADR-0430: a document without the field has none", cbs_explain_lock_count(ex), 0);
	cbs_explain_free(ex);

	lk = cbs_lock_parse(TWO, sizeof(TWO) - 1, err, sizeof(err));
	expect_int("ADR-0430: every lock's entries are one list", cbs_lock_entry_count(lk), 2);
	expect_str("ADR-0430: the first entry", cbs_lock_entry_name(lk, 0), "a-1.0");
	expect_str("ADR-0430: its checksum", cbs_lock_entry_sha256(lk, 0), LOCK_SHA);
	if (cbs_lock_entry_url(lk, 0, 1) == NULL || cbs_lock_entry_url(lk, 0, 2) != NULL)
		fail("ADR-0430: an entry's urls, in order, and no more");
	else
		expect_str("ADR-0430: its second url", cbs_lock_entry_url(lk, 0, 1), "https://two/a");
	expect_str("ADR-0430: the next lock's entry", cbs_lock_entry_name(lk, 1), "b-2.0+c");
	expect_str("ADR-0430: past the end", cbs_lock_entry_name(lk, 2), "");
	cbs_lock_free(lk);

	lk = cbs_lock_parse(LOCK_DOC(""), strlen(LOCK_DOC("")), err, sizeof(err));
	if (lk == NULL || cbs_lock_entry_count(lk) != 0)
		fail("ADR-0430: a lockfile that names nothing is an answer");
	cbs_lock_free(lk);

	lock_refused("ADR-0430: another document", "{\"schema\":\"cbs.lock/v2\",\"locks\":[]}",
	             "cbs.lock/v1");
	lock_refused("ADR-0430: not JSON", "nonsense", "cbs.lock/v1");
	lock_refused("ADR-0430: an entry with no url",
	             LOCK_DOC("{\"name\":\"a-1\",\"urls\":[]," LOCK_SUM "}"), "a-1");
	lock_refused("ADR-0430: a url that is not https",
	             LOCK_DOC("{\"name\":\"a-1\",\"urls\":[\"http://e/a\"]," LOCK_SUM "}"), "https");
	lock_refused("ADR-0430: a second url that is not https",
	             LOCK_DOC("{\"name\":\"a-1\",\"urls\":[\"https://e/a\",\"file:///etc/passwd\"]," LOCK_SUM
	                      "}"),
	             "https");
	lock_refused("ADR-0430: another kind of checksum",
	             LOCK_DOC("{\"name\":\"a-1\",\"urls\":[\"https://e/a\"],"
	                      "\"checksum\":{\"kind\":\"sha512\",\"value\":\"" LOCK_SHA "\"}}"),
	             "sha256");
	lock_refused("ADR-0430: no checksum",
	             LOCK_DOC("{\"name\":\"a-1\",\"urls\":[\"https://e/a\"]}"), "sha256");
	lock_refused("ADR-0430: a short checksum",
	             LOCK_DOC("{\"name\":\"a-1\",\"urls\":[\"https://e/a\"],"
	                      "\"checksum\":{\"kind\":\"sha256\",\"value\":\"abc\"}}"),
	             "64");
}

int main(void)
{
	printf("=== CBS recipe identity (ADR-0305) ===\n");
	test_outputs();
	test_output_files();
	test_abi();
	test_happy_path();
	test_release_and_runtime();
	test_legacy_capability_count();
	test_first_url_of_several();
	test_rejections();
	test_truncation_is_refused();
	test_null_safety();
	test_declared_format();
	test_locks();

	if (g_failures != 0) {
		printf("CBS RECIPE TEST: FAIL (%d failure(s))\n", g_failures);
		return 1;
	}
	printf("CBS RECIPE TEST: PASS\n");
	return 0;
}
