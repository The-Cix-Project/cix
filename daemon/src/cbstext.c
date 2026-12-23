/* See cbstext.h. */
#include "cbstext.h"

#include <stdio.h>
#include <string.h>

/* Sets *key to an approval line's whole metadata key and *hex to its value. */
static int cbs_approval_line(const char *line, size_t len, const char **key, size_t *key_len,
                             const char **hex, size_t *hex_len)
{
	static const char approval[] = "artifact_sha256";
	const char *p = line, *end = line + len, *q;

	while (p < end && (*p == ' ' || *p == '\t'))
		p++;
	if (p == end || *p != '"')
		return 0;
	*key = ++p;
	while (p < end && *p != '"')
		p++;
	*key_len = (size_t)(p - *key);
	if (!(*key_len == sizeof(approval) - 1 && memcmp(*key, approval, *key_len) == 0) &&
	    !(*key_len > sizeof(approval) && memcmp(*key, approval, sizeof(approval) - 1) == 0 &&
	      (*key)[sizeof(approval) - 1] == '.') &&
	    !(*key_len == strlen(PKG_BUILT_AGAINST_KEY) &&
	      memcmp(*key, PKG_BUILT_AGAINST_KEY, *key_len) == 0))
		return 0;
	if (p == end || *p != '"')
		return 0;
	p++;
	while (p < end && (*p == ' ' || *p == '\t'))
		p++;
	if (p == end || *p != '"')
		return 0;
	q = memchr(p + 1, '"', (size_t)(end - p - 1));
	if (q == NULL)
		return 0;
	*hex = p + 1;
	*hex_len = (size_t)(q - p - 1);
	return 1;
}

/* key's approval in set, or NULL. */
const char *cbs_approval_of(const struct cbs_approvals *set, const char *key)
{
	int i;

	for (i = 0; i < set->n; i++)
		if (strcmp(set->key[i], key) == 0)
			return set->sha[i];
	return NULL;
}

/* 1 when some key in `a` is missing from `b`. */
int cbs_approvals_missing(const struct cbs_approvals *a, const struct cbs_approvals *b)
{
	int i;

	for (i = 0; i < a->n; i++)
		if (cbs_approval_of(b, a->key[i]) == NULL)
			return 1;
	return 0;
}

/* 1 when a key both hold names different bytes on each side. */
int cbs_approvals_conflict(const struct cbs_approvals *a, const struct cbs_approvals *b)
{
	int i;

	for (i = 0; i < a->n; i++) {
		const char *other = cbs_approval_of(b, a->key[i]);

		if (other != NULL && strcmp(other, a->sha[i]) != 0)
			return 1;
	}
	return 0;
}

/* One side of a comparison: where it has read to, and what it is in. */
struct side {
	const char *p;
	struct cbs_approvals *set;
	int in_block;      /* within a """ string */
	int upstream_depth; /* open braces of an upstream block being passed over */
};

static size_t line_len(const char *p)
{
	const char *nl = strchr(p, '\n');

	return nl != NULL ? (size_t)(nl - p) : strlen(p);
}

static const char *past_blanks(const char *p, const char *end)
{
	while (p < end && (*p == ' ' || *p == '\t' || *p == '\r'))
		p++;
	return p;
}

static int line_is_cosmetic(const char *line, size_t len)
{
	const char *p = past_blanks(line, line + len);

	return p == line + len || *p == '#';
}

static int line_opens_upstream(const char *line, size_t len)
{
	static const char word[] = "upstream";
	const char *end = line + len, *p = past_blanks(line, end);

	if ((size_t)(end - p) <= sizeof(word) - 1 || memcmp(p, word, sizeof(word) - 1) != 0)
		return 0;
	p += sizeof(word) - 1;
	return past_blanks(p, end) > p && *past_blanks(p, end) == '"';
}

/* The braces a line opens less those it closes, outside its strings and
 * its comment. */
static int line_braces(const char *line, size_t len)
{
	size_t i;
	int quoted = 0, depth = 0;

	for (i = 0; i < len; i++) {
		if (quoted) {
			if (line[i] == '\\')
				i++;
			else if (line[i] == '"')
				quoted = 0;
		} else if (line[i] == '"') {
			quoted = 1;
		} else if (line[i] == '#') {
			break;
		} else if (line[i] == '{') {
			depth++;
		} else if (line[i] == '}') {
			depth--;
		}
	}
	return depth;
}

