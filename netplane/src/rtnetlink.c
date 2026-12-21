#include "rtnetlink.h"

#include <errno.h>
#include <net/if.h>
#include <linux/if_link.h>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <linux/veth.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "nlmsg.h"

int rtnl_open(void)
{
	int fd;
	struct sockaddr_nl addr;

	/*
	 * SOCK_CLOEXEC per the standing rule from ADR-0009: any fd a
	 * long-running process opens for its own bookkeeping must not
	 * leak into a clone3()'d child.
	 */
	fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_ROUTE);
	if (fd < 0)
		return -1;

	memset(&addr, 0, sizeof(addr));
	addr.nl_family = AF_NETLINK;

	if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
		close(fd);
		return -1;
	}
	return fd;
}

void rtnl_close(int fd)
{
	close(fd);
}

int rtnl_bridge_create(int fd, const char *name)
{
	struct nl_msg m;
	struct nlmsghdr *nh;
	struct ifinfomsg *ifi;
	struct rtattr *linkinfo;

	nl_msg_init(&m);
	nh = nl_msg_put(&m, sizeof(*nh));
	ifi = nl_msg_put(&m, sizeof(*ifi));
	if (nh == NULL || ifi == NULL)
		return -1;
	ifi->ifi_family = AF_UNSPEC;

	if (nl_msg_put_attr_str(&m, IFLA_IFNAME, name) == NULL)
		return -1;

	linkinfo = nl_msg_nest_start(&m, IFLA_LINKINFO);
	if (linkinfo == NULL)
		return -1;
	if (nl_msg_put_attr_str(&m, IFLA_INFO_KIND, "bridge") == NULL)
		return -1;
	nl_msg_nest_end(&m, linkinfo);

	nh->nlmsg_type = RTM_NEWLINK;
	nh->nlmsg_flags = NLM_F_CREATE | NLM_F_EXCL;
	return nl_msg_send_and_ack(fd, &m);
}

int rtnl_veth_create(int fd, const char *name, const char *peer_name)
{
	struct nl_msg m;
	struct nlmsghdr *nh;
	struct ifinfomsg *ifi;
	struct ifinfomsg *peer_ifi;
	struct rtattr *linkinfo, *infodata, *vethpeer;

	nl_msg_init(&m);
	nh = nl_msg_put(&m, sizeof(*nh));
	ifi = nl_msg_put(&m, sizeof(*ifi));
	if (nh == NULL || ifi == NULL)
		return -1;
	ifi->ifi_family = AF_UNSPEC;

	if (nl_msg_put_attr_str(&m, IFLA_IFNAME, name) == NULL)
		return -1;

	linkinfo = nl_msg_nest_start(&m, IFLA_LINKINFO);
	if (linkinfo == NULL)
		return -1;
	if (nl_msg_put_attr_str(&m, IFLA_INFO_KIND, "veth") == NULL)
		return -1;

	infodata = nl_msg_nest_start(&m, IFLA_INFO_DATA);
	if (infodata == NULL)
		return -1;

	/*
	 * The kernel's veth driver (drivers/net/veth.c, veth_newlink())
	 * expects VETH_INFO_PEER's payload to open with a raw embedded
	 * struct ifinfomsg (not itself an rtattr), followed by ordinary
	 * IFLA_* attributes -- here just the peer's name.
	 */
	vethpeer = nl_msg_nest_start(&m, VETH_INFO_PEER);
	if (vethpeer == NULL)
		return -1;
	peer_ifi = nl_msg_put(&m, sizeof(*peer_ifi));
	if (peer_ifi == NULL)
		return -1;
	peer_ifi->ifi_family = AF_UNSPEC;
	if (nl_msg_put_attr_str(&m, IFLA_IFNAME, peer_name) == NULL)
		return -1;
	nl_msg_nest_end(&m, vethpeer);

	nl_msg_nest_end(&m, infodata);
	nl_msg_nest_end(&m, linkinfo);

	nh->nlmsg_type = RTM_NEWLINK;
	nh->nlmsg_flags = NLM_F_CREATE | NLM_F_EXCL;
	return nl_msg_send_and_ack(fd, &m);
}

