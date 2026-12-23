/*
 * Reading a CBS recipe's identity out of `cbs explain --json`
 * (ADR-0305). See cbsrecipe.h for why this is a separate translation
 * unit and why the accessors are getters rather than one struct fill.
 */
#include "cbsrecipe.h"

#include "json.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct cbs_explain {
	struct json_value *root;
};

/* "" rather than NULL for an absent string, so every caller can print
 * the result without a NULL check. json_as_string() already answers
 * NULL for a JSON null, which is what explain emits for an undeclared
 * upstream/toolchain. */
static const char *str_or_empty(const struct json_value *v)
{
	const char *s = json_as_string(v);

	return s != NULL ? s : "";
}

struct cbs_explain *cbs_explain_parse(const char *text, size_t len, char *err, size_t err_size)
{
	struct cbs_explain *ex;
	struct json_value *root;
	const struct json_value *v;

	if (text == NULL || len == 0) {
		snprintf(err, err_size, "explain output is empty");
		return NULL;
	}
	root = json_parse(text, len);
	if (root == NULL) {
		snprintf(err, err_size, "explain output is not valid JSON");
		return NULL;
	}

	/*
	 * Three fields CPDL guarantees: validate_package() requires
	 * exactly one version and exactly one release declaration, and a
	 * package node always has a name. Their absence does not mean a
	 * recipe declared nothing -- it means this JSON is not an explain
	 * document, and saying so is more useful than mapping empty
	 * fields onto a recipe and failing later on a name mismatch.
	 */
	if (json_as_string(json_object_get(root, "name")) == NULL) {
		snprintf(err, err_size, "explain output has no package name");
		json_free(root);
		return NULL;
	}
	if (json_as_string(json_object_get(root, "version")) == NULL) {
		snprintf(err, err_size, "explain output has no version");
		json_free(root);
		return NULL;
	}
	v = json_object_get(root, "release");
	if (v == NULL || v->type != JSON_NUMBER) {
		snprintf(err, err_size, "explain output has no release number");
		json_free(root);
		return NULL;
	}

	ex = calloc(1, sizeof(*ex));
	if (ex == NULL) {
		snprintf(err, err_size, "out of memory reading explain output");
		json_free(root);
		return NULL;
	}
	ex->root = root;
	return ex;
}

void cbs_explain_free(struct cbs_explain *ex)
{
	if (ex == NULL)
		return;
	json_free(ex->root);
	free(ex);
}

const char *cbs_explain_name(const struct cbs_explain *ex)
{
	if (ex == NULL)
		return "";
	return str_or_empty(json_object_get(ex->root, "name"));
}

int cbs_explain_version(const struct cbs_explain *ex, char *out, size_t out_size)
{
	const char *version;
	long long release;
	int n;

	if (ex == NULL || out == NULL || out_size == 0)
		return -1;
	version = str_or_empty(json_object_get(ex->root, "version"));
	release = (long long)json_as_number(json_object_get(ex->root, "release"));
	n = snprintf(out, out_size, "%s-%lld", version, release);
	if (n < 0 || (size_t)n >= out_size) {
		out[0] = '\0';
		return -1;
	}
	return 0;
}

int cbs_explain_version_parts(const struct cbs_explain *ex, char *out_version,
                              size_t out_version_size, long long *out_release)
{
	const char *version;
	int n;

	if (ex == NULL || out_version == NULL || out_version_size == 0 || out_release == NULL)
		return -1;
	version = str_or_empty(json_object_get(ex->root, "version"));
	*out_release = (long long)json_as_number(json_object_get(ex->root, "release"));
	n = snprintf(out_version, out_version_size, "%s", version);
	if (n < 0 || (size_t)n >= out_version_size) {
		out_version[0] = '\0';
		return -1;
	}
	return 0;
}

static const struct json_value *sources_array(const struct cbs_explain *ex)
{
	const struct json_value *v;

	if (ex == NULL)
		return NULL;
	v = json_object_get(ex->root, "sources");
	if (v == NULL || v->type != JSON_ARRAY)
		return NULL;
	return v;
}

