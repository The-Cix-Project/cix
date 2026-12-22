/*
 * #793 (ADR-0344): how a running container's own interface is held, and
 * whether a mac mapping still finds it. A running container's interface
 * has left the host's view, so the grant record is the only thing that
 * puts it back (devicegrant_add_moved), and a re-apply resolves the
 * container's own mapping against that record. Pure: records in, matches
 * and verdicts out, so it runs in a build container.
 *
 * The two shapes are those measured on the site box on 2026-12-16, with
 * documentation addresses (RFC 7042) in place of the site's: a radio held
 * through its PHY (br-1) and a NIC held through itself (legacy-1). The
 * degraded records show which missing field makes a mapping match nothing.
 */
#include "devicegrant.h"
#include "devicematch.h"

#include <stdio.h>
#include <string.h>

#define MAC_A "00:00:5e:00:53:01"
#define MAC_B "00:00:5e:00:53:02"

static int g_failures;
static struct device_snapshot g_snap;

static void check(int ok, const char *what)
{
	if (!ok) {
		fprintf(stderr, "  FAIL: %s\n", what);
		g_failures++;
	}
}

static void record(struct registry_interface_record *r, const char *granted, const char *phy,
                   const char *anchor, const char *mac, int permanent)
{
	memset(r, 0, sizeof(*r));
	snprintf(r->granted, sizeof(r->granted), "%s", granted);
	snprintf(r->phy, sizeof(r->phy), "%s", phy);
	snprintf(r->anchor, sizeof(r->anchor), "%s", anchor);
	snprintf(r->mac, sizeof(r->mac), "%s", mac);
	r->mac_permanent = permanent;
}

/* A fresh snapshot: the host sees nothing, the container holds the one interface. */
static void hold(const char *container, const char *host, const struct registry_interface_record *r)
{
	char hosts[1][CONTAINER_IFNAME_MAX];

	memset(&g_snap, 0, sizeof(g_snap));
	snprintf(hosts[0], sizeof(hosts[0]), "%s", host);
	devicegrant_add_moved(&g_snap, container, hosts, r, 1);
	devicegrant_add_interface_claims(&g_snap, container, hosts, r, 1);
}

/* The same, on a host whose own walk already found a card called
 * <host> at <mac>, on <parent>. */
static void hold_beside(const char *container, const char *host,
                        const struct registry_interface_record *r, const char *parent,
                        const char *mac)
{
	char hosts[1][CONTAINER_IFNAME_MAX];
	char id[DEVICE_ID_MAX];
	struct discovered_device *d;

	memset(&g_snap, 0, sizeof(g_snap));
	snprintf(id, sizeof(id), "net:%s", host);
	d = devicegrant_append_record(&g_snap, id, "net", parent, "the host's own card", "");
	snprintf(d->ifname, sizeof(d->ifname), "%s", host);
	snprintf(d->mac, sizeof(d->mac), "%s", mac);
	d->mac_permanent = 1;
	snprintf(hosts[0], sizeof(hosts[0]), "%s", host);
	devicegrant_add_moved(&g_snap, container, hosts, r, 1);
	devicegrant_add_interface_claims(&g_snap, container, hosts, r, 1);
}

/* How many records a mac mapping on <mac> matches now. */
static int mac_matches(const char *mac, int *first)
{
	int idx[8];
	int n = devicematch_find(DEVICEMATCH_MAC, mac, g_snap.recs, g_snap.n, idx, 8);

	if (first != NULL)
		*first = n > 0 ? idx[0] : -1;
	return n;
}

/* The verdict on record <id> for <requester>: 0, or the refusal's status. */
static int verdict_for(const char *id, const char *requester)
{
	struct device_verdict v;
	int idx = device_record_index(g_snap.recs, g_snap.n, id);

	if (idx < 0)
		return 404;
	return device_grant_verdict(g_snap.recs, g_snap.n, idx, g_snap.claims, g_snap.claim_count, 0,
	                            requester, &v);
}

/* A radio held whole, like br-1: its PHY is the grant, its net record carries the mac. */
static void test_phy_grant(void)
{
	struct registry_interface_record r;
	int first;

	printf("  a radio held through its PHY\n");
	record(&r, "phy:phy1", "phy1", "usb:1-1", MAC_A, 1);
	hold("br-1", "wlan1", &r);

	check(mac_matches(MAC_A, &first) == 1, "the mac mapping finds the held radio's interface");
	check(first >= 0 && strcmp(g_snap.recs[first].id, "net:wlan1") == 0,
	      "and it is net:wlan1, built from the host's name");
	check(first >= 0 && strcmp(g_snap.recs[first].parent, "phy:phy1") == 0,
	      "under the PHY the grant was of");
	check(verdict_for("phy:phy1", "br-1") == 0, "the holder is granted its own PHY again");
	check(verdict_for("phy:phy1", "other") == 409, "another container is refused it");
}

