/*
 * See srcdepth.h for the grammar and why `n-1` and `n-0.1` are
 * deliberately different things.
 */
#include "srcdepth.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

const char *srcdepth_strerror(enum srcdepth_error e)
{
	switch (e) {
	case SRCDEPTH_OK:
		return "ok";
	case SRCDEPTH_ERR_SYNTAX:
		return "not a depth expression";
	case SRCDEPTH_ERR_NO_CANDIDATES:
		return "no candidate releases";
	case SRCDEPTH_ERR_NO_SUCH_LINE:
		return "not that many release lines";
	case SRCDEPTH_ERR_NO_SUCH_RELEASE:
		return "not that many releases in that line";
	}
	return "unknown";
}

/*
 * A project may number its releases by their date, 20261111 (#828), so
 * the first number of a version may be as large as the type holds. A
 * later one that large is a development snapshot of the release before
 * it ("6.6-20261212", "5.9.20260103"), which is not a release to take.
 */
#define PART_MAX 99999

/*
 * Reads one run of digits. Returns -1 for "no digits here", which is
 * how every syntax rejection below is expressed -- there is no separate
 * "is this a number" pass that could disagree with the parse.
 */
static int read_uint(const char **p, int max)
{
	const char *s = *p;
	int v = 0;

	if (*s < '0' || *s > '9')
		return -1;
	while (*s >= '0' && *s <= '9') {
		int d = *s - '0';

		if (v > (max - d) / 10)
			return -1;
		v = v * 10 + d;
		s++;
	}
	*p = s;
	return v;
}

enum srcdepth_error srcdepth_parse(const char *s, int *out_lines, int *out_releases)
{
	int lines = 0;
	int releases = 0;

	if (s == NULL || (s[0] != 'n' && s[0] != 'N'))
		return SRCDEPTH_ERR_SYNTAX;
	s++;
	if (*s != '\0') {
		if (*s != '-')
			return SRCDEPTH_ERR_SYNTAX;
		s++;
		lines = read_uint(&s, INT_MAX);
		if (lines < 0)
			return SRCDEPTH_ERR_SYNTAX;
		if (*s == '.') {
			s++;
			releases = read_uint(&s, INT_MAX);
			if (releases < 0)
				return SRCDEPTH_ERR_SYNTAX;
		}
		if (*s != '\0') /* trailing junk, or a third component */
			return SRCDEPTH_ERR_SYNTAX;
	}
	if (out_lines != NULL)
		*out_lines = lines;
	if (out_releases != NULL)
		*out_releases = releases;
	return SRCDEPTH_OK;
}

/*
 * The patch level some projects append to a release: "p1" (OpenSSH),
 * ".pl02" (xorriso), "-P1" (ISC). Moves past it and returns its number,
 * or 0 with nothing read when there is none.
 */
static int read_level(const char **s)
{
	const char *p = *s;
	int n;

	if (strncmp(p, ".pl", 3) == 0)
		p += 3;
	else if (strncmp(p, "-P", 2) == 0)
		p += 2;
	else if (p[0] == 'p')
		p++;
	else
		return 0;
	n = read_uint(&p, PART_MAX);
	if (n < 0)
		return 0;
	*s = p;
	return n;
}

struct srcdepth_version srcdepth_version_parse(const char *s)
{
	struct srcdepth_version v;
	int *part[4];
	int i, n;

	memset(&v, 0, sizeof(v));
	if (s == NULL)
		return v;
	while (*s == ' ' || *s == '\t')
		s++;
	/*
	 * A leading "v" is common in tags and means nothing here. Accepting
	 * it costs one line and avoids every caller having to strip it.
	 */
	if (*s == 'v' || *s == 'V')
		s++;

	part[0] = &v.major;
	part[1] = &v.minor;
	part[2] = &v.patch;
	part[3] = &v.sub;
	for (i = 0; i < 4; i++) {
		if (i > 0) {
			if (s[0] != '.' || s[1] < '0' || s[1] > '9')
				break;
			s++;
		}
		n = read_uint(&s, i == 0 ? INT_MAX : PART_MAX);
		if (n < 0)
			return v;
		*part[i] = n;
	}
	v.level = read_level(&s);
	/*
	 * Anything left must be this platform's own recipe suffix ("-24")
	 * or nothing. A version with some other tail ("7.2.3-rc1") is not a
	 * release this should silently treat as 7.2.3, so it is rejected.
	 */
	if (*s == '-') {
		const char *q = s + 1;

		if (read_uint(&q, PART_MAX) < 0 || *q != '\0')
			return v;
	} else if (*s != '\0') {
		return v;
	}
	v.valid = 1;
	return v;
}

int srcdepth_version_cmp(const struct srcdepth_version *a, const struct srcdepth_version *b)
{
	if (a->major != b->major)
		return (a->major < b->major) ? -1 : 1;
	if (a->minor != b->minor)
		return (a->minor < b->minor) ? -1 : 1;
	if (a->patch != b->patch)
		return (a->patch < b->patch) ? -1 : 1;
	if (a->sub != b->sub)
		return (a->sub < b->sub) ? -1 : 1;
	if (a->level != b->level)
		return (a->level < b->level) ? -1 : 1;
	return 0;
}