int cbs_explain_source_count(const struct cbs_explain *ex)
{
	const struct json_value *v = sources_array(ex);

	return v == NULL ? 0 : (int)v->u.array.count;
}

int cbs_explain_source_url_count(const struct cbs_explain *ex, int index)
{
	const struct json_value *sources = sources_array(ex);
	const struct json_value *source;
	const struct json_value *urls;

	if (sources == NULL || index < 0 || (size_t)index >= sources->u.array.count)
		return 0;
	source = sources->u.array.items[index];
	if (source == NULL || source->type != JSON_OBJECT)
		return 0;
	urls = json_object_get(source, "urls");
	if (urls == NULL || urls->type != JSON_ARRAY)
		return 0;
	return (int)urls->u.array.count;
}

int cbs_explain_source_url(const struct cbs_explain *ex, int index, int url_index, char *url,
                            size_t url_size)
{
	const struct json_value *sources = sources_array(ex);
	const struct json_value *source;
	const struct json_value *urls;
	const char *text;

	if (sources == NULL || index < 0 || (size_t)index >= sources->u.array.count ||
	    url_index < 0)
		return -1;
	source = sources->u.array.items[index];
	if (source == NULL || source->type != JSON_OBJECT)
		return -1;
	urls = json_object_get(source, "urls");
	if (urls == NULL || urls->type != JSON_ARRAY ||
	    (size_t)url_index >= urls->u.array.count)
		return -1;
	text = json_as_string(urls->u.array.items[url_index]);
	if (text == NULL || strlen(text) >= url_size)
		return -1;
	snprintf(url, url_size, "%s", text);
	return 0;
}

int cbs_explain_source(const struct cbs_explain *ex, int index, char *url, size_t url_size,
                        char *sha256, size_t sha256_size)
{
	const struct json_value *sources = sources_array(ex);
	const struct json_value *source;
	const struct json_value *urls;
	const char *first_url;
	const char *sha;

	if (sources == NULL || index < 0 || (size_t)index >= sources->u.array.count)
		return -1;
	source = sources->u.array.items[index];
	if (source == NULL || source->type != JSON_OBJECT)
		return -1;

	urls = json_object_get(source, "urls");
	if (urls == NULL || urls->type != JSON_ARRAY || urls->u.array.count == 0)
		return -1;
	first_url = json_as_string(urls->u.array.items[0]);
	sha = json_as_string(json_object_get(source, "sha256"));
	if (first_url == NULL || sha == NULL)
		return -1;

	if (strlen(first_url) >= url_size || strlen(sha) >= sha256_size)
		return -1;
	snprintf(url, url_size, "%s", first_url);
	snprintf(sha256, sha256_size, "%s", sha);
	return 0;
}

/* One `requires` object's role/kind list: the package's own, or one
 * output's (ADR-0038 gives an output the same shape). */
static int requires_from(const struct json_value *requires_obj, const char *role,
                         const char *kind, char *out, size_t out_size)
{
	const struct json_value *group;
	const struct json_value *items;
	size_t i;
	size_t off = 0;

	if (out == NULL || out_size == 0)
		return -1;
	out[0] = '\0';

	if (requires_obj == NULL || requires_obj->type != JSON_OBJECT)
		return 0; /* declares no dependencies at all */
	group = json_object_get(requires_obj, role);
	if (group == NULL || group->type != JSON_OBJECT)
		return 0; /* no such role */
	items = json_object_get(group, kind);
	if (items == NULL || items->type != JSON_ARRAY)
		return 0; /* no such keyword in this role */

	for (i = 0; i < items->u.array.count; i++) {
		const char *value = json_as_string(items->u.array.items[i]);
		int n;

		if (value == NULL || value[0] == '\0')
			continue;
		n = snprintf(out + off, out_size - off, "%s%s", off > 0 ? " " : "", value);
		if (n < 0 || (size_t)n >= out_size - off) {
			out[0] = '\0';
			return -1;
		}
		off += (size_t)n;
	}
	return 0;
}

