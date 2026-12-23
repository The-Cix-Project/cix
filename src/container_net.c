#include "internal.h"
#include "nl80211.h"
#include "rtnetlink.h"

#include <errno.h>
#include <fcntl.h>
#include <net/ethernet.h>
#include <net/if.h>
#include <netinet/in.h>
#include <netpacket/packet.h>
#include <sched.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

/*
 * #344: the interface-attach path's own step durations. See
 * include/container.h for the struct and for why the split is measured
 * rather than argued. A plain static is safe for the same reason
 * container_create_last_error_step()'s buffer is: one caller, one
 * thread, read immediately after the call it describes.
 */
static struct container_net_attach_ms g_attach_ms;

/*
 * CLOCK_MONOTONIC, because this measures an interval and a wall clock
 * can be stepped underneath it -- this platform sets the host clock
 * from NTP (daemon/src/ntp.c) and a container create is exactly the
 * kind of thing that can be in flight when it does. A failure returns
 * 0, which makes a step read as 0 ms rather than as a wild number.
 *
 * Deliberately the same name, type and body as stallwatch.c's own
 * monotonic_millis() (daemon/src/stallwatch.c:176). It is not shared
 * because it cannot be: this file is the runtime library and that one
 * is the daemon, and the library does not depend on the daemon -- which
 * is why container_create_last_error_step() exists rather than a direct
 * logstore_write(). Two copies of four lines in two layers beats a
 * dependency inversion, but they should at least read as one idea.
 */
static long long monotonic_millis(void)
{
	struct timespec ts;

	if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
		return 0;
	return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

const struct container_net_attach_ms *container_net_last_attach_ms(void)
{
	return &g_attach_ms;
}

int container_net_name_record_write(int fd, const char *name)
{
	char rec[CONTAINER_NET_NAME_RECORD];
	ssize_t n;

	if (strlen(name) >= sizeof(rec)) {
		errno = ENAMETOOLONG;
		return -1;
	}
	memset(rec, 0, sizeof(rec));
	memcpy(rec, name, strlen(name));
	/* Far below PIPE_BUF, so on a pipe the write is atomic: whole or
	 * not at all. */
	do {
		n = write(fd, rec, sizeof(rec));
	} while (n < 0 && errno == EINTR);
	if (n != (ssize_t)sizeof(rec)) {
		if (n >= 0)
			errno = EIO;
		return -1;
	}
	return 0;
}

int container_net_name_record_read(int fd, char out[CONTAINER_NET_NAME_RECORD])
{
	size_t got = 0;

	/* Exactly one record however the bytes arrive: never past it, so
	 * the next read starts at the next record. */
	while (got < CONTAINER_NET_NAME_RECORD) {
		ssize_t n = read(fd, out + got, CONTAINER_NET_NAME_RECORD - got);

		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0) {
			if (n == 0)
				errno = EPIPE; /* closed before a whole record */
			return -1;
		}
		got += (size_t)n;
	}
	out[CONTAINER_NET_NAME_RECORD - 1] = '\0';
	return 0;
}

/*
 * The one rule for a host-end veth name (ADR-0425): "vh" + the pidfd's
 * inode in hex + "-" + idx. The inode of a pidfd is unique for the life
 * of the boot, unlike a pid, so a leftover link of an earlier container
 * never holds a later one's name. A name over IFNAMSIZ-1 (15) characters
 * is refused with ENAMETOOLONG rather than truncated; test_container_net
 * gates that the longest index fits. That a pidfd's st_ino is per pid
 * structure rather than per pid number is pidfs behaviour (kernel 6.9 and
 * later, ADR-0425); the platform kernel is newer, but no test here can
 * make two pidfds of one pid number, so test_container_net checks only
 * that a leaked vh<pid>-<idx> link does not hold the new name.
 */
int container_veth_host_name_for(int pidfd, int idx, char *out, size_t out_size)
{
	struct stat st;
	int n;

	if (pidfd < 0) {
		errno = EBADF;
		return -1;
	}
	if (fstat(pidfd, &st) != 0)
		return -1;
	n = snprintf(out, out_size, "vh%lx-%d", (unsigned long)st.st_ino, idx);
	if (n < 0 || (size_t)n >= out_size || n > 15) {
		errno = ENAMETOOLONG;
		return -1;
	}
	return 0;
}

/*
 * #757: measured on the site box (2026-11-27), a create failed here with
 * only "Input/output error", after the kernel had made and moved the
 * veths of interfaces 0 to 4 and none for 5. Which call failed, for
 * which interface, was not recorded, so the cause could not be found.
 * Every failure now names them in step, and errno is that call's.
 */
