/*
 * apigen -- the API route extractor (ADR-0218).
 *
 * A BUILD TOOL, not shipped code. It runs on a build machine, emits into
 * build/generated/, and is never installed on a host -- which is why it
 * lives in tools/ rather than daemon/ or cli/.
 *
 * It reads docs/api/openapi.yaml and produces the one route table that
 * the daemon's dispatcher is generated from, and that each presentation
 * channel's entry points are generated from. The spec is the only thing
 * anyone edits; nothing this tool writes is ever committed, because it
 * writes into build/ which .gitignore covers. There is therefore no
 * committed copy to go stale and no "remember to regenerate" step --
 * the same posture build/version.h already has.
 *
 * DELIBERATELY NOT A YAML PARSER. It reads one regular, indentation-
 * defined subset:
 *
 *   paths:
 *     /some/path:          <- 2 spaces, must start with '/'
 *       get:               <- 4 spaces, must be an HTTP method
 *         operationId: x   <- 6 spaces
 *         x-cix-expose: [cli, web]
 *
 * and it REFUSES anything it does not recognise rather than skipping it.
 * That refusal is the whole point. A generator that silently mis-parses
 * its input is a tool confidently wrong about its own subject, which is
 * the exact failure class ADR-0218 exists to remove -- so every
 * unrecognised construct is a hard error naming the line, never a
 * shrug. It is better for this to stop the build than to quietly emit a
 * table missing a route.
 */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define APIGEN_MAX_OPS 1024
#define APIGEN_PATH_MAX 256
#define APIGEN_ID_MAX 128
#define APIGEN_EXPOSE_MAX 64
#define APIGEN_CLI_MAX 96
/* ADR-0339: the longest x-cix-invalidates list, as "a,b,c". The widest
 * in the contract when it was introduced named 25 reads, about 600
 * bytes; reaching this limit fails the build rather than truncating. */
#define APIGEN_INVALIDATES_MAX 2048
#define APIGEN_MAX_QUERY 12
#define APIGEN_QNAME_MAX 48
/* A property's `title`: the operator's label, so a few words. Longer
 * than that is a description wearing a label's clothes, and apigen
 * refuses it rather than letting it reach a form. */
#define APIGEN_LABEL_MAX 48
#define APIGEN_MAX_COMP_PARAMS 128
#define APIGEN_MAX_PERMS 64
#define APIGEN_PERM_MAX 48
/* ADR-0368: an operation's summary, its MCP tool description and CLI help.
 * The longest in the contract was 2679 bytes (2026-12-07); a longer one is
 * refused, never cut (a 256-byte buffer cut 37 of them mid-word). */
#define APIGEN_SUMMARY_MAX 4096
#define APIGEN_MAX_COMP_SCHEMAS 512
#define APIGEN_MAX_REQUIRED 24
#define APIGEN_MAX_ARRAY_PROPS 8
/*
 * ADR-0338 (#594): a schema's fields, in schema order, so the
 * dashboard renders a form, a table and a detail view from the
 * contract instead of re-typing them.
 *
 * Measured before choosing the sizes: the largest schema in the spec
 * declares well under 48 properties, the longest `pattern` is under
 * 80 characters, and the longest inline `enum` under 200. Each limit
 * is a hard error naming the schema rather than a silent truncation,
 * for the same reason the props buffer already is: a field this tool
 * drops is a field the UI will not render, which is invisible.
 *
 * Fields raised 48 -> 64 on 2026-10-17 (#592): ContainerCreateRequest
 * reached 47 once `ldap_client` and `ldap_allow_groups`, which the
 * daemon had always read, were declared -- one short of the cap, so
 * the next property anyone added to it would have stopped generation.
 */
#define APIGEN_MAX_FIELDS 64
#define APIGEN_TYPE_MAX 16
#define APIGEN_FORMAT_MAX 24
#define APIGEN_NUMLIT_MAX 24
#define APIGEN_PATTERN_MAX 192
#define APIGEN_ENUM_MAX 320
/*
 * One enum value, and how many of them. Measured against
 * docs/api/openapi.yaml on 2026-10-10: 109 enums, the longest
 * carrying 15 values (SourceCatalogueEntry.stage, written across two
 * lines) and the longest single value 17 characters
 * (`nothing to update`). Both caps are therefore at least 2x the contract's
 * current need, and apigen REFUSES a spec that exceeds either rather
 * than truncating -- a dropped or shortened value is a select offering
 * something the daemon never accepts, which is exactly the silent
 * wrongness #594 was filed for.
 */
#define APIGEN_ENUM_ITEM_MAX 64
#define APIGEN_ENUM_ITEMS_MAX 32

struct api_op {
	char method[12];   /* uppercased: GET, POST, ... */
	char path[APIGEN_PATH_MAX];   /* spec path, no /v1 prefix */
	char op_id[APIGEN_ID_MAX];
	char expose[APIGEN_EXPOSE_MAX]; /* raw list contents, "" when absent */
	/* ADR-0418: x-cix-cli, the command words where the default rule
	 * does not give the CLI's own; "" when absent. */
	char cli[APIGEN_CLI_MAX];
	/* ADR-0368: x-cix-mcp, "tool" or "none"; "" until read, and a build
	 * failure if it is still "" once the spec has been read. */
	char mcp[8];
	/* The operation's `summary`: an MCP tool's description, and CLI help. */
	char summary[APIGEN_SUMMARY_MAX];
	int rest_param;
	/* ADR-0317 (#539): the one permission this operation requires,
	 * from x-cix-permission; "" until read, and a build failure if
	 * it is still "" once the spec has been read. */
	char permission[APIGEN_PERM_MAX];
	int line;
	/*
	 * The query parameters this operation DECLARES (#282).
	 *
	 * Emitted into the route table so the dispatcher can refuse one it
	 * was never given, rather than accepting it and running as though
	 * it had not been sent. That silence destroyed a package in an
	 * image the caller never named: DELETE /v1/pkg/htop?image=jumpbox
	 * deleted htop from the DEFAULT image and answered 204, because
	 * the router strips the query string to match segments and nothing
	 * afterwards ever looked at it again.
	 *
	 * The spec is already the authority on which routes exist
	 * (ADR-0218); this extends the identical authority to the
	 * parameters those routes accept, so an undeclared selector cannot
	 * be silently dropped anywhere in the API rather than only here.
	 */
	char query[APIGEN_MAX_QUERY][APIGEN_QNAME_MAX];
	int n_query;
	/*
	 * The shape of this operation's 200 JSON response (#575).
	 *
	 * ADR-0218 made a route the spec does not declare unroutable, and
	 * nothing did the same for a response BODY: a handler could stop
	 * sending a field the spec marks `required`, or rename it, and
	 * every gate stayed green. That is cix#574 -- the source
	 * catalogue moved from a `state` string plus four counts to a
	 * `stage`/`status` pair plus four differently-named counts, the
	 * spec kept declaring the old shape as required, and the result
	 * was a blank verdict on 172 rows.
	 *
	 * resp_schema is a components/schemas key; resp_required holds an
	 * INLINE schema's own required list. One or the other, never
	 * both, and both empty for the forms this tool deliberately does
	 * not read (a bare array, allOf, a string). That silence is
	 * reported as a COUNT by the test that consumes this, so
	 * under-coverage is a visible number rather than a quiet pass --
	 * the route table must be complete because a missing route is
	 * unroutable, but a shape it cannot read simply contributes no
	 * assertion.
	 */
	/*
	 * The property NAMES an inline 200 schema declares, as ",a,b,c,"
	 * so a membership test is one strstr().
	 *
	 * Only for the self-consistency check below: a schema whose
	 * `required` names a property it does not declare is a contract
	 * that contradicts itself, and the spec had exactly one --
	 * `listStorage` promised `disks` while declaring `storage`, which
	 * is what the daemon has always sent. Found by sweeping all 82
	 * gateable GETs against 192.168.15.95 before this gate had ever
	 * been compiled; nothing else in 339 operations or 144 component
	 * schemas has it, so refusing is affordable and permanent.
	 */
	char resp_props[1024];
	char resp_schema[APIGEN_ID_MAX];
	char resp_required[APIGEN_MAX_REQUIRED][APIGEN_QNAME_MAX];
	int n_resp_required;
	/*
	 * ADR-0338 (#594): the REQUEST body's schema, and whether this
	 * operation destroys something.
	 *
	 * The response shape was read for #575 and the request body was
	 * not read at all, which is exactly the half a form needs: 36
	 * hand-written forms in web/index.html re-type what 30
	 * request-shaped schemas already declare.
	 *
	 * `destructive` is NOT simply "the method is DELETE". Measured in
	 * this spec: POST /v1/storage/{name}/format erases a filesystem
	 * and POST /v1/system/factory-reset erases the host, so a
	 * method-only rule would hand the dashboard a plain button for
	 * both. x-cix-destructive states it where the method cannot, and
	 * DELETE implies it so the common case needs no annotation.
	 */
	char req_schema[APIGEN_ID_MAX];
	/* Whether the operation declares a requestBody at all. req_schema
	 * is blanked for a body schema with no properties, so it cannot
	 * answer this; the MCP gateway sends a body exactly when this is
	 * set (ADR-0368). */
	int has_body;
	int body_required; /* requestBody: required: true */
	/* It answers 101: a WebSocket session, never a tool (ADR-0368). */
	int upgrade;
	/*
	 * #592: the path parameters as a schema of their own, synthesized
	 * as `<operationId>Args` -- named for `openForm`'s `args`, which is
	 * what they are to a form. Empty for an operation with none.
	 */
	char args_schema[APIGEN_ID_MAX];
	int destructive;
	/* Whether x-cix-destructive was stated. An explicit `false` on a
	 * DELETE must win over the method's implication, so "unset" and
	 * "set to false" cannot be the same value. */
	int destructive_set;
	/*
	 * ADR-0339 (#599): what kind of read a GET is, and what a change
	 * makes stale. Every GET states `x-cix-read` and every other
	 * method states `x-cix-invalidates`; a missing one fails the
	 * build, exactly as a missing x-cix-permission does, because the
	 * events stream announces from these and a gap would be a page
	 * that stays stale with nothing saying so.
	 *
	 * `invalidates` is the flow list's contents with whitespace
	 * removed, "a,b,c"; an explicit `[]` sets invalidates_set with an
	 * empty list -- a change no read shows, such as a reboot, says so
	 * rather than omitting the key.
	 */
	char read_kind[12];
	int sample_period;
	char invalidates[APIGEN_INVALIDATES_MAX];
	int invalidates_set;
	char volatile_fields[APIGEN_EXPOSE_MAX];
	/*
	 * ADR-0339: a VIEW joined at read time from other reads (the
	 * pipeline joins packages, images, the ESP, deployments, containers
	 * and the source catalogue). Announcing any of these announces the
	 * view too, so the view is declared once here rather than added to
	 * every change and every daemon site that touches one of its inputs.
	 */
	char composed_of[APIGEN_INVALIDATES_MAX];
};

/*
 * components/parameters entries, so a "- $ref:" in an operation's
 * parameter list can be resolved to the real parameter's name and
 * location. Read in their own pass because components: sits AFTER
 * paths: in the spec and the paths reader deliberately stops at the
 * first column-0 key that follows.
 */
struct comp_param {
	char comp[APIGEN_ID_MAX];      /* the components/parameters key */
	char name[APIGEN_QNAME_MAX];   /* its own "name:" */
	int is_query;                  /* its "in:" is query */
	/* #592: its "in:" is path, and the reader is inside its `schema:`.
	 * The field itself is g_comp_param_field[], beside struct
	 * schema_field, which is declared further down. */
	int is_path;
	int in_schema;
};

static struct comp_param g_comp_params[APIGEN_MAX_COMP_PARAMS];
static int g_comp_param_count;

static struct api_op g_ops[APIGEN_MAX_OPS];
static int g_op_count;

/* Every diagnostic names the file and line. A refusal an operator cannot
 * locate is barely better than a silent skip. */
static void die_at(const char *spec, int line, const char *fmt, ...)
{
	va_list ap;

	fprintf(stderr, "apigen: %s:%d: ", spec, line);
	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fprintf(stderr, "\n");
	exit(1);
}

static int indent_of(const char *s)
{
	int n = 0;

	while (s[n] == ' ')
		n++;
	return n;
}

/* A line that is blank or comment-only carries no structure. */
static int is_ignorable(const char *s)
{
	int i = indent_of(s);

	return s[i] == '\0' || s[i] == '\n' || s[i] == '#';
}

/* Blank, as distinct from ignorable: a `#` line is a comment and a
 * blank line inside a folded block is a paragraph break, so the two
 * cannot share one test. */
static int is_blank(const char *s)
{
	int i = indent_of(s);

	return s[i] == '\0' || s[i] == '\n';
}

static int is_http_method(const char *w)
{
	static const char *const m[] = { "get", "put", "post", "delete",
	                                 "patch", "head", "options", NULL };
	int i;

	for (i = 0; m[i] != NULL; i++)
		if (strcmp(w, m[i]) == 0)
			return 1;
	return 0;
}

/* Copies the "key" out of "key: value" / "key:" at a known indent.
 * Returns 0 when the line is not a mapping key at all. */
static int key_at(const char *line, int want_indent, char *out, size_t out_size)
{
	int i = indent_of(line);
	size_t n = 0;

	if (i != want_indent)
		return 0;
	while (line[i] != '\0' && line[i] != ':' && line[i] != '\n') {
		if (n + 1 >= out_size)
			return 0;
		out[n++] = line[i++];
	}
	if (line[i] != ':')
		return 0;
	out[n] = '\0';
	return 1;
}

static const char *value_of(const char *line)
{
	const char *c = strchr(line, ':');

	if (c == NULL)
		return "";
	c++;
	while (*c == ' ')
		c++;
	return c;
}

static void strip_eol(char *s)
{
	size_t n = strlen(s);

	while (n > 0 && (s[n - 1] == '\n' || s[n - 1] == '\r' || s[n - 1] == ' '))
		s[--n] = '\0';
}

/*
 * ADR-0339: a one-line YAML flow list, `[a, b, c]`, into "a,b,c" with
 * its whitespace removed. Anything that is not exactly one bracketed
 * line is refused rather than read as far as it goes, and so is a list
 * too long for `out` -- a truncated invalidation list would silently
 * announce less than the contract says.
 */
static void flow_list_compact(char *out, size_t out_size, const char *value, const char *spec,
                              int lineno, const char *key)
{
	char v[4096];
	size_t len;
	size_t n = 0;
	const char *r;

	snprintf(v, sizeof(v), "%s", value);
	strip_eol(v);
	len = strlen(v);
	if (len < 2 || v[0] != '[' || v[len - 1] != ']')
		die_at(spec, lineno, "%s takes a one-line flow list, [a, b], not \"%s\"", key, v);
	for (r = v + 1; r < v + len - 1; r++) {
		if (*r == ' ' || *r == '\t')
			continue;
		if (*r == '[' || *r == ']')
			die_at(spec, lineno, "%s takes a flat list of names, not a nested one", key);
		if (n + 1 >= out_size)
			die_at(spec, lineno, "%s is longer than apigen can hold (%zu bytes) -- raise the "
			                     "limit rather than truncating it",
			       key, out_size - 1);
		out[n++] = *r;
	}
	out[n] = '\0';
	if (n > 0 && (out[0] == ',' || out[n - 1] == ',' || strstr(out, ",,") != NULL))
		die_at(spec, lineno, "%s has an empty entry", key);
}

static int bracket_depth(const char *s)
{
	int d = 0;

	for (; *s != '\0'; s++) {
		if (*s == '[')
			d++;
		else if (*s == ']')
			d--;
	}
	return d;
}

static int ends_with_colon(const char *s)
{
	size_t n = strlen(s);

	while (n > 0 && (s[n - 1] == '\n' || s[n - 1] == '\r' || s[n - 1] == ' ' ||
	                 s[n - 1] == '\t'))
		n--;
	return n > 0 && s[n - 1] == ':';
}

/*
 * ONE LOGICAL LINE OF THE SPEC -- every reader in this tool takes its
 * lines from here (#602).
 *
 * YAML's flow collections may span physical lines, and this tool is a
 * line-oriented scanner by design (ADR-0218), so a list written across
 * lines reads as a list that silently ENDS EARLY. Measured against
 * docs/api/openapi.yaml on 2026-10-10 -- SIX of them, in three shapes
 * (every line's bracket balance counted, both directions, so six is the
 * whole population and not a sample):
 *
 *     enum: [discover, resolve, ...,            7 of 15 values
 *            install, publish, ...]                 SourceCatalogueEntry.stage
 *
 *     required: [name, dev_path, ...,           8 of 17 names
 *                used_bytes, ...]                   StorageDevice
 *
 *     required:                                 the key reads as EMPTY
 *       [user_jiffies, nice_jiffies, ...]           SystemStats.cpu, .memory
 *
 * TWO of the six were at positions a reader here actually reads, and
 * both were wrong in the generated artefacts: the stage select offered
 * 7 of its 15 values, and StorageDevice declared 8 of its 17 required
 * names -- which `api_shapes.h` hands to the contract-vs-daemon gate,
 * so nine fields went unchecked in every response carrying one. Fixed
 * and measured after: 15 options, 17 required, `parent_disk` among
 * them. The other four sit deeper than any reader looks (an enum at
 * indent 26, a response's array-item `required` at 22, and the two
 * nested `required:` keys at 10, where only property-detail keys are
 * read) -- so joining them changes no output today and removes the trap
 * for when one of those depths gains a reader.
 *
 * The third shape is the one no refusal could ever catch, which is why
 * the fix is a reader rather than a check: nothing on the key's own
 * line is unbalanced, so the key simply reads as having no value at
 * all.
 *
 * So a flow list arrives here joined with single spaces whichever way
 * it was written. Two properties worth stating because they are what
 * keep this honest: the join counts brackets and is NOT string-aware,
 * which is sound for this contract (no line in it carries an unbalanced
 * bracket inside a string -- counted, both directions), and it is
 * BOUNDED -- an unclosed list is a refusal naming the line, never a
 * reader that swallows the rest of the file.
 *
 * `lineno` is owned here and counts physical lines, so it still names
 * the line an operator can go and look at.
 */
#define APIGEN_MAX_FLOW_LINES 8

static char *read_spec_line(char *buf, size_t cap, FILE *f, const char *spec, int *lineno)
{
	int joins;

	if (fgets(buf, (int)cap, f) == NULL)
		return NULL;
	if (lineno != NULL)
		(*lineno)++;

	for (joins = 0; joins <= APIGEN_MAX_FLOW_LINES; joins++) {
		char next[1024];
		const char *p;
		long pos;
		size_t len;
		int depth = bracket_depth(buf);

		if (depth <= 0 && !ends_with_colon(buf))
			return buf;
		if (joins == APIGEN_MAX_FLOW_LINES)
			die_at(spec, lineno != NULL ? *lineno : 0,
			       "flow list is still open after %d lines", APIGEN_MAX_FLOW_LINES);

		pos = ftell(f);
		if (fgets(next, sizeof(next), f) == NULL) {
			if (depth > 0)
				die_at(spec, lineno != NULL ? *lineno : 0,
				       "flow list is not closed before the end of the file");
			return buf;
		}
		p = next;
		while (*p == ' ' || *p == '\t')
			p++;
		/* A key with no value on its own line is only continued when
		 * the next line opens a flow list -- which in YAML is that
		 * key's value. Anything else is an ordinary nested block, and
		 * the line goes back for the caller to read as itself. */
		if (depth <= 0 && *p != '[') {
			if (pos >= 0)
				fseek(f, pos, SEEK_SET);
			return buf;
		}
		strip_eol(buf);
		len = strlen(buf);
		if (len + 1 + strlen(p) + 1 >= cap)
			die_at(spec, lineno != NULL ? *lineno : 0,
			       "flow list is longer than this reader's %d-byte line",
			       (int)cap);
		buf[len] = ' ';
		snprintf(buf + len + 1, cap - len - 1, "%s", p);
		if (lineno != NULL)
			(*lineno)++;
	}
	return buf;
}


/*
 * Emits build/generated/api_routes.h: forward declarations of every
 * op_<operationId> function plus the route table itself, in the shape
 * daemon/include/apiroute.h defines.
 *
 * The table and the op declarations are `static`, so this header is
 * included by exactly one translation unit (daemon/src/main.c). That
 * is a deliberate strengthening of ADR-0218's "link error" property
 * into a COMPILE error: a static function that is declared and
 * referenced (by the table initializer) but never defined fails the
 * build of main.c itself, naming the missing op -- no link step
 * needed, no way to satisfy it from anywhere else.
 *
 * A {param} segment becomes NULL in segs[]; op functions receive the
 * extracted values via ctx->p[0]/p[1] in spec order.
 */
/*
 * Reads components/parameters into g_comp_params (#282).
 *
 * Deliberately its own scan of the file rather than a branch inside the
 * paths reader: that reader breaks out at the first column-0 key after
 * paths:, which is exactly where components: begins, and widening it to
 * stay resident would make it responsible for a second grammar. Two
 * small passes over a file this tool already reads once are cheaper
 * than one reader that has to know where it is.
 */
static void comp_param_field_reset(int cur);
static void comp_param_field_line(int cur, int ind, const char *text, const char *spec,
                                  int lineno);

static void load_component_params(const char *spec)
{
	FILE *f = fopen(spec, "r");
	char line[4096];
	int in_components = 0, in_params = 0, cur = -1;
	int lineno = 0;

	if (f == NULL)
		return;
	while (read_spec_line(line, sizeof(line), f, spec, &lineno) != NULL) {
		char key[APIGEN_PATH_MAX];
		int ind;

		if (is_ignorable(line))
			continue;
		ind = indent_of(line);
		if (ind == 0) {
			in_components = key_at(line, 0, key, sizeof(key)) &&
			                strcmp(key, "components") == 0;
			in_params = 0;
			cur = -1;
			continue;
		}
		if (!in_components)
			continue;
		if (ind == 2) {
			in_params = key_at(line, 2, key, sizeof(key)) &&
			            strcmp(key, "parameters") == 0;
			cur = -1;
			continue;
		}
		if (!in_params)
			continue;
		if (ind == 4) {
			if (!key_at(line, 4, key, sizeof(key)))
				continue;
			if (g_comp_param_count >= APIGEN_MAX_COMP_PARAMS) {
				cur = -1;
				continue;
			}
			cur = g_comp_param_count++;
			memset(&g_comp_params[cur], 0, sizeof(g_comp_params[cur]));
			snprintf(g_comp_params[cur].comp, sizeof(g_comp_params[cur].comp), "%s", key);
			comp_param_field_reset(cur);
			continue;
		}
		if (ind == 6 && cur >= 0 && key_at(line, 6, key, sizeof(key))) {
			char v[APIGEN_QNAME_MAX];

			snprintf(v, sizeof(v), "%s", value_of(line));
			strip_eol(v);
			if (strcmp(key, "name") == 0)
				snprintf(g_comp_params[cur].name, sizeof(g_comp_params[cur].name), "%s", v);
			else if (strcmp(key, "in") == 0 && strcmp(v, "query") == 0)
				g_comp_params[cur].is_query = 1;
		}
		/* #592: and the same keys, with its schema's at 8, as a field. */
		if ((ind == 6 || ind == 8) && cur >= 0)
			comp_param_field_line(cur, ind, line + ind, spec, lineno);
	}
	fclose(f);
}

/*
 * ADR-0317 (#539): the closed permission vocabulary, read from the
 * spec's own top-level `x-cix-permissions:` list -- the contract
 * declares both the words and which operation needs which, so there
 * is no second copy of the list anywhere to drift from it.
 *
 * A word is `public`, `authenticated`, or `<area>:<verb>` in lowercase
 * letters and hyphens. An empty list, a malformed word or a duplicate
 * is a build failure: every operation's annotation is checked against
 * this, so a sloppy vocabulary would make that check meaningless.
 */
static char g_perms[APIGEN_MAX_PERMS][APIGEN_PERM_MAX];
static int g_perm_count;

static int perm_word_is_valid(const char *w)
{
	const char *colon = strchr(w, ':');
	const char *p;

	if (strcmp(w, "public") == 0 || strcmp(w, "authenticated") == 0)
		return 1;
	if (colon == NULL || colon == w || colon[1] == '\0' || strchr(colon + 1, ':') != NULL)
		return 0;
	for (p = w; *p != '\0'; p++) {
		if (p == colon)
			continue;
		if (!((*p >= 'a' && *p <= 'z') || *p == '-'))
			return 0;
	}
	return 1;
}

/*
 * components/schemas, reduced to the one question #575 asks: which keys
 * does a response of this shape PROMISE?
 *
 * Its own pass, for the same reason load_component_params() has one --
 * components: sits after paths: and the paths reader stops at the first
 * column-0 key that follows.
 *
 * Reads a narrow, named subset and is silent about the rest, which is a
 * different posture from the route reader directly above and worth
 * saying why. A route this tool fails to read is UNROUTABLE, so
 * refusing an unrecognised construct is the only safe answer. A schema
 * it fails to read costs an assertion, not a route -- and the schema
 * grammar really does carry allOf, oneOf, nested objects and
 * discriminators that this tool has no business modelling. So it takes
 * `required: [...]` and array properties, leaves everything else, and
 * the consuming test reports how many operations it could gate. An
 * honest number beats a tool pretending to understand OpenAPI.
 */
/*
 * One property of a component schema (ADR-0338, #594).
 *
 * The names and the required list were already read, for the
 * self-consistency check. What was missing is everything a renderer
 * needs in order to draw the field rather than have a person draw it:
 * its type, its enum, and the constraints the daemon already
 * validates. Measured on 2026-10-10, the spec carries 174 of those
 * constraints -- 9 pattern, 48 minimum, 32 maximum, 5 maxLength, 14
 * format, 66 default -- and the dashboard knew none of them, so every
 * one reached the operator as a round-trip 400.
 *
 * `description` is deliberately NOT here yet: in this spec it is
 * almost always a folded block (`description: >` plus continuation
 * lines), which is the one piece of this needing new parser state, so
 * it is its own change rather than a risk bundled into this one.
 */