/* A NIC held through itself, like legacy-1. */
static void test_net_grant(void)
{
	struct registry_interface_record r;
	int first;

	printf("  a NIC held through itself\n");
	record(&r, "net:eth0", "", "pci:0000:00:19.0", MAC_B, 1);
	hold("legacy-1", "eth0", &r);

	check(mac_matches(MAC_B, &first) == 1, "the mac mapping finds the held NIC");
	check(first >= 0 && strcmp(g_snap.recs[first].id, "net:eth0") == 0, "and it is net:eth0");
	check(verdict_for("net:eth0", "legacy-1") == 0, "the holder is granted it again");
	check(verdict_for("net:eth0", "other") == 409, "another container is refused it");
}

/*
 * A record that lost a field. Each of these makes the mapping match
 * nothing -- the refusal "matches no interface now" -- which is what a
 * re-apply of the running container would then see.
 */
static void test_degraded(void)
{
	struct registry_interface_record r;

	printf("  a record missing a field\n");

	record(&r, "phy:phy1", "phy1", "usb:1-1", MAC_A, 0);
	hold("br-1", "wlan1", &r);
	check(mac_matches(MAC_A, NULL) == 0, "mac_permanent false: the mapping matches nothing");

	record(&r, "phy:phy1", "phy1", "usb:1-1", "", 1);
	hold("br-1", "wlan1", &r);
	check(mac_matches(MAC_A, NULL) == 0, "no mac recorded: the mapping matches nothing");

	record(&r, "", "", "", MAC_A, 1);
	hold("br-1", "wlan1", &r);
	check(g_snap.n == 0 && mac_matches(MAC_A, NULL) == 0,
	      "no granted id: no record is rebuilt, the mapping matches nothing");
	check(g_snap.claim_count == 1 && strcmp(g_snap.claims[0].id, "net:wlan1") == 0,
	      "the claim still holds the interface by its host name");
}

/*
 * #793: once an interface has moved into a container the kernel gives its
 * name to the next card. The site box's list on 2026-12-16 had a second
 * card called wlan0, free, and nothing for the access point's own wlan0.
 */
static void test_name_taken_by_another_card(void)
{
	struct registry_interface_record r;
	int first, other;

	printf("  a held radio whose host name another card has taken\n");
	record(&r, "phy:phy0", "phy0", "pci:0000:01:00.0", MAC_A, 1);
	hold_beside("ap-1", "wlan0", &r, "usb:1-2", MAC_B);
	check(mac_matches(MAC_A, &first) == 1, "the holder's mapping still finds its radio");
	check(first >= 0 && strcmp(g_snap.recs[first].id, "net:wlan0@ap-1") == 0 &&
	          strcmp(g_snap.recs[first].ifname, "wlan0") == 0 &&
	          strcmp(g_snap.recs[first].parent, "phy:phy0") == 0,
	      "as net:wlan0@ap-1, under its own PHY");
	check(mac_matches(MAC_B, &other) == 1 && other >= 0 &&
	          strcmp(g_snap.recs[other].id, "net:wlan0") == 0,
	      "and the other card is net:wlan0");
	check(verdict_for("phy:phy0", "ap-1") == 0, "the holder is granted its radio again");
	check(verdict_for("net:wlan0", "other") == 0, "the other card is free");

	printf("  a held NIC whose host name another card has taken\n");
	record(&r, "net:eth0", "", "pci:0000:02:00.0", MAC_A, 1);
	hold_beside("legacy-1", "eth0", &r, "pci:0000:03:00.0", MAC_B);
	check(mac_matches(MAC_A, &first) == 1 && first >= 0 &&
	          strcmp(g_snap.recs[first].id, "net:eth0@legacy-1") == 0,
	      "the holder's mapping finds its NIC, as net:eth0@legacy-1");
	check(verdict_for("net:eth0", "other") == 0, "the new eth0 is not held by legacy-1");
	check(verdict_for("net:eth0@legacy-1", "other") == 409, "legacy-1's own is");
	check(verdict_for("net:eth0@legacy-1", "legacy-1") == 0, "and not against legacy-1");

	printf("  the same card, back on the host while still recorded as held\n");
	hold_beside("legacy-1", "eth0", &r, "pci:0000:02:00.0", MAC_A);
	check(g_snap.n == 1, "one card is one record");
	check(verdict_for("net:eth0", "other") == 409, "still held");
}

int main(void)
{
	printf("test_devicegrant:\n");
	test_name_taken_by_another_card();
	test_phy_grant();
	test_net_grant();
	test_degraded();
	if (g_failures != 0) {
		printf("test_devicegrant: %d FAILED\n", g_failures);
		return 1;
	}
	printf("test_devicegrant: PASS\n");
	return 0;
}