int container_net_host_setup(const struct network_spec *nets, int net_count, pid_t child_pid,
                              int pidfd, int ready_pipe_write, char *step, size_t step_size)
{
	int fd;
	int idx;

	step[0] = '\0';
	fd = rtnl_open();
	if (fd < 0) {
		snprintf(step, step_size, "rtnl_open");
		return -1;
	}

	for (idx = 0; idx < net_count; idx++) {
		char veth_host[16];
		char veth_ctr[CONTAINER_NET_NAME_RECORD];
		const char *call = NULL;
		int saved;

		snprintf(veth_ctr, sizeof(veth_ctr), "vc%d-%d", (int)child_pid, idx);
		veth_host[0] = '\0';

		if (container_veth_host_name_for(pidfd, idx, veth_host, sizeof(veth_host)) != 0)
			call = "container_veth_host_name_for";
		else if (rtnl_veth_create(fd, veth_host, veth_ctr) != 0)
			call = "rtnl_veth_create";
		else if (rtnl_link_set_netns_pid(fd, veth_ctr, child_pid) != 0)
			call = "rtnl_link_set_netns_pid";
		else if (rtnl_link_set_master(fd, veth_host, nets[idx].bridge) != 0)
			call = "rtnl_link_set_master";
		else if (rtnl_link_set_up(fd, veth_host) != 0)
			call = "rtnl_link_set_up";
		else if (container_net_name_record_write(ready_pipe_write, veth_ctr) != 0)
			call = "the name record to the child";
		if (call != NULL) {
			saved = errno;
			snprintf(step, step_size, "interface %d of %d (%s, bridge %s): %s", idx, net_count,
			         veth_host, nets[idx].bridge != NULL ? nets[idx].bridge : "none", call);
			rtnl_close(fd);
			errno = saved;
			return -1;
		}
	}

	rtnl_close(fd);
	return 0;
}

/*
 * Loopback, for ANY container with its own network namespace -- whether
 * or not it has a single network attached (#224).
 *
 * A fresh netns starts with lo present but DOWN, so 127.0.0.1 is not
 * assignable. That is invisible until something binds it, and then it
 * fails as "Cannot assign requested address", which reads like a
 * configuration mistake rather than a missing interface.
 *
 * This used to live inside container_net_child_configure(), which
 * container.c calls only when net_count > 0. So a container with no
 * networks -- every package build sandbox, which is deliberately
 * isolated from the network -- had no working loopback either. Measured
 * on a real build container: uid 0, a writable data dir, fork and
 * waitpid all fine, and a bind to 127.0.0.1 refused. That one missing
 * interface is what stopped 67 daemon-linked tests from being runnable
 * in the build gate, since every one of them forks a cixd and talks to
 * it over loopback.
 *
 * Loopback is not network access: it reaches nothing outside the
 * namespace, so a build sandbox stays as isolated from the network as
 * it was. What changes is that it stops being isolated from ITSELF,
 * which no real Linux system is and no software expects to be.
 */
int container_net_child_loopback_up(void)
{
	int fd = rtnl_open();

	if (fd < 0)
		return -1;
	if (rtnl_link_set_up(fd, "lo") != 0) {
		rtnl_close(fd);
		return -1;
	}
	rtnl_close(fd);
	return 0;
}

/*
 * #827: the host ends of a container that has exited. The kernel removes
 * a veth when its namespace is freed, and a TCP socket with unsent data
 * keeps the namespace for up to a couple of minutes after its process has
 * gone: a port was measured 137 s behind its container, holding the
 * address its replacement had already taken. Deleting the host end takes
 * the container's end with it, whatever still holds the namespace.
 *
 * One already gone is the ordinary case and not an error. Returns how
 * many could not be removed, with errno from the last.
 */
int container_net_remove_ports(const char *const *veth_hosts, int count)
{
	int fd, i, failed = 0, last = 0;

	if (count <= 0)
		return 0;
	fd = rtnl_open();
	if (fd < 0)
		return count;
	for (i = 0; i < count; i++) {
		if (veth_hosts[i][0] == '\0' || rtnl_link_delete(fd, veth_hosts[i]) == 0 ||
		    errno == ENODEV)
			continue;
		last = errno;
		failed++;
	}
	rtnl_close(fd);
	errno = last;
	return failed;
}

/*
 * #827: tells everyone on ifname's network that ip_be is at this
 * interface now. A container that comes back has a new MAC, and a
 * neighbour that is not told goes on sending to the old one until its own
 * entry expires.
 *
 * The kernel can do this by itself (arp_notify), and it was measured not
 * to arrive: it sends in the instant the interface is set up, before the
 * bridge forwards for the port. So this waits for the link to be running,
 * which the kernel settles for both ends of a veth together. A caller says
 * it twice, ANNOUNCE_GAP_MS apart, as RFC 5227 has it, since nothing
 * answers: one gap for all of a container's networks, because its create
 * waits for it.
 *
 * Called in the interface's namespace, after it is up. Never a reason to
 * fail a container: without it the neighbour's own expiry does the job.
 */
#define ANNOUNCE_WAIT_MS 200
#define ANNOUNCE_GAP_MS 10

