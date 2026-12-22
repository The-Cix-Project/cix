#include "devicegrant.h"

#include <stdio.h>
#include <string.h>
#include <strings.h>

/*
 * ADR-0344: how a running container's grants become records and claims.
 * Pure -- the entries come in as data, nothing is read from the host -- so
 * a test feeds it the shapes a real box holds (test_devicegrant). It is
 * the ONE builder: devicegrant_snapshot() calls it for every running
 * container, and nothing else reads held state.
 */

struct discovered_device *devicegrant_append_record(struct device_snapshot *s, const char *id,
                                                    const char *bus, const char *parent,
                                                    const char *description, const char *driver)
{
	struct discovered_device *d;

	if (s->n >= DEVICE_ENUM_MAX || device_record_index(s->recs, s->n, id) >= 0)
		return NULL;
	d = &s->recs[s->n++];
	memset(d, 0, sizeof(*d));
	snprintf(d->id, sizeof(d->id), "%s", id);
	snprintf(d->bus, sizeof(d->bus), "%s", bus);
	snprintf(d->parent, sizeof(d->parent), "%s", parent);
	snprintf(d->description, sizeof(d->description), "%s", description);
	snprintf(d->driver, sizeof(d->driver), "%s", driver);
	return d;
}

void devicegrant_add_claim(struct device_snapshot *s, enum device_claim_kind kind,
                           const char *container, const char *id, int shared, int binding)
{
	struct device_claim *c;

	if (s->claim_count >= DEVICEGRANT_CLAIMS_MAX)
		return;
	c = &s->claims[s->claim_count++];
	memset(c, 0, sizeof(*c));
	c->kind = kind;
	snprintf(c->container, sizeof(c->container), "%s", container);
	snprintf(c->id, sizeof(c->id), "%s", id);
	c->shared = shared;
	c->binding = binding;
}

/*
 * The id of the net record for an interface a container holds: "net:" and
 * the host's name for it, as before it moved -- unless that name now
 * belongs to another card, when it is "net:<host>@<container>", which is
 * where it is.
 *
 * The kernel gives a name out again once the interface that had it has
 * left the host's namespace. Until #817 the held record was then dropped
 * for sharing an id, so the container's own mapping matched nothing
 * (#793) and a wired card's claim landed on the newcomer: on the site box
 * on 2026-12-16 the access point's wlan0 was missing from the list and a
 * second card called wlan0 was in its place. The address tells them
 * apart; without both there is nothing to go on, and the name decides.
 */
static void moved_net_id(const struct device_snapshot *s, const char *container, const char *host,
                         const char *mac, char *out, size_t out_size)
{
	int idx;

	snprintf(out, out_size, "net:%s@%s", host, container);
	if (device_record_index(s->recs, s->n, out) >= 0)
		return;
	snprintf(out, out_size, "net:%s", host);
	idx = device_record_index(s->recs, s->n, out);
	if (idx >= 0 && mac[0] != '\0' && s->recs[idx].mac[0] != '\0' &&
	    strcasecmp(s->recs[idx].mac, mac) != 0)
		snprintf(out, out_size, "net:%s@%s", host, container);
}

/*
 * The records a running container took out of the host's view. An
 * interface moved into a netns -- and a radio's PHY with it -- is gone
 * from the host's walk, and its grant record is the only place that
 * still says what it was; this puts it back in the list, as itself,
 * under the device it hangs off. hosts[j] is the host's name for the
 * interface (the id is built from it), records[j] what the grant recorded.
 */
void devicegrant_add_moved(struct device_snapshot *s, const char *container,
                           const char hosts[][CONTAINER_IFNAME_MAX],
                           const struct registry_interface_record *records, int count)
{
	int j;

	for (j = 0; j < count; j++) {
		const struct registry_interface_record *r = &records[j];
		struct discovered_device *net;
		char id[DEVICE_ID_MAX];

		if (r->granted[0] == '\0')
			continue;
		moved_net_id(s, container, hosts[j], r->mac, id, sizeof(id));
		if (r->phy[0] != '\0') {
			char phy_desc[64];

			snprintf(phy_desc, sizeof(phy_desc), "wireless PHY %s", r->phy);
			devicegrant_append_record(s, r->granted, "phy", r->anchor, phy_desc, r->driver);
			net = devicegrant_append_record(s, id, "net", r->granted, r->description, r->driver);
		} else {
			net = devicegrant_append_record(s, id, "net", r->anchor, r->description, r->driver);
		}
		if (net != NULL) {
			snprintf(net->ifname, sizeof(net->ifname), "%s", hosts[j]);
			snprintf(net->mac, sizeof(net->mac), "%s", r->mac);
			net->mac_permanent = r->mac_permanent;
		}
	}
}

/* What a running container's interfaces hold: the PHY a radio's grant was
 * of, or the net record devicegrant_add_moved() gave the interface -- by
 * the same rule, so a claim never lands on a card that took its name.
 * Called once every container's moved records are in. */
void devicegrant_add_interface_claims(struct device_snapshot *s, const char *container,
                                      const char hosts[][CONTAINER_IFNAME_MAX],
                                      const struct registry_interface_record *records, int count)
{
	int j;

	for (j = 0; j < count; j++) {
		const char *granted = records[j].granted;
		char buf[DEVICE_ID_MAX];

		if (records[j].phy[0] == '\0' || granted[0] == '\0') {
			moved_net_id(s, container, hosts[j], records[j].mac, buf, sizeof(buf));
			granted = buf;
		}
		devicegrant_add_claim(s, DEVICE_CLAIM_GRANT, container, granted, 0, 0);
	}
}
