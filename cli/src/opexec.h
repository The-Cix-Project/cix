/*
 * ADR-0422: one executor for every generated command.
 *
 * A command's grammar is its generated row in build/generated/cli_ops.h:
 * the path parameters are positionals in path order, and each query
 * parameter and top-level request-body property is a flag spelled as
 * its field name (`http_enabled` is `--http-enabled=VALUE`). This file
 * turns argv into the request that row describes -- the path, the query
 * string and the JSON body -- and nothing else. Sending it and printing
 * the answer stay in main.c, so a command printed by a hand formatter
 * prints exactly as it did.
 *
 * A value is written by its type: a string, integer or number as it is;
 * a boolean `true` or `false`; an array of scalars comma-separated; an
 * object, or an array of objects, as JSON; `null` for a nullable field.
 * `@PATH` reads any value from a file and `-` from stdin (once). A
 * secret takes only those two, never a literal.
 *
 * Included by main.c after cli_ops.h, like cmdtree.h: the generated
 * tables are static data, so one translation unit holds them.
 */
#ifndef CIX_CLI_OPEXEC_H
#define CIX_CLI_OPEXEC_H

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "json.h"

/* main.c's, the one query-value encoder. */
static void url_encode_query_value(const char *in, char *out, size_t out_size);

/* A value read from a file or stdin is bounded, so a wrong path names
 * itself instead of filling memory. 16 MiB is above any recipe or
 * deployment the corpus holds. */
#define OPEXEC_VALUE_MAX (16u * 1024u * 1024u)

/* The request one row and its argv describe. */
struct opexec_request {
	char path[1024];  /* path and query string */
	char *body;       /* JSON, or NULL for no body; free() it */
};

/*
 * One command's synopsis -- its words, positionals and flags -- as an
 * indented entry wrapped at 78 columns, then its summary. `lead` is
 * what the first line begins with ("  " in help, "usage: cixctl " in
 * an error).
 */
static void opexec_synopsis(FILE *out, const struct cli_op *op, const char *lead)
{
	char tok[160];
	int col, i;

	col = fprintf(out, "%s%s", lead, op->words);
	for (i = 0; i < op->n_params + op->n_flags; i++) {
		size_t t = 0;

		if (i < op->n_params) {
			const char *s = op->params[i].name;

			for (; *s != '\0' && t + 1 < sizeof(tok); s++)
				tok[t++] = (char)toupper((unsigned char)*s);
			tok[t] = '\0';
		} else {
			const struct cli_op_flag *f = &op->flags[i - op->n_params];
			const char *val = f->secret                          ? "@PATH|-"
			                  : f->enum_list[0] != '\0'          ? f->enum_list
			                  : f->type == 'b'                   ? "true|false"
			                                                     : "VALUE";
			const char *n;

			t += (size_t)snprintf(tok, sizeof(tok), "%s--", f->required ? "" : "[");
			for (n = f->name; *n != '\0' && t + 1 < sizeof(tok); n++)
				tok[t++] = *n == '_' ? '-' : *n;
			tok[t] = '\0';
			snprintf(tok + t, sizeof(tok) - t, "=%s%s%s", val, f->nullable ? "|null" : "",
			         f->required ? "" : "]");
		}
		if (col + 1 + (int)strlen(tok) > 78)
			col = fprintf(out, "\n      ") - 1;
		col += fprintf(out, " %s", tok);
	}
	fprintf(out, "\n");
	/* The summary, word-wrapped under the synopsis. */
	if (op->summary != NULL && op->summary[0] != '\0') {
		const char *p = op->summary;

		col = fprintf(out, "     ");
		while (*p != '\0') {
			const char *e = strchr(p, ' ');
			int n = e != NULL ? (int)(e - p) : (int)strlen(p);

			if (col > 5 && col + 1 + n > 78)
				col = fprintf(out, "\n     ") - 1;
			col += fprintf(out, " %.*s", n, p);
			p += n;
			while (*p == ' ')
				p++;
		}
		fputc('\n', out);
	}
}

static void opexec_usage(const struct cli_op *op)
{
	opexec_synopsis(stderr, op, "usage: cixctl ");
}

/*
 * Help for the generated commands whose words begin with `words`
 * (all of them when nwords is 0). Returns how many were printed.
 */
static int opexec_help(FILE *out, char **words, int nwords)
{
	int i, n = 0;

	for (i = 0; i < CLI_OPS_COUNT; i++) {
		const char *p = CLI_OPS[i].words;
		int w, match = 1;

		for (w = 0; w < nwords && match; w++) {
			size_t len = strlen(words[w]);

			match = strncmp(p, words[w], len) == 0 && (p[len] == ' ' || p[len] == '\0');
			p += len;
			while (*p == ' ')
				p++;
		}
		if (!match)
			continue;
		opexec_synopsis(out, &CLI_OPS[i], "  ");
		n++;
	}
	return n;
}