struct arp_announcement {
	unsigned char hw_type[2], proto_type[2], hw_len, proto_len, op[2];
	unsigned char from_mac[6], from_ip[4], to_mac[6], to_ip[4];
};

static void announce_address(const char *ifname, uint32_t ip_be)
{
	struct arp_announcement a = { { 0, 1 }, { 8, 0 }, 6, 4, { 0, 1 }, { 0 }, { 0 }, { 0 }, { 0 } };
	struct sockaddr_ll to;
	struct ifreq ifr;
	int fd, i;

	fd = socket(AF_PACKET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	if (fd < 0)
		goto failed;
	memset(&to, 0, sizeof(to));
	to.sll_family = AF_PACKET;
	to.sll_protocol = htons(ETH_P_ARP);
	to.sll_halen = 6;
	memset(to.sll_addr, 0xff, 6);
	memset(&ifr, 0, sizeof(ifr));
	snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "%s", ifname);
	if (ioctl(fd, SIOCGIFINDEX, &ifr) != 0)
		goto failed;
	to.sll_ifindex = ifr.ifr_ifindex;
	if (ioctl(fd, SIOCGIFHWADDR, &ifr) != 0)
		goto failed;
	memcpy(a.from_mac, ifr.ifr_hwaddr.sa_data, 6);
	memcpy(a.from_ip, &ip_be, 4);
	memcpy(a.to_ip, &ip_be, 4);
	for (i = 0; i < ANNOUNCE_WAIT_MS; i++) {
		if (ioctl(fd, SIOCGIFFLAGS, &ifr) != 0)
			goto failed;
		if (ifr.ifr_flags & IFF_RUNNING)
			break;
		usleep(1000);
	}
	if (sendto(fd, &a, sizeof(a), 0, (struct sockaddr *)&to, sizeof(to)) != (ssize_t)sizeof(a))
		goto failed;
	close(fd);
	return;
failed:
	fprintf(stderr, "%s: its address could not be announced: %s (#827)\n", ifname,
	        strerror(errno));
	if (fd >= 0)
		close(fd);
}

int container_net_child_configure(const struct network_spec *nets, int net_count,
                                   int ready_pipe_read)
{
	int fd;
	int idx;

	fd = rtnl_open();
	if (fd < 0)
		return -1;

	for (idx = 0; idx < net_count; idx++) {
		char veth_ctr[CONTAINER_NET_NAME_RECORD];
		char ifname[16];

		if (container_net_name_record_read(ready_pipe_read, veth_ctr) != 0) {
			rtnl_close(fd);
			return -1;
		}
		/* ADR-0259: the operator's chosen name when there is one, and
		 * the positional eth<idx> when there is not. */
		if (nets[idx].ifname[0] != '\0')
			snprintf(ifname, sizeof(ifname), "%s", nets[idx].ifname);
		else
			snprintf(ifname, sizeof(ifname), "eth%d", idx);

		if (rtnl_link_rename(fd, veth_ctr, ifname) != 0) {
			rtnl_close(fd);
			return -1;
		}

		if (nets[idx].container_bridge[0] != '\0') {
			/*
			 * This attachment is a PORT of a bridge inside the
			 * container (#30, ADR-0264), not an addressed interface.
			 *
			 * EEXIST is success, not tolerance for its own sake: the
			 * netns is fresh, so the only way the bridge already
			 * exists is that an earlier attachment in this same loop
			 * named it, which is exactly the "several ports, one
			 * bridge" case this supports. Any other errno is a real
			 * failure and still fails the container.
			 *
			 * The address goes on the bridge, never on the port -- a
			 * bridge port with an address of its own does not receive
			 * on it. Zero means no address at all, which is a pure
			 * port and the ordinary case for an access point's own
			 * wireless-side attachment.
			 */
			const char *br = nets[idx].container_bridge;

			if (rtnl_bridge_create(fd, br) != 0 && errno != EEXIST) {
				rtnl_close(fd);
				return -1;
			}
			if (rtnl_link_set_master(fd, ifname, br) != 0 ||
			    rtnl_link_set_up(fd, ifname) != 0) {
				rtnl_close(fd);
				return -1;
			}
			if (nets[idx].container_ip_be != 0 &&
			    rtnl_addr_add_ipv4(fd, br, nets[idx].container_ip_be,
			                        nets[idx].prefix_len) != 0) {
				rtnl_close(fd);
				return -1;
			}
			if (rtnl_link_set_up(fd, br) != 0) {
				rtnl_close(fd);
				return -1;
			}
			continue;
		}

		if (rtnl_addr_add_ipv4(fd, ifname, nets[idx].container_ip_be, nets[idx].prefix_len) != 0 ||
		    rtnl_link_set_up(fd, ifname) != 0) {
			rtnl_close(fd);
			return -1;
		}
	}

	{
		int round;

		for (round = 0; round < 2; round++) {
			if (round > 0 && net_count > 0)
				usleep(ANNOUNCE_GAP_MS * 1000);
			for (idx = 0; idx < net_count; idx++) {
				char ifname[16];

				if (nets[idx].container_ip_be == 0)
					continue;
				if (nets[idx].container_bridge[0] != '\0')
					snprintf(ifname, sizeof(ifname), "%s", nets[idx].container_bridge);
				else if (nets[idx].ifname[0] != '\0')
					snprintf(ifname, sizeof(ifname), "%s", nets[idx].ifname);
				else
					snprintf(ifname, sizeof(ifname), "eth%d", idx);
				announce_address(ifname, nets[idx].container_ip_be);
			}
		}
	}

	/* nets[0] is "primary": the only attachment that could get a
	 * default route, and only when its network actually has a
	 * host-owned address to route through -- a container on a pure-L2
	 * network gets no default route at all, same as a real host
	 * plugged into a real switch with no DHCP (its image/operator owns
	 * routing entirely, e.g. via an explicit --route=0.0.0.0/0:VIA).
	 * Any other attachment already has its own subnet's connected
	 * route, installed automatically by the address assignment above,
	 * regardless of whether that network has its own address either. */
	if (net_count > 0 && nets[0].has_address &&
	    rtnl_route_add_default_ipv4(fd, nets[0].address_ip_be) != 0) {
		rtnl_close(fd);
		return -1;
	}

	rtnl_close(fd);
	return 0;
}

