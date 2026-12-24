/*
 * The CLI command tree must agree with the CLI (#151).
 *
 * cli/src/cmdtree.h describes what commands, subcommands and flags
 * exist, so that completion can reach the end of a command. That table
 * is data, and dispatch_command() is a hand-written strcmp() chain, so
 * without something checking them against each other the table is a
 * second model of the same thing -- and a completion that offers a flag
 * the parser rejects is worse than no completion.
 *
 * This is that check. It re-derives the surface from cli/src/main.c
 * itself and fails the build when the two disagree, which is the same
 * approach test_docindex and test_apigen already take: the guard reads
 * the real source rather than trusting a number someone maintained.
 *
 * What it verifies:
 *
 *   1. Every command the dispatcher routes is in the table.
 *   2. Every command in the table is routed by the dispatcher.
 *   3. Every flag the table offers exists as a literal in main.c, so a
 *      completion can never suggest a flag no parser reads.
 *   4. Every subcommand name in the table exists as a literal too.
 *   5. Every flag literal in main.c is somewhere in the table.
 *   6. Every subcommand the source routes (strcmp(sub, "...")) is
 *      somewhere in the table.
 *   7. Every command in the table, at every level, gets an answer from
 *      `cixctl help` (USAGE_TEXT in cli/src/usage.h, #438, #820), asked
 *      through cixctl's own lookup. Measured 2026-09-23: 14 routed
 *      commands -- volume, deployment, dhcp, factory-reset and ten more --
 *      could be run and completed but did not appear in `cixctl help`.
 *
 * 5 and 6 are the reverse direction, and it used to be missing. The
 * comment that stood here argued it could not be done -- "a flag literal
 * cannot be attributed to its command by scanning alone" -- and called
 * the gap "a missing convenience". Measured on 2026-09-12, the gap was
 * 33 flags: 239 distinct flag literals in main.c against 207 in the
 * table, so --level=, --mail=, --since=, --ssh-key=, every one of
 * `ldap config set`'s nine TLS flags and every one of `cixctl logs`'s
 * six were accepted by a parser and offered by nothing. `pki export`
 * and `pki import` were absent as whole subcommands. The owner's report
 * was "it does not do second or third parameter completion", which is
 * exactly what that looks like from the outside -- not a convenience.
 *
 * The attribution problem was real and is sidestepped rather than
 * solved: these two checks ask whether a flag or subcommand appears
 * ANYWHERE in the table, not whether it hangs off the right node. So a
 * flag listed under the wrong command still passes. That is a weaker
 * guarantee than checks 1-4 give, and it is the strongest one available
 * without a real C parser -- 85 of the table's 274 paths have no
 * matching cmd_* function at all, because those commands switch on
 * their subcommand inline in one function, so a naive name-based
 * attribution would invent failures rather than find them.
 *
 * Comments are stripped before scanning. Without that, prose describing
 * a flag counts as the flag existing -- and cli/src/main.c really does
 * discuss "--name" in a comment about completion, which is precisely
 * the false negative that would let a genuinely missing flag through.
 */
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <string.h>

#include "cmdtree.h"
#include "genfamilies.h"
#include "generated/cli_ops.h"
#include "usage.h"

/* The deepest command in cmdtree.h is four words; eight leaves room. */
#define CLI_HELP_MAX_DEPTH 8

static char *g_src;
static size_t g_src_len;
static int g_failures;

static void fail(const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	fputs("  FAIL: ", stderr);
	vfprintf(stderr, fmt, ap);
	fputc('\n', stderr);
	va_end(ap);
	g_failures++;
}