int rtnl_vlan_create(int fd, const char *name, const char *parent_ifname, int vlan_id)
{
	struct nl_msg m;
	struct nlmsghdr *nh;
	struct ifinfomsg *ifi;
	struct rtattr *linkinfo, *infodata;
	unsigned int parent_ifindex;
	uint16_t vlan_id_u16 = (uint16_t)vlan_id;

	parent_ifindex = if_nametoindex(parent_ifname);
	if (parent_ifindex == 0)
		return -1;

	nl_msg_init(&m);
	nh = nl_msg_put(&m, sizeof(*nh));
	ifi = nl_msg_put(&m, sizeof(*ifi));
	if (nh == NULL || ifi == NULL)
		return -1;
	ifi->ifi_family = AF_UNSPEC;

	if (nl_msg_put_attr_str(&m, IFLA_IFNAME, name) == NULL)
		return -1;
	/* IFLA_LINK ("this netdev is derived from that one") is a
	 * top-level attribute, the same level as IFLA_IFNAME -- not
	 * nested inside IFLA_LINKINFO, unlike the vlan-specific bits
	 * below. */
	if (nl_msg_put_attr_u32(&m, IFLA_LINK, parent_ifindex) == NULL)
		return -1;

	linkinfo = nl_msg_nest_start(&m, IFLA_LINKINFO);
	if (linkinfo == NULL)
		return -1;
	if (nl_msg_put_attr_str(&m, IFLA_INFO_KIND, "vlan") == NULL)
		return -1;

	infodata = nl_msg_nest_start(&m, IFLA_INFO_DATA);
	if (infodata == NULL)
		return -1;
	if (nl_msg_put_attr(&m, IFLA_VLAN_ID, &vlan_id_u16, sizeof(vlan_id_u16)) == NULL)
		return -1;
	nl_msg_nest_end(&m, infodata);

	nl_msg_nest_end(&m, linkinfo);

	nh->nlmsg_type = RTM_NEWLINK;
	nh->nlmsg_flags = NLM_F_CREATE | NLM_F_EXCL;
	return nl_msg_send_and_ack(fd, &m);
}

int rtnl_link_clear_master(int fd, const char *name)
{
	struct nl_msg m;
	struct nlmsghdr *nh;
	struct ifinfomsg *ifi;

	nl_msg_init(&m);
	nh = nl_msg_put(&m, sizeof(*nh));
	ifi = nl_msg_put(&m, sizeof(*ifi));
	if (nh == NULL || ifi == NULL)
		return -1;
	ifi->ifi_family = AF_UNSPEC;

	if (nl_msg_put_attr_str(&m, IFLA_IFNAME, name) == NULL)
		return -1;
	/* IFLA_MASTER=0 detaches from whatever bridge (or other master)
	 * currently owns this link -- confirmed via the kernel's own
	 * rtnetlink handling (do_setlink() treats a zero IFLA_MASTER as
	 * "release," symmetric with rtnl_link_set_master()'s nonzero
	 * ifindex meaning "enslave"). */
	if (nl_msg_put_attr_u32(&m, IFLA_MASTER, 0) == NULL)
		return -1;

	nh->nlmsg_type = RTM_NEWLINK;
	nh->nlmsg_flags = 0;
	return nl_msg_send_and_ack(fd, &m);
}