int container_net_host_attach_interfaces(const struct container_interface *interfaces,
                                          int interface_count, pid_t child_pid, int *out_netns_fd,
                                          pid_t *out_helper_pid, int *out_split_fd)
{
	char ns_path[64];
	int fd;
	int i;
	pid_t helper;
	long long t_fn;
	long long t0;
	int split_report[2] = { -1, -1 };

	memset(&g_attach_ms, 0, sizeof(g_attach_ms));
	*out_netns_fd = -1;
	*out_helper_pid = 0;
	*out_split_fd = -1;
	if (interface_count == 0)
		return 0;
	t_fn = monotonic_millis();

	snprintf(ns_path, sizeof(ns_path), "/proc/%d/ns/net", (int)child_pid);
	*out_netns_fd = open(ns_path, O_RDONLY);
	if (*out_netns_fd < 0)
		return -1;

	fd = rtnl_open();
	if (fd < 0) {
		close(*out_netns_fd);
		*out_netns_fd = -1;
		return -1;
	}

	for (i = 0; i < interface_count; i++) {
		/*
		 * A radio does not move the way a netdev does (#341).
		 *
		 * rtnl_link_set_netns_pid() on a wireless interface returns
		 * EINVAL: the netdev belongs to a wiphy, one wiphy can own
		 * several netdevs, and the kernel refuses to let one of them
		 * leave alone. NL80211_CMD_SET_WIPHY_NETNS moves the whole PHY
		 * instead, which is what an access point needs -- hostapd
		 * drives the radio, so the radio has to be where hostapd is.
		 *
		 * Everything on that wiphy goes with it and the host loses the
		 * radio until this container is deleted. That is the kernel's
		 * model, not a choice made here.
		 */
		int wireless;
		int renamed;
		int rc;

		t0 = monotonic_millis();
		wireless = nl80211_is_wireless(interfaces[i].host);
		g_attach_ms.classify += monotonic_millis() - t0;

		/*
		 * A wiphy will not move while its interfaces are up. nl80211.h
		 * says so in as many words -- "all devices associated with
		 * this wiphy must be down and will follow" -- and skipping it
		 * is why the move failed with a kernel errno that named no
		 * cause anyone could act on.
		 *
		 * Down first, then move. The interface comes back up inside
		 * the container by the helper below, which this path already
		 * did for the rtnetlink case: the kernel downs a link as part
		 * of moving it either way, so "up" always belonged after the
		 * move rather than before it.
		 *
		 * An ordinary netdev used to be left as it was, because
		 * nothing here needed it down. A rename does (ADR-0345): the
		 * kernel refuses to rename an up link with EBUSY. So a named
		 * one is downed too -- which changes nothing it would keep,
		 * since the move itself downs it.
		 */
		/*
		 * errno is carried across the measurement deliberately.
		 * container_set_last_error_step() below renders strerror(errno),
		 * and clock_gettime() is permitted to set errno even when it
		 * succeeds -- so timing a failing call without saving it first
		 * is how a step gets reported with the wrong cause, which this
		 * file already guards against around the move below.
		 */
		renamed = strcmp(interfaces[i].host, interfaces[i].ifname) != 0;
		if (wireless || renamed) {
			int down_rc;
			int down_errno;

			t0 = monotonic_millis();
			down_rc = rtnl_link_set_down(fd, interfaces[i].host);
			down_errno = errno;
			g_attach_ms.down += monotonic_millis() - t0;
			errno = down_errno;

			if (down_rc != 0) {
				char step[128];

				snprintf(step, sizeof(step),
				         "container_create: %s \"%s\": could not be brought down before "
				         "the %s",
				         wireless ? "radio" : "interface", interfaces[i].host,
				         wireless ? "phy move" : "rename");
				container_set_last_error_step(step);
				rtnl_close(fd);
				close(*out_netns_fd);
				*out_netns_fd = -1;
				return -1;
			}
		}

		/*
		 * ADR-0345: renamed here, on the host, before the move, so it
		 * arrives in the container already named. The bring-up below is
		 * not waited for and the container may already be running, so a
		 * rename inside could lose a race with whatever looks for the
		 * name. Both moves keep a name that is free in the target. A
		 * host interface already called ifname is EEXIST, named here.
		 */
		if (renamed && rtnl_link_rename(fd, interfaces[i].host, interfaces[i].ifname) != 0) {
			char step[128];
			int e = errno;

			snprintf(step, sizeof(step), "container_create: interface \"%s\": rename to \"%s\"",
			         interfaces[i].host, interfaces[i].ifname);
			container_set_last_error_step(step);
			rtnl_close(fd);
			close(*out_netns_fd);
			*out_netns_fd = -1;
			errno = e;
			return -1;
		}

		t0 = monotonic_millis();
		rc = wireless ? nl80211_move_phy_to_netns_fd(interfaces[i].ifname, *out_netns_fd)
		              : rtnl_link_set_netns_pid(fd, interfaces[i].ifname, child_pid);
		{
			/* Same reasoning as the down step above: the move's own
			 * errno is the whole diagnosis below, so the measurement
			 * is not allowed to stand between it and its reader. */
			int move_errno = errno;

			g_attach_ms.move += monotonic_millis() - t0;
			errno = move_errno;
		}

		if (rc != 0) {
			char step[128];

			/*
			 * Name the mechanism AND the interface. "attach
			 * interfaces failed" plus an errno leaves an operator
			 * guessing which of two netlink families refused and
			 * which of several interfaces it was about -- and the two
			 * families fail for entirely different reasons, so the
			 * distinction is the first thing worth knowing.
			 */
			snprintf(step, sizeof(step), "container_create: %s \"%s\": %s netns move",
			         wireless ? "radio" : "interface", interfaces[i].ifname,
			         wireless ? "nl80211 phy" : "rtnetlink");
			container_set_last_error_step(step);
			/* Preserve the errno of the move itself: rtnl_close() and
			 * close() below can both overwrite it, and which of the two
			 * mechanisms refused is the whole diagnosis. */
			int e = errno;

			/* It never left: give it its host name back. */
			if (renamed)
				(void)rtnl_link_rename(fd, interfaces[i].ifname, interfaces[i].host);
			rtnl_close(fd);
			close(*out_netns_fd);
			*out_netns_fd = -1;
			errno = e;
			return -1;
		}
	}
	rtnl_close(fd);

	/*
	 * The kernel administratively downs a link as part of moving it to
	 * a new netns (dev_change_net_namespace()) -- confirmed directly,
	 * not assumed -- so "up" has to happen AFTER the move, from inside
	 * the netns it just landed in, not before. A forked, short-lived
	 * helper does the same setns()-then-fresh-socket dance
	 * container_net_teardown_interfaces() uses for the reverse move,
	 * for the same reason: a netlink socket can only address
	 * interfaces visible in its own netns.
	 */
	/*
	 * #344: the helper reports its OWN split back up a pipe, because the
	 * parent cannot see inside it and the whole point of this
	 * measurement is to stop inferring.
	 *
	 * The parent's bring_up number is 1613 ms of which fork() and
	 * setns() "are obviously microseconds" -- which is an inference, and
	 * the one that decides the fix. If rtnl_link_set_up() owns it, the
	 * cost is a driver bringing a USB device up and can only be moved
	 * off the reactor. If setns() or the fork owns any of it, that is a
	 * different problem with a different answer. Measured, then.
	 *
	 * A failed pipe() is not fatal: the helper still does its job and
	 * the split simply reads as zeros, which is the correct degradation
	 * for a diagnostic. Nothing branches on these numbers.
	 */
	if (pipe(split_report) != 0) {
		split_report[0] = -1;
		split_report[1] = -1;
	}

	t0 = monotonic_millis();
	helper = fork();
	if (helper < 0) {
		if (split_report[0] >= 0) {
			close(split_report[0]);
			close(split_report[1]);
		}
		close(*out_netns_fd);
		*out_netns_fd = -1;
		return -1;
	}
	if (helper == 0) {
		int hfd;
		struct container_net_helper_split split;
		long long h0;

		if (split_report[0] >= 0)
			close(split_report[0]);
		memset(&split, 0, sizeof(split));

		/*
		 * Exit with the REAL errno of whatever failed, clamped into an
		 * exit status. The parent cannot see this child's errno any
		 * other way, and it used to _exit(1) for all three failures --
		 * so the parent returned -1 with whatever errno happened to be
		 * lying around from earlier in container_create(), typically a
		 * long-ignored EEXIST from a mkdir. That reported "File exists"
		 * for a failure that had nothing to do with a file, and cost a
		 * full deploy cycle to see through.
		 */
		h0 = monotonic_millis();
		if (setns(*out_netns_fd, CLONE_NEWNET) != 0)
			_exit(errno > 0 && errno < 256 ? errno : EIO);
		split.setns = monotonic_millis() - h0;
		h0 = monotonic_millis();
		hfd = rtnl_open();
		if (hfd < 0)
			_exit(errno > 0 && errno < 256 ? errno : EIO);
		split.rtnl_open = monotonic_millis() - h0;
		for (i = 0; i < interface_count; i++) {
			h0 = monotonic_millis();
			if (rtnl_link_set_up(hfd, interfaces[i].ifname) != 0) {
				int e = errno;

				rtnl_close(hfd);
				_exit(e > 0 && e < 256 ? e : EIO);
			}
			split.set_up += monotonic_millis() - h0;
		}
		rtnl_close(hfd);
		/*
		 * Best-effort, and deliberately after every real step: a
		 * diagnostic must never be the reason a container fails to
		 * come up. A short write or a closed reader changes nothing.
		 */
		if (split_report[1] >= 0) {
			(void)write(split_report[1], &split, sizeof(split));
			close(split_report[1]);
		}
		_exit(0);
	}
	/*
	 * Measured around the whole fork/setns/up/waitpid sequence rather
	 * than around the waitpid alone, because what the reactor pays is
	 * the wall time it spends not serving anything else -- and this
	 * blocking wait is the shape ADR-0247 exists to forbid and #399
	 * already cost 366 seconds of frozen control plane once.
	 */
	/*
	 * The write end goes first, unconditionally: this process must not
	 * keep a writer alive on a pipe somebody else will read to EOF.
	 * The read itself is the CALLER's now -- see below.
	 */
	if (split_report[1] >= 0) {
		close(split_report[1]);
		split_report[1] = -1;
	}

	/*
	 * ADR-0335 step 2: neither the wait nor the read happens here.
	 *
	 * The helper's whole cost is one rtnl_link_set_up() -- 1658 ms of a
	 * 1676 ms attach on a radio, measured -- and it writes its split
	 * only after that call returns. So waiting for the pid and reading
	 * the pipe are the same 1.66 s, and doing either here spends it on
	 * the daemon's single-threaded reactor, which is precisely what
	 * this change removes.
	 *
	 * Both come back to the caller instead. g_attach_ms keeps the
	 * steps measured BEFORE the fork -- classify, down, move -- and the
	 * helper's own three stay zero here; whoever reaps the pid fills
	 * them in from the fd if it wants them. bring_up and total are
	 * likewise not this function's to report any more: it no longer
	 * knows when the bring-up ended.
	 *
	 * A failure inside the helper is therefore no longer this create's
	 * failure. It cannot be: the create has already returned by the
	 * time the helper exits. The reaper reports it.
	 */
	/*
	 * What this used to do here, recorded because the contract changed
	 * rather than merely moved: it waited, and a non-zero helper exit
	 * failed the create with
	 * "bringing moved interfaces up inside the container netns" and the
	 * child's own errno. It cannot any more -- the create has returned
	 * by the time the helper exits -- so reporting that failure is the
	 * reaper's job, and a reaper that drops it loses the only signal
	 * that a container's interface never came up.
	 */
	*out_helper_pid = helper;
	*out_split_fd = split_report[0];
	split_report[0] = -1;
	g_attach_ms.total = monotonic_millis() - t_fn;
	return 0;
}

