/*
 * How two copies of a recipe relate, read from their text (ADR-0324,
 * ADR-0428): what a sync may take from git with no rebuild, and what is
 * a different package under the same version.
 */
#include "cbstext.h"

#include <stdio.h>
#include <string.h>

static int failures;

static void check(int cond, const char *what)
{
	if (!cond) {
		printf("  FAIL: %s\n", what);
		failures++;
	}
}

static struct cbs_approvals g_a, g_b;

static int alike(const char *a, const char *b)
{
	return cbs_texts_build_alike(a, b, "1.2.3", &g_a, &g_b);
}

#define HEAD "package \"p\" {\n    version \"1.2.3\"\n    release 4\n"
#define SOURCES "    sources {\n        main \"p\" { url \"https://h/p-1.2.3.tgz\" }\n    }\n"
#define TAIL "    build { cd \"${src}/p/p-1.2.3\" { run \"make\" {} } }\n}\n"

static const char PLAIN[] = HEAD SOURCES TAIL;

int main(void)
{
	static const char follows[] =
	    HEAD "\n    # its releases\n"
	         "    upstream \"http-index\" {\n"
	         "        source \"https://h/p-{version}.tgz\"\n"
	         "        verify signature \"openpgp-detached\" {\n"
	         "            url \"https://h/p-{version}.tgz.sig\"\n"
	         "            key \"00\"\n"
	         "        }\n"
	         "    }\n" SOURCES "    build { cd \"${src}/p/p-${version}\" { run \"make\" {} } }\n}\n";
	static const char bare[] = HEAD "    upstream \"kernel.org\"\n" SOURCES TAIL;
	static const char other_url[] =
	    HEAD "    upstream \"kernel.org\"\n"
	         "    sources {\n        main \"p\" { url \"https://h/q-1.2.3.tgz\" }\n    }\n" TAIL;
	static const char approved[] =
	    HEAD SOURCES "    metadata {\n        \"artifact_sha256\" \"aa\"\n    }\n" TAIL;
	static const char approved_dev[] = HEAD SOURCES
	    "    metadata {\n        \"artifact_sha256\" \"aa\"\n"
	    "        \"artifact_sha256.p-dev\" \"bb\"\n    }\n" TAIL;
	static const char approved_other[] =
	    HEAD SOURCES "    metadata {\n        \"artifact_sha256\" \"cc\"\n    }\n" TAIL;

	printf("test_cbstext\n");
	check(cbs_texts_same(PLAIN, PLAIN, &g_a, &g_b), "a text is the same as itself");
	check(!cbs_texts_same(PLAIN, bare, &g_a, &g_b), "an upstream block is a different text");
	check(alike(PLAIN, bare) && alike(bare, PLAIN), "that builds the same package");
	check(alike(PLAIN, follows) && alike(follows, bare),
	      "so do a whole block, a comment, and ${version} for the version");
	check(!alike(bare, other_url), "a different source beside it does not");
	check(!alike(PLAIN, HEAD SOURCES "    build { cd \"${src}/p/p-1.2.4\" { run \"make\" {} } }\n}\n"),
	      "nor another version in a path");
	check(!alike(PLAIN, HEAD SOURCES "    build { cd \"${src}/p/p-${release}\" { run \"make\" {} } }\n}\n"),
	      "nor another value in its place");
	check(!alike(follows, HEAD SOURCES), "nor a text that ends early");
	check(!alike(HEAD "    upstream \"kernel.org\" {\n" SOURCES TAIL, PLAIN),
	      "a block that never closes hides nothing after it as alike");

	/* A """ block is a file's own bytes. */
	check(!alike("write \"x\" \"\"\"\n#define A 1\n\"\"\"\n", "write \"x\" \"\"\"\n#define A 2\n\"\"\"\n"),
	      "a #define in written text is not a comment");
	check(!alike("write \"x\" \"\"\"\nv=1.2.3\n\"\"\"\n", "write \"x\" \"\"\"\nv=${version}\n\"\"\"\n"),
	      "and nothing is interpolated there");
	check(!alike("write \"x\" \"\"\"\na\n\nb\n\"\"\"\n", "write \"x\" \"\"\"\na\nb\n\"\"\"\n"),
	      "nor is a blank line there nothing");
	check(alike("write \"x\" \"\"\"\na\n\"\"\"\n# one\n", "write \"x\" \"\"\"\na\n\"\"\"\n\n# two\n"),
	      "after it, comments are comments again");

	/* Approvals are set aside and reported. */
	check(cbs_texts_same(approved, approved_dev, &g_a, &g_b) && g_a.n == 1 && g_b.n == 2 &&
	          strcmp(cbs_approval_of(&g_b, "artifact_sha256.p-dev"), "bb") == 0,
	      "an output's approval is set aside like the main one's");
	check(cbs_approvals_missing(&g_b, &g_a) && !cbs_approvals_missing(&g_a, &g_b) &&
	          !cbs_approvals_conflict(&g_a, &g_b),
	      "one side lacks it, and the two agree on the rest");
	check(cbs_texts_same(approved, approved_other, &g_a, &g_b) &&
	          cbs_approvals_conflict(&g_a, &g_b),
	      "two approvals of different bytes conflict");

	printf("CBSTEXT RESULT: %s (%d failure(s))\n", failures == 0 ? "PASS" : "FAIL", failures);
	return failures == 0 ? 0 : 1;
}