int cbs_explain_requires(const struct cbs_explain *ex, const char *role, const char *kind,
                          char *out, size_t out_size)
{
	if (ex == NULL)
		return -1;
	return requires_from(json_object_get(ex->root, "requires"), role, kind, out, out_size);
}

/* The outputs array (cbs v0.1.119, ADR-0038), or NULL when the engine
 * that derived the document predates it. */
static const struct json_value *outputs_of(const struct cbs_explain *ex)
{
	const struct json_value *v = ex != NULL ? json_object_get(ex->root, "outputs") : NULL;

	return v != NULL && v->type == JSON_ARRAY ? v : NULL;
}

int cbs_explain_output_find(const struct cbs_explain *ex, const char *name)
{
	const struct json_value *outs = outputs_of(ex);
	size_t i;

	if (outs == NULL || name == NULL)
		return -1;
	for (i = 0; i < outs->u.array.count; i++) {
		const struct json_value *o = outs->u.array.items[i];
		const struct json_value *main = json_object_get(o, "main");
		const char *n = json_as_string(json_object_get(o, "name"));

		if (main != NULL && main->type == JSON_BOOL && main->u.boolean)
			continue; /* the package itself, never an output */
		if (n != NULL && strcmp(n, name) == 0)
			return (int)i;
	}
	return -1;
}

int cbs_explain_output_files(const struct cbs_explain *ex, int index,
                             void (*fn)(const char *pattern, int glob, void *ctx), void *ctx)
{
	const struct json_value *outs = outputs_of(ex);
	const struct json_value *files;
	size_t i;
	int n = 0;

	if (outs == NULL || index < 0 || (size_t)index >= outs->u.array.count)
		return -1;
	files = json_object_get(outs->u.array.items[index], "files");
	if (files == NULL || files->type != JSON_ARRAY)
		return 0;
	for (i = 0; i < files->u.array.count; i++) {
		const struct json_value *f = files->u.array.items[i];
		const char *pattern = json_as_string(json_object_get(f, "pattern"));
		const struct json_value *glob = json_object_get(f, "glob");

		if (pattern == NULL || pattern[0] == '\0')
			continue;
		fn(pattern, glob != NULL && glob->type == JSON_BOOL && glob->u.boolean, ctx);
		n++;
	}
	return n;
}

/*
 * CBS's own matcher, ported: cbs_glob_match() and class_match() in
 * cix-build-system's src/fs.c, read at v0.1.133, which partitions a
 * staged tree into outputs (its ADR-0038). It is a copy because cixd
 * links no CBS library (the cbs package ships only the binary); the
 * answer must be CBS's, so this follows it byte for byte, '?', bracket
 * classes and backslash escapes included, and test_cbsrecipe holds it to
 * the same cases. A change to CBS's rule is a change here.
 */
static int class_match(const char **pattern, unsigned char byte)
{
	const char *cursor = *pattern + 1;
	int negate = *cursor == '!';
	int matched = 0;

	if (negate)
		++cursor;
	while (*cursor != '\0' && *cursor != ']') {
		unsigned char first = (unsigned char)*cursor++;

		if (first == '\\' && *cursor != '\0')
			first = (unsigned char)*cursor++;
		if (*cursor == '-' && cursor[1] != '\0' && cursor[1] != ']') {
			unsigned char last;

			++cursor;
			last = (unsigned char)*cursor++;
			if (last == '\\' && *cursor != '\0')
				last = (unsigned char)*cursor++;
			if (byte >= first && byte <= last)
				matched = 1;
		} else if (byte == first) {
			matched = 1;
		}
	}
	if (*cursor == ']')
		++cursor;
	*pattern = cursor;
	return negate ? !matched : matched;
}

