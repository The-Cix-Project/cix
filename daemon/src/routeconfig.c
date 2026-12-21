#include "routeconfig.h"

#include "logstore.h"
#include "persist.h"
#include "route_verdict.h"
#include "rtnetlink.h"

#include <arpa/inet.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/*
 * ADR-0387. The file is [{"dest":"A.B.C.D","prefix":N,"gateway":"A.B.C.D"}],
 * gateway absent for an on-link route. Whether a route is in the kernel
 * is not saved: the kernel is the truth for that, and a start always
 * tries again.
 */

static char g_state_path[512];
static struct route_saved g_routes[ROUTECONFIG_MAX];
static int g_count;

static void ip_str(uint32_t be, char *out, size_t size)
{
	struct in_addr a;

	a.s_addr = be;
	if (inet_ntop(AF_INET, &a, out, (socklen_t)size) == NULL)
		snprintf(out, size, "?");
}

static int save_state(void)
{
	struct json_writer w;
	char ip[INET_ADDRSTRLEN];
	int i, rc;

	if (g_state_path[0] == '\0')
		return 0;
	jw_init(&w);
	jw_arr_open(&w);
	for (i = 0; i < g_count; i++) {
		jw_obj_open(&w);
		jw_key(&w, "dest");
		ip_str(g_routes[i].dest_be, ip, sizeof(ip));
		jw_str(&w, ip);
		jw_key(&w, "prefix");
		jw_int(&w, g_routes[i].prefix);
		if (g_routes[i].gateway_be != 0) {
			jw_key(&w, "gateway");
			ip_str(g_routes[i].gateway_be, ip, sizeof(ip));
			jw_str(&w, ip);
		}
		jw_obj_close(&w);
	}
	jw_arr_close(&w);
	rc = persist_atomic_write(g_state_path, w.buf, w.len);
	jw_free(&w);
	return rc;
}

int routeconfig_init(const char *state_path)
{
	char *buf = NULL;
	size_t len = 0, i;
	struct json_value *root;

	g_count = 0;
	if (snprintf(g_state_path, sizeof(g_state_path), "%s", state_path) >= (int)sizeof(g_state_path))
		return -1;
	if (persist_read_file(g_state_path, &buf, &len) != 0)
		return -1;
	if (buf == NULL)
		return 0; /* nothing kept yet */
	root = json_parse(buf, len);
	free(buf);
	if (root == NULL || root->type != JSON_ARRAY || root->u.array.count > ROUTECONFIG_MAX) {
		json_free(root);
		fprintf(stderr, "%s: malformed saved routes\n", g_state_path);
		return -1;
	}
	for (i = 0; i < root->u.array.count; i++) {
		const struct json_value *item = root->u.array.items[i];
		const char *dest = json_as_string(json_object_get(item, "dest"));
		const char *gw = json_as_string(json_object_get(item, "gateway"));
		const struct json_value *jp = json_object_get(item, "prefix");
		struct in_addr a;
		struct route_saved r;

		memset(&r, 0, sizeof(r));
		if (dest == NULL || inet_pton(AF_INET, dest, &a) != 1 || jp == NULL ||
		    jp->type != JSON_NUMBER) {
			json_free(root);
			fprintf(stderr, "%s: malformed saved route %zu\n", g_state_path, i);
			return -1;
		}
		r.dest_be = a.s_addr;
		r.prefix = (int)json_as_number(jp);
		if (gw != NULL) {
			if (inet_pton(AF_INET, gw, &a) != 1) {
				json_free(root);
				return -1;
			}
			r.gateway_be = a.s_addr;
		}
		if (r.prefix < 0 || r.prefix > 32) {
			json_free(root);
			return -1;
		}
		g_routes[g_count++] = r;
	}
	json_free(root);
	return 0;
}

static int route_find(uint32_t dest_be, int prefix, uint32_t gateway_be)
{
	int i;

	for (i = 0; i < g_count; i++)
		if (g_routes[i].dest_be == dest_be && g_routes[i].prefix == prefix &&
		    g_routes[i].gateway_be == gateway_be)
			return i;
	return -1;
}