struct schema_field {
	char name[APIGEN_QNAME_MAX];
	char type[APIGEN_TYPE_MAX];       /* string, integer, boolean, array, object */
	char items[APIGEN_TYPE_MAX];      /* an array's item type, when scalar */
	char format[APIGEN_FORMAT_MAX];
	char pattern[APIGEN_PATTERN_MAX];
	char enum_list[APIGEN_ENUM_MAX];  /* the inline list, verbatim */
	char minimum[APIGEN_NUMLIT_MAX];
	char maximum[APIGEN_NUMLIT_MAX];
	char max_length[APIGEN_NUMLIT_MAX];
	char default_lit[APIGEN_NUMLIT_MAX];
	int read_only;
	/* ADR-0422: a secret -- `format: password`, or `x-cix-secret: true`
	 * for a structured value no string format can mark. cixctl takes
	 * it only from @PATH or stdin, never as a literal. */
	int secret;
	/*
	 * `x-cix-ui` -- the control the contract ASKS for, where the one
	 * derived from type and format is genuinely wrong (ADR-0338).
	 *
	 * Empty for all but a handful of fields, and it has to be: the
	 * whole point of the generated form is that the contract's own
	 * facts decide the control, so every value here is a place where
	 * the derivation had nothing to work from. JSON Schema says
	 * nothing about a string being one line or twenty, and a recipe
	 * body is twenty.
	 */
	char ui[APIGEN_TYPE_MAX];
	/*
	 * #592: the named schema this field holds -- an object written as a
	 * `$ref`, or an array whose items are one (directly, or as the one
	 * `$ref` member of a `oneOf`). A form renders that schema's fields
	 * as a group, or as a repeated row, rather than as a JSON box.
	 */
	char of[APIGEN_ID_MAX];
	/*
	 * `title` -- JSON Schema's own short name for the property, and
	 * the operator's LABEL (#596, the Generated and Primitives boards
	 * of the owner's UI canvas).
	 *
	 * Without it a label is derived from the key, which produces "Sn",
	 * "Ip", "Uidnumber" and "Givenname" -- the dashboard speaking its
	 * own schema's vocabulary at a person, which is exactly what
	 * web-ux-guidelines' fifth principle forbids. The Primitives board
	 * says where the fix belongs in one line: *"A label that needs to
	 * differ goes in the contract, not in app.js."*
	 *
	 * A STANDARD keyword rather than an `x-cix-` extension, because
	 * JSON Schema already has exactly this concept and every other
	 * reader of this contract gets it for free.
	 */
	char title[APIGEN_LABEL_MAX];
	/*
	 * `type: [string, "null"]` -- a nullable type, which this contract
	 * writes 30 times, 15 of them at property depth. A scalar reader
	 * truncated that to `[string, ` at APIGEN_TYPE_MAX and emitted it
	 * into api.js verbatim, so a renderer dispatching on type had 15
	 * fields of an unknown one, and `prop_is_array` missed the single
	 * `[array, "null"]` entirely. The member that is not "null"
	 * becomes the type and this records the rest of the fact.
	 */
	int nullable;
	/*
	 * The field's own `description`, as an offset into g_desc_arena, or
	 * -1. An offset rather than a buffer because of arithmetic: 512
	 * schemas x 48 fields is 24,576 slots, and the longest description
	 * in this contract is 2,064 characters, so a per-field buffer would
	 * be 63 MB of BSS to hold 189 KB of text.
	 */
	int desc;
};

struct comp_schema {
	char comp[APIGEN_ID_MAX];
	char required[APIGEN_MAX_REQUIRED][APIGEN_QNAME_MAX];
	int n_required;
	/* ADR-0338: the fields, in schema order. `required` above stays
	 * the authority on which are mandatory; it is resolved against
	 * these names at emit time, because `required:` may appear either
	 * side of `properties:` and both orders occur in this spec. */
	struct schema_field field[APIGEN_MAX_FIELDS];
	int n_field;
	int line;                  /* where the schema key is, for a refusal */
	/* Its property names as ",a,b,c," -- see api_op.resp_props. */
	char props[2048];
	/*
	 * A property that is an array whose items name another schema, and
	 * that schema's key -- ONE level deep.
	 *
	 * One level because that is where the half of cix#574 that an
	 * operator actually saw lived: `SourceCatalogue.packages[]` holds
	 * `SourceCatalogueEntry`, whose `stage`/`status` were the blank
	 * columns. A general recursive walk would need the rest of the
	 * grammar this pass just declined to model.
	 */
	struct {
		char prop[APIGEN_QNAME_MAX];
		char items[APIGEN_ID_MAX];
	} arr[APIGEN_MAX_ARRAY_PROPS];
	int n_arr;
	/*
	 * `allOf: [ {$ref: X}, {type: object, properties: ...} ]` -- the one
	 * composition this contract uses, eight times, always in exactly
	 * that shape. `allof_ref` is X; resolve_allof() puts X's fields,
	 * required names, properties and array props IN FRONT of this
	 * schema's own once every schema has been read.
	 */
	int allof;
	char allof_ref[APIGEN_ID_MAX];
};

static struct comp_schema g_comp_schemas[APIGEN_MAX_COMP_SCHEMAS];
static int g_comp_schema_count;

/*
 * THE DESCRIPTION ARENA (ADR-0338, #594).
 *
 * Every field description in one buffer, each field holding an offset.
 * Sized from the contract rather than guessed -- measured against
 * docs/api/openapi.yaml on 2026-10-10, counting only descriptions at
 * property depth: 1,023 written as a single-line scalar totalling
 * 46,056 bytes, and 427 written as a folded `>` block totalling 141,609
 * bytes once joined, longest 2,064. That is ~189 KB including
 * terminators, so 256 KiB leaves about a third spare and a full arena is
 * a refusal naming the field rather than a description that stops
 * mid-sentence.
 *
 * NOT ONE of the 427 uses `|`, and not one carries a line indented
 * deeper than its first -- both counted, in the same pass -- so there is
 * no literal-newline case and no nested list case to model. What there
 * IS: 128 blank lines inside those blocks, which YAML `>` folds to a
 * paragraph break rather than a space. They are kept as "\n\n", because
 * flattening them would be a choice about display made in the wrong
 * place; a form hint can clamp, a detail view can honour them.
 */
#define APIGEN_DESC_ARENA (256 * 1024)

static char g_desc_arena[APIGEN_DESC_ARENA];
static int g_desc_used;

/* Starts a description, returning its offset. */
static int desc_begin(void)
{
	int off = g_desc_used;

	g_desc_arena[off] = '\0';
	return off;
}

/*
 * Appends to the description at `off`, which must be the most recent
 * one begun. `sep` goes between what is already there and `text`.
 */
static void desc_append(const char *spec, int lineno, int off, const char *sep,
                        const char *text)
{
	size_t have = strlen(g_desc_arena + off);
	size_t add = (have > 0 ? strlen(sep) : 0) + strlen(text);

	if ((size_t)off + have + add + 1 >= APIGEN_DESC_ARENA)
		die_at(spec, lineno,
		       "the %d KiB description arena is full -- raise APIGEN_DESC_ARENA",
		       APIGEN_DESC_ARENA / 1024);
	if (have > 0)
		strcpy(g_desc_arena + off + have, sep);
	strcpy(g_desc_arena + off + have + (have > 0 ? strlen(sep) : 0), text);
	g_desc_used = off + (int)strlen(g_desc_arena + off) + 1;
}

/* The last path segment of a "#/components/schemas/Name" reference. */
static void ref_tail(const char *text, char *out, size_t out_size)
{
	const char *q = strchr(text, '#');
	size_t n = 0;

	out[0] = '\0';
	if (q == NULL)
		return;
	q = strrchr(q, '/');
	if (q == NULL)
		return;
	q++;
	while (*q != '\0' && *q != '"' && *q != '\'' && *q != ' ' && *q != '\r' && *q != '\n' &&
	       n + 1 < out_size)
		out[n++] = *q++;
	out[n] = '\0';
}

/*
 * ONE PARAMETER'S OWN KEYS, AS A FIELD (#592).
 *
 * A path parameter is part of a request exactly as a body field is:
 * `PUT /v1/system/sysctl/{key}` cannot be sent without a key, and an
 * operator setting a sysctl has to type one. Until this was read the
 * route table took only each parameter's NAME, so the dashboard knew
 * the key existed and nothing about it -- which is why every create
 * form whose key lives in its URL was hand-built (four of the ten left
 * on 2026-10-17: Set Sysctl, Load Module, Configure Module, DHCP Range).
 *
 * `pb` is the indent of the parameter's own keys: 10 for one written
 * under an operation (its first key shares the `- ` line at 8), 6 for a
 * components/parameters entry. The keys of its `schema:` sit at pb+2
 * and are the keywords a property carries, read into the same struct,
 * so a renderer cannot tell a path field from a body field -- which is
 * the point.
 *
 * `*where` says what the lines at pb+2 belong to, because two
 * different things sit there: the keywords of `schema:` (1), and the
 * continuation lines of a folded `description: >` (2), which are prose
 * and must never be read as keywords. Blank lines never reach here
 * (is_ignorable() drops them first), so a folded description's
 * paragraphs join with a space -- harmless for a hint, which is its
 * first sentence.
 */
static void param_field_key(struct schema_field *fl, int *where, int *is_path, int ind,
                            int pb, const char *text, const char *spec, int lineno)
{
	char k[APIGEN_QNAME_MAX];
	char v[1024];
	const char *colon = strchr(text, ':');
	size_t kl;

	if (ind == pb + 2 && *where == 2) {
		snprintf(v, sizeof(v), "%s", text);
		strip_eol(v);
		desc_append(spec, lineno, fl->desc, " ", v);
		return;
	}
	if (colon == NULL)
		return;
	kl = (size_t)(colon - text);
	if (kl == 0 || kl + 1 >= sizeof(k))
		return;
	memcpy(k, text, kl);
	k[kl] = '\0';
	snprintf(v, sizeof(v), "%s", value_of(colon));
	strip_eol(v);

	if (ind == pb) {
		*where = strcmp(k, "schema") == 0 ? 1 : 0;
		if (strcmp(k, "name") == 0)
			snprintf(fl->name, sizeof(fl->name), "%s", v);
		else if (strcmp(k, "in") == 0)
			*is_path = strcmp(v, "path") == 0;
		else if (strcmp(k, "description") == 0) {
			fl->desc = desc_begin();
			/* Reserve its terminator now, as schema_body_line() does,
			 * so an empty block cannot share an offset with the next
			 * description begun. */
			if (strcmp(v, ">") == 0 || strcmp(v, ">-") == 0) {
				*where = 2;
				g_desc_used = fl->desc + 1;
			} else
				desc_append(spec, lineno, fl->desc, "", v);
		}
		return;
	}
	if (ind != pb + 2 || *where != 1)
		return;
	if (strcmp(k, "type") == 0)
		snprintf(fl->type, sizeof(fl->type), "%s", v);
	else if (strcmp(k, "format") == 0)
		snprintf(fl->format, sizeof(fl->format), "%s", v);
	else if (strcmp(k, "pattern") == 0)
		snprintf(fl->pattern, sizeof(fl->pattern), "%s", v);
	else if (strcmp(k, "enum") == 0)
		snprintf(fl->enum_list, sizeof(fl->enum_list), "%s", v);
	else if (strcmp(k, "minimum") == 0)
		snprintf(fl->minimum, sizeof(fl->minimum), "%s", v);
	else if (strcmp(k, "maximum") == 0)
		snprintf(fl->maximum, sizeof(fl->maximum), "%s", v);
	else if (strcmp(k, "maxLength") == 0)
		snprintf(fl->max_length, sizeof(fl->max_length), "%s", v);
	else if (strcmp(k, "title") == 0) {
		if (strlen(v) >= APIGEN_LABEL_MAX)
			die_at(spec, lineno,
			       "title \"%s\" is %d characters; a label is a few words "
			       "and the explanation belongs in description", v, (int)strlen(v));
		snprintf(fl->title, sizeof(fl->title), "%s", v);
	}
}

/*
 * Where those fields are kept: one per components/parameters entry,
 * and per operation the path parameters it declares, in declaration
 * order -- which the emitter checks against the path template's own.
 * Four is twice the most any operation has (measured 2026-10-17).
 */
#define APIGEN_MAX_PATH_PARAMS 4

static struct schema_field g_comp_param_field[APIGEN_MAX_COMP_PARAMS];
static struct schema_field g_path_field[APIGEN_MAX_OPS][APIGEN_MAX_PATH_PARAMS];
static int g_n_path_field[APIGEN_MAX_OPS];

static void comp_param_field_reset(int cur)
{
	memset(&g_comp_param_field[cur], 0, sizeof(g_comp_param_field[cur]));
	g_comp_param_field[cur].desc = -1;
}

static void comp_param_field_line(int cur, int ind, const char *text, const char *spec,
                                  int lineno)
{
	param_field_key(&g_comp_param_field[cur], &g_comp_params[cur].in_schema,
	                &g_comp_params[cur].is_path, ind, 6, text, spec, lineno);
}

/* One more declared path parameter of operation `op`. */
static void op_add_path_field(int op, const struct schema_field *fl, const char *spec,
                              int lineno)
{
	if (fl->name[0] == '\0')
		return;
	if (g_n_path_field[op] >= APIGEN_MAX_PATH_PARAMS)
		die_at(spec, lineno, "more than %d path parameters on one operation",
		       APIGEN_MAX_PATH_PARAMS);
	g_path_field[op][g_n_path_field[op]++] = *fl;
}

/*
 * `required: [a, b, c]` into out[], returning the number of names the
 * list CONTAINS -- which may exceed `max`, since only the first `max`
 * are written and dropping the rest silently is the caller's refusal to
 * make rather than this reader's to hide.
 *
 * The flow form is the only one the spec uses -- 131 of them, and zero
 * block lists (measured 2026-10-07). This comment used to add that a
 * block list "would read as zero entries here, which costs assertions
 * rather than correctness", and the second half was wrong (#602): a
 * flow list may SPAN LINES, four do, and one of those is StorageDevice,
 * whose 17 required names read as 8 -- which is not an assertion, it is
 * `api_shapes.h` telling the contract-vs-daemon gate to check nine
 * fewer fields than the contract declares. read_spec_line() joins every
 * such list now, before this function ever sees the value.
 */
static int parse_inline_list(const char *v, char out[][APIGEN_QNAME_MAX], int max)
{
	const char *c = v;
	int n = 0;

	while (*c == ' ')
		c++;
	if (*c != '[')
		return 0;
	c++;
	while (*c != '\0' && *c != ']') {
		char item[APIGEN_QNAME_MAX];
		size_t k = 0;

		while (*c == ' ' || *c == ',')
			c++;
		while (*c != '\0' && *c != ',' && *c != ']' && *c != ' ' &&
		       k + 1 < (size_t)APIGEN_QNAME_MAX)
			item[k++] = *c++;
		item[k] = '\0';
		if (k > 0) {
			if (n < max)
				snprintf(out[n], APIGEN_QNAME_MAX, "%s", item);
			n++;
		}
		while (*c != '\0' && *c != ',' && *c != ']')
			c++;
	}
	return n;
}

/*
 * An inline enum list, which is NOT what parse_inline_list() reads
 * (ADR-0338, #594).
 *
 * That function was written for `required: [a, b, c]` -- bare
 * identifiers -- and terminates an item at a SPACE. Reusing it for
 * `enum` was reusing it outside its contract, and this spec contains
 * both forms that break it:
 *
 *     enum: [now, on next start]      -> items "now", "on"
 *     enum: [now, "on next start"]    -> items "now", "\"on"
 *
 * The first truncates silently, so a select would offer "on" for a
 * value the daemon has never accepted. The second ends an item on a
 * lone double quote, which the JS writer then escapes into an
 * unterminated string -- measured by probe-apigen@1-1, where it
 * swallowed the remaining 974 lines of api.js and test_web_syntax
 * refused the file with `expecting '}'`.
 *
 * So: split on commas only, trim the ends, and drop one matching pair
 * of surrounding quotes. parse_inline_list() is left exactly as it is,
 * because `required:` depends on its behaviour and widening a shared
 * reader to fix a second caller is how the first one breaks.
 *
 * Returns the number of values the list CONTAINS, which may exceed
 * `max` -- only the first `max` are written -- or -1 if any one value
 * is too long for an item. Both are the caller's refusal to make, with
 * the field's name, rather than a quiet truncation here.
 */
static int parse_enum_list(const char *v, char out[][APIGEN_ENUM_ITEM_MAX], int max)
{
	const char *c = v;
	int n = 0;

	while (*c == ' ')
		c++;
	if (*c != '[')
		return 0;
	c++;
	while (*c != '\0' && *c != ']') {
		const char *start;
		const char *end;
		size_t len;

		while (*c == ' ')
			c++;
		start = c;
		while (*c != '\0' && *c != ',' && *c != ']')
			c++;
		end = c;
		while (end > start && end[-1] == ' ')
			end--;
		len = (size_t)(end - start);
		if (len >= 2 && ((start[0] == '"' && end[-1] == '"') ||
		                 (start[0] == '\'' && end[-1] == '\''))) {
			start++;
			len -= 2;
		}
		if (len > 0) {
			if (len >= APIGEN_ENUM_ITEM_MAX)
				return -1;
			if (n < max) {
				memcpy(out[n], start, len);
				out[n][len] = '\0';
			}
			n++;
		}
		if (*c == ',')
			c++;
	}
	return n;
}

/*
 * ONE SCHEMA BODY, AT ANY DEPTH (#603).
 *
 * A JSON Schema object looks the same wherever it is written: a
 * `required` flow list, a `properties` map, each property a key with
 * its own detail keys beneath it, and an array property's `items` one
 * level deeper again. The only thing that differs between a schema
 * under `components/schemas` and a request body written inline in a
 * path item is the COLUMN it starts at -- a property name sits at 8 in
 * the first and at 16 in the second.
 *
 * So this takes the base indent and reads either. The alternative was a
 * second reader for the inline depths, and #602 is the concrete
 * argument against it rather than the maxims' abstract one: six flow
 * lists in this contract were being read correctly at one depth and
 * wrongly at another, by code that had no single place to be fixed.
 */
struct schema_reader {
	int base;    /* the indent a property NAME sits at */
	int schema;  /* index into g_comp_schemas */
	int in_props;
	char prop[APIGEN_QNAME_MAX];
	int prop_is_array;
	/* #592: the current property opened `additionalProperties:` as a
	 * block, so the `type:` below it is the type of the map's VALUES. */
	int prop_is_map;
	/* #592: the current array property's `items:` opened a `oneOf`,
	 * whose `- $ref:` member names the schema of its rows. */
	int items_oneof;
	/*
	 * Inside a folded `description: >`: the indent its key sat at, the
	 * arena offset being built, and whether a blank line is owed as a
	 * paragraph break. -1 when not in one.
	 */
	int desc_ind;
	int desc_off;
	int desc_para;
};

static void schema_reader_init(struct schema_reader *r, int base, int schema)
{
	memset(r, 0, sizeof(*r));
	r->base = base;
	r->schema = schema;
	r->desc_ind = -1;
	r->desc_off = -1;
}

/*
 * A folded description's own lines, consumed BEFORE anything dispatches
 * on indentation -- including before is_ignorable(), because a blank
 * line inside a `>` block is a paragraph break and not noise, and 128
 * of them exist in this contract. Returns 1 if the line was part of a
 * description.
 *
 * That ordering is the whole point: continuation lines sit at base+2
 * and deeper, which are depths this reader also reads KEYS at, and the
 * prose really does contain lines like `Default: 30 seconds`.
 * Dispatching first would read a sentence as a field attribute.
 */
static int schema_desc_line(struct schema_reader *r, const char *spec, int lineno,
                            const char *line)
{
	int ind;

	if (r->desc_ind < 0)
		return 0;
	if (is_blank(line)) {
		r->desc_para = 1;
		return 1;
	}
	ind = indent_of(line);
	if (ind > r->desc_ind) {
		char text[1024];

		snprintf(text, sizeof(text), "%s", line + ind);
		strip_eol(text);
		desc_append(spec, lineno, r->desc_off, r->desc_para ? "\n\n" : " ", text);
		r->desc_para = 0;
		return 1;
	}
	r->desc_ind = -1;
	r->desc_off = -1;
	r->desc_para = 0;
	return 0;
}

/*
 * One line of a schema body. Returns 1 if it was consumed.
 *
 * `schema_desc_line()` must have been given the line first; this
 * function dispatches on indentation and would read a description's
 * prose as keys.
 */