int rtnl_link_set_netns_pid(int fd, const char *name, pid_t pid)
{
	struct nl_msg m;
	struct nlmsghdr *nh;
	struct ifinfomsg *ifi;

	nl_msg_init(&m);
	nh = nl_msg_put(&m, sizeof(*nh));
	ifi = nl_msg_put(&m, sizeof(*ifi));
	if (nh == NULL || ifi == NULL)
		return -1;
	ifi->ifi_family = AF_UNSPEC;

	if (nl_msg_put_attr_str(&m, IFLA_IFNAME, name) == NULL)
		return -1;
	if (nl_msg_put_attr_u32(&m, IFLA_NET_NS_PID, (uint32_t)pid) == NULL)
		return -1;

	nh->nlmsg_type = RTM_NEWLINK;
	nh->nlmsg_flags = 0;
	return nl_msg_send_and_ack(fd, &m);
}

int rtnl_link_set_netns_fd(int fd, const char *name, int target_netns_fd)
{
	struct nl_msg m;
	struct nlmsghdr *nh;
	struct ifinfomsg *ifi;

	nl_msg_init(&m);
	nh = nl_msg_put(&m, sizeof(*nh));
	ifi = nl_msg_put(&m, sizeof(*ifi));
	if (nh == NULL || ifi == NULL)
		return -1;
	ifi->ifi_family = AF_UNSPEC;

	if (nl_msg_put_attr_str(&m, IFLA_IFNAME, name) == NULL)
		return -1;
	if (nl_msg_put_attr_u32(&m, IFLA_NET_NS_FD, (uint32_t)target_netns_fd) == NULL)
		return -1;

	nh->nlmsg_type = RTM_NEWLINK;
	nh->nlmsg_flags = 0;
	return nl_msg_send_and_ack(fd, &m);
}

int rtnl_link_set_master(int fd, const char *name, const char *bridge_name)
{
	struct nl_msg m;
	struct nlmsghdr *nh;
	struct ifinfomsg *ifi;
	unsigned int master_ifindex;

	master_ifindex = if_nametoindex(bridge_name);
	if (master_ifindex == 0)
		return -1;

	nl_msg_init(&m);
	nh = nl_msg_put(&m, sizeof(*nh));
	ifi = nl_msg_put(&m, sizeof(*ifi));
	if (nh == NULL || ifi == NULL)
		return -1;
	ifi->ifi_family = AF_UNSPEC;

	if (nl_msg_put_attr_str(&m, IFLA_IFNAME, name) == NULL)
		return -1;
	if (nl_msg_put_attr_u32(&m, IFLA_MASTER, (uint32_t)master_ifindex) == NULL)
		return -1;

	nh->nlmsg_type = RTM_NEWLINK;
	nh->nlmsg_flags = 0;
	return nl_msg_send_and_ack(fd, &m);
}

/*
 * The mirror of rtnl_link_set_up(). ifi_change names IFF_UP as the bit
 * being written and ifi_flags leaves it clear, so this touches nothing
 * else about the link.
 */
int rtnl_link_set_down(int fd, const char *name)
{
	struct nl_msg m;
	struct nlmsghdr *nh;
	struct ifinfomsg *ifi;

	nl_msg_init(&m);
	nh = nl_msg_put(&m, sizeof(*nh));
	ifi = nl_msg_put(&m, sizeof(*ifi));
	if (nh == NULL || ifi == NULL)
		return -1;
	ifi->ifi_family = AF_UNSPEC;
	ifi->ifi_flags = 0;
	ifi->ifi_change = IFF_UP;

	if (nl_msg_put_attr_str(&m, IFLA_IFNAME, name) == NULL)
		return -1;

	nh->nlmsg_type = RTM_NEWLINK;
	nh->nlmsg_flags = 0;
	return nl_msg_send_and_ack(fd, &m);
}

