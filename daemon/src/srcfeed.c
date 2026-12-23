/* See srcfeed.h. */
#include "srcfeed.h"

#include "json.h"
#include "persist.h"
#include "srcdepth.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static char g_dir[PATH_MAX];

#define SLOT "{version}"
#define SLOT_LEN (sizeof(SLOT) - 1)

/* What one kind does; every difference between the three is in here. */
struct feed {
	const char *kind;
	const char *shape;
	int (*listing_url)(const char *source, char *out, size_t out_size);
	/* Calls add() with each name the listing holds. 0, or -1 when the
	 * document is not a listing of this kind. */
	int (*names)(const char *doc, size_t len, void (*add)(const char *name, void *arg),
	             void *arg);
	int by_tag; /* `tag` spells a release; otherwise `source` does */
};

static int is_http(const char *url)
{
	return url != NULL && (strncmp(url, "https://", 8) == 0 || strncmp(url, "http://", 7) == 0);
}

/* "<first `keep` bytes of source><tail>". 0, or -1 when it does not fit. */
static int join(const char *source, size_t keep, const char *tail, char *out, size_t out_size)
{
	if ((size_t)snprintf(out, out_size, "%.*s%s", (int)keep, source, tail) >= out_size) {
		out[0] = '\0';
		return -1;
	}
	return 0;
}

/* The end of "<owner>/<repo>" starting at p, or NULL when either is empty
 * or nothing follows them. */
static const char *owner_repo_end(const char *p)
{
	const char *owner_end = strchr(p, '/');
	const char *repo_end;

	if (owner_end == NULL || owner_end == p)
		return NULL;
	repo_end = strchr(owner_end + 1, '/');
	return repo_end == NULL || repo_end == owner_end + 1 ? NULL : repo_end;
}

static int gitea_url(const char *source, char *out, size_t out_size)
{
	static const char marker[] = "/api/v1/repos/";
	const char *repos = is_http(source) ? strstr(source, marker) : NULL;
	const char *end = repos != NULL ? owner_repo_end(repos + sizeof(marker) - 1) : NULL;

	if (end == NULL || strncmp(end, "/archive/", 9) != 0)
		return -1;
	return join(source, (size_t)(end - source), "/tags?limit=50&page=1", out, out_size);
}

static int gitea_names(const char *doc, size_t len, void (*add)(const char *, void *), void *arg)
{
	struct json_value *root = json_parse(doc, len);
	size_t i;

	if (root == NULL || root->type != JSON_ARRAY) {
		json_free(root);
		return -1;
	}
	for (i = 0; i < root->u.array.count; i++) {
		const char *name = json_as_string(json_object_get(root->u.array.items[i], "name"));

		if (name != NULL)
			add(name, arg);
	}
	json_free(root);
	return 0;
}

static int github_url(const char *source, char *out, size_t out_size)
{
	static const char base[] = "https://github.com/";
	const char *end;

	if (source == NULL || strncmp(source, base, sizeof(base) - 1) != 0)
		return -1;
	end = owner_repo_end(source + sizeof(base) - 1);
	if (end == NULL)
		return -1;
	return join(source, (size_t)(end - source), ".git/info/refs?service=git-upload-pack", out,
	            out_size);
}

/* Copies [p, end) into name and hands it on; a name too long to be a
 * release's is passed over. */
static void add_span(const char *p, const char *end, void (*add)(const char *, void *), void *arg)
{
	char name[256];
	size_t n = (size_t)(end - p);

	if (n == 0 || n >= sizeof(name))
		return;
	memcpy(name, p, n);
	name[n] = '\0';
	add(name, arg);
}

/* git's ref advertisement: one "<sha> refs/tags/<name>" a line, and
 * "<name>^{}" beside it for an annotated tag, which adds nothing. */