/* 1 when a line holds an odd number of """, and so opens or closes one. */
static int line_toggles_block(const char *line, size_t len)
{
	size_t i;
	int n = 0;

	for (i = 0; i + 3 <= len; i++)
		if (memcmp(line + i, "\"\"\"", 3) == 0) {
			n++;
			i += 2;
		}
	return n % 2;
}

static void keep_approval(struct cbs_approvals *s, const char *key, size_t key_len,
                          const char *hex, size_t hex_len)
{
	char kbuf[sizeof(s->key[0])];

	if (key_len >= sizeof(kbuf) || hex_len >= sizeof(s->sha[0]))
		return;
	snprintf(kbuf, sizeof(kbuf), "%.*s", (int)key_len, key);
	if (cbs_approval_of(s, kbuf) != NULL || s->n >= APPROVE_KEYS_MAX)
		return;
	snprintf(s->key[s->n], sizeof(s->key[0]), "%s", kbuf);
	snprintf(s->sha[s->n], sizeof(s->sha[0]), "%.*s", (int)hex_len, hex);
	s->n++;
}

/* Moves past everything set aside, to the next line that counts. */
static void skip_aside(struct side *s, int loose)
{
	while (*s->p != '\0') {
		const char *key, *hex;
		size_t len = line_len(s->p), key_len, hex_len;

		if (s->in_block)
			return;
		if (s->upstream_depth > 0) {
			s->upstream_depth += line_braces(s->p, len);
		} else if (cbs_approval_line(s->p, len, &key, &key_len, &hex, &hex_len)) {
			keep_approval(s->set, key, key_len, hex, hex_len);
		} else if (loose && line_opens_upstream(s->p, len)) {
			s->upstream_depth = line_braces(s->p, len);
		} else if (!loose || !line_is_cosmetic(s->p, len)) {
			return;
		}
		s->p += len;
		if (*s->p == '\n')
			s->p++;
	}
}

/* A line read one byte at a time, ${version} as the version itself. */
struct expand {
	const char *p, *end;
	const char *version; /* NULL: nothing is interpolated here */
	const char *pending; /* the rest of a version being given out */
};

static int expand_next(struct expand *e)
{
	static const char slot[] = "${version}";

	if (e->pending != NULL && *e->pending != '\0')
		return (unsigned char)*e->pending++;
	e->pending = NULL;
	if (e->version != NULL && e->version[0] != '\0' &&
	    (size_t)(e->end - e->p) >= sizeof(slot) - 1 && memcmp(e->p, slot, sizeof(slot) - 1) == 0) {
		e->p += sizeof(slot) - 1;
		e->pending = e->version;
		return (unsigned char)*e->pending++;
	}
	return e->p < e->end ? (unsigned char)*e->p++ : -1;
}

static int lines_match(const char *a, size_t a_len, const char *b, size_t b_len,
                       const char *version)
{
	struct expand x, y;
	int c;

	x.p = a;
	x.end = a + a_len;
	y.p = b;
	y.end = b + b_len;
	x.version = y.version = version;
	x.pending = y.pending = NULL;
	do {
		c = expand_next(&x);
		if (c != expand_next(&y))
			return 0;
	} while (c >= 0);
	return 1;
}

static int texts_match(const char *a, const char *b, int loose, const char *version,
                       struct cbs_approvals *a_set, struct cbs_approvals *b_set)
{
	struct side s[2];
	int k;

	memset(s, 0, sizeof(s));
	s[0].p = a;
	s[0].set = a_set;
	s[1].p = b;
	s[1].set = b_set;
	a_set->n = 0;
	b_set->n = 0;
	for (;;) {
		size_t len[2];

		for (k = 0; k < 2; k++) {
			skip_aside(&s[k], loose);
			len[k] = line_len(s[k].p);
		}
		if (*s[0].p == '\0' || *s[1].p == '\0')
			return *s[0].p == '\0' && *s[1].p == '\0';
		if (!lines_match(s[0].p, len[0], s[1].p, len[1],
		                 loose && !s[0].in_block && !s[1].in_block ? version : NULL))
			return 0;
		for (k = 0; k < 2; k++) {
			s[k].in_block ^= line_toggles_block(s[k].p, len[k]);
			s[k].p += len[k];
			if (*s[k].p == '\n')
				s[k].p++;
		}
	}
}

int cbs_texts_same(const char *a, const char *b, struct cbs_approvals *a_set,
                   struct cbs_approvals *b_set)
{
	return texts_match(a, b, 0, NULL, a_set, b_set);
}

int cbs_texts_build_alike(const char *a, const char *b, const char *version,
                          struct cbs_approvals *a_set, struct cbs_approvals *b_set)
{
	return texts_match(a, b, 1, version, a_set, b_set);
}