static int schema_body_line(struct schema_reader *r, const char *spec, int lineno,
                            const char *line, int ind)
{
	struct comp_schema *s = &g_comp_schemas[r->schema];
	char key[APIGEN_PATH_MAX];

	if (ind == r->base - 2 && key_at(line, r->base - 2, key, sizeof(key))) {
		r->in_props = strcmp(key, "properties") == 0;
		r->prop[0] = '\0';
		if (strcmp(key, "required") == 0) {
			char v[1024];

			snprintf(v, sizeof(v), "%s", value_of(line));
			strip_eol(v);
			s->n_required = parse_inline_list(v, s->required, APIGEN_MAX_REQUIRED);
			if (s->n_required > APIGEN_MAX_REQUIRED)
				die_at(spec, lineno, "%s lists %d required names, apigen caps at %d",
				       s->comp, s->n_required, APIGEN_MAX_REQUIRED);
		}
		return 1;
	}
	if (!r->in_props)
		return 1;
	if (ind == r->base) {
		r->prop_is_array = 0;
		r->prop_is_map = 0;
		r->items_oneof = 0;
		if (!key_at(line, r->base, r->prop, sizeof(r->prop)))
			r->prop[0] = '\0';
		else {
			size_t used = strlen(s->props);

			/*
			 * A PROPERTY WRITTEN AS A YAML FLOW MAPPING is refused,
			 * not read. `restarts: {type: integer}` is valid YAML,
			 * but this parser reads a property's keys one per line
			 * at base+2, and a flow mapping puts them on the name's
			 * own line where nothing looks -- so the field was
			 * recorded with no type, and every consumer read it as
			 * a string. Measured 2026-10-16: Service's `pid`,
			 * `restarts`, `restart_delay_seconds` and
			 * `stop_timeout_seconds` reached the dashboard as
			 * strings, and `on_exit` and `type` lost their enums,
			 * which a generated form would have rendered as free
			 * text. Refused like every other construct this file
			 * cannot read, because a generator that silently
			 * mis-reads is confidently wrong about its own subject.
			 */
			if (value_of(line)[0] == '{')
				die_at(spec, lineno,
				       "property %s.%s is written as a flow mapping (%s) -- "
				       "write its keys one per line below its name; apigen reads a "
				       "property's type, enum and items from there, so a flow "
				       "mapping is a property with no type",
				       s->comp, r->prop, value_of(line));

			if (used + strlen(r->prop) + 2 >= sizeof(s->props))
				die_at(spec, 0,
				       "schema %s declares more properties than this tool can "
				       "record; raise props rather than let the self-consistency "
				       "check go unsound",
				       s->comp);
			snprintf(s->props + used, sizeof(s->props) - used, "%s,", r->prop);
			/* ADR-0338: and a field record, in schema order, for
			 * the keys read at base+2 below to fill in. */
			if (s->n_field >= APIGEN_MAX_FIELDS)
				die_at(spec, lineno,
				       "schema %s declares more than %d properties; raise "
				       "APIGEN_MAX_FIELDS rather than let the dashboard render "
				       "a form that silently omits one",
				       s->comp, APIGEN_MAX_FIELDS);
			snprintf(s->field[s->n_field].name, sizeof(s->field[0].name), "%s",
			         r->prop);
			s->field[s->n_field].desc = -1;
			s->field[s->n_field].nullable = 0;
			s->n_field++;
		}
		return 1;
	}
	/*
	 * The current property's own keys, at base+2 (ADR-0338).
	 *
	 * All but one are a single-line scalar in this spec. `description`
	 * is the exception and is read in BOTH its forms (#594): 1,023 are
	 * a single-line scalar and 427 open a folded `>` block, whose lines
	 * schema_desc_line() gathers. It is read because it is the one
	 * thing in a schema that is authored MEANING rather than derived
	 * structure, which is exactly what ADR-0338's sixth principle says
	 * a human supplies -- and a human already did, once, in the
	 * contract. The dashboard re-typed 185 of them into `index.html` as
	 * hint paragraphs, which is the duplication this removes.
	 *
	 * An unrecognised key is passed over rather than refused -- unlike
	 * the route table, where a key this tool cannot read would make a
	 * route unroutable, a field detail it cannot read simply renders as
	 * an unconstrained input, which is what the hand-written form did
	 * anyway.
	 */
	if (ind == r->base + 2 && key_at(line, r->base + 2, key, sizeof(key))) {
		struct schema_field *fl =
		    s->n_field > 0 ? &s->field[s->n_field - 1] : NULL;
		char v[APIGEN_ENUM_MAX];

		snprintf(v, sizeof(v), "%s", value_of(line));
		strip_eol(v);

		/* The same refusal one level down: an array's item type is
		 * read from the `type:` line BELOW `items:`, so `items:
		 * {type: string}` records an array of nothing in particular --
		 * which is how Service's `cmd` and `after` lost theirs. */
		if (strcmp(key, "items") == 0 && v[0] == '{')
			die_at(spec, lineno,
			       "property %s.%s writes its items as a flow mapping (%s) -- "
			       "write `items:` with `type:` (or `$ref:`) on the line below",
			       s->comp, r->prop, v);

		if (strcmp(key, "type") == 0) {
			char tname[APIGEN_ENUM_ITEM_MAX] = "";
			int null_ok = 0;

			if (v[0] == '[') {
				char ms[APIGEN_ENUM_ITEMS_MAX][APIGEN_ENUM_ITEM_MAX];
				int nm = parse_enum_list(v, ms, APIGEN_ENUM_ITEMS_MAX);
				int m;

				if (nm < 0 || nm > APIGEN_ENUM_ITEMS_MAX)
					die_at(spec, lineno, "type list is not readable: %s", v);
				for (m = 0; m < nm; m++) {
					if (strcmp(ms[m], "null") == 0)
						null_ok = 1;
					else if (tname[0] == '\0')
						snprintf(tname, sizeof(tname), "%s", ms[m]);
				}
				if (tname[0] == '\0')
					die_at(spec, lineno,
					       "type list names no type other than null: %s", v);
			} else {
				snprintf(tname, sizeof(tname), "%s", v);
			}
			r->prop_is_array = strcmp(tname, "array") == 0;
			if (fl != NULL) {
				snprintf(fl->type, sizeof(fl->type), "%s", tname);
				fl->nullable = null_ok;
			}
			return 1;
		}
		if (fl == NULL)
			return 1;
		/*
		 * #592: `additionalProperties:` opening a block is a MAP, and
		 * its values' type is read into `items` -- the same slot an
		 * array's item type uses, because it is the same fact about a
		 * collection: what each member is. A map of strings
		 * (`modprobe` options, a container's env and sysctls, a
		 * deployment's secrets) is then a KEY=VALUE list to a form
		 * rather than JSON. `additionalProperties: false` on one line
		 * is a closed object and not a map.
		 */
		r->prop_is_map = strcmp(key, "additionalProperties") == 0 && v[0] == '\0';
		/*
		 * #592: a property that IS a named schema. Until this was read
		 * such a property recorded no type at all and was emitted as a
		 * string -- ScheduleWrite.schedule and Pressure.some/full among
		 * them -- which a renderer dispatching on type would have
		 * drawn as a text box.
		 */
		if (strcmp(key, "$ref") == 0) {
			ref_tail(v, fl->of, sizeof(fl->of));
			if (fl->type[0] == '\0')
				snprintf(fl->type, sizeof(fl->type), "object");
			return 1;
		}
		if (strcmp(key, "format") == 0) {
			snprintf(fl->format, sizeof(fl->format), "%s", v);
			if (strcmp(v, "password") == 0)
				fl->secret = 1;
		} else if (strcmp(key, "x-cix-secret") == 0) {
			if (strcmp(v, "true") != 0)
				die_at(spec, lineno, "x-cix-secret is only ever true (ADR-0422)");
			fl->secret = 1;
		} else if (strcmp(key, "pattern") == 0)
			snprintf(fl->pattern, sizeof(fl->pattern), "%s", v);
		else if (strcmp(key, "enum") == 0)
			snprintf(fl->enum_list, sizeof(fl->enum_list), "%s", v);
		else if (strcmp(key, "minimum") == 0)
			snprintf(fl->minimum, sizeof(fl->minimum), "%s", v);
		else if (strcmp(key, "maximum") == 0)
			snprintf(fl->maximum, sizeof(fl->maximum), "%s", v);
		else if (strcmp(key, "maxLength") == 0)
			snprintf(fl->max_length, sizeof(fl->max_length), "%s", v);
		else if (strcmp(key, "default") == 0)
			snprintf(fl->default_lit, sizeof(fl->default_lit), "%s", v);
		else if (strcmp(key, "readOnly") == 0)
			fl->read_only = strcmp(v, "true") == 0;
		/* #592: OpenAPI 3.0's own spelling of a nullable field, beside
		 * the `type: [x, "null"]` form read above. Until this was read,
		 * the three storage-migrate `disk` fields -- where `null` is
		 * "the default placement" and "" is refused -- reached a form
		 * with nothing saying null was a value at all. */
		else if (strcmp(key, "nullable") == 0)
			fl->nullable = fl->nullable || strcmp(v, "true") == 0;
		/*
		 * `x-cix-ui` -- the sanctioned override, and its first real
		 * use (ADR-0338, #596).
		 *
		 * The ADR says that where the generated default is genuinely
		 * wrong the override belongs in the contract and never as a
		 * special case in app.js. Six forms need a TEXTAREA, because
		 * their field is a recipe or a config document rather than a
		 * line of text, and nothing in JSON Schema says "multi-line"
		 * -- so the contract says it.
		 *
		 * A bare scalar naming the control, not a nested object: one
		 * need, one word, and a second key can arrive when something
		 * actually wants one. The alternative was guessing from the
		 * field's NAME, which is the rule this whole design exists to
		 * forbid.
		 */
		else if (strcmp(key, "title") == 0) {
			if (strlen(v) >= APIGEN_LABEL_MAX)
				die_at(spec, lineno,
				       "title \"%s\" is %d characters; a label is a few words "
				       "and the explanation belongs in description", v,
				       (int)strlen(v));
			snprintf(fl->title, sizeof(fl->title), "%s", v);
		} else if (strcmp(key, "x-cix-ui") == 0) {
			/*
			 * A CLOSED SET, refused here. An unknown control name
			 * reaches fieldControl(), which knows one, and falls
			 * through to a plain text input -- a silently wrong
			 * field rather than an error, which is the worst
			 * available outcome and exactly what apigen refusing a
			 * missing x-cix-permission already exists to prevent.
			 * Generation is when a contract typo is cheap.
			 */
			/*
			 * #592 added two: `lines`, an array of strings typed one
			 * per line, for an argv -- a comma list cannot carry
			 * `-o a,b`; and `tristate`, a boolean whose ABSENCE means
			 * a platform default the form cannot know (`userns`), so
			 * an unticked box must not send false. And `bytes`: an
			 * integer that is a size, typed with a unit and sent in
			 * bytes -- JSON Schema has no unit, so nothing else says
			 * that 1073741824 is "1 GiB".
			 */
			if (strcmp(v, "textarea") != 0 && strcmp(v, "lines") != 0 &&
			    strcmp(v, "tristate") != 0 && strcmp(v, "bytes") != 0)
				die_at(spec, lineno,
				       "x-cix-ui: %s names no control the dashboard "
				       "builds; the set is { textarea, lines, tristate, bytes }", v);
			snprintf(fl->ui, sizeof(fl->ui), "%s", v);
		}
		else if (strcmp(key, "description") == 0) {
			/* `>` or `>-` opens a block whose lines
			 * schema_desc_line() gathers; anything else is the
			 * whole description on this line. */
			fl->desc = desc_begin();
			if (strcmp(v, ">") == 0 || strcmp(v, ">-") == 0) {
				r->desc_ind = r->base + 2;
				r->desc_off = fl->desc;
				r->desc_para = 0;
				g_desc_used = fl->desc + 1;
			} else {
				desc_append(spec, lineno, fl->desc, "", v);
			}
		}
		return 1;
	}
	if (ind == r->base + 4 && (r->prop_is_array || r->prop_is_map) && s->n_field > 0 &&
	    key_at(line, r->base + 4, key, sizeof(key)) && strcmp(key, "type") == 0) {
		struct schema_field *fl = &s->field[s->n_field - 1];
		char v[APIGEN_TYPE_MAX];

		snprintf(v, sizeof(v), "%s", value_of(line));
		strip_eol(v);
		snprintf(fl->items, sizeof(fl->items), "%s", v);
		return 1;
	}
	/* items: at base+2, its $ref: at base+4 -- the only nesting this
	 * pass follows, and only for a property it has just seen typed as
	 * an array. */
	if (ind == r->base + 4 && r->prop_is_array &&
	    key_at(line, r->base + 4, key, sizeof(key)) && strcmp(key, "$ref") == 0) {
		char items[APIGEN_ID_MAX];
		int a;

		ref_tail(value_of(line), items, sizeof(items));
		if (items[0] == '\0')
			return 1;
		/* #592: and on the field, so a form draws its rows. */
		if (s->n_field > 0)
			snprintf(s->field[s->n_field - 1].of, sizeof(s->field[0].of), "%s", items);
		r->prop_is_array = 0;
		if (s->n_arr >= APIGEN_MAX_ARRAY_PROPS)
			return 1;
		a = s->n_arr++;
		snprintf(s->arr[a].prop, sizeof(s->arr[a].prop), "%s", r->prop);
		snprintf(s->arr[a].items, sizeof(s->arr[a].items), "%s", items);
		return 1;
	}
	/*
	 * #592: `items: oneOf: [- type: string, - $ref: X]` -- the shape of
	 * `networks` and `devices`, where a bare name is shorthand for the
	 * object. The `$ref` member is the row a form draws, and it sends
	 * the object form, which the daemon takes for both. Two `$ref`
	 * members are refused rather than one picked: which row to draw
	 * would then be a guess.
	 */
	if (ind == r->base + 4 && r->prop_is_array &&
	    key_at(line, r->base + 4, key, sizeof(key)) && strcmp(key, "oneOf") == 0) {
		r->items_oneof = 1;
		return 1;
	}
	if (ind == r->base + 6 && r->items_oneof && s->n_field > 0 &&
	    strncmp(line + ind, "- $ref:", 7) == 0) {
		struct schema_field *fl = &s->field[s->n_field - 1];

		if (fl->of[0] != '\0')
			die_at(spec, lineno,
			       "property %s.%s: its items' oneOf names a second $ref -- a form "
			       "can draw one kind of row", s->comp, r->prop);
		ref_tail(line + ind + 7, fl->of, sizeof(fl->of));
		return 1;
	}
	return 0;
}

static void load_component_schemas(const char *spec)
{
	FILE *f = fopen(spec, "r");
	char line[4096];
	int in_components = 0, in_schemas = 0, cur = -1;
	int lineno = 0;
	/*
	 * A component schema's property names sit at indent 8, so that is
	 * this reader's base; the inline request-body reader (#603) uses
	 * the same code at 16.
	 */
	struct schema_reader rd;

	schema_reader_init(&rd, 8, 0);
	if (f == NULL)
		return;
	while (read_spec_line(line, sizeof(line), f, spec, &lineno) != NULL) {
		char key[APIGEN_PATH_MAX];
		int ind;

		if (schema_desc_line(&rd, spec, lineno, line))
			continue;
		if (is_ignorable(line))
			continue;
		ind = indent_of(line);
		if (ind == 0) {
			in_components = key_at(line, 0, key, sizeof(key)) &&
			                strcmp(key, "components") == 0;
			in_schemas = 0;
			cur = -1;
			rd.in_props = 0;
			continue;
		}
		if (!in_components)
			continue;
		if (ind == 2) {
			in_schemas = key_at(line, 2, key, sizeof(key)) &&
			             strcmp(key, "schemas") == 0;
			cur = -1;
			rd.in_props = 0;
			continue;
		}
		if (!in_schemas)
			continue;
		if (ind == 4) {
			rd.in_props = 0;
			rd.prop[0] = '\0';
			if (!key_at(line, 4, key, sizeof(key))) {
				cur = -1;
				continue;
			}
			if (g_comp_schema_count >= APIGEN_MAX_COMP_SCHEMAS)
				die_at(spec, 0, "more than %d component schemas",
				       APIGEN_MAX_COMP_SCHEMAS);
			cur = g_comp_schema_count++;
			memset(&g_comp_schemas[cur], 0, sizeof(g_comp_schemas[cur]));
			snprintf(g_comp_schemas[cur].comp, sizeof(g_comp_schemas[cur].comp), "%s", key);
			g_comp_schemas[cur].line = lineno;
			schema_reader_init(&rd, 8, cur);
			continue;
		}
		if (cur < 0)
			continue;
		/*
		 * `allOf` (#592). Until this was read, the eight schemas that
		 * compose another -- Schedule, the three pipeline rows,
		 * PkiCertIssued and the three recipe details -- emitted NO
		 * fields at all, because their own properties sit four columns
		 * deeper than a plain schema's, under a list item. So the
		 * dashboard could render none of them from the contract, and
		 * Schedule's `next_run_at` and `last_run_at`, which carry
		 * `format: unix-seconds`, never reached the renderer.
		 *
		 * Read in exactly the one shape this contract uses -- a `$ref`
		 * member, then an inline object member -- and every other
		 * member refused, as everything else apigen cannot read is.
		 */
		if (ind == 6 && key_at(line, 6, key, sizeof(key)) && strcmp(key, "allOf") == 0) {
			g_comp_schemas[cur].allof = 1;
			schema_reader_init(&rd, 12, cur);
			continue;
		}
		if (g_comp_schemas[cur].allof && ind == 8) {
			const char *t = line + 8;

			if (strncmp(t, "- $ref:", 7) == 0) {
				const char *q = strstr(t, "#/components/schemas/");
				size_t n = 0;

				if (q == NULL)
					die_at(spec, lineno,
					       "schema %s: an allOf $ref that does not name a "
					       "component schema", g_comp_schemas[cur].comp);
				if (g_comp_schemas[cur].allof_ref[0] != '\0')
					die_at(spec, lineno,
					       "schema %s: allOf names a second $ref -- apigen merges "
					       "exactly one", g_comp_schemas[cur].comp);
				q += strlen("#/components/schemas/");
				while (q[n] != '"' && q[n] != '\'' && q[n] != '\0' && q[n] != '\n' &&
				       n + 1 < sizeof(g_comp_schemas[cur].allof_ref)) {
					g_comp_schemas[cur].allof_ref[n] = q[n];
					n++;
				}
				g_comp_schemas[cur].allof_ref[n] = '\0';
				continue;
			}
			if (strncmp(t, "- type: object", 14) == 0)
				continue;
			die_at(spec, lineno,
			       "schema %s: an allOf member apigen cannot read (%s) -- it reads "
			       "one `- $ref:` and one `- type: object` with properties",
			       g_comp_schemas[cur].comp, t);
		}
		if (schema_body_line(&rd, spec, lineno, line, ind))
			continue;
	}
	fclose(f);
}

/*
 * Fold each allOf schema's referenced schema into it, referenced fields
 * first. Run once every schema is known, because the `$ref` may name a
 * schema written later in the file. A reference to a schema that is
 * itself an allOf is refused rather than half-resolved: none exists,
 * and resolving in file order would make the answer depend on it.
 */
static void resolve_allof(const char *spec)
{
	int i;

	for (i = 0; i < g_comp_schema_count; i++) {
		struct comp_schema *s = &g_comp_schemas[i];
		const struct comp_schema *b = NULL;
		static struct schema_field merged[APIGEN_MAX_FIELDS];
		int j, n = 0;
		char props[sizeof(s->props)];

		if (!s->allof)
			continue;
		if (s->allof_ref[0] == '\0')
			die_at(spec, s->line, "schema %s: allOf with no $ref member", s->comp);
		for (j = 0; j < g_comp_schema_count; j++)
			if (strcmp(g_comp_schemas[j].comp, s->allof_ref) == 0)
				b = &g_comp_schemas[j];
		if (b == NULL)
			die_at(spec, s->line, "schema %s: allOf names %s, which is not a schema",
			       s->comp, s->allof_ref);
		if (b->allof)
			die_at(spec, s->line,
			       "schema %s: allOf names %s, which is itself an allOf -- apigen "
			       "merges one level", s->comp, s->allof_ref);
		if (b->n_field + s->n_field > APIGEN_MAX_FIELDS)
			die_at(spec, s->line, "schema %s: %d fields once %s is merged in; raise "
			       "APIGEN_MAX_FIELDS", s->comp, b->n_field + s->n_field, b->comp);
		for (j = 0; j < b->n_field; j++)
			merged[n++] = b->field[j];
		for (j = 0; j < s->n_field; j++)
			merged[n++] = s->field[j];
		memcpy(s->field, merged, sizeof(merged[0]) * (size_t)n);
		s->n_field = n;

		if (b->n_required + s->n_required > APIGEN_MAX_REQUIRED)
			die_at(spec, s->line, "schema %s: too many required names once %s is "
			       "merged in", s->comp, b->comp);
		memmove(s->required[b->n_required], s->required[0],
		        sizeof(s->required[0]) * (size_t)s->n_required);
		memcpy(s->required[0], b->required[0],
		       sizeof(s->required[0]) * (size_t)b->n_required);
		s->n_required += b->n_required;

		if (strlen(b->props) + strlen(s->props) >= sizeof(props))
			die_at(spec, s->line, "schema %s: property list too long once %s is "
			       "merged in", s->comp, b->comp);
		snprintf(props, sizeof(props), "%s%s", b->props, s->props);
		memcpy(s->props, props, sizeof(props));

		if (b->n_arr + s->n_arr > APIGEN_MAX_ARRAY_PROPS)
			die_at(spec, s->line, "schema %s: too many array properties once %s is "
			       "merged in", s->comp, b->comp);
		memmove(&s->arr[b->n_arr], &s->arr[0], sizeof(s->arr[0]) * (size_t)s->n_arr);
		memcpy(&s->arr[0], &b->arr[0], sizeof(s->arr[0]) * (size_t)b->n_arr);
		s->n_arr += b->n_arr;
	}
}

static const struct comp_schema *comp_schema_find(const char *comp)
{
	int i;

	for (i = 0; i < g_comp_schema_count; i++)
		if (strcmp(g_comp_schemas[i].comp, comp) == 0)
			return &g_comp_schemas[i];
	return NULL;
}

static int perm_is_known(const char *w)
{
	int i;

	for (i = 0; i < g_perm_count; i++) {
		if (strcmp(g_perms[i], w) == 0)
			return 1;
	}
	return 0;
}

static void load_permission_vocabulary(const char *spec)
{
	FILE *f = fopen(spec, "r");
	char line[4096];
	int lineno = 0;
	int in_vocab = 0;
	int seen = 0;

	if (f == NULL)
		return;
	while (read_spec_line(line, sizeof(line), f, spec, &lineno) != NULL) {
		char key[APIGEN_PATH_MAX];
		char w[APIGEN_PERM_MAX];
		const char *text;
		int ind;

		if (is_ignorable(line))
			continue;
		ind = indent_of(line);
		if (ind == 0) {
			in_vocab = key_at(line, 0, key, sizeof(key)) &&
			           strcmp(key, "x-cix-permissions") == 0;
			seen |= in_vocab;
			continue;
		}
		if (!in_vocab)
			continue;
		text = line + ind;
		if (ind != 2 || text[0] != '-')
			die_at(spec, lineno, "x-cix-permissions holds a list of words, one \"- word\" per line");
		text++;
		while (*text == ' ')
			text++;
		snprintf(w, sizeof(w), "%s", text);
		strip_eol(w);
		if (!perm_word_is_valid(w))
			die_at(spec, lineno,
			       "\"%s\" is not a permission -- a permission is public, authenticated, "
			       "or <area>:<verb> in lowercase letters and hyphens (ADR-0317)",
			       w);
		if (perm_is_known(w))
			die_at(spec, lineno, "permission \"%s\" is listed twice", w);
		if (g_perm_count >= APIGEN_MAX_PERMS)
			die_at(spec, lineno, "more than %d permissions", APIGEN_MAX_PERMS);
		snprintf(g_perms[g_perm_count++], APIGEN_PERM_MAX, "%s", w);
	}
	fclose(f);
	if (!seen || g_perm_count == 0) {
		fprintf(stderr,
		        "apigen: %s declares no x-cix-permissions vocabulary -- every operation's "
		        "x-cix-permission is checked against it (ADR-0317)\n",
		        spec);
		exit(1);
	}
}

/* Adds one declared query parameter to an operation, ignoring repeats. */
static void op_add_query(int op, const char *name, const char *spec, int lineno)
{
	int i;

	if (op < 0 || name == NULL || name[0] == '\0')
		return;
	for (i = 0; i < g_ops[op].n_query; i++)
		if (strcmp(g_ops[op].query[i], name) == 0)
			return;
	if (g_ops[op].n_query >= APIGEN_MAX_QUERY)
		die_at(spec, lineno, "more than %d query parameters on one operation",
		       APIGEN_MAX_QUERY);
	snprintf(g_ops[op].query[g_ops[op].n_query], APIGEN_QNAME_MAX, "%s", name);
	g_ops[op].n_query++;
}

/*
 * One entry of an operation's "parameters:" list, accumulated across
 * the lines that describe it and committed when the next entry starts
 * or the list ends -- "name:" and "in:" may appear in either order, so
 * neither can be acted on alone.
 */
static char g_item_name[APIGEN_QNAME_MAX];
static int g_item_is_query;
/* #592: the same entry as a field, for when it turns out to be a path
 * parameter -- which, like a query one, is only known once `in:` has
 * been read. */
static struct schema_field g_item_field;
static int g_item_is_path;
static int g_item_in_schema;
static int g_in_params;

/* Where the response-shape reader is: inside an operation's `responses:`,
 * and inside its `"200":` (#575). */
static int g_in_responses;
/* ADR-0338 (#594): inside an operation's requestBody. Its schema $ref
 * sits at indent 14 -- two shallower than a response's, because
 * responses carry the status-code level and a request body does not. */
static int g_in_request;
/* ADR-0368: the operation whose block summary is being read, or -1. */
static int g_summary_op = -1;
/*
 * AN INLINE REQUEST BODY (#603).
 *
 * 82 of this contract's 123 request bodies are written inline rather
 * than as a `$ref` to a component -- counted, and each of the 82
 * confirmed against its own `_SHAPE` -- so a reader that resolves only
 * a `$ref` leaves the dashboard with a request schema for a third of
 * the operations that take a body. ADR-0338 has a form render from that
 * schema, so this is the difference between a generated form and a
 * hand-written one for most of the API.
 *
 * The body is read into a SYNTHESIZED schema named `<operationId>Request`,
 * which is then an ordinary member of g_comp_schemas: it appears in
 * FIELDS, and `<op>_SHAPE.request` names it, with nothing downstream
 * needing to know it was not written as a component. The contract is
 * unchanged -- the alternative was editing 82 request bodies into named
 * components to suit a generator, which is churn in the authoritative
 * document for no gain to anyone reading it (the same call as #602:
 * read the contract as written).
 *
 * `g_req_schema` is the index being filled, or -1.
 */
static struct schema_reader g_req_rd;
static int g_req_schema = -1;
static int g_in_200;
/* Inside an inline 200 schema's own `properties:` (#575). */
static int g_in_resp_props;

static void param_item_flush(int op, const char *spec, int lineno)
{
	if (g_item_is_query)
		op_add_query(op, g_item_name, spec, lineno);
	if (g_item_is_path && op >= 0)
		op_add_path_field(op, &g_item_field, spec, lineno);
	g_item_name[0] = '\0';
	g_item_is_query = 0;
	memset(&g_item_field, 0, sizeof(g_item_field));
	g_item_field.desc = -1;
	g_item_is_path = 0;
	g_item_in_schema = 0;
}

/*
 * "- $ref: \"#/components/parameters/Foo\"" -- takes the component key
 * and, if that component is a query parameter, declares its real name.
 */
static void param_ref_resolve(int op, const char *text, const char *spec, int lineno)
{
	const char *q = strchr(text, '#');
	char comp[APIGEN_ID_MAX];
	size_t n = 0;
	int i;

	if (q == NULL)
		return;
	q = strrchr(q, '/');
	if (q == NULL)
		return;
	q++;
	while (*q != '\0' && *q != '"' && *q != '\'' && *q != ' ' && *q != '\r' && *q != '\n' &&
	       n + 1 < sizeof(comp))
		comp[n++] = *q++;
	comp[n] = '\0';
	for (i = 0; i < g_comp_param_count; i++)
		if (strcmp(g_comp_params[i].comp, comp) == 0) {
			if (g_comp_params[i].is_query)
				op_add_query(op, g_comp_params[i].name, spec, lineno);
			if (g_comp_params[i].is_path)
				op_add_path_field(op, &g_comp_param_field[i], spec, lineno);
			return;
		}
}

static void emit_routes(const char *out_path, const char *spec)
{
	FILE *o = fopen(out_path, "w");
	int i;

	if (o == NULL) {
		fprintf(stderr, "apigen: cannot write %s\n", out_path);
		exit(1);
	}
	fprintf(o,
	        "/*\n"
	        " * GENERATED by tools/apigen.c from %s -- DO NOT EDIT.\n"
	        " *\n"
	        " * Regenerated on every build; lives under build/ so it can never\n"
	        " * be committed (ADR-0218). To change a route, change the spec.\n"
	        " */\n\n",
	        spec);
	for (i = 0; i < g_op_count; i++)
		fprintf(o, "static void op_%s(const struct api_ctx *ctx);\n", g_ops[i].op_id);
	/*
	 * One array per operation that declares query parameters (#282).
	 * The dispatcher refuses any query parameter absent from its
	 * operation's array, so the spec decides what the API accepts
	 * rather than each handler deciding what it happens to read.
	 */
	fprintf(o, "\n");
	for (i = 0; i < g_op_count; i++) {
		int q;

		if (g_ops[i].n_query == 0)
			continue;
		fprintf(o, "static const char *const q_%s[] = { ", g_ops[i].op_id);
		for (q = 0; q < g_ops[i].n_query; q++)
			fprintf(o, "\"%s\", ", g_ops[i].query[q]);
		fprintf(o, "};\n");
	}
	fprintf(o, "\nstatic const struct api_route g_api_routes[] = {\n");
	for (i = 0; i < g_op_count; i++) {
		char full[APIGEN_PATH_MAX + 8];
		char *seg, *save = NULL;
		int n_segs = 0;

		fprintf(o, "\t{ \"%s\", ", g_ops[i].method);
		snprintf(full, sizeof(full), "v1%s", g_ops[i].path);
		/* count first (n_segs precedes segs in the struct) */
		{
			char tmp[APIGEN_PATH_MAX + 8];
			snprintf(tmp, sizeof(tmp), "%s", full);
			for (seg = strtok_r(tmp, "/", &save); seg != NULL;
			     seg = strtok_r(NULL, "/", &save))
				n_segs++;
		}
		if (n_segs > 8) {
			fprintf(stderr, "apigen: %s has %d segments, apiroute.h caps at 8\n",
			        g_ops[i].path, n_segs);
			exit(1);
		}
		fprintf(o, "%d, { ", n_segs);
		save = NULL;
		for (seg = strtok_r(full, "/", &save); seg != NULL;
		     seg = strtok_r(NULL, "/", &save)) {
			size_t sl = strlen(seg);

			if (seg[0] == '{' && sl > 1 && seg[sl - 1] == '}')
				fprintf(o, "NULL, ");
			else
				fprintf(o, "\"%s\", ", seg);
		}
		if (g_ops[i].n_query > 0)
			fprintf(o, "}, op_%s, \"%s\", %d, q_%s, %d, \"%s\" },\n", g_ops[i].op_id,
			        g_ops[i].op_id, g_ops[i].rest_param, g_ops[i].op_id,
			        g_ops[i].n_query, g_ops[i].permission);
		else
			fprintf(o, "}, op_%s, \"%s\", %d, NULL, 0, \"%s\" },\n", g_ops[i].op_id,
			        g_ops[i].op_id, g_ops[i].rest_param, g_ops[i].permission);
	}
	fprintf(o, "};\n");
	fclose(o);
}