static int github_names(const char *doc, size_t len, void (*add)(const char *, void *), void *arg)
{
	static const char service[] = "# service=git-upload-pack";
	static const char tags[] = " refs/tags/";
	const char *p = doc, *end = doc + len;

	/* the first line is "001e# service=...", four digits of length first */
	if (len < 4 + sizeof(service) - 1 || memcmp(doc + 4, service, sizeof(service) - 1) != 0)
		return -1;
	while (p < end) {
		const char *eol = memchr(p, '\n', (size_t)(end - p));
		const char *q;

		if (eol == NULL)
			eol = end;
		for (q = p; q + sizeof(tags) - 1 < eol; q++)
			if (memcmp(q, tags, sizeof(tags) - 1) == 0)
				break;
		if (q + sizeof(tags) - 1 < eol && !(eol - q > 3 && memcmp(eol - 3, "^{}", 3) == 0))
			add_span(q + sizeof(tags) - 1, eol, add, arg);
		p = eol + 1;
	}
	return 0;
}

/* The path element of `source` with the first {version}: its start, and
 * its length with the '/' that ends it, if one does. */
static const char *versioned_element(const char *source, size_t *len)
{
	const char *slot, *start, *slash;

	if (!is_http(source))
		return NULL;
	slot = strchr(source, '{');
	if (slot == NULL || strncmp(slot, SLOT, SLOT_LEN) != 0)
		return NULL;
	for (start = slot; start[-1] != '/'; start--)
		;
	if (start - source <= 8) /* that '/' is the scheme's: no directory */
		return NULL;
	slash = strchr(slot, '/');
	*len = slash != NULL ? (size_t)(slash - start) + 1 : strlen(start);
	return start;
}

static int index_url(const char *source, char *out, size_t out_size)
{
	size_t len;
	const char *element = versioned_element(source, &len);

	if (element == NULL)
		return -1;
	return join(source, (size_t)(element - source), "", out, out_size);
}

/* Every link's last path element, a directory's with its '/'. A page with
 * no link at all is not a listing. */
static int index_names(const char *doc, size_t len, void (*add)(const char *, void *), void *arg)
{
	const char *p = doc, *end = doc + len;
	int links = 0;

	while ((size_t)(end - p) > 6) {
		const char *q, *start, *stop;
		char quote;

		if (memcmp(p, "href=", 5) != 0 && memcmp(p, "HREF=", 5) != 0) {
			p++;
			continue;
		}
		quote = p[5];
		if (quote != '"' && quote != '\'') {
			p += 5;
			continue;
		}
		start = p + 6;
		stop = memchr(start, quote, (size_t)(end - start));
		if (stop == NULL)
			break;
		links++;
		p = stop + 1;
		for (q = start; q < stop && *q != '?' && *q != '#'; q++)
			;
		stop = q;
		if (stop == start)
			continue;
		for (q = stop - 1; q > start && q[-1] != '/'; q--)
			;
		add_span(q, stop, add, arg);
	}
	return links > 0 ? 0 : -1;
}

static const struct feed FEEDS[] = {
	{ "gitea-tags",
	  "a Gitea API archive url (<base>/api/v1/repos/<owner>/<repo>/archive/<tag>.tar.gz)",
	  gitea_url, gitea_names, 1 },
	{ "github-tags", "a url under https://github.com/<owner>/<repo>/", github_url, github_names,
	  1 },
	{ "http-index",
	  "an http(s) url whose first placeholder is {version}, in a path element below a directory",
	  index_url, index_names, 0 },
};

static const struct feed *feed_find(const char *kind)
{
	size_t i;

	for (i = 0; kind != NULL && i < sizeof(FEEDS) / sizeof(FEEDS[0]); i++)
		if (strcmp(FEEDS[i].kind, kind) == 0)
			return &FEEDS[i];
	return NULL;
}

int srcfeed_serves(const char *kind)
{
	return feed_find(kind) != NULL;
}

const char *srcfeed_shape(const char *kind)
{
	const struct feed *f = feed_find(kind);

	return f != NULL ? f->shape : "a source this platform can list";
}

int srcfeed_listing_url(const char *kind, const char *source, char *out, size_t out_size)
{
	const struct feed *f = feed_find(kind);

	if (out == NULL || out_size == 0)
		return -1;
	out[0] = '\0';
	return f == NULL || source == NULL ? -1 : f->listing_url(source, out, out_size);
}

