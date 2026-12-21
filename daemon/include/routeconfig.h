#ifndef ROUTECONFIG_H
#define ROUTECONFIG_H

#include "json.h"

#include <stdint.h>

/*
 * ADR-0387 (#715): the routes an operator added through
 * POST /v1/system/routes, kept, and put back in the kernel at every
 * start and whenever they are missing. Before this, an added route lived
 * only in the kernel: gibsson-1's default route via the cores' VRRP
 * address (192.168.253.254) was gone after every reboot, and the box was
 * unreachable until it was added again at the console.
 *
 * A route whose gateway cannot be reached yet (the cores are containers,
 * and start after this) is "waiting", not failed: routeconfig_apply()
 * tries it again from the main loop until the kernel takes it.
 */

#define ROUTECONFIG_MAX 64

enum route_saved_state {
	ROUTE_SAVED_WAITING,  /* not in the kernel yet: its gateway is not reachable */
	ROUTE_SAVED_APPLIED,  /* in the kernel, this gateway included */
	ROUTE_SAVED_CONFLICT  /* #823: the kernel routes this destination by another gateway */
};

struct route_saved {
	uint32_t dest_be;    /* 0 with prefix 0: the default route */
	int prefix;
	uint32_t gateway_be; /* 0: none (an on-link route) */
	/* In memory, as this process last saw the kernel. */
	enum route_saved_state state;
	uint32_t kernel_gw_be; /* CONFLICT only: the gateway the kernel uses, 0 on-link */
};

/* Loads the saved list; a missing file is an empty list. 0 or -1. */
int routeconfig_init(const char *state_path);

/*
 * The kernel's whole IPv4 table, read until it fits (a truncated table
 * could hide the longer route a decision turns on). *out is malloc'd,
 * freed by the caller. 0, or -1 when it cannot be read.
 */
struct kernel_route;
int routeconfig_read_table(struct kernel_route **out, int *out_n);

/*
 * #823: where the kernel stands on the route (dest, prefix, gateway),
 * from one read of its table: APPLIED, CONFLICT (with *kernel_gw_be the
 * gateway it uses instead), or WAITING when it has no such destination.
 * route_kept_verdict() decides; an add's EEXIST alone never does. -1
 * when the table cannot be read.
 */
int routeconfig_kernel_state(uint32_t dest_be, int prefix, uint32_t gateway_be,
                             enum route_saved_state *state, uint32_t *kernel_gw_be);

/* Keeps a route in `state` (an existing identical one is not added
 * twice, only given the new state). 0, or -1 when the list is full or
 * the file cannot be written. */
int routeconfig_add(uint32_t dest_be, int prefix, uint32_t gateway_be,
                    enum route_saved_state state, uint32_t kernel_gw_be);

/* Forgets a route; gateway 0 matches any gateway, as the kernel's
 * delete does. 1 when one was kept, 0 when none was. */
int routeconfig_del(uint32_t dest_be, int prefix, uint32_t gateway_be);

/*
 * Puts every kept route the kernel does not have back, and says once in
 * the log for each one whose state changes: in force, waiting for its
 * gateway, or in conflict (#823: the kernel routes its destination by
 * another gateway, which an add's EEXIST alone cannot tell). Returns how
 * many are not in force (waiting or in conflict), so the caller looks
 * again soon; *changed is set when any route's state or the kernel's
 * table moved, so the caller announces the read.
 */
int routeconfig_apply(int *changed);

/* "saved": [{"dest","prefix","gateway","state":"applied"|"waiting"|"conflict",
 * "kernel_gateway" (conflict only)}] */
void routeconfig_write_json(struct json_writer *w);

/* One kept route in the same shape (a POST's 202 answer). -1 when no
 * kept route matches exactly. */
int routeconfig_write_route_json(struct json_writer *w, uint32_t dest_be, int prefix,
                                 uint32_t gateway_be);

#endif