int routeconfig_read_table(struct kernel_route **out, int *out_n)
{
	struct kernel_route *table = NULL;
	int cap = 64, n = 0, fd, tries;

	*out = NULL;
	*out_n = 0;
	fd = rtnl_open();
	if (fd < 0)
		return -1;
	/* The dump reports the real count even when it fills fewer, so a
	 * table that grew between two reads is read again at its size. */
	for (tries = 0; tries < 4; tries++) {
		struct kernel_route *grown = realloc(table, (size_t)cap * sizeof(*table));

		if (grown == NULL)
			break;
		table = grown;
		if (rtnl_route_dump_ipv4(fd, table, cap, &n) != 0)
			break;
		if (n <= cap) {
			rtnl_close(fd);
			*out = table;
			*out_n = n;
			return 0;
		}
		cap = n + 16;
	}
	rtnl_close(fd);
	free(table);
	return -1;
}

int routeconfig_kernel_state(uint32_t dest_be, int prefix, uint32_t gateway_be,
                             enum route_saved_state *state, uint32_t *kernel_gw_be)
{
	struct kernel_route *table;
	int n;
	uint32_t kgw = 0;
	enum route_kept_state v;

	if (routeconfig_read_table(&table, &n) != 0)
		return -1;
	v = route_kept_verdict(dest_be, prefix, gateway_be, table, n, &kgw);
	free(table);
	switch (v) {
	case ROUTE_KEPT_APPLIED:
		*state = ROUTE_SAVED_APPLIED;
		break;
	case ROUTE_KEPT_CONFLICT:
		*state = ROUTE_SAVED_CONFLICT;
		break;
	default:
		*state = ROUTE_SAVED_WAITING;
		break;
	}
	*kernel_gw_be = *state == ROUTE_SAVED_CONFLICT ? kgw : 0;
	return 0;
}

int routeconfig_add(uint32_t dest_be, int prefix, uint32_t gateway_be,
                    enum route_saved_state state, uint32_t kernel_gw_be)
{
	int i = route_find(dest_be, prefix, gateway_be);

	if (i >= 0) {
		g_routes[i].state = state;
		g_routes[i].kernel_gw_be = kernel_gw_be;
		return 0;
	}
	if (g_count >= ROUTECONFIG_MAX)
		return -1;
	g_routes[g_count].dest_be = dest_be;
	g_routes[g_count].prefix = prefix;
	g_routes[g_count].gateway_be = gateway_be;
	g_routes[g_count].state = state;
	g_routes[g_count].kernel_gw_be = kernel_gw_be;
	g_count++;
	if (save_state() != 0) {
		g_count--;
		return -1;
	}
	return 0;
}

int routeconfig_del(uint32_t dest_be, int prefix, uint32_t gateway_be)
{
	int i, removed = 0;

	/* No gateway in the request matches any gateway, as the kernel's
	 * own delete does: otherwise DELETE {dest,prefix} would remove the
	 * route from the kernel and leave it kept, and the next pass would
	 * put it back. */
	for (i = 0; i < g_count;) {
		if (g_routes[i].dest_be == dest_be && g_routes[i].prefix == prefix &&
		    (gateway_be == 0 || g_routes[i].gateway_be == gateway_be)) {
			memmove(&g_routes[i], &g_routes[i + 1],
			        (size_t)(g_count - i - 1) * sizeof(g_routes[0]));
			g_count--;
			removed = 1;
			continue;
		}
		i++;
	}
	if (removed)
		(void)save_state();
	return removed;
}

/* Says once, when a kept route's state changes, what the kernel does
 * instead or that it took the route. */
static void route_note(const struct route_saved *r, enum route_saved_state was)
{
	char dest[INET_ADDRSTRLEN], gw[INET_ADDRSTRLEN], kgw[INET_ADDRSTRLEN];

	if (r->state == was)
		return;
	ip_str(r->dest_be, dest, sizeof(dest));
	ip_str(r->gateway_be, gw, sizeof(gw));
	ip_str(r->kernel_gw_be, kgw, sizeof(kgw));
	if (r->state == ROUTE_SAVED_APPLIED)
		logstore_write("cixd", "info", "route %s/%d via %s is in the kernel (ADR-0387)", dest,
		               r->prefix, r->gateway_be != 0 ? gw : "on-link");
	else if (r->state == ROUTE_SAVED_CONFLICT)
		logstore_write("cixd", "warn",
		               "kept route %s/%d via %s is not in force: the kernel routes %s/%d via %s "
		               "-- delete that route, or this one (#823)",
		               dest, r->prefix, r->gateway_be != 0 ? gw : "on-link", dest, r->prefix,
		               r->kernel_gw_be != 0 ? kgw : "on-link");
}