int srcfeed_pattern(const char *kind, const char *source, const char *tag, char *out,
                    size_t out_size)
{
	const struct feed *f = feed_find(kind);
	const char *element;
	size_t len;

	if (f == NULL || out == NULL || out_size == 0)
		return -1;
	out[0] = '\0';
	if (f->by_tag)
		return join(tag != NULL && tag[0] != '\0' ? tag : SLOT, 255, "", out, out_size);
	element = versioned_element(source, &len);
	return element == NULL ? -1 : join(element, len, "", out, out_size);
}

int srcfeed_version_of(const char *name, const char *pattern, char *out, size_t out_size)
{
	const char *slot;
	size_t prefix, suffix, name_len, ver_len;

	if (name == NULL || pattern == NULL || out == NULL || out_size == 0)
		return -1;
	out[0] = '\0';
	slot = strstr(pattern, SLOT);
	if (slot == NULL)
		return -1;
	prefix = (size_t)(slot - pattern);
	suffix = strlen(slot + SLOT_LEN);
	name_len = strlen(name);
	if (name_len <= prefix + suffix || strncmp(name, pattern, prefix) != 0 ||
	    strcmp(name + name_len - suffix, slot + SLOT_LEN) != 0)
		return -1;
	ver_len = name_len - prefix - suffix;
	if (ver_len >= out_size)
		return -1;
	memcpy(out, name + prefix, ver_len);
	out[ver_len] = '\0';
	if (strpbrk(out, "/ \t\"{}") != NULL) {
		out[0] = '\0';
		return -1;
	}
	return 0;
}

struct collect {
	const char *pattern;
	char (*out)[SRCUPSTREAM_VERSION_MAX];
	size_t n, max;
};

static void collect_name(const char *name, void *arg)
{
	struct collect *c = arg;
	char version[SRCUPSTREAM_VERSION_MAX];
	struct srcdepth_version v, w, oldest;
	size_t i, at = 0;

	if (srcfeed_version_of(name, c->pattern, version, sizeof(version)) != 0)
		return;
	v = srcdepth_version_parse(version);
	if (!v.valid)
		return;
	for (i = 0; i < c->n; i++)
		if (strcmp(c->out[i], version) == 0)
			return;
	if (c->n < c->max) {
		snprintf(c->out[c->n++], SRCUPSTREAM_VERSION_MAX, "%s", version);
		return;
	}
	if (c->max == 0)
		return;
	oldest = srcdepth_version_parse(c->out[0]);
	for (i = 1; i < c->n; i++) {
		w = srcdepth_version_parse(c->out[i]);
		if (srcdepth_version_cmp(&w, &oldest) < 0) {
			oldest = w;
			at = i;
		}
	}
	if (srcdepth_version_cmp(&v, &oldest) > 0)
		snprintf(c->out[at], SRCUPSTREAM_VERSION_MAX, "%s", version);
}

int srcfeed_versions_from_listing(const char *kind, const char *doc, size_t len,
                                  const char *pattern, char out[][SRCUPSTREAM_VERSION_MAX],
                                  size_t max)
{
	const struct feed *f = feed_find(kind);
	struct collect c;

	if (f == NULL || doc == NULL || pattern == NULL)
		return -1;
	c.pattern = pattern;
	c.out = out;
	c.n = 0;
	c.max = max;
	return f->names(doc, len, collect_name, &c) != 0 ? -1 : (int)c.n;
}

int srcfeed_init(const char *dir)
{
	if (dir == NULL || (size_t)snprintf(g_dir, sizeof(g_dir), "%s", dir) >= sizeof(g_dir))
		return -1;
	return persist_mkdir_p(g_dir);
}

/* A package name is a file name here, so only what one may safely be. */
static int cache_path(const char *package, char *out, size_t out_size)
{
	if (g_dir[0] == '\0' || package == NULL || package[0] == '\0' || package[0] == '.' ||
	    strspn(package, "abcdefghijklmnopqrstuvwxyz0123456789._+-") != strlen(package))
		return -1;
	return (size_t)snprintf(out, out_size, "%s/%s.json", g_dir, package) < out_size ? 0 : -1;
}