int container_net_teardown_interfaces(const struct container_interface *interfaces,
                                       int interface_count, int netns_fd)
{
	pid_t pid;
	int status;
	int rc;
	int i;

	if (interface_count == 0)
		return 0;

	pid = fork();
	if (pid < 0) {
		close(netns_fd);
		return -1;
	}
	if (pid == 0) {
		/* Throwaway helper: setns() is whole-process, so this whole
		 * dance is isolated here rather than risking the long-lived
		 * daemon's own netns. root_fd must be opened BEFORE setns()
		 * moves this process itself into the container's netns. */
		int root_fd = open("/proc/self/ns/net", O_RDONLY);
		int fd;
		int hrc = 0;

		if (root_fd < 0 || setns(netns_fd, CLONE_NEWNET) != 0)
			_exit(1);

		/* Created only now, while genuinely inside the container's
		 * netns -- a netlink socket is scoped to whatever netns was
		 * current at its own creation, same rule rtnetlink.h documents
		 * for every other caller. */
		fd = rtnl_open();
		if (fd < 0)
			_exit(1);

		for (i = 0; i < interface_count; i++) {
			/*
			 * Same split as the inbound move: a wiphy goes back by
			 * nl80211, everything else by rtnetlink, each by the name
			 * it has in here. The classifier asks nl80211 over a socket
			 * opened in this netns (wiphy_for()), which is why it
			 * answers about this namespace -- sysfs would not: it
			 * answers from the mount namespace, which setns() did not
			 * change, and that is how #345 stranded a radio.
			 */
			const char *name = interfaces[i].ifname;
			int one = nl80211_is_wireless(name) ? nl80211_move_phy_to_netns_fd(name, root_fd)
			                                    : rtnl_link_set_netns_fd(fd, name, root_fd);

			if (one != 0)
				hrc = 1;
		}

		_exit(hrc);
	}

	/* Our own copy of netns_fd is no longer needed -- the helper
	 * duplicated it across fork() and holds its own reference for as
	 * long as it needs one. */
	close(netns_fd);
	if (waitpid(pid, &status, 0) != pid)
		return -1;
	rc = (WIFEXITED(status) && WEXITSTATUS(status) == 0) ? 0 : -1;

	/*
	 * ADR-0345: back on the host, each renamed interface takes its host
	 * name again, here, where that name is free -- it left with the
	 * interface. The move downed it, so the rename is allowed. One that
	 * did not come back fails here as well, and the result says so.
	 */
	{
		int fd = rtnl_open();

		if (fd < 0)
			return -1;
		for (i = 0; i < interface_count; i++) {
			if (strcmp(interfaces[i].host, interfaces[i].ifname) != 0 &&
			    rtnl_link_rename(fd, interfaces[i].ifname, interfaces[i].host) != 0)
				rc = -1;
		}
		rtnl_close(fd);
	}
	return rc;
}