static int glob_match(const char *pattern, const char *text)
{
	if (*pattern == '\0')
		return *text == '\0';
	if (pattern[0] == '*' && pattern[1] == '*' && (pattern[2] == '/' || pattern[2] == '\0')) {
		const char *rest = pattern + 2;
		const char *cursor = text;

		if (*rest == '\0')
			return 1;
		if (*rest == '/')
			++rest;
		if (glob_match(rest, text))
			return 1;
		while (*cursor != '\0') {
			if (*cursor++ == '/' && glob_match(rest, cursor))
				return 1;
		}
		return 0;
	}
	if (*pattern == '*') {
		const char *cursor = text;

		do {
			if (glob_match(pattern + 1, cursor))
				return 1;
		} while (*cursor != '\0' && *cursor++ != '/');
		return 0;
	}
	if (*text == '\0')
		return 0;
	if (*pattern == '?')
		return *text != '/' && glob_match(pattern + 1, text + 1);
	if (*pattern == '[') {
		const char *next = pattern;

		return *text != '/' && class_match(&next, (unsigned char)*text) &&
		       glob_match(next, text + 1);
	}
	if (*pattern == '\\' && pattern[1] != '\0')
		++pattern;
	return *pattern == *text && glob_match(pattern + 1, text + 1);
}

int cbs_selector_matches(const char *pattern, int glob, const char *path)
{
	size_t length;

	if (pattern == NULL || path == NULL)
		return 0;
	/* CBS's selector_claims() (src/manifest.c): a glob, or an exact path
	 * that also claims the subtree of a directory it names. */
	if (glob)
		return glob_match(pattern, path);
	if (strcmp(pattern, path) == 0)
		return 1;
	length = strlen(pattern);
	return strncmp(pattern, path, length) == 0 && path[length] == '/';
}

int cbs_explain_output_count(const struct cbs_explain *ex)
{
	const struct json_value *outs = outputs_of(ex);

	return outs != NULL ? (int)outs->u.array.count : 0;
}

const char *cbs_explain_output_name(const struct cbs_explain *ex, int index, int *is_main)
{
	const struct json_value *outs = outputs_of(ex);
	const struct json_value *o, *main;

	if (outs == NULL || index < 0 || (size_t)index >= outs->u.array.count)
		return NULL;
	o = outs->u.array.items[index];
	main = json_object_get(o, "main");
	if (is_main != NULL)
		*is_main = main != NULL && main->type == JSON_BOOL && main->u.boolean;
	return json_as_string(json_object_get(o, "name"));
}

int cbs_explain_output_requires(const struct cbs_explain *ex, int index, const char *role,
                                const char *kind, char *out, size_t out_size)
{
	const struct json_value *outs = outputs_of(ex);

	if (outs == NULL || index < 0 || (size_t)index >= outs->u.array.count)
		return -1;
	return requires_from(json_object_get(outs->u.array.items[index], "requires"), role, kind,
	                     out, out_size);
}

const char *cbs_explain_abi(const struct cbs_explain *ex, const char *name)
{
	const struct json_value *outs = outputs_of(ex);
	const char *own = cbs_explain_name(ex);
	int i;

	if (ex == NULL || name == NULL)
		return NULL;
	if (own != NULL && strcmp(own, name) == 0)
		return json_as_string(json_object_get(ex->root, "abi"));
	i = cbs_explain_output_find(ex, name);
	if (outs == NULL || i < 0)
		return NULL;
	return json_as_string(json_object_get(outs->u.array.items[i], "abi"));
}

/* A `replaces` array, space-separated into out; absent or not an array
 * is an empty list. */
static int replaces_from(const struct json_value *items, char *out, size_t out_size)
{
	size_t i;
	size_t off = 0;

	out[0] = '\0';
	if (items == NULL || items->type != JSON_ARRAY)
		return 0;
	for (i = 0; i < items->u.array.count; i++) {
		const char *value = json_as_string(items->u.array.items[i]);
		int n;

		if (value == NULL || value[0] == '\0')
			continue;
		n = snprintf(out + off, out_size - off, "%s%s", off > 0 ? " " : "", value);
		if (n < 0 || (size_t)n >= out_size - off) {
			out[0] = '\0';
			return -1;
		}
		off += (size_t)n;
	}
	return 0;
}

int cbs_explain_replaces(const struct cbs_explain *ex, char *out, size_t out_size)
{
	if (ex == NULL || out == NULL || out_size == 0)
		return -1;
	/* cbs v0.1.99 (cbs#275): absent when the recipe declares none. */
	return replaces_from(json_object_get(ex->root, "replaces"), out, out_size);
}

