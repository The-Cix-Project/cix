/*
 * route_removal_cuts_peer() (ADR-0419): whether a route removal would
 * cut off the request asking for it, over a crafted kernel table in the
 * shape rtnl_route_dump_ipv4() reports. Addresses are documentation
 * ranges.
 */
#include "route_verdict.h"

#include <stdio.h>
#include <string.h>

static int g_failures;

static uint32_t ip(const char *s)
{
	struct in_addr a;

	if (inet_pton(AF_INET, s, &a) != 1) {
		fprintf(stderr, "FAIL: bad address in the test: %s\n", s);
		g_failures++;
		return 0;
	}
	return a.s_addr;
}

static void expect(int ok, const char *what)
{
	if (!ok) {
		fprintf(stderr, "FAIL: %s\n", what);
		g_failures++;
	}
}

static int add(struct kernel_route *t, int n, const char *dst, int prefix, const char *gw)
{
	memset(&t[n], 0, sizeof(t[n]));
	t[n].dst_be = ip(dst);
	t[n].dst_prefix_len = prefix;
	t[n].gateway_be = gw != NULL ? ip(gw) : 0;
	return n + 1;
}

int main(void)
{
	/* A host on 192.0.2.0/24 (address .1), with a default route via
	 * .254, a route to 198.51.100.0/24 via .253, and the local table's
	 * own /32 and broadcast entries. */
	struct kernel_route t[8];
	uint32_t far = ip("203.0.113.9");
	int n = 0;

	n = add(t, n, "0.0.0.0", 0, "192.0.2.254");
	n = add(t, n, "192.0.2.0", 24, NULL);
	n = add(t, n, "198.51.100.0", 24, "192.0.2.253");
	n = add(t, n, "192.0.2.1", 32, NULL);
	n = add(t, n, "192.0.2.255", 32, NULL);
	n = add(t, n, "127.0.0.1", 32, NULL);

	expect(route_removal_cuts_peer(0, 0, ip("192.0.2.254"), far, t, n),
	       "removing the only default route cuts a peer it carries");
	expect(route_removal_cuts_peer(0, 0, 0, far, t, n),
	       "a removal naming no gateway takes the default route too");
	expect(!route_removal_cuts_peer(0, 0, ip("192.0.2.250"), far, t, n),
	       "a removal by a gateway no route has removes nothing");
	expect(!route_removal_cuts_peer(0, 0, ip("192.0.2.254"), ip("192.0.2.40"), t, n),
	       "a peer on the connected subnet is carried by the longer route");
	expect(!route_removal_cuts_peer(0, 0, ip("192.0.2.254"), ip("127.0.0.1"), t, n),
	       "a local peer is carried by its /32");
	expect(!route_removal_cuts_peer(0, 0, ip("192.0.2.254"), ip("198.51.100.7"), t, n),
	       "a peer carried by a more specific route is not cut by the default's removal");
	expect(route_removal_cuts_peer(ip("198.51.100.0"), 24, ip("192.0.2.253"),
	                               ip("198.51.100.7"), t, n),
	       "removing the route that carries the peer cuts it");
	expect(route_removal_cuts_peer(ip("192.0.2.0"), 24, 0, ip("192.0.2.40"), t, n),
	       "removing the connected route cuts a peer on that network");
	expect(!route_removal_cuts_peer(ip("198.51.100.0"), 24, ip("192.0.2.253"), far, t, n),
	       "a route that does not contain the peer never cuts it");
	expect(!route_removal_cuts_peer(ip("203.0.113.0"), 24, 0, far, t, n),
	       "a route the kernel does not have cuts nothing");

	/* Two default routes, as a gateway change by add-then-remove leaves
	 * them: removing either one leaves the other, so neither cuts; a
	 * removal naming no gateway takes both, so it does. */
	n = add(t, n, "0.0.0.0", 0, "192.0.2.250");
	expect(!route_removal_cuts_peer(0, 0, ip("192.0.2.254"), far, t, n),
	       "removing the old of two default routes leaves the new one");
	expect(!route_removal_cuts_peer(0, 0, ip("192.0.2.250"), far, t, n),
	       "removing the new of two default routes leaves the old one");
	expect(route_removal_cuts_peer(0, 0, 0, far, t, n),
	       "a removal naming no gateway takes both default routes");

	/* #824: which of a destination's routes carries it, from the entry
	 * a lookup selected. 254 is the main table. */
	{
		struct kernel_route hit;

		memset(&hit, 0, sizeof(hit));
		hit.dst_be = ip("198.51.100.0");
		hit.dst_prefix_len = 24;
		hit.gateway_be = ip("192.0.2.250");
		hit.table = 254;
		expect(route_carries(ip("198.51.100.0"), 24, ip("192.0.2.250"), &hit, 254) == 1,
		       "the selected entry's gateway is this route's: it carries");
		expect(route_carries(ip("198.51.100.0"), 24, ip("192.0.2.254"), &hit, 254) == 0,
		       "another gateway's entry was selected: a sibling carries");
		hit.table = 100;
		expect(route_carries(ip("198.51.100.0"), 24, ip("192.0.2.250"), &hit, 254) == -1,
		       "an entry in another table says nothing about the main table");
		hit.table = 254;
		hit.dst_be = ip("198.51.100.128");
		hit.dst_prefix_len = 25;
		expect(route_carries(ip("198.51.100.0"), 24, ip("192.0.2.250"), &hit, 254) == -1,
		       "a more specific entry says nothing about this prefix");
		hit.dst_be = 0;
		hit.dst_prefix_len = 0;
		expect(route_carries(0, 0, ip("192.0.2.250"), &hit, 254) == 1,
		       "a default route selected by a probe address carries");
	}

	if (g_failures != 0) {
		fprintf(stderr, "ROUTE VERDICT: FAIL (%d)\n", g_failures);
		return 1;
	}
	printf("ROUTE VERDICT: PASS\n");
	return 0;
}