/* The flag `--spelled` names, or NULL. */
static const struct cli_op_flag *opexec_flag(const struct cli_op *op, const char *spelled,
                                             size_t n)
{
	int i;

	for (i = 0; i < op->n_flags; i++) {
		const char *a = op->flags[i].name;
		size_t k;

		if (strlen(a) != n)
			continue;
		for (k = 0; k < n; k++)
			if ((a[k] == '_' ? '-' : a[k]) != spelled[k])
				break;
		if (k == n)
			return &op->flags[i];
	}
	return NULL;
}

/*
 * Reads a whole file, or stdin for "-", into a NUL-terminated buffer.
 * With `one_line` -- a scalar or a secret -- a single trailing newline
 * is dropped, because a file holding one value ends in one and the
 * value does not. A document (a recipe's content) keeps its bytes. A
 * NUL byte is refused: JSON carries text, and a NUL would end the value
 * there without a word.
 */
static char *opexec_read_value(const char *what, int *stdin_used, int one_line)
{
	FILE *in;
	char *buf;
	size_t len = 0, cap = 4096;

	if (strcmp(what, "-") == 0) {
		if (*stdin_used) {
			fprintf(stderr, "cixctl: stdin can give one value per command\n");
			return NULL;
		}
		*stdin_used = 1;
		in = stdin;
	} else {
		in = fopen(what + 1, "r");
		if (in == NULL) {
			fprintf(stderr, "cixctl: %s: %s\n", what + 1, strerror(errno));
			return NULL;
		}
	}
	buf = malloc(cap);
	while (buf != NULL) {
		size_t got;

		if (len + 1 >= cap) {
			char *nb;

			if (cap >= OPEXEC_VALUE_MAX) {
				fprintf(stderr, "cixctl: %s: larger than %u bytes\n", what,
				        OPEXEC_VALUE_MAX);
				free(buf);
				buf = NULL;
				break;
			}
			nb = realloc(buf, cap * 2);
			if (nb == NULL) {
				free(buf);
				buf = NULL;
				break;
			}
			buf = nb;
			cap *= 2;
		}
		got = fread(buf + len, 1, cap - len - 1, in);
		len += got;
		if (got == 0)
			break;
	}
	if (in != stdin)
		fclose(in);
	if (buf == NULL)
		return NULL;
	if (memchr(buf, '\0', len) != NULL) {
		fprintf(stderr, "cixctl: %s: holds a NUL byte, which a JSON string cannot carry\n",
		        what);
		free(buf);
		return NULL;
	}
	if (one_line && len > 0 && buf[len - 1] == '\n')
		len--;
	buf[len] = '\0';
	return buf;
}

/* Writes one scalar of type t ('s', 'i', 'n', 'b') from text. */
static int opexec_scalar(struct json_writer *w, char t, const char *text, const char *flag)
{
	char *end;

	switch (t) {
	case 'i': {
		long long v;

		errno = 0;
		v = strtoll(text, &end, 10);
		if (errno != 0 || end == text || *end != '\0') {
			fprintf(stderr, "cixctl: --%s: \"%s\" is not an integer\n", flag, text);
			return -1;
		}
		jw_int(w, v);
		return 0;
	}
	case 'n': {
		double v;

		errno = 0;
		v = strtod(text, &end);
		if (errno != 0 || end == text || *end != '\0') {
			fprintf(stderr, "cixctl: --%s: \"%s\" is not a number\n", flag, text);
			return -1;
		}
		jw_num(w, v);
		return 0;
	}
	case 'b':
		if (strcmp(text, "true") == 0)
			jw_bool(w, 1);
		else if (strcmp(text, "false") == 0)
			jw_bool(w, 0);
		else {
			fprintf(stderr, "cixctl: --%s: \"%s\" is not true or false\n", flag, text);
			return -1;
		}
		return 0;
	default:
		jw_str(w, text);
		return 0;
	}
}

/* Whether text is one of the flag's enum values; an empty list allows any. */
static int opexec_enum_ok(const struct cli_op_flag *f, const char *text, const char *flag)
{
	const char *p = f->enum_list;
	size_t tl = strlen(text);

	if (p == NULL || *p == '\0')
		return 1;
	while (*p != '\0') {
		const char *e = strchr(p, '|');
		size_t n = e != NULL ? (size_t)(e - p) : strlen(p);

		if (n == tl && strncmp(p, text, n) == 0)
			return 1;
		p += n;
		if (*p == '|')
			p++;
	}
	fprintf(stderr, "cixctl: --%s: \"%s\" is not one of %s\n", flag, text, f->enum_list);
	return 0;
}