int rtnl_link_set_up(int fd, const char *name)
{
	struct nl_msg m;
	struct nlmsghdr *nh;
	struct ifinfomsg *ifi;

	nl_msg_init(&m);
	nh = nl_msg_put(&m, sizeof(*nh));
	ifi = nl_msg_put(&m, sizeof(*ifi));
	if (nh == NULL || ifi == NULL)
		return -1;
	ifi->ifi_family = AF_UNSPEC;
	ifi->ifi_flags = IFF_UP;
	ifi->ifi_change = IFF_UP;

	if (nl_msg_put_attr_str(&m, IFLA_IFNAME, name) == NULL)
		return -1;

	nh->nlmsg_type = RTM_NEWLINK;
	nh->nlmsg_flags = 0;
	return nl_msg_send_and_ack(fd, &m);
}

int rtnl_addr_add_ipv4(int fd, const char *link_name, uint32_t addr_be, int prefix_len)
{
	struct nl_msg m;
	struct nlmsghdr *nh;
	struct ifaddrmsg *ifa;
	unsigned int ifindex;

	ifindex = if_nametoindex(link_name);
	if (ifindex == 0)
		return -1;

	nl_msg_init(&m);
	nh = nl_msg_put(&m, sizeof(*nh));
	ifa = nl_msg_put(&m, sizeof(*ifa));
	if (nh == NULL || ifa == NULL)
		return -1;
	ifa->ifa_family = AF_INET;
	ifa->ifa_prefixlen = (unsigned char)prefix_len;
	ifa->ifa_index = ifindex;

	if (nl_msg_put_attr(&m, IFA_LOCAL, &addr_be, sizeof(addr_be)) == NULL)
		return -1;
	if (nl_msg_put_attr(&m, IFA_ADDRESS, &addr_be, sizeof(addr_be)) == NULL)
		return -1;

	nh->nlmsg_type = RTM_NEWADDR;
	nh->nlmsg_flags = NLM_F_CREATE | NLM_F_EXCL;
	return nl_msg_send_and_ack(fd, &m);
}

int rtnl_addr_del_ipv4(int fd, const char *link_name, uint32_t addr_be, int prefix_len)
{
	struct nl_msg m;
	struct nlmsghdr *nh;
	struct ifaddrmsg *ifa;
	unsigned int ifindex;

	ifindex = if_nametoindex(link_name);
	if (ifindex == 0)
		return -1;

	nl_msg_init(&m);
	nh = nl_msg_put(&m, sizeof(*nh));
	ifa = nl_msg_put(&m, sizeof(*ifa));
	if (nh == NULL || ifa == NULL)
		return -1;
	ifa->ifa_family = AF_INET;
	ifa->ifa_prefixlen = (unsigned char)prefix_len;
	ifa->ifa_index = ifindex;

	if (nl_msg_put_attr(&m, IFA_LOCAL, &addr_be, sizeof(addr_be)) == NULL)
		return -1;
	if (nl_msg_put_attr(&m, IFA_ADDRESS, &addr_be, sizeof(addr_be)) == NULL)
		return -1;

	nh->nlmsg_type = RTM_DELADDR;
	nh->nlmsg_flags = 0;
	return nl_msg_send_and_ack(fd, &m);
}

int rtnl_route_add_ipv4(int fd, uint32_t dest_be, int dest_prefix_len, uint32_t gateway_be)
{
	struct nl_msg m;
	struct nlmsghdr *nh;
	struct rtmsg *rtm;

	nl_msg_init(&m);
	nh = nl_msg_put(&m, sizeof(*nh));
	rtm = nl_msg_put(&m, sizeof(*rtm));
	if (nh == NULL || rtm == NULL)
		return -1;
	rtm->rtm_family = AF_INET;
	rtm->rtm_dst_len = (unsigned char)dest_prefix_len;
	rtm->rtm_src_len = 0;
	rtm->rtm_tos = 0;
	rtm->rtm_table = RT_TABLE_MAIN;
	rtm->rtm_protocol = RTPROT_STATIC;
	rtm->rtm_scope = RT_SCOPE_UNIVERSE;
	rtm->rtm_type = RTN_UNICAST;

	if (dest_prefix_len > 0 && nl_msg_put_attr(&m, RTA_DST, &dest_be, sizeof(dest_be)) == NULL)
		return -1;
	if (gateway_be != 0 && nl_msg_put_attr(&m, RTA_GATEWAY, &gateway_be, sizeof(gateway_be)) == NULL)
		return -1;

	nh->nlmsg_type = RTM_NEWROUTE;
	nh->nlmsg_flags = NLM_F_CREATE;
	return nl_msg_send_and_ack(fd, &m);
}