int cbs_explain_output_replaces(const struct cbs_explain *ex, int index, char *out,
                                size_t out_size)
{
	const struct json_value *outs = outputs_of(ex);

	if (out == NULL || out_size == 0)
		return -1;
	out[0] = '\0';
	if (outs == NULL || index < 0 || (size_t)index >= outs->u.array.count)
		return -1;
	/* cix-build-system#314: an engine that predates it emits no
	 * `replaces` on an output, which reads as an empty list. */
	return replaces_from(json_object_get(outs->u.array.items[index], "replaces"), out,
	                     out_size);
}

int cbs_explain_resources_memory(const struct cbs_explain *ex, long long *out)
{
	const struct json_value *resources;
	const struct json_value *memory;
	double v;

	if (ex == NULL || out == NULL)
		return -1;
	*out = 0;

	/* cbs v0.1.100 (cbs#276): null when the recipe declares none, and
	 * absent altogether from any earlier engine. */
	resources = json_object_get(ex->root, "resources");
	if (resources == NULL || resources->type == JSON_NULL)
		return 0;
	if (resources->type != JSON_OBJECT)
		return -1;
	memory = json_object_get(resources, "memory");
	if (memory == NULL || memory->type == JSON_NULL)
		return 0;
	if (memory->type != JSON_NUMBER)
		return -1;
	/* A double holds every whole number up to 2^53 exactly, which is
	 * eight pebibytes; anything above that, or fractional, or not
	 * positive is not a byte count cbs could have written. */
	v = json_as_number(memory);
	if (!(v >= 1.0) || v > 9007199254740992.0 || v != (double)(long long)v)
		return -1;
	*out = (long long)v;
	return 0;
}

const char *cbs_explain_format(const struct cbs_explain *ex)
{
	if (ex == NULL)
		return "";
	return str_or_empty(json_object_get(ex->root, "format"));
}

/*
 * cbs v0.1.102 reports upstream as an object, {provider, tag, source,
 * verify} (cbs ff700c7); v0.1.100 gave the bare provider string. The
 * provider is the discovery kind srcupstream.c dispatches on.
 */
const char *cbs_explain_upstream(const struct cbs_explain *ex)
{
	if (ex == NULL)
		return "";
	return str_or_empty(json_object_get(json_object_get(ex->root, "upstream"), "provider"));
}

const char *cbs_explain_upstream_param(const struct cbs_explain *ex, const char *key)
{
	if (ex == NULL || key == NULL)
		return "";
	return str_or_empty(json_object_get(json_object_get(ex->root, "upstream"), key));
}

const char *cbs_explain_upstream_verify(const struct cbs_explain *ex, const char *key)
{
	if (ex == NULL || key == NULL)
		return "";
	return str_or_empty(json_object_get(
	    json_object_get(json_object_get(ex->root, "upstream"), "verify"), key));
}

const char *cbs_explain_toolchain(const struct cbs_explain *ex)
{
	if (ex == NULL)
		return "";
	return str_or_empty(json_object_get(ex->root, "toolchain"));
}

const char *cbs_explain_toolchain_reason(const struct cbs_explain *ex)
{
	if (ex == NULL)
		return "";
	return str_or_empty(json_object_get(ex->root, "toolchain_reason"));
}

int cbs_explain_capabilities(const struct cbs_explain *ex, char *out, size_t out_size)
{
	const struct json_value *v;
	size_t i;
	size_t off = 0;

	if (ex == NULL || out == NULL || out_size == 0)
		return -1;
	out[0] = '\0';

	v = json_object_get(ex->root, "capabilities");
	if (v == NULL)
		return 0; /* declares none */
	/*
	 * A number means an older cbs, which cannot name them -- see the
	 * header. Reported rather than treated as zero, because zero and
	 * "one I cannot name" must not look alike to the caller.
	 */
	if (v->type == JSON_NUMBER)
		return json_as_number(v) > 0 ? 1 : 0;
	if (v->type != JSON_ARRAY)
		return 0;

	for (i = 0; i < v->u.array.count; i++) {
		const char *name = json_as_string(v->u.array.items[i]);
		int n;

		if (name == NULL || name[0] == '\0')
			continue;
		n = snprintf(out + off, out_size - off, "%s%s", off > 0 ? " " : "", name);
		if (n < 0 || (size_t)n >= out_size - off) {
			out[0] = '\0';
			return -1;
		}
		off += (size_t)n;
	}
	return 0;
}