/*
 * ADR-0156/task #861: attaches a network to an ALREADY-RUNNING
 * container (not at clone3()-time -- container_net_host_setup()/
 * container_net_child_configure() above are that path's own pair,
 * cooperating via a ready_pipe the child reads before its own
 * execve()). No such cooperating child exists here, so the daemon
 * does every step itself: create the veth pair, move its container
 * side into child_pid's own netns, attach the host side to the
 * bridge and bring it up (exactly container_net_host_setup()'s own
 * sequence) -- then, since renaming/addressing/bringing up the
 * container-side end can only be done from inside the netns it now
 * lives in, a short-lived forked helper setns()s in and does that
 * part, mirroring container_net_host_attach_interfaces()'s own
 * identical dance for physical interfaces.
 */
int container_net_attach_running(const char *bridge, uint32_t container_ip_be, int prefix_len,
                                  pid_t child_pid, const char *veth_host, const char *veth_ctr,
                                  const char *ifname)
{
	int fd;
	int netns_fd;
	char ns_path[64];
	pid_t helper;
	int status;

	fd = rtnl_open();
	if (fd < 0)
		return -1;

	if (rtnl_veth_create(fd, veth_host, veth_ctr) != 0 ||
	    rtnl_link_set_netns_pid(fd, veth_ctr, child_pid) != 0 ||
	    rtnl_link_set_master(fd, veth_host, bridge) != 0 || rtnl_link_set_up(fd, veth_host) != 0) {
		rtnl_close(fd);
		return -1;
	}
	rtnl_close(fd);

	snprintf(ns_path, sizeof(ns_path), "/proc/%d/ns/net", (int)child_pid);
	netns_fd = open(ns_path, O_RDONLY);
	if (netns_fd < 0)
		return -1;

	helper = fork();
	if (helper < 0) {
		close(netns_fd);
		return -1;
	}
	if (helper == 0) {
		int hfd;

		if (setns(netns_fd, CLONE_NEWNET) != 0)
			_exit(1);
		hfd = rtnl_open();
		if (hfd < 0)
			_exit(1);
		if (rtnl_link_rename(hfd, veth_ctr, ifname) != 0) {
			rtnl_close(hfd);
			_exit(1);
		}
		if (rtnl_addr_add_ipv4(hfd, ifname, container_ip_be, prefix_len) != 0 ||
		    rtnl_link_set_up(hfd, ifname) != 0) {
			rtnl_close(hfd);
			_exit(1);
		}
		announce_address(ifname, container_ip_be);
		usleep(ANNOUNCE_GAP_MS * 1000);
		announce_address(ifname, container_ip_be);
		rtnl_close(hfd);
		_exit(0);
	}
	close(netns_fd);
	if (waitpid(helper, &status, 0) != helper || !WIFEXITED(status) || WEXITSTATUS(status) != 0)
		return -1;
	return 0;
}