int rtnl_route_add_default_ipv4(int fd, uint32_t gateway_be)
{
	return rtnl_route_add_ipv4(fd, 0, 0, gateway_be);
}

int rtnl_route_del_ipv4(int fd, uint32_t dest_be, int dest_prefix_len, uint32_t gateway_be)
{
	struct nl_msg m;
	struct nlmsghdr *nh;
	struct rtmsg *rtm;

	nl_msg_init(&m);
	nh = nl_msg_put(&m, sizeof(*nh));
	rtm = nl_msg_put(&m, sizeof(*rtm));
	if (nh == NULL || rtm == NULL)
		return -1;
	rtm->rtm_family = AF_INET;
	rtm->rtm_dst_len = (unsigned char)dest_prefix_len;
	rtm->rtm_src_len = 0;
	rtm->rtm_tos = 0;
	rtm->rtm_table = RT_TABLE_MAIN;
	rtm->rtm_protocol = RTPROT_STATIC;
	rtm->rtm_scope = RT_SCOPE_UNIVERSE;
	rtm->rtm_type = RTN_UNICAST;

	if (dest_prefix_len > 0 && nl_msg_put_attr(&m, RTA_DST, &dest_be, sizeof(dest_be)) == NULL)
		return -1;
	if (gateway_be != 0 && nl_msg_put_attr(&m, RTA_GATEWAY, &gateway_be, sizeof(gateway_be)) == NULL)
		return -1;

	nh->nlmsg_type = RTM_DELROUTE;
	nh->nlmsg_flags = 0;
	return nl_msg_send_and_ack(fd, &m);
}

/* One RTM_NEWROUTE message as a kernel_route: the dump's entries and
 * the lookup's answer are read by this one parser. -1 for a message
 * that is not an IPv4 route. */
static int route_from_msg(const struct nlmsghdr *rnh, struct kernel_route *kr)
{
	const struct rtmsg *r = (const struct rtmsg *)NLMSG_DATA(rnh);
	const struct rtattr *rta;
	int rtal;

	if (r->rtm_family != AF_INET)
		return -1;
	memset(kr, 0, sizeof(*kr));
	kr->dst_prefix_len = r->rtm_dst_len;
	kr->protocol = r->rtm_protocol;
	kr->scope = r->rtm_scope;
	kr->table = r->rtm_table;
	rta = (const struct rtattr *)RTM_RTA(r);
	rtal = (int)RTM_PAYLOAD(rnh);
	for (; RTA_OK(rta, rtal); rta = RTA_NEXT(rta, rtal)) {
		switch (rta->rta_type) {
		case RTA_DST:
			memcpy(&kr->dst_be, RTA_DATA(rta), sizeof(kr->dst_be));
			break;
		case RTA_GATEWAY:
			memcpy(&kr->gateway_be, RTA_DATA(rta), sizeof(kr->gateway_be));
			break;
		case RTA_OIF:
			memcpy(&kr->oif_index, RTA_DATA(rta), sizeof(kr->oif_index));
			break;
		case RTA_TABLE:
			memcpy(&kr->table, RTA_DATA(rta), sizeof(kr->table));
			break;
		default:
			break;
		}
	}
	return 0;
}