/*
 * Emits build/generated/cix_api.h: one path constant per operation, for
 * the CLI (ADR-0218 layer 1).
 *
 * The point is not convenience, it is that a channel cannot invent,
 * misspell or drift a path. A hand-typed "/v1/containters/%s" compiles
 * and fails at runtime; CIX_API_getContainer either exists or the
 * build stops. Every path parameter becomes a %s, in spec order, so
 * the existing snprintf() call sites keep their shape -- this is a
 * substitution of the string, not a new calling convention, which is
 * what makes converting ~250 sites a mechanical, compiler-checked
 * edit rather than a rewrite.
 *
 * The method is emitted alongside because it is half of the route's
 * identity: a call site that names the operation should not be free to
 * pick a different verb than the contract declares.
 */
/*
 * ADR-0418 decision 4: a literal beside a {param} is a reserved name of
 * that collection. /pkg/sources/catalogue and /pkg/sources/{name} are
 * siblings, and the router prefers the literal, so a source named
 * `catalogue` could be created and never read. Derived here from the
 * paths, so the list is every such word the contract has, never a
 * second list kept by hand: cix_api_name_reserved("/pkg/sources",
 * name) is the question a create asks before it writes.
 */
static int cli_is_collection(const char *path, size_t n);

static void emit_reserved(FILE *o)
{
	static char seen[APIGEN_MAX_OPS][160];
	int i, j, k, nseen = 0;

	fprintf(o, "\n/* ADR-0418: the names each collection reserves (see apigen's\n"
	           " * emit_reserved()). 1 when `name` is one of them. */\n"
	           "static inline int cix_api_name_reserved(const char *collection, const char *name)\n"
	           "{\n"
	           "\tstatic const char *const reserved[][2] = {\n");
	for (i = 0; i < g_op_count; i++) {
		const char *p = g_ops[i].path;

		/* Every prefix of p that ends at a '/' and is a collection. */
		for (j = 1; p[j] != '\0'; j++) {
			const char *lit, *end;
			char pair[160];
			int dup = 0;

			if (p[j] != '/' || !cli_is_collection(p, (size_t)j))
				continue;
			lit = p + j + 1;
			if (*lit == '{' || *lit == '\0')
				continue;
			end = strchr(lit, '/');
			if (end == NULL)
				end = lit + strlen(lit);
			snprintf(pair, sizeof(pair), "%.*s\t%.*s", j, p, (int)(end - lit), lit);
			for (k = 0; k < nseen; k++)
				if (strcmp(seen[k], pair) == 0)
					dup = 1;
			if (dup || nseen >= APIGEN_MAX_OPS)
				continue;
			snprintf(seen[nseen++], sizeof(seen[0]), "%s", pair);
			fprintf(o, "\t\t{ \"%.*s\", \"%.*s\" },\n", j, p, (int)(end - lit), lit);
		}
	}
	fprintf(o, "\t};\n"
	           "\tsize_t k;\n\n"
	           "\tfor (k = 0; k < sizeof(reserved) / sizeof(reserved[0]); k++)\n"
	           "\t\tif (strcmp(reserved[k][0], collection) == 0 && strcmp(reserved[k][1], name) == 0)\n"
	           "\t\t\treturn 1;\n"
	           "\treturn 0;\n"
	           "}\n");
}

static void emit_cli(const char *out_path, const char *spec)
{
	FILE *o = fopen(out_path, "w");
	int i;

	if (o == NULL) {
		fprintf(stderr, "apigen: cannot write %s\n", out_path);
		exit(1);
	}
	fprintf(o,
	        "/*\n"
	        " * GENERATED by tools/apigen.c from %s -- DO NOT EDIT.\n"
	        " *\n"
	        " * One entry per API operation. Regenerated on every build and\n"
	        " * emitted under build/, so it can never be committed (ADR-0218).\n"
	        " * To change a path, change the spec.\n"
	        " *\n"
	        " * CIX_API_<operationId>        the path, with %%s per parameter\n"
	        " * CIX_API_<operationId>_METHOD the verb the contract declares\n"
	        " */\n"
	        "#ifndef CIX_GENERATED_API_H\n"
	        "#define CIX_GENERATED_API_H\n\n"
	        "#include <stddef.h>\n"
	        "#include <string.h>\n\n",
	        spec);
	for (i = 0; i < g_op_count; i++) {
		const char *c = g_ops[i].path;
		int in_param = 0;

		fprintf(o, "#define CIX_API_%s \"/v1", g_ops[i].op_id);
		for (; *c != '\0'; c++) {
			if (*c == '{') {
				in_param = 1;
				fputs("%s", o);
				continue;
			}
			if (*c == '}') {
				in_param = 0;
				continue;
			}
			if (!in_param)
				fputc(*c, o);
		}
		fprintf(o, "\"\n#define CIX_API_%s_METHOD \"%s\"\n", g_ops[i].op_id,
		        g_ops[i].method);
	}
	emit_reserved(o);
	fprintf(o, "\n#endif /* CIX_GENERATED_API_H */\n");
	fclose(o);
}

/*
 * ADR-0418 decision 1, stage 1: the CLI's operations as data.
 *
 * One row per operation whose x-cix-expose names `cli`: its method, its
 * path, the command words the default rule gives it, and each path
 * parameter with its VALUE KIND -- the operationId of the GET that
 * lists that parameter's collection (`{name}` under /containers is
 * whatever listContainers lists). A kind is an operationId, never a
 * path, because ADR-0418 moves paths and never renames operations.
 *
 * The default words, one rule for every operation:
 *   - the path's literal segments, a leading `system` dropped (ADR-0418
 *     writes /system/hostauth/config as `cixctl hostauth config`);
 *   - a COLLECTION noun -- a literal some path follows with a
 *     parameter -- made singular (`containers` -> `container`); any
 *     other word as it is (`dns`, `status`);
 *   - then the verb. A literal straight after a parameter is one
 *     already (`/containers/{name}/start`). On a collection or an item:
 *     GET `ls` or `show`, POST `add`, PUT `set`, PATCH `update`, DELETE
 *     `rm`. On anything else -- a singleton -- GET `show`, PUT `set`,
 *     DELETE `rm`, and a POST takes its last word as the verb when it
 *     has a parent (`/config/diff` is `config diff`) and none when it
 *     is the whole path (`/login` is `login`).
 * Where today's CLI differs, the difference is measured against
 * cli/src/cmdtree.h and stated as an override, never assumed.
 */
static int cli_is_collection(const char *path, size_t n)
{
	int i;

	for (i = 0; i < g_op_count; i++)
		if (strncmp(g_ops[i].path, path, n) == 0 && g_ops[i].path[n] == '/' &&
		    g_ops[i].path[n + 1] == '{')
			return 1;
	return 0;
}

static int cli_list_op(const char *coll, size_t n)
{
	int i;

	for (i = 0; i < g_op_count; i++)
		if (strcmp(g_ops[i].method, "GET") == 0 && strlen(g_ops[i].path) == n &&
		    strncmp(g_ops[i].path, coll, n) == 0)
			return i;
	return -1;
}

static char cli_type_code(const char *t)
{
	if (strcmp(t, "integer") == 0)
		return 'i';
	if (strcmp(t, "number") == 0)
		return 'n';
	if (strcmp(t, "boolean") == 0)
		return 'b';
	if (strcmp(t, "array") == 0)
		return 'a';
	if (strcmp(t, "object") == 0)
		return 'o';
	return 's';
}

/*
 * ADR-0422: an operation's flags, as `clif_<operationId>[]`. A query
 * parameter is a string. A body property takes its schema's type; an
 * array's items are its scalar item type, or an object when they name
 * a schema. The array ends with a NULL-named entry, so none is empty.
 */
/*
 * Whether an operation's body is not a set of typed fields -- an open
 * map, a oneOf, a section document -- so cixctl writes it by hand
 * (ADR-0422 decision 7) and its fields are not flags.
 */
/* Whether schema `comp`, or one it names, holds a secret field: a flag
 * whose JSON value is that schema carries the secret too. */
static void emit_js_string(FILE *o, const char *raw);
static int cli_schema_has_secret(const char *comp, int depth)
{
	const struct comp_schema *s = comp[0] != '\0' ? comp_schema_find(comp) : NULL;
	int f;

	if (s == NULL || depth > 8)
		return 0;
	for (f = 0; f < s->n_field; f++)
		if (s->field[f].secret || cli_schema_has_secret(s->field[f].of, depth + 1))
			return 1;
	return 0;
}

static int cli_body_by_hand(const struct api_op *op)
{
	const struct comp_schema *s =
	    op->req_schema[0] != '\0' ? comp_schema_find(op->req_schema) : NULL;
	int f;

	if (!op->has_body)
		return 0;
	if (s == NULL || s->n_field == 0)
		return 1;
	for (f = 0; f < s->n_field; f++)
		if (!s->field[f].read_only && s->field[f].type[0] == '\0')
			return 1;
	return 0;
}

static void cli_emit_flags(FILE *o, const struct api_op *op)
{
	const struct comp_schema *s =
	    op->req_schema[0] != '\0' && !cli_body_by_hand(op) ? comp_schema_find(op->req_schema)
	                                                        : NULL;
	int q, f, n = op->n_query;

	for (f = 0; s != NULL && f < s->n_field; f++)
		n += !s->field[f].read_only;
	/* opexec.h reads at most OPEXEC_FLAGS_MAX of them. */
	if (n > 64) {
		fprintf(stderr, "apigen: %s has %d flags; cixctl's executor reads 64\n", op->op_id,
		        n);
		exit(1);
	}
	fprintf(o, "static const struct cli_op_flag clif_%s[] = {\n", op->op_id);
	for (q = 0; q < op->n_query; q++)
		fprintf(o, "\t{ \"%s\", 'q', 's', 0, 0, 0, 0, \"\" },\n", op->query[q]);
	for (f = 0; s != NULL && f < s->n_field; f++) {
		const struct schema_field *fl = &s->field[f];
		char type = cli_type_code(fl->type[0] != '\0' ? fl->type : "string");
		char items = 0;
		char en[APIGEN_ENUM_MAX];
		int r, req = 0;

		if (fl->read_only)
			continue;
		if (!fl->secret) {
			static const char *const words[] = { "password", "passphrase", "token",
				                             "secret", "secrets", "private_key",
				                             "key_pem", NULL };
			size_t nl = strlen(fl->name);
			int w;

			for (w = 0; words[w] != NULL; w++) {
				size_t wl = strlen(words[w]);

				if (nl >= wl && strcmp(fl->name + nl - wl, words[w]) == 0 &&
				    (nl == wl || fl->name[nl - wl - 1] == '_')) {
					fprintf(stderr,
					        "apigen: %s: request field \"%s\" is named like a secret "
					        "and is not marked -- give it format: password, or "
					        "x-cix-secret: true for a structured value (ADR-0422)\n",
					        op->op_id, fl->name);
					exit(1);
				}
			}
		}
		if (type == 'a')
			items = fl->items[0] != '\0' ? cli_type_code(fl->items) : 'o';
		for (r = 0; r < s->n_required; r++)
			if (strcmp(s->required[r], fl->name) == 0)
				req = 1;
		en[0] = '\0';
		if (fl->enum_list[0] != '\0') {
			char items_v[APIGEN_ENUM_ITEMS_MAX][APIGEN_ENUM_ITEM_MAX];
			char tmp[APIGEN_ENUM_MAX];
			size_t el = 0;
			int n, e;

			snprintf(tmp, sizeof(tmp), "%s", fl->enum_list);
			n = parse_enum_list(tmp, items_v, APIGEN_ENUM_ITEMS_MAX);
			for (e = 0; e < n && n <= APIGEN_ENUM_ITEMS_MAX; e++)
				el += (size_t)snprintf(en + el, sizeof(en) - el, "%s%s", e ? "|" : "",
				                       items_v[e]);
		}
		fprintf(o, "\t{ \"%s\", 'b', '%c', %s%c%s, %d, %d, %d, \"%s\" },\n", fl->name, type,
		        items ? "'" : "", items ? items : '0', items ? "'" : "", req,
		        fl->secret || cli_schema_has_secret(fl->of, 0),
		        fl->nullable, en);
	}
	fprintf(o, "\t{ NULL, 0, 0, 0, 0, 0, 0, NULL },\n};\n\n");
}

/* Each CLI operation's command words, as emitted, for the checks and
 * the completion tree below (ADR-0422). */
static struct {
	char words[APIGEN_CLI_MAX];
	int np;
	int op; /* index into g_ops */
} g_cli[APIGEN_MAX_OPS];
static int g_cli_n;

/*
 * Two operations must never be one command: the executor would pick
 * one silently, so the build refuses it. A command whose positional
 * sits where another command has a word (`storage format NAME` beside
 * `storage format status`) is not a collision: the longest run of
 * literal words wins, as the hand tree always resolved it.
 */
static void cli_check_words(const char *spec)
{
	int a, b, bad = 0;

	for (a = 0; a < g_cli_n; a++)
		for (b = 0; b < g_cli_n; b++) {
			if (a == b)
				continue;
			if (a < b && strcmp(g_cli[a].words, g_cli[b].words) == 0) {
				fprintf(stderr, "apigen: %s and %s are both the command \"%s\" (ADR-0422)\n",
				        g_ops[g_cli[a].op].op_id, g_ops[g_cli[b].op].op_id, g_cli[a].words);
				bad++;
			}
		}
	if (bad > 0)
		die_at(spec, 0, "%d CLI command collision(s); give one side x-cix-cli words", bad);
}

/* The completion tree's nodes: one per distinct word path. */
#define CLI_TREE_MAX 2048
static struct {
	char name[48];
	int first, next, last; /* children, as a list; -1 for none */
	int ops[8], nops;      /* g_cli rows whose words end here */
} g_tn[CLI_TREE_MAX];
static int g_tn_n;

static int cli_tree_child(int parent, const char *name, size_t n)
{
	int c;

	for (c = g_tn[parent].first; c >= 0; c = g_tn[c].next)
		if (strlen(g_tn[c].name) == n && strncmp(g_tn[c].name, name, n) == 0)
			return c;
	if (g_tn_n >= CLI_TREE_MAX || n >= sizeof(g_tn[0].name)) {
		fprintf(stderr, "apigen: the CLI completion tree outgrew its table\n");
		exit(1);
	}
	c = g_tn_n++;
	snprintf(g_tn[c].name, sizeof(g_tn[c].name), "%.*s", (int)n, name);
	g_tn[c].first = g_tn[c].next = g_tn[c].last = -1;
	g_tn[c].nops = 0;
	if (g_tn[parent].last >= 0)
		g_tn[g_tn[parent].last].next = c;
	else
		g_tn[parent].first = c;
	g_tn[parent].last = c;
	return c;
}

/* A node's flags: every flag of every row ending at it, once each. */
static void cli_tree_emit_flags(FILE *o, int id)
{
	char seen[256][APIGEN_ID_MAX];
	int nseen = 0, k;

	fprintf(o, "static const char *const gn_%d_flags[] = {\n", id);
	for (k = 0; k < g_tn[id].nops; k++) {
		const struct api_op *op = &g_ops[g_cli[g_tn[id].ops[k]].op];
		const struct comp_schema *s =
		    op->req_schema[0] != '\0' && !cli_body_by_hand(op) ? comp_schema_find(op->req_schema)
		                                                        : NULL;
		int nf = op->n_query + (s != NULL ? s->n_field : 0), f;

		for (f = 0; f < nf; f++) {
			const char *name = f < op->n_query ? op->query[f] : s->field[f - op->n_query].name;
			int d, dup = 0;
			const char *c;

			if (f >= op->n_query && s->field[f - op->n_query].read_only)
				continue;
			for (d = 0; d < nseen; d++)
				dup |= strcmp(seen[d], name) == 0;
			if (dup || nseen >= 256)
				continue;
			snprintf(seen[nseen++], sizeof(seen[0]), "%s", name);
			fputs("\t\"--", o);
			for (c = name; *c != '\0'; c++)
				fputc(*c == '_' ? '-' : *c, o);
			fputs("=\",\n", o);
		}
	}
	fprintf(o, "\tNULL\n};\n\n");
}

static void cli_tree_emit(FILE *o, int id)
{
	int c;

	for (c = g_tn[id].first; c >= 0; c = g_tn[c].next)
		cli_tree_emit(o, c);
	if (g_tn[id].nops > 0)
		cli_tree_emit_flags(o, id);
	if (g_tn[id].first < 0)
		return;
	if (id == 0)
		fprintf(o, "static const struct cli_node CLI_GEN_TREE[] = {\n");
	else
		fprintf(o, "static const struct cli_node gn_%d_subs[] = {\n", id);
	for (c = g_tn[id].first; c >= 0; c = g_tn[c].next) {
		fprintf(o, "\t{ \"%s\", ", g_tn[c].name);
		if (g_tn[c].nops > 0)
			fprintf(o, "gn_%d_flags, ", c);
		else
			fprintf(o, "NULL, ");
		if (g_tn[c].first >= 0)
			fprintf(o, "gn_%d_subs },\n", c);
		else
			fprintf(o, "NULL },\n");
	}
	fprintf(o, "\t{ NULL, NULL, NULL }\n};\n\n");
}

/*
 * ADR-0422: the generated commands as a completion tree, in cmdtree.h's
 * own node shape, so the one completion walker reads a generated family
 * exactly as it reads a hand one. Only where cmdtree.h is included.
 */
static void cli_emit_tree(FILE *o)
{
	int r;

	g_tn_n = 1;
	g_tn[0].first = g_tn[0].next = g_tn[0].last = -1;
	g_tn[0].nops = 0;
	for (r = 0; r < g_cli_n; r++) {
		const char *p = g_cli[r].words;
		int node = 0;

		while (*p != '\0') {
			const char *e = strchr(p, ' ');
			size_t n = e != NULL ? (size_t)(e - p) : strlen(p);

			node = cli_tree_child(node, p, n);
			p += n;
			while (*p == ' ')
				p++;
		}
		if (g_tn[node].nops < 8)
			g_tn[node].ops[g_tn[node].nops++] = r;
	}
	fprintf(o, "#ifdef CIX_CLI_CMDTREE_H\n");
	cli_tree_emit(o, 0);
	fprintf(o, "#endif /* CIX_CLI_CMDTREE_H */\n\n");
}

static void emit_cli_ops(const char *out_path, const char *spec)
{
	FILE *o = fopen(out_path, "w");
	int i;

	if (o == NULL) {
		fprintf(stderr, "apigen: cannot write %s\n", out_path);
		exit(1);
	}
	fprintf(o,
	        "/*\n"
	        " * GENERATED by tools/apigen.c from %s -- DO NOT EDIT.\n"
	        " *\n"
	        " * ADR-0418 stage 1: every operation the CLI exposes, its default\n"
	        " * command words, and each path parameter's value kind (the\n"
	        " * operationId listing its collection, \"\" when none does).\n"
	        " */\n"
	        "#ifndef CIX_GENERATED_CLI_OPS_H\n"
	        "#define CIX_GENERATED_CLI_OPS_H\n\n"
	        "struct cli_op_param {\n"
	        "\tconst char *name;\n"
	        "\tconst char *kind; /* listing operationId, \"\" when none */\n"
	        "\tconst char *kind_path; /* its path, earlier params as %%s */\n"
	        "};\n\n"
	        "/*\n"
	        " * ADR-0422: a flag is a field name. One per query parameter and\n"
	        " * per top-level request-body property, in that order. type and\n"
	        " * items: 's' string, 'i' integer, 'n' number, 'b' boolean,\n"
	        " * 'a' array, 'o' object; items is 0 unless type is 'a'.\n"
	        " */\n"
	        "struct cli_op_flag {\n"
	        "\tconst char *name; /* the field's own name, _ not - */\n"
	        "\tchar in;          /* 'q' query, 'b' body */\n"
	        "\tchar type;\n"
	        "\tchar items;\n"
	        "\tunsigned char required;\n"
	        "\tunsigned char secret; /* ADR-0422: never a literal */\n"
	        "\tunsigned char nullable; /* `null` is a value */\n"
	        "\tconst char *enum_list; /* \"a|b|c\", \"\" when none */\n"
	        "};\n\n"
	        "struct cli_op {\n"
	        "\tconst char *op_id;\n"
	        "\tconst char *method;\n"
	        "\tconst char *path;\n"
	        "\tconst char *words; /* space-separated */\n"
	        "\tstruct cli_op_param params[4];\n"
	        "\tint n_params;\n"
	        "\tconst struct cli_op_flag *flags;\n"
	        "\tint n_flags;\n"
	        "\tunsigned char has_body;\n"
	        "\tunsigned char body_by_hand; /* not typed fields: a hand-written body */\n"
	        "\tconst char *summary; /* the operation's one line, for help */\n"
	        "};\n\n",
	        spec);
	for (i = 0; i < g_op_count; i++)
		if (strstr(g_ops[i].expose, "cli") != NULL)
			cli_emit_flags(o, &g_ops[i]);
	fprintf(o, "static const struct cli_op CLI_OPS[] = {\n");
	for (i = 0; i < g_op_count; i++) {
		const struct api_op *op = &g_ops[i];
		const char *p = op->path;
		const char *words[16];
		size_t lens[16];
		char dflt[APIGEN_CLI_MAX];
		size_t dl;
		int nw = 0, np = 0, k;
		int after_param = 0, ends_action = 0, ends_item = 0, ends_coll = 0;
		const char *verb = NULL;
		struct {
			const char *s;
			size_t n;
			int list;
		} params[4];

		if (strstr(op->expose, "cli") == NULL)
			continue;
		while (*p == '/') {
			const char *s = ++p;
			size_t n;

			while (*p != '\0' && *p != '/')
				p++;
			n = (size_t)(p - s);
			if (n == 0)
				continue;
			if (s[0] == '{') {
				if (np < 4) {
					params[np].s = s + 1;
					params[np].n = n - 2;
					params[np].list = cli_list_op(op->path, (size_t)(s - 1 - op->path));
					np++;
				}
				after_param = 1;
				ends_item = 1;
				ends_action = ends_coll = 0;
				continue;
			}
			ends_coll = cli_is_collection(op->path, (size_t)(p - op->path));
			ends_action = after_param && *p == '\0' && !ends_coll;
			ends_item = 0;
			after_param = 0;
			if (nw == 0 && n == 6 && strncmp(s, "system", 6) == 0 && *p != '\0')
				continue;
			if (nw < 16) {
				words[nw] = s;
				lens[nw] = n;
				nw++;
			}
		}
		dflt[0] = '\0';
		dl = 0;
		for (k = 0; k < nw; k++) {
			size_t n = lens[k];
			int coll = cli_is_collection(op->path, (size_t)(words[k] + n - op->path));

			if (k == nw - 1 && ends_action)
				coll = 0;
			if (coll && n > 3 && strncmp(words[k] + n - 3, "ies", 3) == 0)
				dl += (size_t)snprintf(dflt + dl, sizeof(dflt) - dl, "%s%.*sy", k ? " " : "",
				                       (int)(n - 3), words[k]);
			else if (coll && n > 4 && strncmp(words[k] + n - 4, "sses", 4) == 0)
				dl += (size_t)snprintf(dflt + dl, sizeof(dflt) - dl, "%s%.*s", k ? " " : "",
				                       (int)(n - 2), words[k]);
			else if (coll && n > 1 && words[k][n - 1] == 's')
				dl += (size_t)snprintf(dflt + dl, sizeof(dflt) - dl, "%s%.*s", k ? " " : "",
				                       (int)(n - 1), words[k]);
			else
				dl += (size_t)snprintf(dflt + dl, sizeof(dflt) - dl, "%s%.*s", k ? " " : "",
				                       (int)n, words[k]);
			if (dl >= sizeof(dflt)) {
				fprintf(stderr, "apigen: %s: command words too long\n", op->op_id);
				exit(1);
			}
		}
		/* An action word after a parameter is the command's verb
		 * (`container start NAME`), unless another method shares the
		 * path: then each takes its method's verb, or GET and PUT on
		 * `/images/{name}/policy` would be one command (ADR-0422). */
		if (ends_action) {
			int j;

			for (j = 0; j < g_op_count; j++)
				if (j != i && strstr(g_ops[j].expose, "cli") != NULL &&
				    strcmp(g_ops[j].path, op->path) == 0 &&
				    strcmp(op->method, "POST") != 0)
					ends_action = 0;
		}
		if (!ends_action) {
			int coll_or_item = ends_item || ends_coll;

			if (strcmp(op->method, "GET") == 0)
				verb = ends_coll ? "ls" : "show";
			else if (strcmp(op->method, "PUT") == 0)
				verb = "set";
			else if (strcmp(op->method, "PATCH") == 0)
				verb = "update";
			else if (strcmp(op->method, "DELETE") == 0)
				verb = "rm";
			else if (strcmp(op->method, "POST") == 0 && coll_or_item)
				verb = "add";
			if (verb != NULL)
				dl += (size_t)snprintf(dflt + dl, sizeof(dflt) - dl, " %s", verb);
		}
		/* An override that says what the rule already says carries
		 * nothing, and would hide the rule changing under it. */
		if (op->cli[0] != '\0' && strcmp(op->cli, dflt) == 0) {
			fprintf(stderr,
			        "apigen: %s: x-cix-cli \"%s\" is what the default rule gives -- remove "
			        "it\n",
			        op->op_id, op->cli);
			exit(1);
		}
		fprintf(o, "\t{ \"%s\", \"%s\", \"/v1%s\", \"%s\", {", op->op_id, op->method, op->path,
		        op->cli[0] != '\0' ? op->cli : dflt);
		for (k = 0; k < np; k++) {
			const char *c;
			int in_param = 0;

			fprintf(o, " { \"%.*s\", \"%s\", \"", (int)params[k].n, params[k].s,
			        params[k].list >= 0 ? g_ops[params[k].list].op_id : "");
			/* The listing's path, its own parameters as %s: they are
			 * the positionals before this one (an image's versions are
			 * listed under the image). */
			if (params[k].list >= 0) {
				fputs("/v1", o);
				for (c = g_ops[params[k].list].path; *c != '\0'; c++) {
					if (*c == '{') {
						in_param = 1;
						fputs("%s", o);
					} else if (*c == '}') {
						in_param = 0;
					} else if (!in_param) {
						fputc(*c, o);
					}
				}
			}
			fprintf(o, "\" },");
		}
		fprintf(o, " }, %d, clif_%s, (int)(sizeof(clif_%s) / sizeof(clif_%s[0])) - 1, %d, %d, ",
		        np, op->op_id, op->op_id, op->op_id, op->has_body ? 1 : 0,
		        cli_body_by_hand(op));
		emit_js_string(o, op->summary);
		fprintf(o, " },\n");
		if (g_cli_n >= APIGEN_MAX_OPS)
			die_at(spec, 0, "more CLI operations than APIGEN_MAX_OPS");
		snprintf(g_cli[g_cli_n].words, sizeof(g_cli[0].words), "%s",
		         op->cli[0] != '\0' ? op->cli : dflt);
		g_cli[g_cli_n].np = np;
		g_cli[g_cli_n].op = i;
		g_cli_n++;
	}
	fprintf(o, "};\n\n#define CLI_OPS_COUNT ((int)(sizeof(CLI_OPS) / sizeof(CLI_OPS[0])))\n\n");
	cli_check_words(spec);
	cli_emit_tree(o);
	fprintf(o, "#endif /* CIX_GENERATED_CLI_OPS_H */\n");
	fclose(o);
}