int routeconfig_apply(int *changed)
{
	struct kernel_route *table = NULL;
	int i, fd = -1, n = 0, have_table = 0, waiting = 0;

	*changed = 0;

	for (i = 0; i < g_count; i++) {
		struct route_saved *r = &g_routes[i];
		enum route_saved_state was = r->state;
		uint32_t was_kgw = r->kernel_gw_be;
		uint32_t kgw = 0;
		int added;

		/* Every kept route, every pass: one the kernel dropped (its
		 * interface went down) goes back in. */
		if (fd < 0 && (fd = rtnl_open()) < 0)
			break;
		added = rtnl_route_add_ipv4(fd, r->dest_be, r->prefix, r->gateway_be) == 0;
		if (added) {
			*changed = 1; /* the kernel's table moved: it lacked the route */
			r->state = ROUTE_SAVED_APPLIED;
			r->kernel_gw_be = 0;
		} else if (errno != EEXIST) {
			if (was != ROUTE_SAVED_WAITING)
				logstore_write("cixd", "warn",
				               "a kept route is no longer accepted by the kernel (%s) -- "
				               "retrying until its gateway is reachable (ADR-0387)",
				               strerror(errno));
			r->state = ROUTE_SAVED_WAITING;
			r->kernel_gw_be = 0;
			waiting++;
		} else {
			/* #823: EEXIST names the destination, never the gateway, so
			 * the table decides whether this route is the one in force. */
			if (!have_table) {
				if (routeconfig_read_table(&table, &n) != 0)
					break;
				have_table = 1;
			}
			switch (route_kept_verdict(r->dest_be, r->prefix, r->gateway_be, table, n, &kgw)) {
			case ROUTE_KEPT_APPLIED:
				r->state = ROUTE_SAVED_APPLIED;
				r->kernel_gw_be = 0;
				break;
			case ROUTE_KEPT_CONFLICT:
				r->state = ROUTE_SAVED_CONFLICT;
				r->kernel_gw_be = kgw;
				waiting++; /* looked at often, so a fix takes effect at once */
				break;
			default:
				/* gone between the add and the read: next pass adds it */
				r->state = ROUTE_SAVED_WAITING;
				r->kernel_gw_be = 0;
				waiting++;
				break;
			}
		}
		if (r->state != was || r->kernel_gw_be != was_kgw)
			*changed = 1;
		route_note(r, was);
	}
	if (fd >= 0)
		rtnl_close(fd);
	free(table);
	/* A pass cut short by a socket or a read failing leaves every route
	 * it did not reach as it was, and is tried again soon. */
	return i < g_count ? g_count : waiting;
}

/* One kept route, as GET /v1/system/routes lists it (SavedRoute). */
static void route_write_one(struct json_writer *w, const struct route_saved *r)
{
	char ip[INET_ADDRSTRLEN];

	jw_obj_open(w);
	jw_key(w, "dest");
	ip_str(r->dest_be, ip, sizeof(ip));
	jw_str(w, ip);
	jw_key(w, "prefix");
	jw_int(w, r->prefix);
	jw_key(w, "gateway");
	if (r->gateway_be != 0) {
		ip_str(r->gateway_be, ip, sizeof(ip));
		jw_str(w, ip);
	} else {
		jw_null(w);
	}
	jw_key(w, "state");
	jw_str(w, r->state == ROUTE_SAVED_APPLIED    ? "applied"
	         : r->state == ROUTE_SAVED_CONFLICT ? "conflict"
	                                            : "waiting");
	if (r->state == ROUTE_SAVED_CONFLICT) {
		jw_key(w, "kernel_gateway");
		if (r->kernel_gw_be != 0) {
			ip_str(r->kernel_gw_be, ip, sizeof(ip));
			jw_str(w, ip);
		} else {
			jw_null(w);
		}
	}
	jw_obj_close(w);
}

void routeconfig_write_json(struct json_writer *w)
{
	int i;

	jw_arr_open(w);
	for (i = 0; i < g_count; i++)
		route_write_one(w, &g_routes[i]);
	jw_arr_close(w);
}

int routeconfig_write_route_json(struct json_writer *w, uint32_t dest_be, int prefix,
                                 uint32_t gateway_be)
{
	int i = route_find(dest_be, prefix, gateway_be);

	if (i < 0)
		return -1;
	route_write_one(w, &g_routes[i]);
	return 0;
}
