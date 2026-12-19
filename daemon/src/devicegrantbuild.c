#include "devicegrant.h"

#include <stdio.h>
#include <string.h>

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
 * The records a running container took out of the host's view. An
 * interface moved into a netns -- and a radio's PHY with it -- is gone
 * from the host's walk, and its grant record is the only place that
 * still says what it was; this puts it back in the list, as itself,
 * under the device it hangs off. hosts[j] is the host's name for the
 * interface (the id is built from it), records[j] what the grant recorded.
 */
void devicegrant_add_moved(struct device_snapshot *s,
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
		if (r->phy[0] != '\0') {
			char phy_desc[64];

			snprintf(phy_desc, sizeof(phy_desc), "wireless PHY %s", r->phy);
			devicegrant_append_record(s, r->granted, "phy", r->anchor, phy_desc, r->driver);
			snprintf(id, sizeof(id), "net:%s", hosts[j]);
			net = devicegrant_append_record(s, id, "net", r->granted, r->description, r->driver);
		} else {
			net = devicegrant_append_record(s, r->granted, "net", r->anchor, r->description,
			                                r->driver);
		}
		if (net != NULL) {
			snprintf(net->mac, sizeof(net->mac), "%s", r->mac);
			net->mac_permanent = r->mac_permanent;
		}
	}
}

/* What a running container's interfaces hold: the record each grant was
 * of, or -- for a grant recorded before records existed -- the net record
 * of its host name. */
void devicegrant_add_interface_claims(struct device_snapshot *s, const char *container,
                                      const char hosts[][CONTAINER_IFNAME_MAX],
                                      const struct registry_interface_record *records, int count)
{
	int j;

	for (j = 0; j < count; j++) {
		const char *granted = records[j].granted;
		char buf[DEVICE_ID_MAX];

		if (granted[0] == '\0') {
			snprintf(buf, sizeof(buf), "net:%s", hosts[j]);
			granted = buf;
		}
		devicegrant_add_claim(s, DEVICE_CLAIM_GRANT, container, granted, 0, 0);
	}
}