/*
 * Emits build/generated/api_shapes.h: the keys each operation's 200
 * response PROMISES, as a table something can walk (#575).
 *
 * A table and not a #define per operation, which is what emit_cli()
 * writes, because the consumer is a loop: a test that calls every
 * parameterless GET and compares the keys that came back against the
 * keys the contract declares required. A header of 339 #defines cannot
 * be iterated, and a hand-written list of endpoints to check is the
 * second source of truth this whole generator exists to remove.
 *
 * `required` is NULL when the contract declares none and when the
 * schema is a form this tool deliberately does not read. Those are
 * different facts to a reader and the same fact to the gate -- nothing
 * to assert -- so they are not distinguished here. What matters is that
 * the consumer reports how many operations it DID gate, which is the
 * number that goes stale visibly if the spec drifts towards shapes this
 * cannot see.
 */
static void emit_shapes(const char *out_path, const char *spec)
{
	FILE *o = fopen(out_path, "w");
	int i, j, k;

	if (o == NULL) {
		fprintf(stderr, "apigen: cannot write %s\n", out_path);
		exit(1);
	}
	fprintf(o,
	        "/*\n"
	        " * GENERATED by tools/apigen.c from %s -- DO NOT EDIT.\n"
	        " *\n"
	        " * One entry per API operation: its path, method, how many path\n"
	        " * parameters it takes, the keys its 200 response declares required,\n"
	        " * and the same for the items of every array property that declares\n"
	        " * any (#575). Regenerated on every build and emitted under build/,\n"
	        " * so it can never be committed (ADR-0218).\n"
	        " */\n"
	        "#ifndef CIX_GENERATED_API_SHAPES_H\n"
	        "#define CIX_GENERATED_API_SHAPES_H\n\n"
	        "struct cix_api_shape_array {\n"
	        "\tconst char *prop;                 /* NULL terminates the list */\n"
	        "\tconst char *const *required;      /* NULL-terminated */\n"
	        "};\n\n"
	        "struct cix_api_shape {\n"
	        "\tconst char *op_id;\n"
	        "\tconst char *path;    /* with %%s per path parameter */\n"
	        "\tconst char *path_raw; /* as the contract spells it, {name} and all */\n"
	        "\tconst char *method;\n"
	        "\tint n_params;\n"
	        "\tconst char *const *required;             /* NULL-terminated, or NULL */\n"
	        "\tconst struct cix_api_shape_array *arrays; /* prop==NULL terminated, or NULL */\n"
	        "};\n\n",
	        spec);
	/*
	 * Named arrays first: a C initializer cannot hold an anonymous one
	 * with static storage duration.
	 */
	for (i = 0; i < g_op_count; i++) {
		const struct comp_schema *cs = NULL;
		int n_req, n_emitted = 0;

		if (g_ops[i].resp_schema[0] != '\0')
			cs = comp_schema_find(g_ops[i].resp_schema);
		n_req = cs != NULL ? cs->n_required : g_ops[i].n_resp_required;
		if (n_req > 0) {
			fprintf(o, "static const char *const shape_req_%s[] = { ", g_ops[i].op_id);
			for (j = 0; j < n_req; j++)
				fprintf(o, "\"%s\", ",
				        cs != NULL ? cs->required[j] : g_ops[i].resp_required[j]);
			fprintf(o, "NULL };\n");
		}
		if (cs == NULL)
			continue;
		/*
		 * EVERY array property whose items declare keys, not the first
		 * one. `Pipeline` carries both `packages[]` and `edges[]`, and
		 * which of the two a gate happens to pick is not a question
		 * that should have an answer -- picking one would need
		 * defending and would leave the other able to drift.
		 */
		for (j = 0; j < cs->n_arr; j++) {
			const struct comp_schema *it = comp_schema_find(cs->arr[j].items);

			if (it == NULL || it->n_required == 0)
				continue;
			fprintf(o, "static const char *const shape_item_%s_%d[] = { ",
			        g_ops[i].op_id, n_emitted);
			for (k = 0; k < it->n_required; k++)
				fprintf(o, "\"%s\", ", it->required[k]);
			fprintf(o, "NULL };\n");
			n_emitted++;
		}
		if (n_emitted == 0)
			continue;
		fprintf(o, "static const struct cix_api_shape_array shape_arrays_%s[] = {",
		        g_ops[i].op_id);
		n_emitted = 0;
		for (j = 0; j < cs->n_arr; j++) {
			const struct comp_schema *it = comp_schema_find(cs->arr[j].items);

			if (it == NULL || it->n_required == 0)
				continue;
			fprintf(o, " { \"%s\", shape_item_%s_%d },", cs->arr[j].prop, g_ops[i].op_id,
			        n_emitted);
			n_emitted++;
		}
		fprintf(o, " { NULL, NULL } };\n");
	}
	fprintf(o, "\nstatic const struct cix_api_shape cix_api_shapes[] = {\n");
	for (i = 0; i < g_op_count; i++) {
		const struct comp_schema *cs = NULL;
		const char *c;
		int have_req = 0, have_arrays = 0, n_params = 0;
		int in_param = 0;

		if (g_ops[i].resp_schema[0] != '\0')
			cs = comp_schema_find(g_ops[i].resp_schema);
		have_req = cs != NULL ? cs->n_required > 0 : g_ops[i].n_resp_required > 0;
		if (cs != NULL) {
			for (j = 0; j < cs->n_arr; j++) {
				const struct comp_schema *it = comp_schema_find(cs->arr[j].items);

				if (it != NULL && it->n_required > 0) {
					have_arrays = 1;
					break;
				}
			}
		}
		for (c = g_ops[i].path; *c != '\0'; c++) {
			if (*c == '{')
				in_param = 1;
			else if (*c == '}' && in_param) {
				in_param = 0;
				n_params++;
			}
		}
		fprintf(o, "\t{ \"%s\", \"/v1", g_ops[i].op_id);
		in_param = 0;
		for (c = g_ops[i].path; *c != '\0'; c++) {
			if (*c == '{') {
				in_param = 1;
				fputs("%s", o);
				continue;
			}
			if (*c == '}') {
				in_param = 0;
				continue;
			}
			if (!in_param)
				fputc(*c, o);
		}
		fprintf(o, "\", \"/v1%s\", \"%s\", %d, ", g_ops[i].path, g_ops[i].method, n_params);
		if (have_req)
			fprintf(o, "shape_req_%s, ", g_ops[i].op_id);
		else
			fputs("NULL, ", o);
		if (have_arrays)
			fprintf(o, "shape_arrays_%s", g_ops[i].op_id);
		else
			fputs("NULL", o);
		fputs(" },\n", o);
	}
	fprintf(o, "};\n\n#endif /* CIX_GENERATED_API_SHAPES_H */\n");
	fclose(o);
}

/*
 * Emits the dashboard's API map (ADR-0218 layer 1, web side).
 *
 * A plain script defining one global, loaded before app.js, because
 * that is what the dashboard already is -- no module system, no build
 * step of its own. Each operation becomes a function returning its
 * path, so a parameterised call reads CIX_API.getContainer(name)
 * instead of "/v1/containers/" + encodeURIComponent(name).
 *
 * The parameters are encodeURIComponent()'d here rather than at ~226
 * call sites. That is not tidiness: the old hand-written calls did it
 * inconsistently, and a container name is operator-supplied text.
 *
 * Unlike the C header this cannot live only under build/ -- the
 * dashboard is SERVED, so the file has to reach the web root. It is
 * still never committed: the cix recipe copies it out of the build
 * tree at install time, alongside web/*.
 */
/*
 * ADR-0338 (#594): three writers that turn a YAML scalar into valid
 * JavaScript.
 *
 * They exist because the first draft of this emitter wrote YAML values
 * straight through, and YAML's inline forms are not JS: `enum: [ok,
 * failed]` becomes an array of undefined identifiers, which is a
 * ReferenceError at load -- the whole dashboard, not one field. The
 * rule is that nothing from the spec reaches api.js unquoted unless it
 * is provably a number or a boolean.
 */
static void emit_js_string(FILE *o, const char *raw)
{
	size_t n = strlen(raw);
	size_t i;

	/* A YAML scalar may or may not carry its own quotes. */
	if (n >= 2 && ((raw[0] == '"' && raw[n - 1] == '"') ||
	               (raw[0] == '\'' && raw[n - 1] == '\''))) {
		raw++;
		n -= 2;
	}
	fputc('"', o);
	for (i = 0; i < n; i++) {
		/*
		 * A raw newline inside a JS string literal is a SyntaxError,
		 * not a stray character -- the same way an unterminated string
		 * was in #594, and with the same blast radius, since one
		 * unparseable line takes the whole file down. Descriptions
		 * carry "\n\n" for a YAML paragraph break, so this is reached
		 * rather than theoretical.
		 */
		if (raw[i] == '\n') {
			fputs("\\n", o);
			continue;
		}
		if (raw[i] == '\r') {
			fputs("\\r", o);
			continue;
		}
		if (raw[i] == '\t') {
			fputs("\\t", o);
			continue;
		}
		if (raw[i] == '\\' || raw[i] == '"')
			fputc('\\', o);
		fputc(raw[i], o);
	}
	fputc('"', o);
}

/* A schema name, or `null` when the operation has none. */
static void emit_js_name(FILE *o, const char *name)
{
	if (name[0] == '\0') {
		fprintf(o, "null");
		return;
	}
	emit_js_string(o, name);
}

/* A number or boolean verbatim; anything else as a string. */
static void emit_js_literal(FILE *o, const char *raw)
{
	const char *p = raw;
	int digits = 0;

	if (strcmp(raw, "true") == 0 || strcmp(raw, "false") == 0 || strcmp(raw, "null") == 0) {
		fprintf(o, "%s", raw);
		return;
	}
	if (*p == '-' || *p == '+')
		p++;
	for (; *p != '\0'; p++) {
		if (*p >= '0' && *p <= '9') {
			digits++;
			continue;
		}
		if (*p == '.' && digits > 0)
			continue;
		digits = 0;
		break;
	}
	if (digits > 0) {
		fprintf(o, "%s", raw);
		return;
	}
	emit_js_string(o, raw);
}

/* ADR-0339: the operation a name in x-cix-invalidates refers to. */
static const struct api_op *op_by_id(const char *id, size_t id_len)
{
	int i;

	for (i = 0; i < g_op_count; i++)
		if (strlen(g_ops[i].op_id) == id_len && strncmp(g_ops[i].op_id, id, id_len) == 0)
			return &g_ops[i];
	return NULL;
}

/*
 * #605: AN ARRAY'S ITEMS THAT DECLARE `required` INLINE ARE REFUSED,
 * wherever in the contract they are written.
 *
 * emit_shapes() hands the contract-vs-daemon gate the required keys of
 * an array's items only when those items are a `$ref` to a named
 * schema, because `arr[].items` holds a schema NAME and an inline item
 * has none. So an inline item's `required:` reached nothing, and the
 * gate had never checked it. Measured 2026-10-19: 15 such lists, 12 in
 * component schemas, two inside inline 200 responses and one nested
 * inside another inline item; promoting them moved the shapes header
 * from 54 array-item entries to 68.
 *
 * Refused rather than read, for the reason the flow-mapping refusals
 * above give: a second store of required keys for unnamed items would
 * be a parallel of the one named schemas already have, and the README's
 * rule is that an object a surface reads is a named schema anyway.
 *
 * Its own pass over the file, keyed on indentation alone, because the
 * three places these were written are read by three different readers
 * here, and only one of them reaches an item's keys at all. A folded
 * or literal block's lines are skipped, so prose cannot read as a key.
 */
#define APIGEN_MAX_DEPTH 64

static void check_inline_item_required(const char *spec)
{
	FILE *f = fopen(spec, "r");
	char line[4096];
	char key[APIGEN_MAX_DEPTH][APIGEN_QNAME_MAX];
	int fold = -1, lineno = 0;

	if (f == NULL)
		return;
	memset(key, 0, sizeof(key));
	for (;;) {
		int first = lineno + 1;
		const char *t, *v;
		size_t n;
		int ind, d, k;

		if (read_spec_line(line, sizeof(line), f, spec, &lineno) == NULL)
			break;
		if (is_ignorable(line))
			continue;
		ind = indent_of(line);
		if (fold >= 0 && ind > fold)
			continue;
		fold = -1;
		if (ind % 2 != 0 || ind / 2 >= APIGEN_MAX_DEPTH)
			continue;
		d = ind / 2;
		t = line + ind;
		if (strncmp(t, "- ", 2) == 0) {
			snprintf(key[d], sizeof(key[d]), "-");
		} else {
			n = strcspn(t, ":");
			if (t[n] != ':')
				continue;
			if (n >= sizeof(key[d]))
				n = sizeof(key[d]) - 1;
			memcpy(key[d], t, n);
			key[d][n] = '\0';
			v = t + n + 1;
			while (*v == ' ')
				v++;
			if (*v == '>' || *v == '|')
				fold = ind;
			if (strcmp(key[d], "required") == 0 && d >= 2 &&
			    strcmp(key[d - 1], "items") == 0)
				die_at(spec, first,
				       "the items of array property \"%s\" declare `required` inline -- "
				       "promote the item to a named schema under components/schemas and "
				       "`$ref` it; only a named item's required keys reach the "
				       "contract-vs-daemon gate, so these would be checked by nothing (#605)",
				       key[d - 2]);
		}
		for (k = d + 1; k < APIGEN_MAX_DEPTH; k++)
			key[k][0] = '\0';
	}
	fclose(f);
}

/*
 * ADR-0339 (#599): every GET says what kind of read it is, and every
 * change says which reads it makes stale -- the two facts the events
 * stream announces from. A missing one is a build failure, as a
 * missing x-cix-permission is (ADR-0317): a default would make "this
 * change announces nothing" representable without anyone deciding it.
 *
 * Run after every other check, so a spec that is malformed in some
 * other way is refused for THAT, and test_apigen's fixtures for the
 * older rules keep failing for the reason each was written for.
 */
static void check_read_annotations(const char *spec)
{
	int i;

	for (i = 0; i < g_op_count; i++) {
		const struct api_op *o = &g_ops[i];
		int is_get = strcmp(o->method, "GET") == 0;
		const char *p;

		if (is_get) {
			if (o->read_kind[0] == '\0')
				die_at(spec, o->line,
				       "%s %s has no x-cix-read -- every read must say whether it is "
				       "state, sample, session, stream or derived (ADR-0339)",
				       o->method, o->path);
			if (o->invalidates_set)
				die_at(spec, o->line,
				       "%s %s is a read and declares x-cix-invalidates -- only a change "
				       "makes a read stale",
				       o->method, o->path);
		} else {
			if (o->read_kind[0] != '\0')
				die_at(spec, o->line,
				       "%s %s is not a GET and declares x-cix-read -- it is a change, "
				       "and states x-cix-invalidates instead",
				       o->method, o->path);
			if (!o->invalidates_set)
				die_at(spec, o->line,
				       "%s %s has no x-cix-invalidates -- every change must name the reads "
				       "it makes stale, or [] for none (ADR-0339)",
				       o->method, o->path);
		}
		/* A sample must say how often the daemon re-reads it. A stream
		 * may say how often a subscription to it is sampled, and saying
		 * so is what makes it subscribable (ADR-0339 phase 2); a stream
		 * that is a WebSocket of its own does not. Nothing else has a
		 * period. */
		if (strcmp(o->read_kind, "sample") == 0 ? o->sample_period <= 0
		    : strcmp(o->read_kind, "stream") != 0 && o->sample_period > 0)
			die_at(spec, o->line,
			       "%s %s: x-cix-sample-period goes with x-cix-read: sample (required) or "
			       "stream (to make it subscribable), and with nothing else",
			       o->method, o->path);
		/* A view: a state read, joined from announced reads that are not
		 * themselves views -- one level, so there is no cycle to reason
		 * about and an announcement reaches its views in one step. */
		for (p = o->composed_of; *p != '\0';) {
			const char *comma = strchr(p, ',');
			size_t n = comma != NULL ? (size_t)(comma - p) : strlen(p);
			const struct api_op *t = op_by_id(p, n);

			if (strcmp(o->read_kind, "state") != 0)
				die_at(spec, o->line,
				       "%s %s: x-cix-composed-of declares a view, which is a state read",
				       o->method, o->path);
			if (t == NULL || strcmp(t->method, "GET") != 0 ||
			    (strcmp(t->read_kind, "state") != 0 && strcmp(t->read_kind, "sample") != 0 &&
			     strcmp(t->read_kind, "session") != 0))
				die_at(spec, o->line,
				       "%s %s is composed of \"%.*s\", which is not an announced read",
				       o->method, o->path, (int)n, p);
			if (t == o)
				die_at(spec, o->line, "%s %s cannot be composed of itself", o->method,
				       o->path);
			if (t->composed_of[0] != '\0')
				die_at(spec, o->line,
				       "%s %s is composed of \"%.*s\", which is itself a view -- one level only",
				       o->method, o->path, (int)n, p);
			p += n;
			if (*p == ',')
				p++;
		}
		if (o->volatile_fields[0] != '\0' && strcmp(o->read_kind, "state") != 0)
			die_at(spec, o->line,
			       "%s %s: x-cix-volatile-fields only applies to a state read -- it names "
			       "what the drift check leaves out of the hash",
			       o->method, o->path);
		/* `[*]`: a bulk change -- applying a whole config document,
		 * restoring a backup -- that can change any read there is.
		 * Spelled out rather than listed, because a list of everything
		 * is a list that is wrong the day a read is added. Alone only. */
		if (strcmp(o->invalidates, "*") == 0)
			continue;
		if (strchr(o->invalidates, '*') != NULL)
			die_at(spec, o->line,
			       "%s %s: x-cix-invalidates `*` means every read, and stands alone",
			       o->method, o->path);
		/* Each name an announced read: a stream is subscribed to and a
		 * derived read is computed on request, so neither is ever
		 * made stale. */
		for (p = o->invalidates; *p != '\0';) {
			const char *comma = strchr(p, ',');
			size_t n = comma != NULL ? (size_t)(comma - p) : strlen(p);
			const struct api_op *t = op_by_id(p, n);

			if (t == NULL || strcmp(t->method, "GET") != 0)
				die_at(spec, o->line,
				       "%s %s invalidates \"%.*s\", which is not a GET operation",
				       o->method, o->path, (int)n, p);
			if (strcmp(t->read_kind, "state") != 0 && strcmp(t->read_kind, "sample") != 0 &&
			    strcmp(t->read_kind, "session") != 0)
				die_at(spec, o->line,
				       "%s %s invalidates \"%.*s\", a %s read -- only state, sample and "
				       "session reads are announced",
				       o->method, o->path, (int)n, p, t->read_kind);
			p += n;
			if (*p == ',')
				p++;
		}
	}
}

/*
 * ADR-0368: every operation says whether MCP clients may call it --
 * `x-cix-mcp: tool` or `x-cix-mcp: none`. A missing one is a build
 * failure, as a missing x-cix-permission or x-cix-read is: a default in
 * either direction would make "an agent can call this" happen, or not,
 * without anyone deciding it. Run last, after check_read_annotations(),
 * so a fixture written for an older rule is refused for that rule.
 */
static void check_mcp_annotations(const char *spec)
{
	int i;

	for (i = 0; i < g_op_count; i++)
		if (g_ops[i].mcp[0] == '\0')
			die_at(spec, g_ops[i].line,
			       "%s %s has no x-cix-mcp -- every operation must say tool or none: "
			       "whether MCP clients may call it (ADR-0368)",
			       g_ops[i].method, g_ops[i].path);
}

/*
 * ADR-0368: what an operation must be for a tool to stand for it, and
 * how its arguments are named. A tool's arguments are its path
 * parameters, its query parameters, and -- when it declares a
 * requestBody -- one `body` argument holding the body, so no body
 * property can collide with a parameter and a free-form body has a
 * form. A parameter named `body` would collide with that argument.
 */
static void check_mcp_arguments(const char *spec)
{
	int i, q;

	for (i = 0; i < g_op_count; i++) {
		const struct api_op *op = &g_ops[i];

		if (strcmp(op->mcp, "tool") != 0)
			continue;
		/*
		 * Two kinds of operation have no tool form, decided from the
		 * contract alone: a WebSocket upgrade (it answers 101) is a
		 * session, not a call; and an app password -- an agent's
		 * credential -- can never hold `authenticated`. A body that is
		 * not JSON is a tool, answered as a base64 resource. A read
		 * whose x-cix-read is `stream` is a plain GET of a changing
		 * value, and is not refused for that. What only the handler's
		 * text can answer is test_mcp_exposure's.
		 */
		if (op->upgrade)
			die_at(spec, op->line,
			       "%s is x-cix-mcp: tool, and it answers 101 -- a WebSocket session, "
			       "not a call, so it is never a tool (ADR-0368)",
			       op->op_id);
		if (strcmp(op->permission, "authenticated") == 0)
			die_at(spec, op->line,
			       "%s is x-cix-mcp: tool, and its permission is authenticated, which an "
			       "app password never holds (ADR-0368)",
			       op->op_id);
		if (!op->has_body)
			continue;
		for (q = 0; q < op->n_query; q++)
			if (strcmp(op->query[q], "body") == 0)
				die_at(spec, op->line,
				       "%s is x-cix-mcp: tool with a requestBody, and a query parameter is "
				       "named \"body\", the argument its body travels in (ADR-0368)",
				       op->op_id);
		if (strstr(op->path, "{body}") != NULL)
			die_at(spec, op->line,
			       "%s is x-cix-mcp: tool with a requestBody, and a path parameter is "
			       "named \"body\", the argument its body travels in (ADR-0368)",
			       op->op_id);
	}
}

/* ADR-0339: a read the events stream announces -- state, sample or
 * session. Streams and derived reads are never announced. */
static int is_announced_read(const struct api_op *o)
{
	return strcmp(o->read_kind, "state") == 0 || strcmp(o->read_kind, "sample") == 0 ||
	       strcmp(o->read_kind, "session") == 0;
}

/* ADR-0339: a read's slot in the generation vector, or -1. */
static int announced_slot(const struct api_op *target)
{
	int i, slot = 0;

	for (i = 0; i < g_op_count; i++) {
		if (!is_announced_read(&g_ops[i]))
			continue;
		if (&g_ops[i] == target)
			return slot;
		slot++;
	}
	return -1;
}

/*
 * ADR-0339: build/generated/events_slots.h -- one compile-checked
 * constant per announced read, so a daemon site that announces a read
 * names it as EV_listContainers and a misspelling is a build failure
 * rather than an announcement that silently goes nowhere. Safe to
 * include anywhere: defines only.
 */