static char *slurp(const char *path, size_t *out_len)
{
	FILE *f = fopen(path, "rb");
	char *buf;
	long n;

	if (f == NULL)
		return NULL;
	fseek(f, 0, SEEK_END);
	n = ftell(f);
	fseek(f, 0, SEEK_SET);
	if (n < 0) {
		fclose(f);
		return NULL;
	}
	buf = malloc((size_t)n + 1);
	if (buf == NULL) {
		fclose(f);
		return NULL;
	}
	if (fread(buf, 1, (size_t)n, f) != (size_t)n) {
		fclose(f);
		free(buf);
		return NULL;
	}
	fclose(f);
	buf[n] = '\0';
	*out_len = (size_t)n;
	return buf;
}

/* True if the exact quoted literal "word" appears in main.c. */
static int literal_present(const char *word)
{
	char needle[160];

	if (snprintf(needle, sizeof(needle), "\"%s\"", word) >= (int)sizeof(needle))
		return 1; /* too long to check rather than a failure */
	return strstr(g_src, needle) != NULL;
}

/* True if the dispatcher routes this top-level command name. */
static int dispatcher_routes(const char *name)
{
	char needle[160];

	if (snprintf(needle, sizeof(needle), "strcmp(cmd, \"%s\")", name) >= (int)sizeof(needle))
		return 0;
	return strstr(g_src, needle) != NULL;
}

/*
 * Blanks out comments in place, preserving length and newlines so any
 * offset arithmetic and line counting stay valid. Without this, a flag
 * merely DISCUSSED in a comment reads as a flag that exists -- see the
 * header comment for the real case that caused.
 */
static void strip_comments(char *src)
{
	size_t i = 0;

	while (src[i] != '\0') {
		if (src[i] == '"' || src[i] == '\'') {
			char quote = src[i++];

			while (src[i] != '\0' && src[i] != quote) {
				if (src[i] == '\\' && src[i + 1] != '\0')
					i++;
				i++;
			}
			if (src[i] != '\0')
				i++;
			continue;
		}
		if (src[i] == '/' && src[i + 1] == '*') {
			src[i] = ' ';
			src[i + 1] = ' ';
			i += 2;
			while (src[i] != '\0' && !(src[i] == '*' && src[i + 1] == '/')) {
				if (src[i] != '\n')
					src[i] = ' ';
				i++;
			}
			if (src[i] != '\0') {
				src[i] = ' ';
				src[i + 1] = ' ';
				i += 2;
			}
			continue;
		}
		if (src[i] == '/' && src[i + 1] == '/') {
			while (src[i] != '\0' && src[i] != '\n')
				src[i++] = ' ';
			continue;
		}
		i++;
	}
}

/* Recursive membership tests over the whole table -- "does this appear
 * anywhere", deliberately not "does it hang off the right node"; see the
 * header comment for why that is the available guarantee. */
static int level_has_flag(const struct cli_node *level, const char *flag)
{
	int i, j;

	for (i = 0; level != NULL && level[i].name != NULL; i++) {
		for (j = 0; level[i].flags != NULL && level[i].flags[j] != NULL; j++) {
			if (strcmp(level[i].flags[j], flag) == 0)
				return 1;
		}
		if (level_has_flag(level[i].subs, flag))
			return 1;
	}
	return 0;
}

static int level_has_sub(const struct cli_node *level, const char *name)
{
	int i;

	for (i = 0; level != NULL && level[i].name != NULL; i++) {
		if (strcmp(level[i].name, name) == 0)
			return 1;
		if (level_has_sub(level[i].subs, name))
			return 1;
	}
	return 0;
}

/*
 * Flags the table legitimately does not carry, each because it is not a
 * command's flag at all. Kept as an explicit list rather than a rule, so
 * adding one is a visible line in a diff and has to be argued for.
 */
static const char *const g_flag_exempt[] = {
	"--json",  /* global: parsed in main() before dispatch, valid with every command,
	             * so hanging it off any single node would be a lie and hanging it off
	             * all of them would drown every completion */
	"--help",  /* global the same way (#438): cixctl --help prints the command groups
	             * before any command is read */
	"--plain", /* global the same way (ADR-0432): which transport, before any command */
	"--host=", /* global the same way: the daemon's address, parsed in main()
	             * before the command word and nowhere after it. logout's node
	             * used to offer it, as if `logout --host=` were valid */
	"--port=", /* global the same way: the daemon's port. daemon-config set --port=
	             * covered it by coincidence, until that family was generated
	             * (ADR-0422) */
	NULL
};