/*
 * Writes the flag's value as JSON by its type. An array may also be
 * given as JSON, starting with `[`, for an item a comma list cannot
 * carry (an argv entry holding a comma).
 */
static int opexec_value(struct json_writer *w, const struct cli_op_flag *f, const char *text,
                        const char *flag)
{
	if (f->nullable && strcmp(text, "null") == 0) {
		jw_null(w);
		return 0;
	}
	if (f->type == 'o' || (f->type == 'a' && (f->items == 'o' || text[0] == '['))) {
		struct json_value *v = json_parse(text, strlen(text));

		if (v == NULL || v->type != (f->type == 'o' ? JSON_OBJECT : JSON_ARRAY)) {
			fprintf(stderr, "cixctl: --%s: not a JSON %s\n", flag,
			        f->type == 'o' ? "object" : "array");
			json_free(v);
			return -1;
		}
		jw_value(w, v);
		json_free(v);
		return 0;
	}
	if (f->type == 'a') {
		const char *p = text;

		jw_arr_open(w);
		while (*text != '\0') {
			const char *e = strchr(p, ',');
			size_t n = e != NULL ? (size_t)(e - p) : strlen(p);
			char *item = strndup(p, n);
			int rc;

			if (item == NULL)
				return -1;
			rc = opexec_enum_ok(f, item, flag) ? opexec_scalar(w, f->items, item, flag) : -1;
			free(item);
			if (rc != 0)
				return -1;
			if (e == NULL)
				break;
			p = e + 1;
		}
		jw_arr_close(w);
		return 0;
	}
	if (!opexec_enum_ok(f, text, flag))
		return -1;
	return opexec_scalar(w, f->type, text, flag);
}

/*
 * Builds the request `op` describes from argv (the words after the
 * command's own). Returns 0, or 2 after printing why and the usage.
 */
static int opexec_build(const struct cli_op *op, int argc, char **argv,
                        struct opexec_request *out)
{
	const char *pos[4];
	const char *given[64];
	int npos = 0, stdin_used = 0, i, rc = 2;
	size_t pl = 0;
	const char *p;
	char query[1024];
	size_t ql = 0;
	struct json_writer w;
	int in_body = 0;

	memset(out, 0, sizeof(*out));
	memset(given, 0, sizeof(given));
	/* apigen refuses a row with more flags than given[] holds. */
	if (op->body_by_hand) {
		fprintf(stderr, "cixctl: %s's body is not a set of fields; its command writes it\n",
		        op->words);
		return 2;
	}
	for (i = 0; i < argc; i++) {
		const char *a = argv[i];

		if (strncmp(a, "--", 2) == 0) {
			const char *eq = strchr(a + 2, '=');
			const struct cli_op_flag *f;

			if (eq == NULL) {
				fprintf(stderr, "cixctl: %s: a flag takes a value, as --%s=VALUE\n", a,
				        a + 2);
				opexec_usage(op);
				return 2;
			}
			f = opexec_flag(op, a + 2, (size_t)(eq - a - 2));
			if (f == NULL) {
				fprintf(stderr, "cixctl: %s does not take %.*s\n", op->words,
				        (int)(eq - a), a);
				opexec_usage(op);
				return 2;
			}
			if (given[f - op->flags] != NULL) {
				fprintf(stderr, "cixctl: %.*s is given twice\n", (int)(eq - a), a);
				return 2;
			}
			given[f - op->flags] = eq + 1;
			continue;
		}
		if (npos >= op->n_params) {
			fprintf(stderr, "cixctl: %s takes %d name(s); \"%s\" is one too many\n",
			        op->words, op->n_params, a);
			opexec_usage(op);
			return 2;
		}
		if (a[0] == '\0' || strpbrk(a, "/?# \t") != NULL) {
			fprintf(stderr, "cixctl: \"%s\" is not a name\n", a);
			return 2;
		}
		pos[npos++] = a;
	}
	if (npos < op->n_params) {
		opexec_usage(op);
		return 2;
	}
	for (i = 0; i < op->n_flags; i++) {
		if (op->flags[i].required && given[i] == NULL) {
			const char *n;

			fprintf(stderr, "cixctl: %s needs --", op->words);
			for (n = op->flags[i].name; *n != '\0'; n++)
				fputc(*n == '_' ? '-' : *n, stderr);
			fputc('\n', stderr);
			opexec_usage(op);
			return 2;
		}
	}