static void emit_events_slots(const char *out_path, const char *spec)
{
	FILE *o = fopen(out_path, "w");
	int i, slot = 0;

	if (o == NULL) {
		fprintf(stderr, "apigen: cannot write %s\n", out_path);
		exit(1);
	}
	fprintf(o, "/*\n * GENERATED by tools/apigen.c from %s -- DO NOT EDIT.\n *\n"
	           " * ADR-0339: one slot per announced read (state, sample, session).\n */\n\n"
	           "#ifndef CIX_EVENTS_SLOTS_H\n#define CIX_EVENTS_SLOTS_H\n\n",
	        spec);
	for (i = 0; i < g_op_count; i++)
		if (is_announced_read(&g_ops[i]))
			fprintf(o, "#define EV_%s %d\n", g_ops[i].op_id, slot++);
	fprintf(o, "\n#define EVENTS_READ_COUNT %d\n\n#endif\n", slot);
	fclose(o);
}

/*
 * ADR-0339: build/generated/events_table.h -- every announced read with
 * its kind, sample period and permission, and every change with the
 * slots it makes stale. Included by daemon/src/events.c alone.
 */
static void emit_events_table(const char *out_path, const char *spec)
{
	FILE *o = fopen(out_path, "w");
	int i, n_changes = 0;

	if (o == NULL) {
		fprintf(stderr, "apigen: cannot write %s\n", out_path);
		exit(1);
	}
	fprintf(o, "/*\n * GENERATED by tools/apigen.c from %s -- DO NOT EDIT.\n *\n"
	           " * ADR-0339: the announced reads and what each change makes stale.\n */\n\n",
	        spec);
	fprintf(o, "static const struct events_read g_events_reads[EVENTS_READ_COUNT] = {\n");
	for (i = 0; i < g_op_count; i++) {
		const char *k = g_ops[i].read_kind;

		if (!is_announced_read(&g_ops[i]))
			continue;
		/* A read with no path parameter is one the daemon can run
		 * itself, to verify or sample it; the path is what it asks. */
		fprintf(o, "\t{ \"%s\", %s, %d, \"%s\", \"%s\", \"/v1%s\", %d },\n", g_ops[i].op_id,
		        strcmp(k, "state") == 0    ? "EVENTS_READ_STATE"
		        : strcmp(k, "sample") == 0 ? "EVENTS_READ_SAMPLE"
		                                   : "EVENTS_READ_SESSION",
		        g_ops[i].sample_period, g_ops[i].permission, g_ops[i].volatile_fields,
		        g_ops[i].path, strchr(g_ops[i].path, '{') == NULL);
	}
	fprintf(o, "};\n\n");
	for (i = 0; i < g_op_count; i++) {
		const char *p = g_ops[i].invalidates;

		if (!g_ops[i].invalidates_set || *p == '\0' || strcmp(p, "*") == 0)
			continue;
		fprintf(o, "static const unsigned short ev_inv_%s[] = { ", g_ops[i].op_id);
		while (*p != '\0') {
			const char *comma = strchr(p, ',');
			size_t n = comma != NULL ? (size_t)(comma - p) : strlen(p);

			fprintf(o, "%d, ", announced_slot(op_by_id(p, n)));
			p += n;
			if (*p == ',')
				p++;
		}
		fprintf(o, "};\n");
	}
	fprintf(o, "\nstatic const struct events_change g_events_changes[] = {\n");
	for (i = 0; i < g_op_count; i++) {
		const char *p = g_ops[i].invalidates;
		int n = 0;

		if (!g_ops[i].invalidates_set)
			continue;
		/* `[*]`: every read, as n = -1 (events_announce_change()). */
		if (strcmp(p, "*") == 0) {
			fprintf(o, "\t{ \"%s\", NULL, -1 },\n", g_ops[i].op_id);
			n_changes++;
			continue;
		}
		if (*p != '\0')
			for (n = 1; *p != '\0'; p++)
				n += *p == ',';
		if (n > 0)
			fprintf(o, "\t{ \"%s\", ev_inv_%s, %d },\n", g_ops[i].op_id, g_ops[i].op_id, n);
		else
			fprintf(o, "\t{ \"%s\", NULL, 0 },\n", g_ops[i].op_id);
		n_changes++;
	}
	fprintf(o, "};\n\n#define EVENTS_CHANGE_COUNT %d\n", n_changes);

	/* ADR-0339: (view, component) pairs from x-cix-composed-of. A
	 * trailing sentinel keeps the array non-empty when no view exists;
	 * EVENTS_COMPOSED_COUNT does not count it. */
	{
		int n_pairs = 0;

		fprintf(o, "\nstatic const struct events_composed g_events_composed[] = {\n");
		for (i = 0; i < g_op_count; i++) {
			const char *p = g_ops[i].composed_of;

			while (*p != '\0') {
				const char *comma = strchr(p, ',');
				size_t n = comma != NULL ? (size_t)(comma - p) : strlen(p);

				fprintf(o, "\t{ %d, %d }, /* %s <- %.*s */\n", announced_slot(&g_ops[i]),
				        announced_slot(op_by_id(p, n)), g_ops[i].op_id, (int)n, p);
				n_pairs++;
				p += n;
				if (*p == ',')
					p++;
			}
		}
		fprintf(o, "\t{ -1, -1 },\n};\n\n#define EVENTS_COMPOSED_COUNT %d\n", n_pairs);
	}
	/* ADR-0339 phase 2: the subscribable reads, a stream read with a
	 * period, and how often a subscription to each is sampled. The
	 * sentinel keeps the array non-empty; EVENTS_STREAM_COUNT does not
	 * count it. */
	{
		int n_streams = 0;

		fprintf(o, "\nstatic const struct events_stream g_events_streams[] = {\n");
		for (i = 0; i < g_op_count; i++) {
			if (strcmp(g_ops[i].read_kind, "stream") != 0 || g_ops[i].sample_period <= 0)
				continue;
			fprintf(o, "\t{ \"%s\", %d },\n", g_ops[i].op_id, g_ops[i].sample_period);
			n_streams++;
		}
		fprintf(o, "\t{ NULL, 0 },\n};\n\n#define EVENTS_STREAM_COUNT %d\n", n_streams);
	}
	fclose(o);
}

static void emit_web(const char *out_path, const char *spec)
{
	FILE *o = fopen(out_path, "w");
	int i;

	if (o == NULL) {
		fprintf(stderr, "apigen: cannot write %s\n", out_path);
		exit(1);
	}
	fprintf(o,
	        "/*\n"
	        " * GENERATED by tools/apigen.c from %s -- DO NOT EDIT.\n"
	        " *\n"
	        " * Regenerated on every build and never committed (ADR-0218);\n"
	        " * the cix recipe copies it into the web root at install time.\n"
	        " * To change a path, change the spec.\n"
	        " */\n"
	        "const CIX_API = {\n",
	        spec);
	for (i = 0; i < g_op_count; i++) {
		const char *c;
		int np = 0, seen = 0;

		for (c = g_ops[i].path; *c != '\0'; c++)
			if (*c == '{')
				np++;
		fprintf(o, "\t%s: (", g_ops[i].op_id);
		for (c = NULL, seen = 0; seen < np; seen++)
			fprintf(o, "%sp%d", seen ? ", " : "", seen);
		fprintf(o, ") => `/v1");
		seen = 0;
		for (c = g_ops[i].path; *c != '\0'; c++) {
			if (*c == '{') {
				fprintf(o, "${encodeURIComponent(p%d)}", seen++);
				while (*c != '\0' && *c != '}')
					c++;
				continue;
			}
			fputc(*c, o);
		}
		fprintf(o, "`,\n");
		fprintf(o, "\t%s_METHOD: \"%s\",\n", g_ops[i].op_id, g_ops[i].method);
		/* ADR-0317 (#544): the permission this operation requires, so
		 * the dashboard can tell what a session may do without a second
		 * copy of the policy in JS (sessionMay() in web/app.js). */
		fprintf(o, "\t%s_PERMISSION: \"%s\",\n", g_ops[i].op_id, g_ops[i].permission);
		/* #548: the path template, so the dashboard can tell which
		 * operation a request is (its pre-check in apiRequest()). */
		fprintf(o, "\t%s_PATH: \"/v1%s\",\n", g_ops[i].op_id, g_ops[i].path);
		/*
		 * ADR-0338 (#594): everything a renderer needs to pick a
		 * widget and submit it, in one object -- so a screen names an
		 * operation and gets a correct form rather than hand-building
		 * one. `destructive` is what makes the confirm fire because
		 * the contract says so rather than because someone remembered.
		 */
		fprintf(o, "\t%s_SHAPE: { method: \"%s\", path: \"/v1%s\", permission: \"%s\", "
		           "params: %d, args: ",
		        g_ops[i].op_id, g_ops[i].method, g_ops[i].path, g_ops[i].permission, np);
		/* #592: the path parameters' own fields, so a form can ask for
		 * a key that lives in the URL as it asks for one in the body. */
		emit_js_name(o, g_ops[i].args_schema);
		fprintf(o, ", request: ");
		emit_js_name(o, g_ops[i].req_schema);
		fprintf(o, ", response: ");
		emit_js_name(o, g_ops[i].resp_schema);
		fprintf(o, ", destructive: %s",
		        (g_ops[i].destructive_set ? g_ops[i].destructive
		                                  : strcmp(g_ops[i].method, "DELETE") == 0)
		            ? "true"
		            : "false");
		/* ADR-0339: a read's kind (and a sample's period), or the reads
		 * a change makes stale -- what the events client compares an
		 * announcement against. */
		if (g_ops[i].read_kind[0] != '\0')
			fprintf(o, ", read: \"%s\"", g_ops[i].read_kind);
		else
			fprintf(o, ", read: null");
		if (g_ops[i].sample_period > 0)
			fprintf(o, ", samplePeriod: %d", g_ops[i].sample_period);
		if (g_ops[i].invalidates_set) {
			const char *p = g_ops[i].invalidates;

			fprintf(o, ", invalidates: [");
			while (*p != '\0') {
				const char *comma = strchr(p, ',');
				size_t n = comma != NULL ? (size_t)(comma - p) : strlen(p);

				fprintf(o, "%s\"%.*s\"", p == g_ops[i].invalidates ? "" : ", ", (int)n, p);
				p += n;
				if (*p == ',')
					p++;
			}
			fprintf(o, "]");
		} else {
			fprintf(o, ", invalidates: null");
		}
		fprintf(o, " },\n");
	}
	/*
	 * ADR-0338: the schemas' own fields, in schema order.
	 *
	 * This is the lever the whole change turns on: the modal form, the
	 * list table and the key-value detail stop being three
	 * hand-written widgets and become three renderers over one
	 * structure. A field this emits carries the constraints the daemon
	 * validates, so a form can refuse what the daemon would refuse
	 * instead of discovering it in a 400.
	 */
	fprintf(o, "\tFIELDS: {\n");
	for (i = 0; i < g_comp_schema_count; i++) {
		const struct comp_schema *s = &g_comp_schemas[i];
		int f;

		if (s->n_field == 0)
			continue;
		fprintf(o, "\t\t%s: [\n", s->comp);
		for (f = 0; f < s->n_field; f++) {
			const struct schema_field *fl = &s->field[f];
			int q, req = 0;

			for (q = 0; q < s->n_required; q++)
				if (strcmp(s->required[q], fl->name) == 0)
					req = 1;
			fprintf(o, "\t\t\t{ name: \"%s\", type: \"%s\", required: %s", fl->name,
			        fl->type[0] != '\0' ? fl->type : "string", req ? "true" : "false");
			/* Early, beside the name it replaces: a reader of this
			 * file should see the operator's word next to the
			 * schema's. */
			if (fl->title[0] != '\0') {
				fprintf(o, ", title: ");
				emit_js_string(o, fl->title);
			}
			if (fl->items[0] != '\0')
				fprintf(o, ", items: \"%s\"", fl->items);
			if (fl->format[0] != '\0')
				fprintf(o, ", format: \"%s\"", fl->format);
			if (fl->pattern[0] != '\0') {
				fprintf(o, ", pattern: ");
				emit_js_string(o, fl->pattern);
			}
			if (fl->enum_list[0] != '\0') {
				/* An inline bare list in YAML -- `enum: [ok, failed]`
				 * -- and emitting it verbatim would be a JS array of
				 * UNDEFINED IDENTIFIERS, i.e. a ReferenceError that
				 * takes the whole dashboard down at load. Every value
				 * is re-quoted. */
				char items[APIGEN_ENUM_ITEMS_MAX][APIGEN_ENUM_ITEM_MAX];
				char tmp[APIGEN_ENUM_MAX];
				int n, e;

				snprintf(tmp, sizeof(tmp), "%s", fl->enum_list);
				n = parse_enum_list(tmp, items, APIGEN_ENUM_ITEMS_MAX);
				if (n < 0) {
					fprintf(stderr, "apigen: %s.%s has an enum value longer "
					        "than %d characters\n", s->comp, fl->name,
					        APIGEN_ENUM_ITEM_MAX - 1);
					exit(1);
				}
				if (n > APIGEN_ENUM_ITEMS_MAX) {
					fprintf(stderr, "apigen: %s.%s has %d enum values, "
					        "api.js caps at %d\n", s->comp, fl->name, n,
					        APIGEN_ENUM_ITEMS_MAX);
					exit(1);
				}
				fprintf(o, ", options: [");
				for (e = 0; e < n; e++) {
					if (e > 0)
						fprintf(o, ", ");
					emit_js_string(o, items[e]);
				}
				fprintf(o, "]");
			}
			if (fl->minimum[0] != '\0') {
				fprintf(o, ", minimum: ");
				emit_js_literal(o, fl->minimum);
			}
			if (fl->maximum[0] != '\0') {
				fprintf(o, ", maximum: ");
				emit_js_literal(o, fl->maximum);
			}
			if (fl->max_length[0] != '\0') {
				fprintf(o, ", maxLength: ");
				emit_js_literal(o, fl->max_length);
			}
			if (fl->nullable)
				fprintf(o, ", nullable: true");
			if (fl->default_lit[0] != '\0') {
				/* `fallback`, not `default` -- the latter is a reserved
				 * word in JS and an object literal key that reads as
				 * one invites a future `obj.default` that parses
				 * differently in older engines. */
				fprintf(o, ", fallback: ");
				emit_js_literal(o, fl->default_lit);
			}
			if (fl->read_only)
				fprintf(o, ", readOnly: true");
			if (fl->ui[0] != '\0') {
				fprintf(o, ", ui: ");
				emit_js_string(o, fl->ui);
			}
			/* #592: the schema of a group or of each row. */
			if (fl->of[0] != '\0')
				fprintf(o, ", of: \"%s\"", fl->of);
			/*
			 * DESCRIPTION LAST, DELIBERATELY, and gated as an invariant
			 * in test_apigen.
			 *
			 * It is the only value here that is free English, so it is
			 * the only one that can contain the literal text of another
			 * key -- `options: [`, `minimum: 8`, `required: true` are
			 * all things a sentence about this API might say. Every
			 * reader of this file that matches on a key by text (this
			 * project's own tests, to begin with) can then anchor to
			 * "before the description" and be exact, which is not
			 * possible if prose can sit in the middle of the object.
			 */
			if (fl->desc >= 0 && g_desc_arena[fl->desc] != '\0') {
				fprintf(o, ", description: ");
				emit_js_string(o, g_desc_arena + fl->desc);
			}
			fprintf(o, " },\n");
		}
		fprintf(o, "\t\t],\n");
	}
	fprintf(o, "\t},\n");
	fprintf(o, "};\n");
	fclose(o);
}

/*
 * The config section vocabulary, generated from the ConfigDocument
 * schema (ADR-0206).
 *
 * ADR-0206's fifth point is the owner's hard requirement on the whole
 * design: the schema generates the vocabulary, and nothing hand-
 * maintains a second copy of it. Agreement between two hand-maintained
 * lists is exactly what drifts, and every drift this project has
 * suffered has that shape.
 *
 * So this emits an X-macro of the section names, IN SCHEMA ORDER,
 * which daemon/src/config.c expands to build its renderer table. A
 * section in the schema with no renderer fails to compile; a renderer
 * with no schema entry has nothing to expand from and is equally a
 * build error. That is the enforcement the ADR asks for -- adding a
 * subsystem and forgetting fails the build rather than shipping a
 * quietly partial document.
 *
 * Its own pass over the file, because main()'s parser deliberately
 * stops at the first column-0 key after paths: and components: is
 * exactly that. Same posture as the rest of this tool: anything
 * unrecognised inside the block is a hard error naming the line.
 */
/*
 * Strips a trailing newline and, if the value is quoted, the quotes --
 * so `x-cix-config-key: "image,name"` and `x-cix-config-key: name`
 * both yield exactly the field list, and a comma inside a key cannot
 * be mistaken for YAML structure.
 */
static void scalar_value(const char *line, char *out, size_t out_size)
{
	size_t n;

	snprintf(out, out_size, "%s", value_of(line));
	strip_eol(out);
	n = strlen(out);
	if (n >= 2 && out[0] == '"' && out[n - 1] == '"') {
		memmove(out, out + 1, n - 2);
		out[n - 2] = '\0';
	}
}

/*
 * The ConfigDocument schema is the single source of the configuration
 * vocabulary (ADR-0206) and, since ADR-0292, of how each section may
 * be written. Each section declares:
 *
 *   x-cix-config-kind   object | array
 *   x-cix-config-key    arrays only -- the identity field(s)
 *   x-cix-config-apply  replace | reconcile | state (ADR-0419)
 *   x-cix-config-state  optional -- the members that are OBSERVED
 *   x-cix-config-secret optional -- the fields that hold a secret, each
 *                       reported as its observed marker <field>_set
 *
 * The first three are REQUIRED, and anything else under a section is a
 * hard error. x-cix-config-state is optional because "this section
 * reports nothing back" is a real and common answer, and writing an
 * empty string for it everywhere would be noise rather than a
 * decision. A section whose write semantics are unstated would otherwise
 * default to something, and a default here is a decision nobody made
 * about how an operator's document is allowed to change a live host.
 */
/*
 * ADR-0317 (#540): the permission vocabulary for the daemon, so that
 * "every permission" and "is this a permission" have one source there
 * too -- the list apigen already checked every operation against. A
 * header of its own rather than a section of the route table, because
 * the route table references every handler and hostauth.c must not
 * need them to know the words.
 */
static void emit_permissions(const char *out_path)
{
	FILE *o = fopen(out_path, "w");
	int i;

	if (o == NULL) {
		fprintf(stderr, "apigen: cannot write %s\n", out_path);
		exit(1);
	}
	fprintf(o, "/* Generated by tools/apigen.c from docs/api/openapi.yaml's "
	           "x-cix-permissions (ADR-0317). Do not edit. */\n");
	fprintf(o, "#ifndef CIX_PERMISSIONS_H\n#define CIX_PERMISSIONS_H\n\n");
	fprintf(o, "#define CIX_PERMISSION_COUNT %d\n\n", g_perm_count);
	fprintf(o, "static const char *const cix_permissions[CIX_PERMISSION_COUNT] = {\n");
	for (i = 0; i < g_perm_count; i++)
		fprintf(o, "\t\"%s\",\n", g_perms[i]);
	fprintf(o, "};\n\n#endif\n");
	fclose(o);
}

/*
 * ADR-0368: the MCP tool table -- one row per operation the contract
 * marks `x-cix-mcp: tool`, nothing else. cixd builds each tool's input
 * schema from the names here: every path and query argument is a string
 * in a URL, so the names are the schema, and nothing is described twice.
 * A row's path is the contract's, `{name}` and all; `path_params` and
 * `query_params` are comma-separated names, path ones in path order.
 */
/*
 * ADR-0368: a tool's inputSchema, rendered as JSON text here so cixd
 * carries it whole and builds nothing at runtime. Text that came from
 * the contract is JSON-escaped into the buffer; the buffer is then
 * C-escaped by emit_js_string() as it is written, so a pattern's `\-`
 * is `\\-` on the wire and `\-` again once a client parses it.
 */
struct mcp_json {
	char *p;
	size_t len, cap;
};

static void mj_raw(struct mcp_json *b, const char *s)
{
	size_t n = strlen(s);

	if (b->len + n + 1 > b->cap) {
		size_t cap = b->cap != 0 ? b->cap : 1024;

		while (b->len + n + 1 > cap)
			cap *= 2;
		b->p = realloc(b->p, cap);
		if (b->p == NULL) {
			fprintf(stderr, "apigen: out of memory\n");
			exit(1);
		}
		b->cap = cap;
	}
	memcpy(b->p + b->len, s, n + 1);
	b->len += n;
}

/* A JSON string, with one level of YAML quoting removed. */
static void mj_str(struct mcp_json *b, const char *raw)
{
	size_t n = strlen(raw), i;
	char c[8];

	if (n >= 2 && ((raw[0] == '"' && raw[n - 1] == '"') ||
	               (raw[0] == '\'' && raw[n - 1] == '\''))) {
		raw++;
		n -= 2;
	}
	mj_raw(b, "\"");
	for (i = 0; i < n; i++) {
		unsigned char ch = (unsigned char)raw[i];

		if (ch == '"' || ch == '\\') {
			c[0] = '\\';
			c[1] = (char)ch;
			c[2] = '\0';
		} else if (ch == '\n') {
			snprintf(c, sizeof(c), "\\n");
		} else if (ch < 0x20) {
			snprintf(c, sizeof(c), "\\u%04x", ch);
		} else {
			c[0] = (char)ch;
			c[1] = '\0';
		}
		mj_raw(b, c);
	}
	mj_raw(b, "\"");
}

/* A number, boolean or null verbatim; anything else as a string. */
static void mj_literal(struct mcp_json *b, const char *raw)
{
	const char *p = raw;
	int digits = 0, other = 0;

	if (strcmp(raw, "true") == 0 || strcmp(raw, "false") == 0 || strcmp(raw, "null") == 0) {
		mj_raw(b, raw);
		return;
	}
	if (*p == '-' || *p == '+')
		p++;
	for (; *p != '\0'; p++) {
		if (*p >= '0' && *p <= '9')
			digits++;
		else if (*p != '.')
			other = 1;
	}
	if (digits > 0 && !other)
		mj_raw(b, raw);
	else
		mj_str(b, raw);
}

static void mj_object(struct mcp_json *b, const struct comp_schema *s, int depth);

/* One property's JSON Schema. */
static void mj_field(struct mcp_json *b, const struct schema_field *fl, int depth)
{
	const struct comp_schema *of = fl->of[0] != '\0' ? comp_schema_find(fl->of) : NULL;
	const char *type = fl->type[0] != '\0' ? fl->type : "string";

	/* A field holding a named schema is that schema, or an array of
	 * it; depth bounds a schema that names itself. */
	if (of != NULL && depth < 4) {
		if (strcmp(type, "array") == 0) {
			mj_raw(b, "{\"type\":\"array\",\"items\":");
			mj_object(b, of, depth + 1);
		} else {
			mj_object(b, of, depth + 1);
			return;
		}
	} else {
		mj_raw(b, "{\"type\":");
		if (fl->nullable) {
			mj_raw(b, "[");
			mj_str(b, type);
			mj_raw(b, ",\"null\"]");
		} else {
			mj_str(b, type);
		}
		if (strcmp(type, "array") == 0) {
			mj_raw(b, ",\"items\":{\"type\":");
			mj_str(b, fl->items[0] != '\0' ? fl->items : "string");
			mj_raw(b, "}");
		}
	}
	if (fl->format[0] != '\0') {
		mj_raw(b, ",\"format\":");
		mj_str(b, fl->format);
	}
	if (fl->pattern[0] != '\0') {
		mj_raw(b, ",\"pattern\":");
		mj_str(b, fl->pattern);
	}
	if (fl->enum_list[0] != '\0') {
		char items[APIGEN_ENUM_ITEMS_MAX][APIGEN_ENUM_ITEM_MAX];
		char tmp[APIGEN_ENUM_MAX];
		int n, e;

		snprintf(tmp, sizeof(tmp), "%s", fl->enum_list);
		n = parse_enum_list(tmp, items, APIGEN_ENUM_ITEMS_MAX);
		if (n < 0 || n > APIGEN_ENUM_ITEMS_MAX) {
			fprintf(stderr, "apigen: %s has an enum the MCP table cannot hold\n", fl->name);
			exit(1);
		}
		mj_raw(b, ",\"enum\":[");
		for (e = 0; e < n; e++) {
			if (e > 0)
				mj_raw(b, ",");
			if (strcmp(type, "string") == 0)
				mj_str(b, items[e]);
			else
				mj_literal(b, items[e]);
		}
		mj_raw(b, "]");
	}
	if (fl->minimum[0] != '\0') {
		mj_raw(b, ",\"minimum\":");
		mj_literal(b, fl->minimum);
	}
	if (fl->maximum[0] != '\0') {
		mj_raw(b, ",\"maximum\":");
		mj_literal(b, fl->maximum);
	}
	if (fl->max_length[0] != '\0') {
		mj_raw(b, ",\"maxLength\":");
		mj_literal(b, fl->max_length);
	}
	if (fl->default_lit[0] != '\0') {
		mj_raw(b, ",\"default\":");
		mj_literal(b, fl->default_lit);
	}
	if (fl->title[0] != '\0') {
		mj_raw(b, ",\"title\":");
		mj_str(b, fl->title);
	}
	if (fl->desc >= 0 && g_desc_arena[fl->desc] != '\0') {
		mj_raw(b, ",\"description\":");
		mj_str(b, g_desc_arena + fl->desc);
	}
	mj_raw(b, "}");
}

/* Writes the properties of `s` a caller may send, each preceded by a
 * comma when *first is clear; a readOnly field is the server's. */