static int flag_is_exempt(const char *flag)
{
	int i;

	for (i = 0; g_flag_exempt[i] != NULL; i++) {
		if (strcmp(g_flag_exempt[i], flag) == 0)
			return 1;
	}
	return 0;
}

/*
 * Every flag literal the parser reads must be offered by something.
 *
 * The token shape is validated rather than assumed: "--" then at least
 * one [a-z0-9-], an optional "=", and then the closing quote and
 * nothing else. That precision is load-bearing. main.c is full of usage
 * banners that also begin with a quote and two dashes --
 * "--gateway=A.B.C.D --interface=IFNAME] [--wait]\n" is a real one --
 * and a scanner that took everything up to the next quote reported 19
 * of those as missing flags. A guard that cries wolf gets switched off,
 * so it matches only what is unambiguously a flag literal and leaves
 * prose alone.
 */
static void scan_flag_literals(void)
{
	size_t off = 0;

	for (;;) {
		const char *at = strstr(g_src + off, "\"--");
		const char *c;
		char tok[160];
		size_t len;

		if (at == NULL)
			return;
		off = (size_t)(at - g_src) + 3;

		c = at + 3;
		while ((*c >= 'a' && *c <= 'z') || (*c >= '0' && *c <= '9') || *c == '-')
			c++;
		if (c == at + 3)
			continue; /* "--" with no name: prose, not a flag */
		if (*c == '=')
			c++;
		if (*c != '"')
			continue; /* something follows the flag inside the same string: prose */

		len = (size_t)(c - (at + 1)); /* from the first '-' up to the quote */
		if (len == 0 || len >= sizeof(tok))
			continue;
		memcpy(tok, at + 1, len);
		tok[len] = '\0';
		if (flag_is_exempt(tok))
			continue;
		if (!level_has_flag(CLI_TREE, tok))
			fail("cli/src/main.c reads flag %s, which cmdtree.h offers nowhere -- "
			     "it can be typed but never completed",
			     tok);
	}
}

/* And every subcommand the source routes must be in the table. */
static void scan_routed_subcommands(void)
{
	static const char *const open = "strcmp(sub, \"";
	size_t off = 0;
	size_t openlen = strlen(open);

	for (;;) {
		const char *at = strstr(g_src + off, open);
		const char *start, *end;
		char tok[160];
		size_t len;

		if (at == NULL)
			return;
		start = at + openlen;
		off = (size_t)(start - g_src);
		end = strchr(start, '"');
		if (end == NULL)
			continue;
		len = (size_t)(end - start);
		if (len == 0 || len >= sizeof(tok))
			continue;
		memcpy(tok, start, len);
		tok[len] = '\0';
		if (!level_has_sub(CLI_TREE, tok))
			fail("cli/src/main.c routes subcommand '%s', which appears nowhere in "
			     "cmdtree.h -- it could be run but never completed",
			     tok);
	}
}

static void check_node(const struct cli_node *n, const char *path)
{
	int i;

	for (i = 0; n->flags != NULL && n->flags[i] != NULL; i++) {
		if (!literal_present(n->flags[i]))
			fail("%s offers flag %s, which appears nowhere in cli/src/main.c -- "
			     "completion would suggest a flag no parser reads",
			     path, n->flags[i]);
	}
	for (i = 0; n->subs != NULL && n->subs[i].name != NULL; i++) {
		char child[256];

		if (!literal_present(n->subs[i].name))
			fail("%s names subcommand '%s', which appears nowhere in cli/src/main.c",
			     path, n->subs[i].name);
		snprintf(child, sizeof(child), "%s %s", path, n->subs[i].name);
		check_node(&n->subs[i], child);
	}
}