int cbs_explain_metadata(const struct cbs_explain *ex, const char *key, char *out,
                          size_t out_size)
{
	const struct json_value *block;
	const char *value;

	if (ex == NULL || key == NULL || out == NULL || out_size == 0)
		return -1;
	out[0] = '\0';

	block = json_object_get(ex->root, "metadata");
	if (block == NULL || block->type != JSON_OBJECT)
		return 0; /* no metadata block at all */
	value = json_as_string(json_object_get(block, key));
	if (value == NULL)
		return 0; /* key absent, or not a string */
	if ((size_t)snprintf(out, out_size, "%s", value) >= out_size) {
		out[0] = '\0';
		return -1;
	}
	return 0;
}

int cbs_explain_phase_count(const struct cbs_explain *ex)
{
	const struct json_value *v;

	if (ex == NULL)
		return 0;
	v = json_object_get(ex->root, "phases");
	if (v == NULL || v->type != JSON_ARRAY)
		return 0;
	return (int)v->u.array.count;
}

const char *cbs_explain_phase_name(const struct cbs_explain *ex, int index)
{
	const struct json_value *v;

	if (ex == NULL || index < 0)
		return NULL;
	v = json_object_get(ex->root, "phases");
	if (v == NULL || v->type != JSON_ARRAY || (size_t)index >= v->u.array.count)
		return NULL;
	return json_as_string(json_object_get(v->u.array.items[index], "name"));
}

/* ---- lockfiles (ADR-0430) ---- */

static const struct json_value *array_field(const struct json_value *obj, const char *key)
{
	const struct json_value *v = obj != NULL ? json_object_get(obj, key) : NULL;

	return v != NULL && v->type == JSON_ARRAY ? v : NULL;
}

int cbs_explain_lock_count(const struct cbs_explain *ex)
{
	const struct json_value *v = ex != NULL ? array_field(ex->root, "locks") : NULL;

	return v == NULL ? 0 : (int)v->u.array.count;
}

const char *cbs_explain_source_name(const struct cbs_explain *ex, int index)
{
	const struct json_value *v = sources_array(ex);

	if (v == NULL || index < 0 || (size_t)index >= v->u.array.count)
		return "";
	return str_or_empty(json_object_get(v->u.array.items[index], "name"));
}

int cbs_explain_lock_source(const struct cbs_explain *ex, int index)
{
	const struct json_value *v = ex != NULL ? array_field(ex->root, "locks") : NULL;
	const char *name;
	int i, n = cbs_explain_source_count(ex);

	if (v == NULL || index < 0 || (size_t)index >= v->u.array.count)
		return -1;
	name = str_or_empty(json_object_get(v->u.array.items[index], "source"));
	for (i = 0; name[0] != '\0' && i < n; i++)
		if (strcmp(cbs_explain_source_name(ex, i), name) == 0)
			return i;
	return -1;
}

struct cbs_lock {
	struct json_value *root;
	const struct json_value **entries; /* into root */
	int count;
};

static int is_sha256(const char *s)
{
	return s != NULL && strlen(s) == 64 && strspn(s, "0123456789abcdef") == 64;
}