int rtnl_route_dump_ipv4(int fd, struct kernel_route *out, int max, int *out_count)
{
	struct nl_msg m;
	struct nlmsghdr *nh;
	struct rtmsg *rtm;
	/*
	 * A dump's response is several datagrams, each holding many
	 * messages, and each sized by the kernel rather than by us. The
	 * buffer is therefore sized per datagram from the datagram itself.
	 *
	 * It used to be a fixed 8192 bytes, "generously sized for a real
	 * routing table". Generous is not a property a receive buffer can
	 * have: a netlink datagram larger than the buffer is TRUNCATED and
	 * its remainder discarded, with no error and no short-read to
	 * notice. A big enough routing table would have silently dropped
	 * routes, and dropping the NLMSG_DONE that ends the sequence would
	 * have left this loop waiting for a datagram that had already been
	 * delivered. Same defect as the nl80211 family lookup (#341),
	 * found by looking for it after that one was measured.
	 */
	char *rbuf = NULL;
	size_t rbuf_size = 0;
	ssize_t n;
	int count = 0;
	int done = 0;
	int rc = -1;

	nl_msg_init(&m);
	nh = nl_msg_put(&m, sizeof(*nh));
	rtm = nl_msg_put(&m, sizeof(*rtm));
	if (nh == NULL || rtm == NULL)
		return -1;
	rtm->rtm_family = AF_INET;

	nh->nlmsg_len = (uint32_t)m.len;
	nh->nlmsg_type = RTM_GETROUTE;
	/* NLM_F_DUMP, not NLM_F_ACK -- a dump's response is the sequence
	 * of RTM_NEWROUTE messages itself, terminated by NLMSG_DONE, never
	 * a single NLMSG_ERROR ack. */
	nh->nlmsg_flags = NLM_F_REQUEST | NLM_F_DUMP;
	nh->nlmsg_seq = 1;
	nh->nlmsg_pid = 0;

	n = send(fd, m.buf, m.len, 0);
	if (n < 0)
		return -1;
	if ((size_t)n != m.len) {
		errno = EIO;
		return -1;
	}

	while (!done) {
		struct nlmsghdr *rnh;
		int len;
		ssize_t dgram;

		dgram = recv(fd, NULL, 0, MSG_PEEK | MSG_TRUNC);
		if (dgram < 0)
			goto out;
		if ((size_t)dgram > rbuf_size) {
			char *grown = realloc(rbuf, (size_t)dgram);

			if (grown == NULL) {
				errno = ENOMEM;
				goto out;
			}
			rbuf = grown;
			rbuf_size = (size_t)dgram;
		}

		n = recv(fd, rbuf, rbuf_size, 0);
		if (n < 0)
			goto out;
		if (n != dgram) {
			errno = EBADMSG;
			goto out;
		}

		rnh = (struct nlmsghdr *)rbuf;
		len = (int)n;
		for (; NLMSG_OK(rnh, len); rnh = NLMSG_NEXT(rnh, len)) {
			struct kernel_route kr;

			if (rnh->nlmsg_type == NLMSG_DONE) {
				done = 1;
				break;
			}
			if (rnh->nlmsg_type == NLMSG_ERROR) {
				errno = EPROTO;
				goto out;
			}
			if (rnh->nlmsg_type != RTM_NEWROUTE)
				continue;

			if (route_from_msg(rnh, &kr) != 0)
				continue;
			if (count < max)
				out[count] = kr;
			count++;
		}
	}

	*out_count = count;
	rc = 0;
out:
	{
		int saved = errno;

		free(rbuf);
		errno = saved;
	}
	return rc;
}