/* 7: `cixctl help` answers for this command and every one below it. */
static void check_help(const struct cli_node *n, char **words, int depth)
{
	int i;

	if (depth >= CLI_HELP_MAX_DEPTH) {
		fail("a command in cmdtree.h is deeper than %d words", CLI_HELP_MAX_DEPTH);
		return;
	}
	words[depth] = (char *)n->name;
	if (usage_help_depth(USAGE_TEXT, words, depth + 1) == 0) {
		char path[256];
		size_t used = 0;
		int w;

		path[0] = '\0';
		for (w = 0; w <= depth && used < sizeof(path); w++)
			used += (size_t)snprintf(path + used, sizeof(path) - used, "%s%s",
			                         w > 0 ? " " : "", words[w]);
		fail("`cixctl help %s` finds no entry -- it can be run but its help says "
		     "\"no help\"; give it an entry in cli/src/usage.h, or name it in its "
		     "parent's entry",
		     path);
	}
	for (i = 0; n->subs != NULL && n->subs[i].name != NULL; i++)
		check_help(&n->subs[i], words, depth + 1);
}

int main(void)
{
	const char *src_path = "cli/src/main.c";
	size_t off;
	int i, top = 0;

	g_src = slurp(src_path, &g_src_len);
	if (g_src == NULL) {
		fprintf(stderr, "test_clitree: cannot read %s -- run from the repository root\n",
		        src_path);
		return 1;
	}
	strip_comments(g_src);

	/* 1 + 3 + 4: everything the table claims must exist in the source. */
	for (i = 0; CLI_TREE[i].name != NULL; i++) {
		top++;
		if (!dispatcher_routes(CLI_TREE[i].name))
			fail("table has top-level command '%s', which dispatch_command() does not route",
			     CLI_TREE[i].name);
		check_node(&CLI_TREE[i], CLI_TREE[i].name);
	}

	/*
	 * 2: and everything the dispatcher routes must be in the table.
	 *
	 * Walks every `strcmp(cmd, "..."` in main.c, which is exactly the
	 * dispatcher's own routing form. This is the direction that caught
	 * the original defect: the hand-kept shell list had drifted to 59
	 * entries against 62 routed commands, so three commands could be
	 * run and never completed.
	 */
	for (off = 0; off + 14 < g_src_len;) {
		const char *at = strstr(g_src + off, "strcmp(cmd, \"");
		const char *start, *end;
		char name[128];
		size_t len;
		int found = 0;

		if (at == NULL)
			break;
		start = at + strlen("strcmp(cmd, \"");
		end = strchr(start, '"');
		off = (size_t)(start - g_src);
		if (end == NULL)
			continue;
		len = (size_t)(end - start);
		if (len == 0 || len >= sizeof(name))
			continue;
		memcpy(name, start, len);
		name[len] = '\0';
		for (i = 0; CLI_TREE[i].name != NULL; i++) {
			if (strcmp(CLI_TREE[i].name, name) == 0) {
				found = 1;
				break;
			}
		}
		/* __complete is the completion protocol itself, and __request
		 * prints what a generated command would send (ADR-0422), so they
		 * are the routed words the tree does not offer. pager is handled
		 * in main() before the dispatcher and has no endpoint, but an
		 * operator types it, so it is completed like any other (#628). */
		if (!found && strcmp(name, "__complete") != 0 && strcmp(name, "__request") != 0)
			fail("dispatch_command() routes '%s', which is missing from cmdtree.h -- "
			     "it could be run but never completed",
			     name);
	}

	/*
	 * 5 and 6: the reverse direction, which used to be missing
	 * entirely. Worth 33 flags and two whole subcommands when it was
	 * first switched on -- see the header comment.
	 */
	scan_flag_literals();
	scan_routed_subcommands();

	/*
	 * 7: every command in the table has help. `cixctl help WORDS` is
	 * asked for each one, through the same lookup cixctl uses
	 * (usage_help_depth(), cli/src/usage.h), and must find an entry that
	 * begins with all its words, or a parent's entry that names the rest.
	 * Measured 2026-09-23 at the top level only: 14 routed commands had
	 * no help line. Measured 2026-12-21 at every level (#820): 136 of the
	 * table's 399 commands answered "no help", pkg sync and schedule run
	 * among them.
	 */
	for (i = 0; CLI_TREE[i].name != NULL; i++) {
		char *words[CLI_HELP_MAX_DEPTH];

		check_help(&CLI_TREE[i], words, 0);
	}

	/*
	 * 9 (ADR-0422): a family is in exactly one of the hand tree and the
	 * generated set. A generated family has rows, and no hand node,
	 * dispatch route or usage entry beside them -- each of those would
	 * be a second, hand-kept spelling of commands the contract owns.
	 */
	{
		int f, k;

		for (f = 0; CLI_GENERATED_FAMILIES[f] != NULL; f++) {
			const char *fam = CLI_GENERATED_FAMILIES[f];
			size_t len = strlen(fam);
			char route[160];
			char *fam_word[1];
			const char *p;
			int rows = 0;

			for (i = 0; CLI_TREE[i].name != NULL; i++)
				if (strcmp(CLI_TREE[i].name, fam) == 0)
					fail("'%s' is a generated family and also a node in cmdtree.h", fam);
			for (k = 0; k < CLI_OPS_COUNT; k++)
				rows += strncmp(CLI_OPS[k].words, fam, len) == 0 &&
				        CLI_OPS[k].words[len] == ' ';
			if (rows == 0)
				fail("'%s' is a generated family with no generated command", fam);
			snprintf(route, sizeof(route), "strcmp(cmd, \"%s\")", fam);
			if (strstr(g_src, route) != NULL)
				fail("'%s' is a generated family and dispatch_command() routes it by hand",
				     fam);
			fam_word[0] = (char *)fam;
			for (p = USAGE_TEXT; *p != '\0'; p += usage_line_len(p))
				if (usage_is_entry_start(p) && usage_entry_matches(p, fam_word, 1)) {
					fail("'%s' is a generated family and still has a USAGE_TEXT entry", fam);
					break;
				}
		}
	}

	/*
	 * 9a (ADR-0422): a generated family has no row in the CLI reference.
	 * `cixctl help FAMILY` is its reference, generated from the contract;
	 * a hand row beside it is a second copy that goes stale.
	 */
	{
		size_t ref_len = 0;
		char *ref = slurp("docs/guides/cli-reference.md", &ref_len);
		int f;

		if (ref == NULL) {
			fail("cannot read docs/guides/cli-reference.md");
		} else {
			for (f = 0; CLI_GENERATED_FAMILIES[f] != NULL; f++) {
				char row_space[160], row_tick[160];

				snprintf(row_space, sizeof(row_space), "\n| `%s ",
				         CLI_GENERATED_FAMILIES[f]);
				snprintf(row_tick, sizeof(row_tick), "\n| `%s`",
				         CLI_GENERATED_FAMILIES[f]);
				if (strstr(ref, row_space) != NULL || strstr(ref, row_tick) != NULL)
					fail("'%s' is a generated family and still has a row in "
					     "docs/guides/cli-reference.md",
					     CLI_GENERATED_FAMILIES[f]);
			}
			free(ref);
		}
	}

	/*
	 * 9b (ADR-0422): CLI_OP_PRESENT names a generated command's output by
	 * op id, by hand. A command with no entry prints raw JSON and a
	 * misspelled id is never matched, and neither fails anywhere -- so
	 * the table and the generated families must name the same operations.
	 */
	{
		const char *tbl = strstr(g_src, "CLI_OP_PRESENT[] = {");
		const char *tend = tbl != NULL ? strstr(tbl, "\n};") : NULL;
		const char *p;
		int k;

		if (tbl == NULL || tend == NULL) {
			fail("cannot find CLI_OP_PRESENT in %s", src_path);
		} else {
			for (k = 0; k < CLI_OPS_COUNT; k++) {
				char first[64], want[160];
				size_t n = strcspn(CLI_OPS[k].words, " ");
				const char *hit;

				if (n >= sizeof(first))
					continue;
				memcpy(first, CLI_OPS[k].words, n);
				first[n] = '\0';
				if (!cli_family_is_generated(first))
					continue;
				snprintf(want, sizeof(want), "{ \"%s\",", CLI_OPS[k].op_id);
				hit = strstr(tbl, want);
				if (hit == NULL || hit > tend)
					fail("%s ('%s') is generated and has no CLI_OP_PRESENT entry -- it "
					     "would print raw JSON",
					     CLI_OPS[k].op_id, CLI_OPS[k].words);
			}
			for (p = strstr(tbl, "\t{ \""); p != NULL && p < tend;
			     p = strstr(p + 1, "\t{ \"")) {
				char id[128];
				size_t n = strcspn(p + 4, "\"");
				int found = 0;

				if (n >= sizeof(id))
					continue;
				memcpy(id, p + 4, n);
				id[n] = '\0';
				for (k = 0; k < CLI_OPS_COUNT && !found; k++) {
					size_t fl = strcspn(CLI_OPS[k].words, " ");
					char first[64];

					if (strcmp(CLI_OPS[k].op_id, id) != 0 || fl >= sizeof(first))
						continue;
					memcpy(first, CLI_OPS[k].words, fl);
					first[fl] = '\0';
					found = cli_family_is_generated(first);
				}
				if (!found)
					fail("CLI_OP_PRESENT names %s, which is not an operation of a "
					     "generated family",
					     id);
			}
		}
	}

	/*
	 * 8: a flag matched by a hand-counted prefix length must be
	 * matched by the RIGHT one.
	 *
	 * `strncmp(argv[i], "--max-concurrent-jobs=", 23)` shipped with
	 * 23 against a 22-byte literal. Comparing one byte too many
	 * includes the literal's own NUL, so it matched only an argument
	 * that ended there -- the flag with no value -- and every real
	 * invocation fell through to "unknown option". The offset used to
	 * read the value was wrong the same way, so even a match would
	 * have dropped the first character of it.
	 *
	 * Nothing caught it. `cixctl help` advertised the flag, cmdtree.h
	 * offered it for completion, and checks 3 and 5 above were both
	 * satisfied -- because the LITERAL is present and correct in
	 * main.c, which is all they ask. The flag existed everywhere
	 * except in the one comparison that had to be right, and
	 * ADR-0157's operator control over build concurrency was
	 * unreachable from the CLI for as long as it had existed. Found
	 * by hand, trying to use it.
	 *
	 * Off-by-one in the other direction is just as bad and is caught
	 * by the same equality: a length one short makes `--memory-maxX=`
	 * match `--memory-max=`.
	 */
	for (off = 0; off < g_src_len;) {
		const char *at = strstr(g_src + off, "strncmp(argv[");
		const char *quote, *end, *comma;
		char flag[160];
		size_t len;
		long declared;

		if (at == NULL)
			break;
		off = (size_t)(at - g_src) + 1;
		quote = strchr(at, '"');
		if (quote == NULL)
			continue;
		end = strchr(quote + 1, '"');
		if (end == NULL)
			continue;
		len = (size_t)(end - (quote + 1));
		if (len == 0 || len >= sizeof(flag))
			continue;
		memcpy(flag, quote + 1, len);
		flag[len] = '\0';
		/* Only the prefix form has a length to get wrong. */
		if (flag[len - 1] != '=')
			continue;
		comma = strchr(end, ',');
		if (comma == NULL)
			continue;
		declared = strtol(comma + 1, NULL, 10);
		if (declared > 0 && (size_t)declared != len)
			fail("cli/src/main.c compares %zu bytes of \"%s\" against %ld -- the flag can "
			     "never match with a value, and the offset that reads the value is wrong "
			     "the same way",
			     len, flag, declared);
	}

	/*
	 * 9 (ADR-0418 stage 1): the generated value kinds completion reads.
	 * A kind's listing path fills its own parameters from the positionals
	 * before this one, so it must carry exactly as many %s as there are
	 * earlier parameters, or completion would fill it with the wrong
	 * value or read past the typed words. The commands whose generated
	 * words are already a command in this tree, and the parameters with
	 * no listing to complete from, are reported as numbers: the work
	 * ADR-0418 has left, visible rather than assumed.
	 */
	{
		int k, p, cmds = 0, matched = 0, kinds = 0, unkinded = 0;

		for (k = 0; k < CLI_OPS_COUNT; k++) {
			const struct cli_node *level = CLI_TREE, *node = NULL;
			char words[128], *w, *save = NULL;

			cmds++;
			snprintf(words, sizeof(words), "%s", CLI_OPS[k].words);
			for (w = strtok_r(words, " ", &save); w != NULL; w = strtok_r(NULL, " ", &save)) {
				node = NULL;
				for (i = 0; level != NULL && level[i].name != NULL; i++)
					if (strcmp(level[i].name, w) == 0)
						node = &level[i];
				if (node == NULL)
					break;
				level = node->subs;
			}
			if (w == NULL && node != NULL)
				matched++;
			/*
			 * 10: the families ADR-0418's move release made one name
			 * are generated, so each of their operations must be a
			 * command here, word for word. A family joins this list
			 * when its commands are made to match; the generation
			 * stage empties the list by making it every family.
			 */
			{
				static const char *const families[] = {
					"hostauth", "boot", "backup", "kmod", "storage role",
					"storage partition", "storage data", "storage logs",
					"storage rebuildable", "storage format", "pkg build",
					"pkg cache", "pkg source", "pkg queue", "pkg recipe commit",
					"schedule actions", NULL,
				};
				int f;

				for (f = 0; families[f] != NULL; f++) {
					size_t fl = strlen(families[f]);

					if (strncmp(CLI_OPS[k].words, families[f], fl) == 0 &&
					    (CLI_OPS[k].words[fl] == '\0' || CLI_OPS[k].words[fl] == ' ') &&
					    !(w == NULL && node != NULL))
						fail("%s: its generated command '%s' is in a family ADR-0418 "
						     "made one name, and is not a command in cmdtree.h",
						     CLI_OPS[k].op_id, CLI_OPS[k].words);
				}
			}
			for (p = 0; p < CLI_OPS[k].n_params; p++) {
				const char *s = CLI_OPS[k].params[p].kind_path;
				int holes = 0;

				if (CLI_OPS[k].params[p].kind[0] == '\0') {
					unkinded++;
					continue;
				}
				kinds++;
				for (; (s = strstr(s, "%s")) != NULL; s += 2)
					holes++;
				if (holes != p)
					fail("%s: parameter %s lists from %s, which takes %d value(s) where %d "
					     "come before it",
					     CLI_OPS[k].op_id, CLI_OPS[k].params[p].name,
					     CLI_OPS[k].params[p].kind_path, holes, p);
			}
		}
		printf("  cli ops: %d generated commands, %d already in this tree; %d path "
		       "parameters complete from a listing, %d have none to complete from\n",
		       cmds, matched, kinds, unkinded);
	}

	free(g_src);
	if (g_failures > 0) {
		fprintf(stderr, "test_clitree: %d failure(s)\n", g_failures);
		return 1;
	}
	printf("  cli tree: %d top-level commands, consistent with the dispatcher\n", top);
	return 0;
}