static void mj_props(struct mcp_json *b, const struct comp_schema *s, int depth, int *first)
{
	int f;

	for (f = 0; f < s->n_field; f++) {
		if (s->field[f].read_only)
			continue;
		mj_raw(b, *first ? "" : ",");
		*first = 0;
		mj_str(b, s->field[f].name);
		mj_raw(b, ":");
		mj_field(b, &s->field[f], depth);
	}
}

/* The required names of `s` a caller sends, comma-led likewise. */
static void mj_required(struct mcp_json *b, const struct comp_schema *s, int *first)
{
	int q, f;

	for (q = 0; q < s->n_required; q++)
		for (f = 0; f < s->n_field; f++)
			if (strcmp(s->field[f].name, s->required[q]) == 0 && !s->field[f].read_only) {
				mj_raw(b, *first ? "" : ",");
				*first = 0;
				mj_str(b, s->required[q]);
			}
}

static void mj_object(struct mcp_json *b, const struct comp_schema *s, int depth)
{
	int first = 1;

	mj_raw(b, "{\"type\":\"object\",\"properties\":{");
	mj_props(b, s, depth, &first);
	mj_raw(b, "},\"required\":[");
	first = 1;
	mj_required(b, s, &first);
	mj_raw(b, "]}");
}

static void emit_mcp(const char *out_path, const char *spec)
{
	FILE *o = fopen(out_path, "w");
	int i, count = 0;

	if (o == NULL) {
		fprintf(stderr, "apigen: cannot write %s\n", out_path);
		exit(1);
	}
	fprintf(o, "/* Generated by tools/apigen.c from %s's x-cix-mcp (ADR-0368). Do not "
	           "edit. */\n",
	        spec);
	fprintf(o, "#ifndef CIX_MCP_TOOLS_H\n#define CIX_MCP_TOOLS_H\n\n#include <stddef.h> /* NULL, for the table's last row */\n\n");
	fprintf(o, "struct cix_mcp_tool {\n"
	           "\tconst char *name;         /* the operationId */\n"
	           "\tconst char *method;\n"
	           "\tconst char *path;         /* with /v1, {name} per path parameter */\n"
	           "\tconst char *permission;   /* x-cix-permission */\n"
	           "\tconst char *summary;\n"
	           "\tconst char *path_params;  /* comma-separated, in path order */\n"
	           "\tconst char *query_params; /* comma-separated */\n"
	           "\tint has_body;             /* a requestBody: the `body` argument carries it */\n"
	           "\tint read_only;            /* a GET */\n"
	           "\tint destructive;          /* x-cix-destructive, or a DELETE when unstated */\n"
	           "\tconst char *input_schema; /* the tool's inputSchema, as JSON */\n"
	           "};\n\n");
	fprintf(o, "static const struct cix_mcp_tool cix_mcp_tools[] = {\n");
	for (i = 0; i < g_op_count; i++) {
		const struct api_op *op = &g_ops[i];
		char pp[APIGEN_PATH_MAX], qp[APIGEN_MAX_QUERY * APIGEN_QNAME_MAX];
		const char *p;
		size_t pl = 0, ql = 0;
		int q;

		if (strcmp(op->mcp, "tool") != 0)
			continue;
		pp[0] = qp[0] = '\0';
		for (p = strchr(op->path, '{'); p != NULL; p = strchr(p + 1, '{')) {
			const char *e = strchr(p, '}');

			if (e == NULL)
				break;
			pl += (size_t)snprintf(pp + pl, sizeof(pp) - pl, "%s%.*s", pl > 0 ? "," : "",
			                       (int)(e - p - 1), p + 1);
			if (pl >= sizeof(pp))
				die_at(spec, op->line, "%s %s: too many path parameters for the MCP table",
				       op->method, op->path);
		}
		for (q = 0; q < op->n_query; q++) {
			ql += (size_t)snprintf(qp + ql, sizeof(qp) - ql, "%s%s", ql > 0 ? "," : "",
			                       op->query[q]);
			if (ql >= sizeof(qp))
				die_at(spec, op->line, "%s %s: too many query parameters for the MCP table",
				       op->method, op->path);
		}
		{
			const struct comp_schema *args =
			    op->args_schema[0] != '\0' ? comp_schema_find(op->args_schema) : NULL;
			const struct comp_schema *body =
			    op->req_schema[0] != '\0' ? comp_schema_find(op->req_schema) : NULL;
			struct mcp_json js = { NULL, 0, 0 };
			int first = 1;

			mj_raw(&js, "{\"type\":\"object\",\"properties\":{");
			if (args != NULL)
				mj_props(&js, args, 0, &first);
			for (q = 0; q < op->n_query; q++) {
				mj_raw(&js, first ? "" : ",");
				first = 0;
				mj_str(&js, op->query[q]);
				mj_raw(&js, ":{\"type\":\"string\",\"description\":\"A query parameter.\"}");
			}
			/* One argument for the whole body, whatever its shape: a
			 * schema with fields is rendered, and a free-form one (a
			 * map, a merge) is an object the handler validates. */
			if (op->has_body) {
				mj_raw(&js, first ? "" : ",");
				first = 0;
				mj_raw(&js, "\"body\":");
				if (body != NULL && body->n_field > 0) {
					mj_object(&js, body, 0);
					js.len--; /* reopen the object to add its description */
					js.p[js.len] = '\0';
				} else {
					mj_raw(&js, "{\"type\":\"object\"");
				}
				mj_raw(&js, ",\"description\":\"The request body.\"}");
			}
			mj_raw(&js, "},\"required\":[");
			first = 1;
			if (args != NULL)
				mj_required(&js, args, &first);
			if (op->has_body && op->body_required) {
				mj_raw(&js, first ? "" : ",");
				first = 0;
				mj_raw(&js, "\"body\"");
			}
			mj_raw(&js, "],\"additionalProperties\":false}");

			fprintf(o, "\t{ \"%s\", \"%s\", \"/v1%s\", \"%s\", ", op->op_id, op->method,
			        op->path, op->permission);
			emit_js_string(o, op->summary);
			fprintf(o, ", \"%s\", \"%s\", %d, %d, %d, ", pp, qp, op->has_body,
			        strcmp(op->method, "GET") == 0,
			        op->destructive_set ? op->destructive : strcmp(op->method, "DELETE") == 0);
			emit_js_string(o, js.p);
			fprintf(o, " },\n");
			free(js.p);
		}
		count++;
	}
	/* An empty initialiser list is not valid C; a NULL row ends a table
	 * that may have none. */
	fprintf(o, "\t{ NULL, NULL, NULL, NULL, NULL, NULL, NULL, 0, 0, 0, NULL },\n};\n\n");
	fprintf(o, "#define CIX_MCP_TOOL_COUNT %d\n\n#endif\n", count);
	fclose(o);
}

/* Whether the comma-separated list `csv` names `want` exactly. */
static int csv_has(const char *csv, const char *want)
{
	size_t wn = strlen(want);
	const char *p = csv;

	while (*p != '\0') {
		const char *e = strchr(p, ',');
		size_t n = e != NULL ? (size_t)(e - p) : strlen(p);

		if (n == wn && strncmp(p, want, n) == 0)
			return 1;
		p += n;
		if (*p == ',')
			p++;
	}
	return 0;
}

static void emit_config_sections(const char *out_path, const char *spec)
{
	FILE *f = fopen(spec, "r");
	FILE *o;
	char line[4096];
	char names[256][APIGEN_ID_MAX];
	char kinds[256][16];
	char keys[256][128];
	char modes[256][16];
	char states[256][320];
	char secrets[256][128];
	int has_key[256];
	int count = 0;
	int lineno = 0;
	int in_doc = 0, in_props = 0;
	int replace_count = 0;
	int reconcile_count = 0;
	int i;

	if (f == NULL) {
		fprintf(stderr, "apigen: cannot reopen %s\n", spec);
		exit(1);
	}
	while (read_spec_line(line, sizeof(line), f, spec, &lineno) != NULL) {
		char key[APIGEN_PATH_MAX];
		int ind;

		if (is_ignorable(line))
			continue;
		ind = indent_of(line);
		if (!in_doc) {
			if (ind == 4 && key_at(line, 4, key, sizeof(key)) &&
			    strcmp(key, "ConfigDocument") == 0)
				in_doc = 1;
			continue;
		}
		/* The schema ends where the next same-level key begins. */
		if (ind <= 4)
			break;
		if (!in_props) {
			if (ind == 6 && key_at(line, 6, key, sizeof(key)) &&
			    strcmp(key, "properties") == 0)
				in_props = 1;
			continue;
		}
		if (ind > 10)
			continue; /* a folded description's continuation lines */
		if (ind == 10) {
			if (count == 0)
				die_at(spec, lineno, "a section attribute before any section");
			if (!key_at(line, 10, key, sizeof(key)))
				die_at(spec, lineno, "expected a section attribute here, got: %.60s",
				       line + ind);
			if (strcmp(key, "description") == 0)
				continue;
			if (strcmp(key, "x-cix-config-kind") == 0) {
				scalar_value(line, kinds[count - 1], sizeof(kinds[0]));
				continue;
			}
			if (strcmp(key, "x-cix-config-key") == 0) {
				scalar_value(line, keys[count - 1], sizeof(keys[0]));
				has_key[count - 1] = 1;
				continue;
			}
			if (strcmp(key, "x-cix-config-apply") == 0) {
				scalar_value(line, modes[count - 1], sizeof(modes[0]));
				continue;
			}
			if (strcmp(key, "x-cix-config-state") == 0) {
				scalar_value(line, states[count - 1], sizeof(states[0]));
				continue;
			}
			if (strcmp(key, "x-cix-config-secret") == 0) {
				scalar_value(line, secrets[count - 1], sizeof(secrets[0]));
				continue;
			}
			die_at(spec, lineno,
			       "unrecognised attribute \"%s\" under config section \"%s\"", key,
			       names[count - 1]);
		}
		if (ind != 8)
			continue;
		if (!key_at(line, 8, key, sizeof(key)))
			die_at(spec, lineno,
			       "expected a config section name here, got: %.60s", line + ind);
		for (i = 0; i < count; i++) {
			if (strcmp(names[i], key) == 0)
				die_at(spec, lineno,
				       "config section \"%s\" is listed twice -- the section "
				       "vocabulary must be a set", key);
		}
		if (count >= (int)(sizeof(names) / sizeof(names[0])))
			die_at(spec, lineno, "too many config sections");
		snprintf(names[count], sizeof(names[count]), "%s", key);
		kinds[count][0] = '\0';
		keys[count][0] = '\0';
		modes[count][0] = '\0';
		states[count][0] = '\0';
		secrets[count][0] = '\0';
		has_key[count] = 0;
		count++;
	}
	fclose(f);

	if (!in_doc)
		die_at(spec, 0, "no ConfigDocument schema found -- ADR-0206 requires it to "
		                "exist, since it is the source of the config vocabulary");
	if (count == 0)
		die_at(spec, 0, "ConfigDocument has no properties -- a config document with "
		                "no sections would be a silently empty view");

	for (i = 0; i < count; i++) {
		int is_array = strcmp(kinds[i], "array") == 0;

		if (!is_array && strcmp(kinds[i], "object") != 0)
			die_at(spec, 0,
			       "config section \"%s\": x-cix-config-kind must be \"object\" or "
			       "\"array\" (got \"%s\")", names[i], kinds[i]);
		if (strcmp(modes[i], "replace") != 0 && strcmp(modes[i], "reconcile") != 0 &&
		    strcmp(modes[i], "state") != 0)
			die_at(spec, 0,
			       "config section \"%s\": x-cix-config-apply must be \"replace\", "
			       "\"reconcile\" or \"state\" (got \"%s\") -- ADR-0419: every section is "
			       "declared or state, and none is \"manual\"", names[i], modes[i]);
		if (secrets[i][0] != '\0') {
			/*
			 * ADR-0419: a secret is never in the document. What the
			 * document carries instead is the observed marker
			 * <field>_set, so each secret must have its marker in
			 * the section's state list -- one spelling, derived
			 * from the mark, never a second list to keep in step.
			 */
			const char *p = secrets[i];

			if (strcmp(modes[i], "state") == 0)
				die_at(spec, 0,
				       "config section \"%s\" is state, so it is never applied and "
				       "x-cix-config-secret means nothing for it", names[i]);
			while (*p != '\0') {
				char want[160];
				const char *e = strchr(p, ',');
				size_t n = e != NULL ? (size_t)(e - p) : strlen(p);

				if (n == 0 || n + 5 > sizeof(want))
					die_at(spec, 0, "config section \"%s\": x-cix-config-secret has "
					       "an empty or overlong field name", names[i]);
				memcpy(want, p, n);
				memcpy(want + n, "_set", 5);
				if (!csv_has(states[i], want))
					die_at(spec, 0,
					       "config section \"%s\": secret field \"%.*s\" needs its "
					       "observed marker \"%s\" in x-cix-config-state -- the "
					       "document reports that a secret is set, never the secret",
					       names[i], (int)n, p, want);
				p += n;
				if (*p == ',')
					p++;
			}
		}
		if (is_array && !has_key[i])
			die_at(spec, 0,
			       "config section \"%s\" is an array and must declare "
			       "x-cix-config-key -- \"\" to compare it by position, which is "
			       "right only for an ordered list of scalars", names[i]);
		if (!is_array && has_key[i])
			die_at(spec, 0,
			       "config section \"%s\" is an object, so x-cix-config-key means "
			       "nothing for it", names[i]);
		if (strcmp(modes[i], "replace") == 0)
			replace_count++;
		if (strcmp(modes[i], "reconcile") == 0)
			reconcile_count++;
	}

	o = fopen(out_path, "w");
	if (o == NULL) {
		fprintf(stderr, "apigen: cannot write %s\n", out_path);
		exit(1);
	}
	fprintf(o, "/* Generated by tools/apigen.c from %s -- do not edit. */\n", spec);
	fprintf(o, "#ifndef CIX_GENERATED_CONFIG_SECTIONS_H\n");
	fprintf(o, "#define CIX_GENERATED_CONFIG_SECTIONS_H\n\n");
	fprintf(o, "/* Section order is the contract: a section never depends on one\n");
	fprintf(o, " * below it. The last two fields are the section's OBSERVED members\n");
	fprintf(o, " * (what the host reports rather than what it was told) and its\n");
	fprintf(o, " * SECRET fields (never in the document, ADR-0419). See the\n");
	fprintf(o, " * ConfigDocument schema for why each is declared there. */\n");
	fprintf(o, "#define CIX_CONFIG_SECTIONS(X) \\\n");
	for (i = 0; i < count; i++)
		fprintf(o, "\tX(%s, CONFIG_KIND_%s, \"%s\", CONFIG_APPLY_%s, \"%s\", \"%s\")%s\n",
		        names[i],
		        strcmp(kinds[i], "array") == 0 ? "ARRAY" : "OBJECT", keys[i],
		        strcmp(modes[i], "replace") == 0     ? "REPLACE"
		        : strcmp(modes[i], "reconcile") == 0 ? "RECONCILE"
		                                             : "STATE",
		        states[i], secrets[i],
		        i + 1 < count ? " \\" : "");
	fprintf(o, "\n/* The sections one setter can replace outright. Expanded on its\n");
	fprintf(o, " * own so the apply functions are declared, defined and tabulated\n");
	fprintf(o, " * from this list and nothing else -- a section declared\n");
	fprintf(o, " * \"replace\" with no apply function does not link, and an apply\n");
	fprintf(o, " * function for a section that is not is an unused-function error. */\n");
	fprintf(o, "#define CIX_CONFIG_SECTIONS_REPLACE(X) \\\n");
	for (i = 0; i < count; i++) {
		if (strcmp(modes[i], "replace") != 0)
			continue;
		replace_count--;
		fprintf(o, "\tX(%s)%s\n", names[i], replace_count > 0 ? " \\" : "");
	}
	fprintf(o, "\n/* The sections applied element by element. Same guard as above:\n");
	fprintf(o, " * the element operations are declared and tabulated from this\n");
	fprintf(o, " * list alone. */\n");
	fprintf(o, "#define CIX_CONFIG_SECTIONS_RECONCILE(X) \\\n");
	for (i = 0; i < count; i++) {
		if (strcmp(modes[i], "reconcile") != 0)
			continue;
		reconcile_count--;
		fprintf(o, "\tX(%s)%s\n", names[i], reconcile_count > 0 ? " \\" : "");
	}
	fprintf(o, "\n#define CIX_CONFIG_SECTION_COUNT %d\n\n", count);
	fprintf(o, "#endif\n");
	fclose(o);
}

