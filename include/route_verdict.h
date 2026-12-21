#ifndef CIX_ROUTE_VERDICT_H
#define CIX_ROUTE_VERDICT_H

/*
 * Two decisions about a kept route (ADR-0387), each a pure function of
 * the kernel's IPv4 table as rtnl_route_dump_ipv4() reports it, so each
 * is tested without a kernel.
 *
 * 1. #823: is a kept route in force? The add is NLM_F_EXCL, and the
 *    kernel answers EEXIST for any route to the same destination and
 *    prefix, whatever its gateway. So EEXIST alone does not mean the
 *    kept route is in force: the kernel may route that destination by
 *    another gateway (the installer's net.conf default, say). Only a
 *    route in the table with this destination, prefix AND gateway does.
 *
 * 2. ADR-0419: would removing a route cut off the request asking for
 *    it? A route carries traffic to an address when it contains the
 *    address and no route in the table with a longer prefix does --
 *    the kernel's own longest-prefix match. A local address or a peer
 *    on a connected subnet is carried by a longer route, so removing a
 *    default route never refuses those. The table is every table the
 *    dump returns, so a longer route in a table no lookup reaches would
 *    let a removal through; this host adds no routing rules of its own.
 */
#include "rtnetlink.h"

#include <arpa/inet.h>
#include <stdint.h>

static inline uint32_t route_mask_be(int prefix)
{
	if (prefix <= 0)
		return 0;
	if (prefix >= 32)
		return 0xffffffffu;
	return htonl(0xffffffffu << (32 - prefix));
}

static inline int route_contains(uint32_t dst_be, int prefix, uint32_t addr_be)
{
	uint32_t m = route_mask_be(prefix);

	return (addr_be & m) == (dst_be & m);
}

enum route_kept_state {
	ROUTE_KEPT_ABSENT,   /* the kernel has no route to this destination and prefix */
	ROUTE_KEPT_APPLIED,  /* the kernel has this route, this gateway included */
	ROUTE_KEPT_CONFLICT  /* the kernel routes this destination by another gateway */
};

/*
 * The kept route's state in `table`. On CONFLICT, *kernel_gw_be is the
 * gateway the kernel uses (0 for on-link).
 */
static inline enum route_kept_state route_kept_verdict(uint32_t dst_be, int prefix,
                                                       uint32_t gw_be,
                                                       const struct kernel_route *table, int n,
                                                       uint32_t *kernel_gw_be)
{
	int i, seen = 0;
	uint32_t m = route_mask_be(prefix);

	for (i = 0; i < n; i++) {
		if (table[i].dst_prefix_len != prefix || (table[i].dst_be & m) != (dst_be & m))
			continue;
		if (table[i].gateway_be == gw_be)
			return ROUTE_KEPT_APPLIED;
		if (!seen) {
			*kernel_gw_be = table[i].gateway_be;
			seen = 1;
		}
	}
	return seen ? ROUTE_KEPT_CONFLICT : ROUTE_KEPT_ABSENT;
}

/*
 * Whether removing the route (dst_be, prefix) -- with gateway gw_be, or
 * any gateway when gw_be is 0, as the removal itself matches -- would
 * remove the route that carries traffic to peer_be. 0 when the table
 * has no such route, since then there is nothing of the peer's path to
 * remove.
 */
static inline int route_removal_cuts_peer(uint32_t dst_be, int prefix, uint32_t gw_be,
                                          uint32_t peer_be, const struct kernel_route *table,
                                          int n)
{
	int i, present = 0;

	if (!route_contains(dst_be, prefix, peer_be))
		return 0;
	for (i = 0; i < n; i++) {
		if (table[i].dst_prefix_len == prefix &&
		    route_contains(dst_be, prefix, table[i].dst_be) &&
		    (gw_be == 0 || table[i].gateway_be == gw_be))
			present = 1;
		if (table[i].dst_prefix_len > prefix &&
		    route_contains(table[i].dst_be, table[i].dst_prefix_len, peer_be))
			return 0;
	}
	return present;
}

#endif
