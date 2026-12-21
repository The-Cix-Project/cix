/*
 * route_kept_verdict() (#823) and route_removal_cuts_peer() (ADR-0419):
 * the two decisions about a kept route, over a crafted kernel table in
 * the shape rtnl_route_dump_ipv4() reports. Addresses are documentation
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

int main(void)
{
	/* A host on 192.0.2.0/24 (address .1), with a default route via
	 * .254, a route to 198.51.100.0/24 via .253, and the local table's
	 * own /32 and broadcast entries. */
	struct kernel_route t[6];
	uint32_t kgw = 0;
	int n = 0;

	memset(t, 0, sizeof(t));
	t[n].dst_be = 0;
	t[n].dst_prefix_len = 0;
	t[n++].gateway_be = ip("192.0.2.254");
	t[n].dst_be = ip("192.0.2.0");
	t[n++].dst_prefix_len = 24;
	t[n].dst_be = ip("198.51.100.0");
	t[n].dst_prefix_len = 24;
	t[n++].gateway_be = ip("192.0.2.253");
	t[n].dst_be = ip("192.0.2.1");
	t[n++].dst_prefix_len = 32;
	t[n].dst_be = ip("192.0.2.255");
	t[n++].dst_prefix_len = 32;
	t[n].dst_be = ip("127.0.0.1");
	t[n++].dst_prefix_len = 32;

	/* #823 */
	expect(route_kept_verdict(0, 0, ip("192.0.2.254"), t, n, &kgw) == ROUTE_KEPT_APPLIED,
	       "a kept default route the kernel has is applied");
	expect(route_kept_verdict(0, 0, ip("192.0.2.250"), t, n, &kgw) == ROUTE_KEPT_CONFLICT &&
	           kgw == ip("192.0.2.254"),
	       "a kept default route by another gateway is a conflict naming the kernel's");
	expect(route_kept_verdict(ip("203.0.113.0"), 24, ip("192.0.2.253"), t, n, &kgw) ==
	           ROUTE_KEPT_ABSENT,
	       "a kept route the kernel lacks is absent");
	expect(route_kept_verdict(ip("198.51.100.0"), 25, ip("192.0.2.253"), t, n, &kgw) ==
	           ROUTE_KEPT_ABSENT,
	       "the same destination at another prefix is a different route");

	/* ADR-0419: removing the default route */
	expect(route_removal_cuts_peer(0, 0, ip("192.0.2.254"), ip("203.0.113.9"), t, n),
	       "removing the default route cuts a peer it carries");
	expect(route_removal_cuts_peer(0, 0, 0, ip("203.0.113.9"), t, n),
	       "a removal naming no gateway matches the default route too");
	expect(!route_removal_cuts_peer(0, 0, ip("192.0.2.250"), ip("203.0.113.9"), t, n),
	       "a removal naming a gateway the kernel's route does not have removes nothing of it");
	expect(!route_removal_cuts_peer(0, 0, ip("192.0.2.254"), ip("192.0.2.40"), t, n),
	       "a peer on the connected subnet is carried by the longer route");
	expect(!route_removal_cuts_peer(0, 0, ip("192.0.2.254"), ip("127.0.0.1"), t, n),
	       "a local peer is carried by its /32");
	expect(!route_removal_cuts_peer(0, 0, ip("192.0.2.254"), ip("198.51.100.7"), t, n),
	       "a peer carried by a more specific route is not cut by the default's removal");

	/* removing a more specific route */
	expect(route_removal_cuts_peer(ip("198.51.100.0"), 24, ip("192.0.2.253"),
	                               ip("198.51.100.7"), t, n),
	       "removing the route that carries the peer cuts it");
	expect(!route_removal_cuts_peer(ip("198.51.100.0"), 24, ip("192.0.2.253"),
	                                ip("203.0.113.9"), t, n),
	       "a route that does not contain the peer never cuts it");
	expect(!route_removal_cuts_peer(ip("203.0.113.0"), 24, 0, ip("203.0.113.9"), t, n),
	       "a route the kernel does not have cuts nothing");

	if (g_failures != 0) {
		fprintf(stderr, "ROUTE VERDICT: FAIL (%d)\n", g_failures);
		return 1;
	}
	printf("ROUTE VERDICT: PASS\n");
	return 0;
}