int main(int argc, char **argv)
{
	const char *spec;
	FILE *f;
	char line[4096];
	int lineno = 0;
	int in_paths = 0;
	char cur_path[APIGEN_PATH_MAX];
	int cur_op = -1;   /* index into g_ops of the operation being read */
	int i, j;
	int list = 0;
	const char *emit_path = NULL;
	const char *emit_cli_path = NULL;
	const char *emit_web_path = NULL;
	const char *emit_config_path = NULL;
	const char *emit_permissions_path = NULL;
	const char *emit_shapes_path = NULL;
	const char *emit_events_slots_path = NULL;
	const char *emit_events_table_path = NULL;
	const char *emit_mcp_path = NULL;
	const char *emit_cli_ops_path = NULL;

	if (argc < 2) {
		fprintf(stderr, "usage: apigen <openapi.yaml> "
		                "[--list | --emit-routes <out.h> | --emit-cli <out.h> | "
		                "--emit-web <out.js> | --emit-config-sections <out.h> | "
		                "--emit-permissions <out.h> | --emit-shapes <out.h> | "
		                "--emit-events-slots <out.h> | --emit-events-table <out.h> | --emit-mcp <out.h>]\n");
		return 2;
	}
	spec = argv[1];
	for (i = 2; i < argc; i++) {
		if (strcmp(argv[i], "--list") == 0)
			list = 1;
		else if (strcmp(argv[i], "--emit-routes") == 0 && i + 1 < argc)
			emit_path = argv[++i];
		else if (strcmp(argv[i], "--emit-cli") == 0 && i + 1 < argc)
			emit_cli_path = argv[++i];
		else if (strcmp(argv[i], "--emit-cli-ops") == 0 && i + 1 < argc)
			emit_cli_ops_path = argv[++i];
		else if (strcmp(argv[i], "--emit-web") == 0 && i + 1 < argc)
			emit_web_path = argv[++i];
		else if (strcmp(argv[i], "--emit-permissions") == 0 && i + 1 < argc)
			emit_permissions_path = argv[++i];
		else if (strcmp(argv[i], "--emit-shapes") == 0 && i + 1 < argc)
			emit_shapes_path = argv[++i];
		else if (strcmp(argv[i], "--emit-config-sections") == 0 && i + 1 < argc)
			emit_config_path = argv[++i];
		else if (strcmp(argv[i], "--emit-events-slots") == 0 && i + 1 < argc)
			emit_events_slots_path = argv[++i];
		else if (strcmp(argv[i], "--emit-mcp") == 0 && i + 1 < argc)
			emit_mcp_path = argv[++i];
		else if (strcmp(argv[i], "--emit-events-table") == 0 && i + 1 < argc)
			emit_events_table_path = argv[++i];
		else {
			fprintf(stderr, "apigen: unknown option '%s'\n", argv[i]);
			return 2;
		}
	}

	/* Parameters referenced by $ref must be known before the paths are
	 * read, and components: comes after paths: in the file (#282). */
	load_component_params(spec);
	/* #575: a response schema named by $ref must be known before the
	 * paths are read, for the same reason -- components: comes after. */
	load_component_schemas(spec);
	/* Before anything reads a field list: an allOf schema's fields are
	 * not complete until its referenced schema has been merged in. */
	resolve_allof(spec);
	/* ADR-0317: the words every x-cix-permission is checked against. */
	load_permission_vocabulary(spec);

	f = fopen(spec, "r");
	if (f == NULL) {
		fprintf(stderr, "apigen: cannot open %s\n", spec);
		return 1;
	}
	cur_path[0] = '\0';

	while (read_spec_line(line, sizeof(line), f, spec, &lineno) != NULL) {
		char key[APIGEN_PATH_MAX];
		int ind;

		/* An inline request body's folded description, before any
		 * dispatch and before is_ignorable() -- see schema_desc_line()
		 * for why that ordering is the whole point (#603). */
		if (g_req_schema >= 0 && schema_desc_line(&g_req_rd, spec, lineno, line))
			continue;
		if (is_ignorable(line))
			continue;
		ind = indent_of(line);

		/* ADR-0368: a folded or literal summary (`summary: >`, 89 of them)
		 * is the more-indented lines that follow, joined with spaces. */
		if (g_summary_op >= 0) {
			if (ind > 6) {
				char *s = g_ops[g_summary_op].summary;
				size_t have = strlen(s);
				char text[512];

				if (strlen(line + ind) >= sizeof(text))
					die_at(spec, lineno, "a summary line longer than %zu bytes",
					       sizeof(text) - 1);
				snprintf(text, sizeof(text), "%s", line + ind);
				strip_eol(text);
				if (have + 1 + strlen(text) >= sizeof(g_ops[0].summary))
					die_at(spec, lineno,
					       "%s's summary is longer than %d bytes -- shorten it; a "
					       "summary is never cut",
					       g_ops[g_summary_op].op_id, APIGEN_SUMMARY_MAX - 1);
				snprintf(s + have, sizeof(g_ops[0].summary) - have, "%s%s", have > 0 ? " " : "",
				         text);
				continue;
			}
			g_summary_op = -1;
		}

		/* paths: opens the only section this tool reads, and the next
		 * column-0 key closes it. Everything outside is another
		 * document's business (components/, servers:, info:). */
		if (ind == 0) {
			if (key_at(line, 0, key, sizeof(key)) && strcmp(key, "paths") == 0) {
				in_paths = 1;
				cur_path[0] = '\0';
				cur_op = -1;
				continue;
			}
			if (in_paths)
				break;
			continue;
		}
		if (!in_paths)
			continue;

		if (ind == 2) {
			if (!key_at(line, 2, key, sizeof(key)))
				die_at(spec, lineno, "expected a path key here, got: %.60s",
				       line + ind);
			if (key[0] != '/')
				die_at(spec, lineno,
				       "\"%s\" is not a path -- every key directly under paths: must "
				       "start with '/'", key);
			param_item_flush(cur_op, spec, lineno);
			g_in_params = 0;
			g_in_responses = 0;
			g_in_200 = 0;
			g_in_resp_props = 0;
			g_in_request = 0;
			g_req_schema = -1;
			snprintf(cur_path, sizeof(cur_path), "%s", key);
			cur_op = -1;
			continue;
		}

		if (ind == 4) {
			if (!key_at(line, 4, key, sizeof(key)))
				die_at(spec, lineno, "expected an HTTP method here, got: %.60s",
				       line + ind);
			if (!is_http_method(key))
				die_at(spec, lineno,
				       "\"%s\" is not an HTTP method. Only methods may appear directly "
				       "under a path; this tool refuses to guess what else might mean.",
				       key);
			if (cur_path[0] == '\0')
				die_at(spec, lineno, "method \"%s\" appears before any path", key);
			if (g_op_count >= APIGEN_MAX_OPS)
				die_at(spec, lineno, "more than %d operations", APIGEN_MAX_OPS);
			param_item_flush(cur_op, spec, lineno);
			g_in_params = 0;
			/* #575: the response reader resets here for the same reason
			 * g_in_params does -- a new operation must not inherit where
			 * the previous one left off, even where the grammar makes it
			 * harmless today. */
			g_in_responses = 0;
			g_in_200 = 0;
			g_in_resp_props = 0;
			g_in_request = 0;
			g_req_schema = -1;
			cur_op = g_op_count++;
			memset(&g_ops[cur_op], 0, sizeof(g_ops[cur_op]));
			for (j = 0; key[j] != '\0'; j++)
				g_ops[cur_op].method[j] = (char)(key[j] - 'a' + 'A');
			g_ops[cur_op].method[j] = '\0';
			snprintf(g_ops[cur_op].path, sizeof(g_ops[cur_op].path), "%s", cur_path);
			g_ops[cur_op].line = lineno;
			continue;
		}

		/* Operation-level keys. Only the two this tool consumes are
		 * read; the rest (summary, description, responses, ...) are
		 * another concern and are passed over deliberately, not
		 * accidentally -- they are the documented body of the API, and
		 * reading them is not this tool's job. */
		if (ind == 6 && cur_op >= 0) {
			if (!key_at(line, 6, key, sizeof(key)))
				continue;
			/* Any operation-level key ends the parameter list that
			 * may have preceded it (#282). */
			param_item_flush(cur_op, spec, lineno);
			g_in_params = strcmp(key, "parameters") == 0;
			/*
			 * #575: the same for the response-shape reader. An
			 * operation-level key that is not `responses` ends it, so a
			 * `required` belonging to some later section cannot be read
			 * as a response's.
			 */
			g_in_responses = strcmp(key, "responses") == 0;
			g_in_resp_props = 0;
			if (!g_in_responses)
				g_in_200 = 0;
			/* ADR-0338: and the same for the request-body reader.
			 * An operation-level key that is not `requestBody` ends
			 * it, which is also where a synthesized inline schema
			 * (#603) stops receiving lines -- its own reader state
			 * must go with it, or the next operation's body would be
			 * read into the previous operation's schema. */
			g_in_request = strcmp(key, "requestBody") == 0;
			if (g_in_request && cur_op >= 0)
				g_ops[cur_op].has_body = 1;
			if (!g_in_request)
				g_req_schema = -1;
			if (strcmp(key, "x-cix-destructive") == 0) {
				char v[16];

				snprintf(v, sizeof(v), "%s", value_of(line));
				strip_eol(v);
				if (strcmp(v, "true") != 0 && strcmp(v, "false") != 0)
					die_at(spec, lineno,
					       "x-cix-destructive must be true or false, not \"%s\"", v);
				g_ops[cur_op].destructive = strcmp(v, "true") == 0;
				g_ops[cur_op].destructive_set = 1;
			}
			if (strcmp(key, "operationId") == 0) {
				char v[APIGEN_ID_MAX];

				snprintf(v, sizeof(v), "%s", value_of(line));
				strip_eol(v);
				if (v[0] == '\0')
					die_at(spec, lineno, "empty operationId");
				snprintf(g_ops[cur_op].op_id, sizeof(g_ops[cur_op].op_id), "%s", v);
			} else if (strcmp(key, "summary") == 0) {
				char v[sizeof(g_ops[0].summary)];
				size_t n;

				/* ADR-0368: an MCP tool's description. A summary is one
				 * line in this contract, sometimes quoted. */
				if (strlen(value_of(line)) >= sizeof(v))
					die_at(spec, lineno,
					       "a summary longer than %zu bytes -- shorten it; a summary is "
					       "never cut",
					       sizeof(v) - 1);
				snprintf(v, sizeof(v), "%s", value_of(line));
				strip_eol(v);
				n = strlen(v);
				if (n >= 2 && (v[0] == '"' || v[0] == '\'') && v[n - 1] == v[0]) {
					memmove(v, v + 1, n - 2);
					v[n - 2] = '\0';
				}
				if (strcmp(v, ">") == 0 || strcmp(v, ">-") == 0 || strcmp(v, "|") == 0 ||
				    strcmp(v, "|-") == 0) {
					/* A block: its lines follow (the hook at the loop's top). */
					g_ops[cur_op].summary[0] = '\0';
					g_summary_op = cur_op;
				} else {
					snprintf(g_ops[cur_op].summary, sizeof(g_ops[cur_op].summary), "%s", v);
				}
			} else if (strcmp(key, "x-cix-rest-param") == 0) {
				char v[16];

				snprintf(v, sizeof(v), "%s", value_of(line));
				strip_eol(v);
				if (strcmp(v, "true") != 0)
					die_at(spec, lineno,
					       "x-cix-rest-param only takes the value true -- omit it "
					       "entirely for an ordinary single-segment parameter");
				g_ops[cur_op].rest_param = 1;
			} else if (strcmp(key, "x-cix-permission") == 0) {
				char v[APIGEN_PERM_MAX];

				snprintf(v, sizeof(v), "%s", value_of(line));
				strip_eol(v);
				if (g_ops[cur_op].permission[0] != '\0')
					die_at(spec, lineno,
					       "%s %s declares x-cix-permission twice -- one permission per "
					       "operation (ADR-0317)",
					       g_ops[cur_op].method, g_ops[cur_op].path);
				if (!perm_is_known(v))
					die_at(spec, lineno,
					       "%s %s requires \"%s\", which is not in x-cix-permissions -- "
					       "the vocabulary is closed (ADR-0317)",
					       g_ops[cur_op].method, g_ops[cur_op].path, v);
				snprintf(g_ops[cur_op].permission, sizeof(g_ops[cur_op].permission), "%s", v);
			} else if (strcmp(key, "x-cix-expose") == 0) {
				char v[APIGEN_EXPOSE_MAX];

				snprintf(v, sizeof(v), "%s", value_of(line));
				strip_eol(v);
				/* Whitespace-free, so a consumer can treat the value as
				 * one token: "[cli, web]" and "[cli,web]" mean the same
				 * thing and must not read differently downstream. */
				{
					char *w = v;
					char *r = v;

					while (*r != '\0') {
						if (*r != ' ' && *r != '\t')
							*w++ = *r;
						r++;
					}
					*w = '\0';
				}
				snprintf(g_ops[cur_op].expose, sizeof(g_ops[cur_op].expose), "%s", v);
			} else if (strcmp(key, "x-cix-cli") == 0) {
				/* ADR-0418: the command words, where the default rule
				 * (emit_cli_ops()) does not give the CLI's own. One
				 * quoted string of lower-case words. */
				char v[APIGEN_CLI_MAX + 2];
				size_t n, k;

				snprintf(v, sizeof(v), "%s", value_of(line));
				strip_eol(v);
				n = strlen(v);
				if (n < 3 || v[0] != '"' || v[n - 1] != '"')
					die_at(spec, lineno, "x-cix-cli must be one quoted string of words");
				v[n - 1] = '\0';
				for (k = 1; v[k] != '\0'; k++)
					if (!((v[k] >= 'a' && v[k] <= 'z') || (v[k] >= '0' && v[k] <= '9') ||
					      v[k] == '-' || v[k] == ' '))
						die_at(spec, lineno,
						       "x-cix-cli \"%s\": words are lower-case letters, digits "
						       "and '-', separated by one space",
						       v + 1);
				if (strstr(v + 1, "  ") != NULL || v[1] == ' ' || v[n - 2] == ' ')
					die_at(spec, lineno, "x-cix-cli \"%s\": one space between words", v + 1);
				snprintf(g_ops[cur_op].cli, sizeof(g_ops[cur_op].cli), "%s", v + 1);
			} else if (strcmp(key, "x-cix-mcp") == 0) {
				char v[16];

				/* ADR-0368: whether MCP clients may call this, decided
				 * per operation and never defaulted. */
				snprintf(v, sizeof(v), "%s", value_of(line));
				strip_eol(v);
				if (g_ops[cur_op].mcp[0] != '\0')
					die_at(spec, lineno, "%s %s declares x-cix-mcp twice",
					       g_ops[cur_op].method, g_ops[cur_op].path);
				if (strcmp(v, "tool") != 0 && strcmp(v, "none") != 0)
					die_at(spec, lineno,
					       "x-cix-mcp must be tool or none, not \"%s\" (ADR-0368)", v);
				snprintf(g_ops[cur_op].mcp, sizeof(g_ops[cur_op].mcp), "%s", v);
			} else if (strcmp(key, "x-cix-read") == 0) {
				char v[16];

				/* ADR-0339: the five kinds, and nothing else. */
				snprintf(v, sizeof(v), "%s", value_of(line));
				strip_eol(v);
				if (g_ops[cur_op].read_kind[0] != '\0')
					die_at(spec, lineno, "%s %s declares x-cix-read twice",
					       g_ops[cur_op].method, g_ops[cur_op].path);
				if (strcmp(v, "state") != 0 && strcmp(v, "sample") != 0 &&
				    strcmp(v, "session") != 0 && strcmp(v, "stream") != 0 &&
				    strcmp(v, "derived") != 0)
					die_at(spec, lineno,
					       "x-cix-read must be state, sample, session, stream or derived, "
					       "not \"%s\" (ADR-0339)",
					       v);
				snprintf(g_ops[cur_op].read_kind, sizeof(g_ops[cur_op].read_kind), "%s", v);
			} else if (strcmp(key, "x-cix-sample-period") == 0) {
				char v[16];
				char *end;
				long p;

				snprintf(v, sizeof(v), "%s", value_of(line));
				strip_eol(v);
				p = strtol(v, &end, 10);
				if (end == v || *end != '\0' || p < 1 || p > 3600)
					die_at(spec, lineno,
					       "x-cix-sample-period is whole seconds from 1 to 3600, not \"%s\"",
					       v);
				g_ops[cur_op].sample_period = (int)p;
			} else if (strcmp(key, "x-cix-invalidates") == 0) {
				if (g_ops[cur_op].invalidates_set)
					die_at(spec, lineno, "%s %s declares x-cix-invalidates twice",
					       g_ops[cur_op].method, g_ops[cur_op].path);
				flow_list_compact(g_ops[cur_op].invalidates, sizeof(g_ops[cur_op].invalidates),
				                  value_of(line), spec, lineno, "x-cix-invalidates");
				g_ops[cur_op].invalidates_set = 1;
			} else if (strcmp(key, "x-cix-composed-of") == 0) {
				flow_list_compact(g_ops[cur_op].composed_of, sizeof(g_ops[cur_op].composed_of),
				                  value_of(line), spec, lineno, "x-cix-composed-of");
			} else if (strcmp(key, "x-cix-volatile-fields") == 0) {
				flow_list_compact(g_ops[cur_op].volatile_fields,
				                  sizeof(g_ops[cur_op].volatile_fields), value_of(line), spec,
				                  lineno, "x-cix-volatile-fields");
			}
			continue;
		}

		/*
		 * The 200 response's schema (#575).
		 *
		 * Two forms, and they are the only two the spec uses for an
		 * object response -- measured 2026-10-07: 159 operations name
		 * a components/schemas entry with `$ref` at indent 16, and 69
		 * declare an inline `type: object`, of which 42 carry their
		 * own `required`. A bare array (2), a string (3), and anything
		 * reached through allOf nest deeper than this reads, so they
		 * record no shape -- see api_op's own comment for why silence
		 * is the right answer here and a refusal is the right answer
		 * for a route.
		 */
		/* ADR-0368: `requestBody: required: true` makes a tool's
		 * `body` argument required. */
		if (g_in_request && cur_op >= 0 && ind == 8 && key_at(line, 8, key, sizeof(key)) &&
		    strcmp(key, "required") == 0 && strncmp(value_of(line), "true", 4) == 0)
			g_ops[cur_op].body_required = 1;
		/* ADR-0338: requestBody: content: application/json: schema:
		 * $ref -- the $ref at 14, which names a component. */
		if (g_in_request && cur_op >= 0 && ind == 14 &&
		    key_at(line, 14, key, sizeof(key)) && strcmp(key, "$ref") == 0) {
			ref_tail(value_of(line), g_ops[cur_op].req_schema,
			         sizeof(g_ops[cur_op].req_schema));
			continue;
		}
		/*
		 * Or the schema is written out here, which is how 82 of the 123
		 * are (#603). It is read into a synthesized component named
		 * `<operationId>Request` by the same reader that reads a real
		 * one, at base 16 instead of 8.
		 *
		 * `type:` is not required to come first -- `required:` and
		 * `properties:` appear in both orders in this spec -- so the
		 * schema is created by the first line at 14 that is not a
		 * `$ref`, whatever it is.
		 */
		if (g_in_request && cur_op >= 0 && ind >= 14) {
			if (g_req_schema < 0 && ind == 14 && key_at(line, 14, key, sizeof(key)) &&
			    (strcmp(key, "type") == 0 || strcmp(key, "required") == 0 ||
			     strcmp(key, "properties") == 0)) {
				char name[APIGEN_ID_MAX];
				int s;

				snprintf(name, sizeof(name), "%sRequest", g_ops[cur_op].op_id);
				/*
				 * A synthesized name must not collide with a real
				 * component: one would silently overwrite the other,
				 * and which won would depend on pass order. The
				 * contract is free to add a component called
				 * `fooRequest` at any time, so this is checked rather
				 * than assumed to be impossible.
				 */
				if (comp_schema_find(name) != NULL)
					die_at(spec, lineno,
					       "%s's inline request body would be synthesized as "
					       "\"%s\", which is already a component schema -- give "
					       "one of them another name",
					       g_ops[cur_op].op_id, name);
				if (g_comp_schema_count >= APIGEN_MAX_COMP_SCHEMAS)
					die_at(spec, lineno, "more than %d component schemas",
					       APIGEN_MAX_COMP_SCHEMAS);
				s = g_comp_schema_count++;
				memset(&g_comp_schemas[s], 0, sizeof(g_comp_schemas[s]));
				snprintf(g_comp_schemas[s].comp, sizeof(g_comp_schemas[s].comp),
				         "%s", name);
				g_comp_schemas[s].line = lineno;
				snprintf(g_ops[cur_op].req_schema, sizeof(g_ops[cur_op].req_schema),
				         "%s", name);
				schema_reader_init(&g_req_rd, 16, s);
				g_req_schema = s;
			}
			if (g_req_schema >= 0 && schema_body_line(&g_req_rd, spec, lineno, line, ind))
				continue;
		}
		if (g_in_responses && cur_op >= 0) {
			if (ind == 8) {
				g_in_200 = key_at(line, 8, key, sizeof(key)) &&
				           strcmp(key, "\"200\"") == 0;
				if (key_at(line, 8, key, sizeof(key)) && strcmp(key, "\"101\"") == 0)
					g_ops[cur_op].upgrade = 1;
				continue;
			}
			if (g_in_200 && ind == 16 && key_at(line, 16, key, sizeof(key))) {
				if (strcmp(key, "$ref") == 0) {
					ref_tail(value_of(line), g_ops[cur_op].resp_schema,
					         sizeof(g_ops[cur_op].resp_schema));
				} else if (strcmp(key, "required") == 0) {
					char v[1024];

					snprintf(v, sizeof(v), "%s", value_of(line));
					strip_eol(v);
					g_ops[cur_op].n_resp_required =
					    parse_inline_list(v, g_ops[cur_op].resp_required,
					                      APIGEN_MAX_REQUIRED);
					if (g_ops[cur_op].n_resp_required > APIGEN_MAX_REQUIRED)
						die_at(spec, lineno,
						       "%s's response lists %d required names, apigen "
						       "caps at %d", g_ops[cur_op].op_id,
						       g_ops[cur_op].n_resp_required, APIGEN_MAX_REQUIRED);
				}
				g_in_resp_props = strcmp(key, "properties") == 0;
				continue;
			}
			/* An inline schema's own property names, at 18. */
			if (g_in_200 && g_in_resp_props && ind == 18 &&
			    key_at(line, 18, key, sizeof(key))) {
				size_t used = strlen(g_ops[cur_op].resp_props);

				if (used + strlen(key) + 2 >= sizeof(g_ops[cur_op].resp_props))
					die_at(spec, lineno,
					       "operation \"%s\" declares more inline response properties "
					       "than this tool can record; raise resp_props rather than let "
					       "the self-consistency check below go unsound",
					       g_ops[cur_op].op_id);
				snprintf(g_ops[cur_op].resp_props + used,
				         sizeof(g_ops[cur_op].resp_props) - used, "%s,", key);
				continue;
			}
		}

		/*
		 * The parameter list itself (#282): entries at 8, their own
		 * keys at 10. Only the declared NAMES are wanted here --
		 * schema, description and required are the contract's
		 * business and not this tool's.
		 */
		if (g_in_params && cur_op >= 0 && (ind == 8 || ind == 10 || ind == 12)) {
			const char *text = line + ind;

			if (ind == 8) {
				param_item_flush(cur_op, spec, lineno);
				if (text[0] != '-')
					continue;
				text++;
				while (*text == ' ')
					text++;
				if (strncmp(text, "$ref:", 5) == 0) {
					param_ref_resolve(cur_op, text, spec, lineno);
					continue;
				}
			}
			/* #592: the entry as a field too. The `- ` line's key is
			 * one of the entry's own, so it counts as indent 10. */
			param_field_key(&g_item_field, &g_item_in_schema, &g_item_is_path,
			                ind == 8 ? 10 : ind, 10, text, spec, lineno);
			if (ind == 12)
				continue;
			{
				char k[APIGEN_QNAME_MAX];
				const char *colon = strchr(text, ':');
				size_t kl;

				if (colon == NULL)
					continue;
				kl = (size_t)(colon - text);
				if (kl == 0 || kl + 1 >= sizeof(k))
					continue;
				memcpy(k, text, kl);
				k[kl] = '\0';
				{
					char v[APIGEN_QNAME_MAX];

					snprintf(v, sizeof(v), "%s", value_of(colon));
					strip_eol(v);
					if (strcmp(k, "name") == 0)
						snprintf(g_item_name, sizeof(g_item_name), "%s", v);
					else if (strcmp(k, "in") == 0 && strcmp(v, "query") == 0)
						g_item_is_query = 1;
				}
			}
			continue;
		}
	}
	param_item_flush(cur_op, spec, lineno);
	fclose(f);

	if (g_op_count == 0) {
		fprintf(stderr, "apigen: %s: no operations found -- refusing to emit an empty "
		                "route table, which would silently unroute the whole API\n", spec);
		return 1;
	}

	/*
	 * A request schema that names NOTHING is worse than none (#603).
	 *
	 * FIELDS omits a schema with no fields, so an operation whose
	 * `request:` names such a schema hands a renderer a key that
	 * resolves to undefined -- which fails at render time, where
	 * `request: null` would have fallen back to an authored form
	 * correctly. A body with no properties is not a form, and saying so
	 * is the whole of the fix.
	 *
	 * This really happens: a request body may be a bare scalar
	 * (`schema: { type: string }`), and before the keyword allow-list
	 * above, `attachContainerNetwork`'s `oneOf` body produced exactly
	 * this -- a name in its shape and no table to look it up in.
	 */
	{
		int i;

		for (i = 0; i < g_op_count; i++) {
			const struct comp_schema *s;

			if (g_ops[i].req_schema[0] == '\0')
				continue;
			s = comp_schema_find(g_ops[i].req_schema);
			if (s != NULL && s->n_field == 0)
				g_ops[i].req_schema[0] = '\0';
		}
	}

	/*
	 * #592: each operation's path parameters, as the schema `args`
	 * names -- in the TEMPLATE's order, which is the order the route
	 * function takes them, so a form can pass them straight through.
	 *
	 * A declaration that does not match the template is refused rather
	 * than reordered. All 132 operations with path parameters declare
	 * them in template order (measured 2026-10-17), so this costs
	 * nothing today and keeps a field from ever filling another's
	 * place in a URL. An undeclared template parameter is refused for
	 * the same reason: it would be a form field nobody described.
	 */
	{
		int i;

		for (i = 0; i < g_op_count; i++) {
			struct comp_schema *s;
			char name[APIGEN_ID_MAX];
			const char *c;
			int n = 0, s_idx;

			for (c = g_ops[i].path; *c != '\0'; c++) {
				char seg[APIGEN_QNAME_MAX];
				size_t k = 0;

				if (*c != '{')
					continue;
				c++;
				while (*c != '}' && *c != '\0' && k + 1 < sizeof(seg))
					seg[k++] = *c++;
				seg[k] = '\0';
				if (n >= g_n_path_field[i] || strcmp(g_path_field[i][n].name, seg) != 0)
					die_at(spec, g_ops[i].line,
					       "%s: path parameter {%s} is not the declared parameter in "
					       "that position -- declare every path parameter, in the "
					       "order the path names them", g_ops[i].op_id, seg);
				n++;
			}
			if (n != g_n_path_field[i])
				die_at(spec, g_ops[i].line,
				       "%s declares %d path parameters and its path names %d",
				       g_ops[i].op_id, g_n_path_field[i], n);
			if (n == 0)
				continue;
			snprintf(name, sizeof(name), "%sArgs", g_ops[i].op_id);
			if (comp_schema_find(name) != NULL)
				die_at(spec, g_ops[i].line,
				       "%s's path parameters would be synthesized as \"%s\", which is "
				       "already a component schema -- give one of them another name",
				       g_ops[i].op_id, name);
			if (g_comp_schema_count >= APIGEN_MAX_COMP_SCHEMAS)
				die_at(spec, g_ops[i].line, "more than %d component schemas",
				       APIGEN_MAX_COMP_SCHEMAS);
			s_idx = g_comp_schema_count++;
			s = &g_comp_schemas[s_idx];
			memset(s, 0, sizeof(*s));
			snprintf(s->comp, sizeof(s->comp), "%s", name);
			s->line = g_ops[i].line;
			for (n = 0; n < g_n_path_field[i]; n++) {
				s->field[n] = g_path_field[i][n];
				/* A path segment is always a string on the wire, and
				 * always present: OpenAPI requires `required: true`
				 * of every path parameter. */
				if (s->field[n].type[0] == '\0')
					snprintf(s->field[n].type, sizeof(s->field[n].type), "string");
				snprintf(s->required[n], sizeof(s->required[n]), "%s",
				         s->field[n].name);
				snprintf(s->props + strlen(s->props), sizeof(s->props) - strlen(s->props),
				         "%s,", s->field[n].name);
			}
			s->n_field = g_n_path_field[i];
			s->n_required = g_n_path_field[i];
			snprintf(g_ops[i].args_schema, sizeof(g_ops[i].args_schema), "%s", name);
		}
	}

	/*
	 * Every operation must have an operationId, because it is the join
	 * key between the spec, the daemon's handler, and each channel's
	 * entry point. An operation without one cannot be dispatched to or
	 * declared, so it is a hard error rather than a skipped row.
	 */
	for (i = 0; i < g_op_count; i++) {
		if (g_ops[i].op_id[0] == '\0')
			die_at(spec, g_ops[i].line,
			       "%s %s has no operationId -- it is the join key between the spec, the "
			       "daemon handler and each channel, so an operation without one cannot "
			       "be routed",
			       g_ops[i].method, g_ops[i].path);
	}
	/*
	 * #575: a schema whose `required` names a property it does not
	 * declare is a contract that contradicts itself, and nothing could
	 * ever satisfy it.
	 *
	 * A build failure rather than a warning, by the same argument every
	 * other refusal in this tool makes: the spec is the authority, and
	 * an authority that disagrees with itself is worse than one that is
	 * merely incomplete. There is no legitimate reason to write one.
	 *
	 * The spec had exactly one, found by sweeping all 82 gateable GETs
	 * against 192.168.15.95 before `test_apishape` had ever been
	 * compiled: `listStorage` declared `required: [disks]` with a
	 * `properties` block naming `storage`, which is what the daemon has
	 * always sent. Fixed in the same change. 144 component schemas and
	 * the other 338 operations were clean, so this check costs nothing
	 * and closes the hole permanently -- and it needs no daemon, which
	 * makes it the cheaper half of #575's two gates.
	 */
	for (i = 0; i < g_op_count; i++) {
		int q;

		for (q = 0; q < g_ops[i].n_resp_required; q++) {
			char needle[APIGEN_QNAME_MAX + 2];

			snprintf(needle, sizeof(needle), "%s,", g_ops[i].resp_required[q]);
			if (strstr(g_ops[i].resp_props, needle) != NULL)
				continue;
			die_at(spec, g_ops[i].line,
			       "%s declares its 200 response requires \"%s\", but that schema's own "
			       "properties do not include it -- nothing could satisfy this, so it is "
			       "a contract that contradicts itself",
			       g_ops[i].op_id, g_ops[i].resp_required[q]);
		}
	}
	/*
	 * #592: every `of` names a schema this tool read. A form draws a
	 * group or a row from it, and one naming nothing would draw an
	 * empty box the operator could not fill.
	 */
	for (i = 0; i < g_comp_schema_count; i++) {
		int f;

		for (f = 0; f < g_comp_schemas[i].n_field; f++) {
			const char *of = g_comp_schemas[i].field[f].of;

			if (of[0] != '\0' && comp_schema_find(of) == NULL)
				die_at(spec, g_comp_schemas[i].line,
				       "%s.%s refers to schema %s, which does not exist",
				       g_comp_schemas[i].comp, g_comp_schemas[i].field[f].name, of);
		}
	}
	for (i = 0; i < g_comp_schema_count; i++) {
		int q;

		for (q = 0; q < g_comp_schemas[i].n_required; q++) {
			char needle[APIGEN_QNAME_MAX + 2];

			snprintf(needle, sizeof(needle), "%s,", g_comp_schemas[i].required[q]);
			if (strstr(g_comp_schemas[i].props, needle) != NULL)
				continue;
			die_at(spec, g_comp_schemas[i].line,
			       "schema %s requires \"%s\", but does not declare it as a property -- "
			       "nothing could satisfy this, so it is a contract that contradicts "
			       "itself",
			       g_comp_schemas[i].comp, g_comp_schemas[i].required[q]);
		}
	}
	/*
	 * ADR-0317 (#539): every operation states the permission it
	 * requires. A default would make "no stated policy" representable
	 * again, so a missing one is a build failure, not a fallback --
	 * the owner's decision of 2026-09-29.
	 */
	for (i = 0; i < g_op_count; i++) {
		if (g_ops[i].permission[0] == '\0')
			die_at(spec, g_ops[i].line,
			       "%s %s has no x-cix-permission -- every operation must state the "
			       "permission it requires (ADR-0317)",
			       g_ops[i].method, g_ops[i].path);
	}
	for (i = 0; i < g_op_count; i++) {
		for (j = i + 1; j < g_op_count; j++) {
			if (strcmp(g_ops[i].op_id, g_ops[j].op_id) == 0)
				die_at(spec, g_ops[j].line,
				       "duplicate operationId \"%s\" (first seen at line %d) -- ids must "
				       "be unique to be a join key at all",
				       g_ops[j].op_id, g_ops[i].line);
		}
	}
	check_inline_item_required(spec);
	check_read_annotations(spec);
	check_mcp_annotations(spec);
	check_mcp_arguments(spec);

	if (emit_path != NULL)
		emit_routes(emit_path, spec);
	if (emit_cli_path != NULL)
		emit_cli(emit_cli_path, spec);
	if (emit_cli_ops_path != NULL)
		emit_cli_ops(emit_cli_ops_path, spec);
	if (emit_shapes_path != NULL)
		emit_shapes(emit_shapes_path, spec);
	if (emit_web_path != NULL)
		emit_web(emit_web_path, spec);
	if (emit_events_slots_path != NULL)
		emit_events_slots(emit_events_slots_path, spec);
	if (emit_events_table_path != NULL)
		emit_events_table(emit_events_table_path, spec);
	if (emit_mcp_path != NULL)
		emit_mcp(emit_mcp_path, spec);
	if (emit_permissions_path != NULL)
		emit_permissions(emit_permissions_path);
	if (emit_config_path != NULL)
		emit_config_sections(emit_config_path, spec);
	if (list) {
		for (i = 0; i < g_op_count; i++)
			printf("%s /v1%s %s %s\n", g_ops[i].method, g_ops[i].path, g_ops[i].op_id,
			       g_ops[i].expose[0] != '\0' ? g_ops[i].expose : "-");
	} else {
		printf("%d\n", g_op_count);
	}
	return 0;
}