	/* The path, its parameters filled in order. */
	npos = 0;
	for (p = op->path; *p != '\0' && pl + 1 < sizeof(out->path); p++) {
		if (*p == '{') {
			const char *e = strchr(p, '}');

			pl += (size_t)snprintf(out->path + pl, sizeof(out->path) - pl, "%s",
			                       pos[npos++]);
			p = e;
			continue;
		}
		out->path[pl++] = *p;
	}
	out->path[pl < sizeof(out->path) ? pl : sizeof(out->path) - 1] = '\0';

	jw_init(&w);
	query[0] = '\0';
	for (i = 0; i < op->n_flags; i++) {
		const struct cli_op_flag *f = &op->flags[i];
		char flag[96], *read = NULL;
		const char *text = given[i];
		size_t k;

		if (text == NULL)
			continue;
		for (k = 0; f->name[k] != '\0' && k + 1 < sizeof(flag); k++)
			flag[k] = f->name[k] == '_' ? '-' : f->name[k];
		flag[k] = '\0';
		if (text[0] == '@' || strcmp(text, "-") == 0) {
			read = opexec_read_value(text, &stdin_used,
			                         f->secret || (f->type != 'o' && f->type != 'a' &&
			                                       f->type != 's'));
			if (read == NULL)
				goto out;
			text = read;
		} else if (f->secret) {
			fprintf(stderr,
			        "cixctl: --%s is a secret: give it as --%s=@PATH or --%s=- (stdin), "
			        "never on the command line (ADR-0422)\n",
			        flag, flag, flag);
			goto out;
		}
		if (f->in == 'q') {
			char enc[768];

			/* url_encode_query_value() stops at the buffer, quietly. */
			if (strlen(text) * 3 >= sizeof(enc)) {
				fprintf(stderr, "cixctl: --%s is too long for a query value\n", flag);
				free(read);
				goto out;
			}
			url_encode_query_value(text, enc, sizeof(enc));
			ql += (size_t)snprintf(query + ql, sizeof(query) - ql, "%c%s=%s",
			                       ql == 0 ? '?' : '&', f->name, enc);
			free(read);
			if (ql >= sizeof(query)) {
				fprintf(stderr, "cixctl: the query string is too long\n");
				goto out;
			}
			continue;
		}
		if (!in_body) {
			jw_obj_open(&w);
			in_body = 1;
		}
		jw_key(&w, f->name);
		if (opexec_value(&w, f, text, flag) != 0) {
			free(read);
			goto out;
		}
		free(read);
	}
	if (op->has_body) {
		if (!in_body) {
			jw_obj_open(&w);
			in_body = 1;
		}
		jw_obj_close(&w);
		out->body = strndup(w.buf, w.len);
		if (out->body == NULL)
			goto out;
	}
	if (pl + ql + 1 > sizeof(out->path)) {
		fprintf(stderr, "cixctl: the request path is too long\n");
		free(out->body);
		out->body = NULL;
		goto out;
	}
	memcpy(out->path + strlen(out->path), query, ql + 1);
	rc = 0;
out:
	jw_free(&w);
	return rc;
}

/*
 * The row whose words argv begins with, the longest such, and how many
 * words it took; NULL when none matches.
 */
static const struct cli_op *opexec_find(int argc, char **argv, int *nwords)
{
	const struct cli_op *best = NULL;
	int i, bestn = 0;

	for (i = 0; i < CLI_OPS_COUNT; i++) {
		char words[160], *w, *save = NULL;
		int n = 0;

		snprintf(words, sizeof(words), "%s", CLI_OPS[i].words);
		for (w = strtok_r(words, " ", &save); w != NULL; w = strtok_r(NULL, " ", &save), n++)
			if (n >= argc || strcmp(argv[n], w) != 0)
				break;
		if (w == NULL && n > bestn) {
			best = &CLI_OPS[i];
			bestn = n;
		}
	}
	*nwords = bestn;
	return best;
}

/*
 * `cixctl __request WORDS... ARGS...`: the request the generated
 * command would send -- method, path, then the body -- printed and not
 * sent. Hidden, like __complete: it is how test_cli checks the executor
 * without a daemon, before any command runs through it (ADR-0422 stage
 * 1).
 */
static int opexec_show(int argc, char **argv)
{
	struct opexec_request req;
	const struct cli_op *op;
	int nw, rc;

	op = opexec_find(argc, argv, &nw);
	if (op == NULL) {
		fprintf(stderr, "cixctl: no generated command starts that way\n");
		return 2;
	}
	rc = opexec_build(op, argc - nw, argv + nw, &req);
	if (rc != 0)
		return rc;
	printf("%s %s\n", op->method, req.path);
	if (req.body != NULL)
		printf("%s\n", req.body);
	free(req.body);
	return 0;
}

#endif /* CIX_CLI_OPEXEC_H */