/* Why cixd cannot fetch and check this entry, or NULL when it can. */
static const char *lock_entry_fault(const struct json_value *entry)
{
	const struct json_value *urls = array_field(entry, "urls");
	const struct json_value *sum = json_object_get(entry, "checksum");
	const char *kind;
	size_t i;

	if (str_or_empty(json_object_get(entry, "name"))[0] == '\0')
		return "it has no name";
	if (urls == NULL || urls->u.array.count == 0)
		return "it has no url";
	for (i = 0; i < urls->u.array.count; i++) {
		const char *u = json_as_string(urls->u.array.items[i]);

		if (u == NULL || strncmp(u, "https://", 8) != 0)
			return "one of its urls is not https";
	}
	kind = sum != NULL ? str_or_empty(json_object_get(sum, "kind")) : "";
	if (strcmp(kind, "sha256") != 0)
		return "its checksum is not a sha256, the only kind this host checks";
	if (!is_sha256(json_as_string(json_object_get(sum, "value"))))
		return "its sha256 is not 64 lowercase hex digits";
	return NULL;
}

struct cbs_lock *cbs_lock_parse(const char *text, size_t len, char *err, size_t err_size)
{
	struct json_value *root = text != NULL && len > 0 ? json_parse(text, len) : NULL;
	const struct json_value *locks = array_field(root, "locks");
	struct cbs_lock *lk;
	size_t i, j, total = 0;

	if (root == NULL ||
	    strcmp(str_or_empty(json_object_get(root, "schema")), "cbs.lock/v1") != 0 ||
	    locks == NULL) {
		snprintf(err, err_size, "cbs lock did not answer with a cbs.lock/v1 document");
		json_free(root);
		return NULL;
	}
	for (i = 0; i < locks->u.array.count; i++) {
		const struct json_value *entries = array_field(locks->u.array.items[i], "entries");

		if (entries == NULL) {
			snprintf(err, err_size, "cbs lock's answer has a lock with no entries list");
			json_free(root);
			return NULL;
		}
		total += entries->u.array.count;
	}
	lk = calloc(1, sizeof(*lk));
	if (lk != NULL)
		lk->entries = calloc(total > 0 ? total : 1, sizeof(*lk->entries));
	if (lk == NULL || lk->entries == NULL) {
		snprintf(err, err_size, "out of memory reading cbs lock's answer");
		free(lk);
		json_free(root);
		return NULL;
	}
	lk->root = root;
	for (i = 0; i < locks->u.array.count; i++) {
		const struct json_value *entries = array_field(locks->u.array.items[i], "entries");

		for (j = 0; j < entries->u.array.count; j++) {
			const struct json_value *entry = entries->u.array.items[j];
			const char *fault = lock_entry_fault(entry);

			if (fault != NULL) {
				snprintf(err, err_size, "the lockfile's entry \"%s\" cannot be fetched: %s",
				         str_or_empty(json_object_get(entry, "name")), fault);
				cbs_lock_free(lk);
				return NULL;
			}
			lk->entries[lk->count++] = entry;
		}
	}
	return lk;
}

void cbs_lock_free(struct cbs_lock *lk)
{
	if (lk == NULL)
		return;
	json_free(lk->root);
	free(lk->entries);
	free(lk);
}

int cbs_lock_entry_count(const struct cbs_lock *lk)
{
	return lk != NULL ? lk->count : 0;
}

static const struct json_value *lock_entry(const struct cbs_lock *lk, int index)
{
	return lk != NULL && index >= 0 && index < lk->count ? lk->entries[index] : NULL;
}

const char *cbs_lock_entry_name(const struct cbs_lock *lk, int index)
{
	const struct json_value *e = lock_entry(lk, index);

	return e != NULL ? str_or_empty(json_object_get(e, "name")) : "";
}

const char *cbs_lock_entry_sha256(const struct cbs_lock *lk, int index)
{
	const struct json_value *e = lock_entry(lk, index);

	return e != NULL ? str_or_empty(json_object_get(json_object_get(e, "checksum"), "value")) : "";
}

const char *cbs_lock_entry_url(const struct cbs_lock *lk, int index, int url_index)
{
	const struct json_value *e = lock_entry(lk, index);
	const struct json_value *urls = array_field(e, "urls");

	if (urls == NULL || url_index < 0 || (size_t)url_index >= urls->u.array.count)
		return NULL;
	return json_as_string(urls->u.array.items[url_index]);
}