int srcfeed_store_listing(const char *package, const char *kind, const char *doc, size_t len,
                          const char *pattern, long now)
{
	char versions[SRCUPSTREAM_MAX_CANDIDATES][SRCUPSTREAM_VERSION_MAX];
	char path[PATH_MAX];
	struct json_writer w;
	int n, i, rc;

	if (cache_path(package, path, sizeof(path)) != 0)
		return -1;
	n = srcfeed_versions_from_listing(kind, doc, len, pattern, versions,
	                                  SRCUPSTREAM_MAX_CANDIDATES);
	if (n < 0)
		return -1;
	jw_init(&w);
	jw_obj_open(&w);
	jw_key(&w, "fetched_at");
	jw_int(&w, now);
	jw_key(&w, "versions");
	jw_arr_open(&w);
	for (i = 0; i < n; i++)
		jw_str(&w, versions[i]);
	jw_arr_close(&w);
	jw_obj_close(&w);
	rc = persist_atomic_write(path, w.buf, w.len);
	jw_free(&w);
	return rc;
}

/* The cache document for `package`, or NULL when there is none. */
static struct json_value *load(const char *package)
{
	char path[PATH_MAX];
	char *buf = NULL;
	size_t len = 0;
	struct json_value *root;

	if (cache_path(package, path, sizeof(path)) != 0 ||
	    persist_read_file(path, &buf, &len) != 0 || buf == NULL)
		return NULL;
	root = json_parse(buf, len);
	free(buf);
	if (root != NULL && root->type != JSON_OBJECT) {
		json_free(root);
		return NULL;
	}
	return root;
}

size_t srcfeed_candidates(const char *package, char out[][SRCUPSTREAM_VERSION_MAX], size_t max)
{
	struct json_value *root = load(package);
	const struct json_value *arr;
	size_t i, n = 0;

	if (root == NULL)
		return 0;
	arr = json_object_get(root, "versions");
	for (i = 0; arr != NULL && arr->type == JSON_ARRAY && i < arr->u.array.count && n < max; i++) {
		const char *v = json_as_string(arr->u.array.items[i]);

		if (v != NULL && v[0] != '\0' && strlen(v) < SRCUPSTREAM_VERSION_MAX)
			snprintf(out[n++], SRCUPSTREAM_VERSION_MAX, "%s", v);
	}
	json_free(root);
	return n;
}

long srcfeed_fetched_at(const char *package)
{
	struct json_value *root = load(package);
	long t;

	if (root == NULL)
		return 0;
	t = (long)json_as_number(json_object_get(root, "fetched_at"));
	json_free(root);
	return t;
}

int srcfeed_store_error(const char *package, const char *why, long now)
{
	char versions[SRCUPSTREAM_MAX_CANDIDATES][SRCUPSTREAM_VERSION_MAX];
	char path[PATH_MAX];
	struct json_writer w;
	size_t n, i;
	long fetched;
	int rc;

	if (cache_path(package, path, sizeof(path)) != 0 || why == NULL)
		return -1;
	/* What an earlier refresh found stays: a failed fetch makes the
	 * data old, not wrong, and fetched_at already says how old. */
	n = srcfeed_candidates(package, versions, SRCUPSTREAM_MAX_CANDIDATES);
	fetched = srcfeed_fetched_at(package);
	jw_init(&w);
	jw_obj_open(&w);
	jw_key(&w, "fetched_at");
	jw_int(&w, fetched);
	jw_key(&w, "versions");
	jw_arr_open(&w);
	for (i = 0; i < n; i++)
		jw_str(&w, versions[i]);
	jw_arr_close(&w);
	jw_key(&w, "error");
	jw_str(&w, why);
	jw_key(&w, "error_at");
	jw_int(&w, now);
	jw_obj_close(&w);
	rc = persist_atomic_write(path, w.buf, w.len);
	jw_free(&w);
	return rc;
}

int srcfeed_error(const char *package, char *out, size_t out_size)
{
	struct json_value *root;
	const char *e;

	if (out == NULL || out_size == 0)
		return -1;
	out[0] = '\0';
	root = load(package);
	if (root == NULL)
		return 0;
	e = json_as_string(json_object_get(root, "error"));
	if (e != NULL)
		snprintf(out, out_size, "%s", e);
	json_free(root);
	return 0;
}