/*
 * The reverse of the above -- deliberately simple: veth_host is
 * always the HOST-side end of the pair, still living in the daemon's
 * own default netns, so no setns() dance is needed at all here.
 * Deleting either end of a veth pair deletes both (confirmed kernel
 * behavior, already relied on implicitly everywhere a container's own
 * netns teardown already frees its create-time veths) -- so this one
 * rtnl_link_delete() also removes the container-side end from inside
 * the still-running container's own netns, with no need to enter it.
 */
int container_net_detach_running(const char *veth_host)
{
	int fd;
	int rc;

	fd = rtnl_open();
	if (fd < 0)
		return -1;
	rc = rtnl_link_delete(fd, veth_host);
	rtnl_close(fd);
	return rc;
}

int container_net_install_routes(const struct route_spec *routes, int route_count)
{
	int fd;
	int i;

	if (route_count == 0)
		return 0;

	fd = rtnl_open();
	if (fd < 0)
		return -1;

	for (i = 0; i < route_count; i++) {
		if (rtnl_route_add_ipv4(fd, routes[i].dest_be, routes[i].dest_prefix_len,
		                         routes[i].gateway_be) != 0) {
			rtnl_close(fd);
			return -1;
		}
	}

	rtnl_close(fd);
	return 0;
}

int container_net_enable_ip_forward(void)
{
	int fd;
	static const char one[] = "1\n";

	fd = open("/proc/sys/net/ipv4/ip_forward", O_WRONLY);
	if (fd < 0)
		return -1;
	if (write(fd, one, sizeof(one) - 1) != (ssize_t)(sizeof(one) - 1)) {
		close(fd);
		return -1;
	}
	close(fd);
	return 0;
}

