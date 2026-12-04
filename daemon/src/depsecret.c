/*
 * depsecret.c -- the secrets each deployment was applied with
 * (ADR-0392, #724). See depsecret.h.
 */
#include "depsecret.h"
#include "daemonpaths.h"
#include "persist.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* The whole file, or NULL when there is none or it does not parse. */
static struct json_value *load(void)
{
	char *buf = NULL;
	size_t len = 0;
	struct json_value *root;

	if (persist_read_file(DEPLOYMENT_SECRETS_PATH, &buf, &len) != 0 || buf == NULL)
		return NULL;
	root = json_parse(buf, len);
	free(buf);
	if (root != NULL && root->type != JSON_OBJECT) {
		json_free(root);
		return NULL;
	}
	return root;
}

static int is_string(const struct json_value *v)
{
	return v != NULL && v->type == JSON_STRING && v->u.string != NULL;
}

int depsecret_merge(const char *deployment, const struct json_value *given,
                    struct json_writer *w)
{
	struct json_value *root = load();
	const struct json_value *kept = root != NULL ? json_object_get(root, deployment) : NULL;
	size_t i;
	int added = 0;

	jw_obj_open(w);
	if (given != NULL && given->type == JSON_OBJECT) {
		for (i = 0; i < given->u.object.count; i++) {
			if (!is_string(given->u.object.values[i]))
				continue;
			jw_key(w, given->u.object.keys[i]);
			jw_str(w, given->u.object.values[i]->u.string);
		}
	}
	if (kept != NULL && kept->type == JSON_OBJECT) {
		for (i = 0; i < kept->u.object.count; i++) {
			const char *key = kept->u.object.keys[i];

			if (!is_string(kept->u.object.values[i]))
				continue;
			if (given != NULL && given->type == JSON_OBJECT &&
			    is_string(json_object_get(given, key)))
				continue; /* a given value replaces the kept one */
			jw_key(w, key);
			jw_str(w, kept->u.object.values[i]->u.string);
			added++;
		}
	}
	jw_obj_close(w);
	json_free(root);
	return added;
}

/*
 * Rewrites the file with `deployment`'s secrets replaced by `merged`
 * (NULL: removed), every other deployment's carried over unchanged.
 */
static int rewrite(const char *deployment, const struct json_value *merged)
{
	struct json_value *root = load();
	struct json_writer w;
	size_t i;
	int rc;

	jw_init(&w);
	jw_obj_open(&w);
	if (root != NULL) {
		for (i = 0; i < root->u.object.count; i++) {
			if (strcmp(root->u.object.keys[i], deployment) == 0)
				continue;
			jw_key(&w, root->u.object.keys[i]);
			jw_value(&w, root->u.object.values[i]);
		}
	}
	if (merged != NULL) {
		jw_key(&w, deployment);
		jw_value(&w, merged);
	}
	jw_obj_close(&w);
	json_free(root);
	rc = persist_atomic_write_private(DEPLOYMENT_SECRETS_PATH, w.buf, w.len);
	jw_free(&w);
	return rc == 0 ? 0 : -1;
}

int depsecret_keep(const char *deployment, const struct json_value *given)
{
	struct json_writer w;
	struct json_value *merged;
	int rc;

	if (given == NULL || given->type != JSON_OBJECT || given->u.object.count == 0)
		return 0; /* nothing new to keep */
	jw_init(&w);
	depsecret_merge(deployment, given, &w);
	merged = json_parse(w.buf, w.len);
	jw_free(&w);
	if (merged == NULL)
		return -1;
	rc = rewrite(deployment, merged);
	json_free(merged);
	return rc;
}

int depsecret_forget(const char *deployment)
{
	struct json_value *root = load();
	int had = root != NULL && json_object_get(root, deployment) != NULL;

	json_free(root);
	if (!had)
		return 0;
	return rewrite(deployment, NULL);
}

/*
 * #748: a value rendered from a kept secret never leaves the daemon in a
 * read. A container's stored definition holds what the apply rendered,
 * so its env, cmd and services carry the secret itself, and every reader
 * (cix-readers, every agent) saw it: measured on the box, 2026-11-26,
 * vpn-1's switchboard key and the collector's app password. Every kept
 * secret value of at least DEPSECRET_REDACT_MIN bytes found in w's text
 * from `from` on is written back as its {{SECRET:KEY}} token, matched in
 * its JSON-escaped form, longest value first so one secret inside another
 * cannot leave half of it behind. A shorter value is too likely to match
 * ordinary text to be found by value, and is not kept short by any real
 * deployment.
 */
#define DEPSECRET_REDACT_MIN 6
#define DEPSECRET_REDACT_MAX 256

struct redact_pair {
	char *value; /* JSON-escaped */
	size_t value_len;
	char *token; /* JSON-escaped */
	size_t token_len;
};

static char *escaped(const char *s, size_t *out_len)
{
	struct json_writer t;
	char *out;

	jw_init(&t);
	jw_raw_escaped_content(&t, s);
	out = malloc(t.len + 1);
	if (out != NULL) {
		memcpy(out, t.buf, t.len);
		out[t.len] = '\0';
		*out_len = t.len;
	}
	jw_free(&t);
	return out;
}

static int by_length_desc(const void *a, const void *b)
{
	const struct redact_pair *x = a, *y = b;

	return x->value_len < y->value_len ? 1 : x->value_len > y->value_len ? -1 : 0;
}

void depsecret_redact(struct json_writer *w, size_t from)
{
	struct json_value *root;
	struct redact_pair pairs[DEPSECRET_REDACT_MAX];
	struct json_writer out;
	size_t d, k, n = 0, i, p;

	if (w == NULL || from >= w->len)
		return;
	root = load();
	if (root == NULL)
		return;
	for (d = 0; d < root->u.object.count; d++) {
		const struct json_value *dep = root->u.object.values[d];

		if (dep == NULL || dep->type != JSON_OBJECT)
			continue;
		for (k = 0; k < dep->u.object.count && n < DEPSECRET_REDACT_MAX; k++) {
			const struct json_value *v = dep->u.object.values[k];
			char token[256];

			if (!is_string(v) || strlen(v->u.string) < DEPSECRET_REDACT_MIN)
				continue;
			snprintf(token, sizeof(token), "{{SECRET:%s}}", dep->u.object.keys[k]);
			pairs[n].value = escaped(v->u.string, &pairs[n].value_len);
			pairs[n].token = escaped(token, &pairs[n].token_len);
			if (pairs[n].value == NULL || pairs[n].token == NULL) {
				free(pairs[n].value);
				free(pairs[n].token);
				continue;
			}
			n++;
		}
	}
	json_free(root);
	if (n == 0)
		return;
	qsort(pairs, n, sizeof(pairs[0]), by_length_desc);

	jw_init(&out);
	for (i = from; i < w->len;) {
		for (p = 0; p < n; p++) {
			if (pairs[p].value_len <= w->len - i &&
			    memcmp(w->buf + i, pairs[p].value, pairs[p].value_len) == 0)
				break;
		}
		if (p < n) {
			jw_raw_text(&out, pairs[p].token, pairs[p].token_len);
			i += pairs[p].value_len;
		} else {
			jw_raw_text(&out, w->buf + i, 1);
			i++;
		}
	}
	w->len = from;
	jw_raw_text(w, out.buf, out.len);
	jw_free(&out);
	for (p = 0; p < n; p++) {
		free(pairs[p].value);
		free(pairs[p].token);
	}
}
