#ifndef CIX_ROUTE_VERDICT_H
#define CIX_ROUTE_VERDICT_H

/*
 * ADR-0419 (the owner's choice, 2026-12-21): would removing a route cut
 * off the request asking for it? A pure function of the kernel's IPv4
 * table as rtnl_route_dump_ipv4() reports it, so it is tested without a
 * kernel.
 *
 * A destination and prefix can have several routes, one per gateway:
 * the add is NLM_F_CREATE without NLM_F_EXCL, so a second gateway is
 * added beside the first, not refused. Measured on a Cix host on
 * 2026-12-21 with a documentation-range destination: two adds by two
 * gateways both answered 204 and the table then held both routes.
 * Which of two such routes carries traffic was not measured, so this
 * decision does not depend on it.
 *
 * A removal takes every route it matches: all of the destination's
 * routes when it names no gateway, or the one by that gateway (a
 * gateway appears once per destination; a second identical add is
 * EEXIST). It cuts the peer off only when the peer is reached through
 * that destination -- it contains the peer and no longer route in the
 * table does, the kernel's longest-prefix match -- and no route to that
 * destination is left. A route left beside the removed one still
 * carries the peer, so a gateway changed by adding the new route and
 * then removing the old one is never refused. A peer on a connected
 * network or on the host itself is reached through a longer route.
 * The table is every table the dump returns; this host adds no routing
 * rules of its own.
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

/* Whether removing (dst_be, prefix) by gw_be -- 0: by any gateway --
 * would cut off peer_be. */
static inline int route_removal_cuts_peer(uint32_t dst_be, int prefix, uint32_t gw_be,
                                          uint32_t peer_be, const struct kernel_route *table,
                                          int n)
{
	int i, matched = 0, left = 0;

	if (!route_contains(dst_be, prefix, peer_be))
		return 0;
	for (i = 0; i < n; i++) {
		if (table[i].dst_prefix_len > prefix &&
		    route_contains(table[i].dst_be, table[i].dst_prefix_len, peer_be))
			return 0;
		if (table[i].dst_prefix_len != prefix || !route_contains(dst_be, prefix, table[i].dst_be))
			continue;
		if (gw_be == 0 || table[i].gateway_be == gw_be)
			matched++;
		else
			left++;
	}
	return matched > 0 && left == 0;
}

/*
 * #824: whether a kept route (dst_be, prefix, gw_be) is the one carrying
 * traffic, from the kernel's answer to a lookup of an address inside it
 * (rtnl_route_lookup_ipv4(), the entry the lookup selected). 1: the
 * lookup landed on this destination and prefix in the main table, the
 * table kept routes are added to, by this gateway. 0: it landed there by
 * another gateway, so a sibling route carries it. -1: it landed
 * elsewhere -- a more specific route, or another table by a policy
 * rule -- so this lookup cannot say which sibling the main table picks.
 */
static inline int route_carries(uint32_t dst_be, int prefix, uint32_t gw_be,
                                const struct kernel_route *hit, uint32_t main_table)
{
	if (hit->table != main_table || hit->dst_prefix_len != prefix ||
	    (hit->dst_be & route_mask_be(prefix)) != (dst_be & route_mask_be(prefix)))
		return -1;
	return hit->gateway_be == gw_be;
}

#endif