int container_net_apply_sysctl(const char *key, const char *value)
{
	char path[16 + CONTAINER_SYSCTL_KEY_MAX];
	char *p;
	int fd;
	size_t len;

	if (snprintf(path, sizeof(path), "/proc/sys/%s", key) >= (int)sizeof(path))
		return -1;
	for (p = path; *p != '\0'; p++) {
		if (*p == '.')
			*p = '/';
	}

	fd = open(path, O_WRONLY);
	if (fd < 0)
		return -1;
	len = strlen(value);
	if (write(fd, value, len) != (ssize_t)len) {
		close(fd);
		return -1;
	}
	close(fd);
	return 0;
}

int container_net_apply_sysctls_running(pid_t child_pid, const struct container_sysctl *sysctls,
                                        int count, int *failed_index, int *failed_errno)
{
	char ns_path[64];
	int netns_fd;
	int report[2];
	int result[2] = { -1, 0 }; /* failed index, errno */
	pid_t helper;
	int status;
	ssize_t got;

	*failed_index = -1;
	*failed_errno = 0;
	if (count <= 0)
		return 0;
	snprintf(ns_path, sizeof(ns_path), "/proc/%d/ns/net", (int)child_pid);
	netns_fd = open(ns_path, O_RDONLY | O_CLOEXEC);
	if (netns_fd < 0) {
		*failed_errno = errno;
		return -1;
	}
	/*
	 * Refuse a netns that is the daemon's own. Every container is
	 * created with CLONE_NEWNET today, so this should never fire -- and
	 * that is why it is here: if a container ever shared the host's
	 * netns, a "container" sysctl write would silently become a HOST
	 * one, the exact escape ADR-0030's net.*-only rule exists to rule
	 * out. EPERM names it as a refusal rather than a failure.
	 */
	{
		struct stat ours, theirs;

		if (stat("/proc/self/ns/net", &ours) != 0 || fstat(netns_fd, &theirs) != 0 ||
		    (ours.st_dev == theirs.st_dev && ours.st_ino == theirs.st_ino)) {
			*failed_errno = EPERM;
			close(netns_fd);
			return -1;
		}
	}
	if (pipe2(report, O_CLOEXEC) != 0) {
		*failed_errno = errno;
		close(netns_fd);
		return -1;
	}
	helper = fork();
	if (helper < 0) {
		*failed_errno = errno;
		close(netns_fd);
		close(report[0]);
		close(report[1]);
		return -1;
	}
	if (helper == 0) {
		int i;

		close(report[0]);
		if (setns(netns_fd, CLONE_NEWNET) != 0) {
			result[1] = errno;
			(void)write(report[1], result, sizeof(result));
			_exit(1);
		}
		for (i = 0; i < count; i++) {
			if (container_net_apply_sysctl(sysctls[i].key, sysctls[i].value) != 0) {
				result[0] = i;
				result[1] = errno;
				(void)write(report[1], result, sizeof(result));
				_exit(1);
			}
		}
		_exit(0);
	}
	close(netns_fd);
	close(report[1]);
	/*
	 * Bounded: the helper opens and writes at most CONTAINER_MAX_SYSCTLS
	 * files under /proc/sys/net and exits. It makes no network call and
	 * waits on no other process -- the same shape as the other netns
	 * helpers in this file, and in test_blocking_waits' budget on that
	 * argument (#447).
	 */
	got = read(report[0], result, sizeof(result));
	close(report[0]);
	if (waitpid(helper, &status, 0) != helper || !WIFEXITED(status) ||
	    WEXITSTATUS(status) != 0) {
		if (got == (ssize_t)sizeof(result)) {
			*failed_index = result[0];
			*failed_errno = result[1];
		}
		return -1;
	}
	return 0;
}