int srcdepth_on_line(const char *version, const char *line)
{
	size_t n;

	if (version == NULL || line == NULL)
		return 0;
	if (strcmp(line, SRCDEPTH_ANY_LINE) == 0)
		return 1;
	if (version[0] == 'v' || version[0] == 'V')
		version++;
	n = strlen(line);
	return n > 0 && strncmp(version, line, n) == 0 && !(version[n] >= '0' && version[n] <= '9');
}

int srcdepth_default_line(const char *version, char *out, size_t out_size)
{
	size_t n;

	if (version == NULL || out == NULL || out_size == 0)
		return -1;
	out[0] = '\0';
	if (version[0] == 'v' || version[0] == 'V')
		version++;
	n = strspn(version, "0123456789");
	if (n == 0 || n >= out_size)
		return -1;
	/* A version that is one number, a date or a count, has no part that
	 * stays the same from one release to the next: as its own line it would
	 * never move. */
	if (version[n] != '.' || version[n + 1] < '0' || version[n + 1] > '9') {
		if (sizeof(SRCDEPTH_ANY_LINE) > out_size)
			return -1;
		memcpy(out, SRCDEPTH_ANY_LINE, sizeof(SRCDEPTH_ANY_LINE));
		return 0;
	}
	memcpy(out, version, n);
	out[n] = '\0';
	return 0;
}

#define SRCDEPTH_MAX_CANDIDATES 512

enum srcdepth_error srcdepth_resolve(const char *const *candidates, size_t count,
                                      int lines, int releases,
                                      char *out, size_t out_size,
                                      char *err, size_t err_size)
{
	struct srcdepth_version v[SRCDEPTH_MAX_CANDIDATES];
	const char *raw[SRCDEPTH_MAX_CANDIDATES];
	size_t n = 0;
	size_t i, j;
	int seen_lines = 0;
	int cur_major = 0, cur_minor = 0;
	size_t in_line = 0;

	if (err != NULL && err_size > 0)
		err[0] = '\0';
	if (out != NULL && out_size > 0)
		out[0] = '\0';
	if (candidates == NULL || count == 0)
		return SRCDEPTH_ERR_NO_CANDIDATES;

	/* Parse, dropping anything unparseable rather than failing: one bad
	 * entry in an upstream feed must not take a package offline. */
	for (i = 0; i < count && n < SRCDEPTH_MAX_CANDIDATES; i++) {
		struct srcdepth_version p = srcdepth_version_parse(candidates[i]);

		if (!p.valid)
			continue;
		/* Drop exact duplicates -- a feed listing a version twice must
		 * not make "one release back" mean "the same release". */
		for (j = 0; j < n; j++)
			if (srcdepth_version_cmp(&v[j], &p) == 0)
				break;
		if (j < n)
			continue;
		v[n] = p;
		raw[n] = candidates[i];
		n++;
	}
	if (n == 0) {
		if (err != NULL)
			snprintf(err, err_size, "no candidate release parsed as a version");
		return SRCDEPTH_ERR_NO_CANDIDATES;
	}

	/* Descending by version: newest line first, newest release first. */
	for (i = 0; i + 1 < n; i++) {
		for (j = 0; j + 1 < n - i; j++) {
			if (srcdepth_version_cmp(&v[j], &v[j + 1]) < 0) {
				struct srcdepth_version tv = v[j];
				const char *tr = raw[j];

				v[j] = v[j + 1];
				v[j + 1] = tv;
				raw[j] = raw[j + 1];
				raw[j + 1] = tr;
			}
		}
	}

	/*
	 * Two passes rather than one, because the error message has to name
	 * the line it was talking about. A single loop that breaks once it
	 * walks past the target has already advanced cur_major/in_line to
	 * the NEXT line by then, and would report "release 5 of line 7.1,
	 * which publishes only 0" when the truth is about 7.2. Counting
	 * first and choosing second keeps the numbers honest.
	 */

	/* Pass 1: how many distinct lines, and where does each start. */
	{
		size_t line_start[SRCDEPTH_MAX_CANDIDATES];
		size_t line_count[SRCDEPTH_MAX_CANDIDATES];
		size_t nlines = 0;

		for (i = 0; i < n; i++) {
			if (nlines == 0 || v[i].major != cur_major || v[i].minor != cur_minor) {
				cur_major = v[i].major;
				cur_minor = v[i].minor;
				line_start[nlines] = i;
				line_count[nlines] = 0;
				nlines++;
			}
			line_count[nlines - 1]++;
		}
		seen_lines = (int)nlines;

		if (lines < 0 || (size_t)lines >= nlines) {
			if (err != NULL)
				snprintf(err, err_size,
				          "depth asks to go back %d release line(s), but the channel "
				          "publishes only %d line(s)",
				          lines, seen_lines);
			return SRCDEPTH_ERR_NO_SUCH_LINE;
		}

		/* Pass 2: pick within that line. */
		in_line = line_count[lines];
		i = line_start[lines];
		if (releases < 0 || (size_t)releases >= in_line) {
			if (err != NULL)
				snprintf(err, err_size,
				          "depth asks for release %d back within line %d.%d, which "
				          "publishes only %d release(s)",
				          releases, v[i].major, v[i].minor, (int)in_line);
			return SRCDEPTH_ERR_NO_SUCH_RELEASE;
		}
		if (out != NULL)
			snprintf(out, out_size, "%s", raw[i + (size_t)releases]);
		return SRCDEPTH_OK;
	}
}