int rtnl_route_lookup_ipv4(int fd, uint32_t dst_be, struct kernel_route *out)
{
	struct nl_msg m;
	struct nlmsghdr *nh, *rnh;
	struct rtmsg *rtm;
	char *rbuf;
	ssize_t n, dgram;
	int rc = -1;

	nl_msg_init(&m);
	nh = nl_msg_put(&m, sizeof(*nh));
	rtm = nl_msg_put(&m, sizeof(*rtm));
	if (nh == NULL || rtm == NULL)
		return -1;
	rtm->rtm_family = AF_INET;
	rtm->rtm_dst_len = 32;
	/* The FIB entry the lookup matched, with its own prefix, rather
	 * than the /32 result the kernel would otherwise clone for it. */
	rtm->rtm_flags = RTM_F_FIB_MATCH;
	if (nl_msg_put_attr(&m, RTA_DST, &dst_be, sizeof(dst_be)) == NULL)
		return -1;
	nh->nlmsg_len = (uint32_t)m.len;
	nh->nlmsg_type = RTM_GETROUTE;
	nh->nlmsg_flags = NLM_F_REQUEST;
	nh->nlmsg_seq = 1;
	nh->nlmsg_pid = 0;

	n = send(fd, m.buf, m.len, 0);
	if (n < 0)
		return -1;
	if ((size_t)n != m.len) {
		errno = EIO;
		return -1;
	}
	/* Sized from the datagram, never from a guess (#341). */
	dgram = recv(fd, NULL, 0, MSG_PEEK | MSG_TRUNC);
	if (dgram < 0)
		return -1;
	rbuf = malloc(dgram > 0 ? (size_t)dgram : 1);
	if (rbuf == NULL) {
		errno = ENOMEM;
		return -1;
	}
	n = recv(fd, rbuf, (size_t)dgram, 0);
	if (n != dgram || !NLMSG_OK((struct nlmsghdr *)rbuf, (int)n)) {
		errno = n < 0 ? errno : EBADMSG;
		goto out;
	}
	rnh = (struct nlmsghdr *)rbuf;
	if (rnh->nlmsg_type == NLMSG_ERROR) {
		const struct nlmsgerr *e = (const struct nlmsgerr *)NLMSG_DATA(rnh);

		/* No route is the kernel's own error (EHOSTUNREACH by default); a zero error here
		 * would be an ack with no answer, which is a protocol fault. */
		errno = e->error != 0 ? -e->error : EPROTO;
		goto out;
	}
	if (rnh->nlmsg_type != RTM_NEWROUTE || route_from_msg(rnh, out) != 0) {
		errno = EPROTO;
		goto out;
	}
	rc = 0;
out:
	{
		int saved = errno;

		free(rbuf);
		errno = saved;
	}
	return rc;
}

int rtnl_link_delete(int fd, const char *name)
{
	struct nl_msg m;
	struct nlmsghdr *nh;
	struct ifinfomsg *ifi;

	nl_msg_init(&m);
	nh = nl_msg_put(&m, sizeof(*nh));
	ifi = nl_msg_put(&m, sizeof(*ifi));
	if (nh == NULL || ifi == NULL)
		return -1;
	ifi->ifi_family = AF_UNSPEC;

	if (nl_msg_put_attr_str(&m, IFLA_IFNAME, name) == NULL)
		return -1;

	nh->nlmsg_type = RTM_DELLINK;
	nh->nlmsg_flags = 0;
	return nl_msg_send_and_ack(fd, &m);
}

int rtnl_link_rename(int fd, const char *old_name, const char *new_name)
{
	struct nl_msg m;
	struct nlmsghdr *nh;
	struct ifinfomsg *ifi;
	unsigned int ifindex;

	ifindex = if_nametoindex(old_name);
	if (ifindex == 0)
		return -1;

	nl_msg_init(&m);
	nh = nl_msg_put(&m, sizeof(*nh));
	ifi = nl_msg_put(&m, sizeof(*ifi));
	if (nh == NULL || ifi == NULL)
		return -1;
	ifi->ifi_family = AF_UNSPEC;
	ifi->ifi_index = (int)ifindex;

	if (nl_msg_put_attr_str(&m, IFLA_IFNAME, new_name) == NULL)
		return -1;

	nh->nlmsg_type = RTM_NEWLINK;
	nh->nlmsg_flags = 0;
	return nl_msg_send_and_ack(fd, &m);
}
