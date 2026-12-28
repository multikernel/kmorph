#include <arpa/inet.h>
#include <net/if.h>

#include "test.h"
#include "kmorph/netsnap.h"

static const char snapshot[] =
	"link 0000:01:00.0 enp1s0 52:54:00:12:34:56 1500\n"
	"addr 0000:01:00.0 192.168.122.59/24 192.168.122.255 1000003600 1000001800\n"
	"addr 0000:01:00.0 fd00::59/64 - forever forever\n"
	"route 0000:01:00.0 0.0.0.0/0 192.168.122.1 100 16 0\n"
	"route 0000:01:00.0 10.1.0.0/16 - 0 4 253\n"
	"link 0000:02:00.0 enp2s0 52:54:00:ab:cd:ef 9000\n";

static void a_snapshot_survives_formatting(void)
{
	static struct netsnap s;
	char buf[1024];

	CHECK_EQ(netsnap_parse(snapshot, &s), 0);
	CHECK_EQ(s.count, 2);
	CHECK_STREQ(s.links[0].name, "enp1s0");
	CHECK_EQ(s.links[0].mac[5], 0x56);
	CHECK_EQ(s.links[0].naddrs, 2);
	CHECK_EQ(s.links[0].addrs[1].family, AF_INET6);
	CHECK(!s.links[0].addrs[1].has_brd);
	CHECK_EQ(s.links[0].addrs[0].valid_until, 1000003600);
	CHECK_EQ(s.links[0].addrs[1].preferred_until, 0);
	CHECK_EQ(s.links[0].nroutes, 2);
	CHECK(s.links[0].routes[0].has_gw);
	CHECK_EQ(s.links[0].routes[0].metric, 100);
	CHECK_EQ(s.links[0].routes[1].scope, 253);
	CHECK_EQ(s.links[1].mtu, 9000);
	CHECK_EQ(netsnap_format(&s, buf, sizeof(buf)), (int)strlen(snapshot));
	CHECK_STREQ(buf, snapshot);
}

static void malformed_lines_are_refused(void)
{
	static struct netsnap s;

	CHECK(netsnap_parse("addr 0000:01:00.0 10.0.0.1/24 - forever forever\n", &s) < 0);
	CHECK(netsnap_parse("link 0000:01:00.0 eth0 52:54:00:12:34:56 1500\n"
			    "addr 0000:01:00.0 10.0.0.1/24 -\n", &s) < 0);
	CHECK(netsnap_parse("link 0000:01:00.0 eth0 52:54:00:12:34:56 1500\n"
			    "addr 0000:01:00.0 10.0.0.1/24 - soon forever\n", &s) < 0);
	CHECK(netsnap_parse("link 0000:01:00.0 eth0 52:54:00:12:34 1500\n", &s) < 0);
	CHECK(netsnap_parse("link 0000:01:00.0 eth0 52:54:00:12:34:56 1500\n"
			    "addr 0000:01:00.0 10.0.0.1/33 - forever forever\n", &s) < 0);
	CHECK(netsnap_parse("link 0000:01:00.0 eth0 52:54:00:12:34:56 1500\n"
			    "route 0000:01:00.0 0.0.0.0/0 fd00::1 0 4 0\n", &s) < 0);
	CHECK(netsnap_parse("bogus 0000:01:00.0\n", &s) < 0);
}

static char trace[2048];
static int missing_pci;
static time_t clock_now = 1000000000;

static unsigned int find_waits[8], finds;

static int fake_find(const char *pci, unsigned int wait_ms, char *name, size_t len, int *ifindex)
{
	if (finds < 8)
		find_waits[finds++] = wait_ms;
	if (missing_pci && !strcmp(pci, "0000:02:00.0"))
		return -ETIMEDOUT;
	snprintf(name, len, "eth%c", pci[6]);
	*ifindex = 7;
	return 0;
}

static int fake_talk(void *ctx, struct rtnl_req *r)
{
	char line[128];
	const struct rtattr *a;

	(void)ctx;
	switch (r->hdr.nlmsg_type) {
	case RTM_NEWLINK: {
		const struct ifinfomsg *ifi = rtnl_body(&r->hdr);

		a = rtnl_attr(&r->hdr, sizeof(*ifi), IFLA_IFNAME);
		snprintf(line, sizeof(line), "link %d%s%s%s;", ifi->ifi_index,
			 ifi->ifi_flags & IFF_UP ? " up" : "",
			 a ? " name " : "", a ? (const char *)rtnl_attr_data(a) : "");
		break;
	}
	case RTM_NEWADDR: {
		const struct ifaddrmsg *ifa = rtnl_body(&r->hdr);
		char ip[INET6_ADDRSTRLEN];

		struct ifa_cacheinfo ci;

		a = rtnl_attr(&r->hdr, sizeof(*ifa), IFA_LOCAL);
		inet_ntop(ifa->ifa_family, rtnl_attr_data(a), ip, sizeof(ip));
		memcpy(&ci, rtnl_attr_data(rtnl_attr(&r->hdr, sizeof(*ifa), IFA_CACHEINFO)),
		       sizeof(ci));
		snprintf(line, sizeof(line), "addr %s/%u%s %d/%d;", ip, ifa->ifa_prefixlen,
			 ifa->ifa_flags & IFA_F_NODAD ? " nodad" : "",
			 (int)ci.ifa_valid, (int)ci.ifa_prefered);
		break;
	}
	case RTM_NEWROUTE: {
		const struct rtmsg *rt = rtnl_body(&r->hdr);

		a = rtnl_attr(&r->hdr, sizeof(*rt), RTA_GATEWAY);
		snprintf(line, sizeof(line), "route /%u%s;", rt->rtm_dst_len, a ? " via" : "");
		break;
	}
	default:
		snprintf(line, sizeof(line), "?;");
	}
	strncat(trace, line, sizeof(trace) - strlen(trace) - 1);
	return 0;
}

static time_t fake_now(void)
{
	return clock_now;
}

static const struct netsnap_env env = { fake_find, fake_talk, fake_now, NULL };

static void each_link_is_named_raised_addressed_and_routed(void)
{
	static struct netsnap s;

	CHECK_EQ(netsnap_parse(snapshot, &s), 0);
	trace[0] = '\0';
	missing_pci = 0;
	clock_now = 1000000000;
	CHECK_EQ(netsnap_apply(&env, &s, NULL, NULL), 2);
	CHECK_STREQ(trace,
		    "link 7 name enp1s0;link 7 up;"
		    "addr 192.168.122.59/24 nodad 3600/1800;addr fd00::59/64 nodad -1/-1;"
		    "route /16;route /0 via;"
		    "link 7 name enp2s0;link 7 up;");
}

static void a_nic_that_never_appears_is_skipped(void)
{
	static struct netsnap s;
	bool restored[NETSNAP_MAX_LINKS];

	CHECK_EQ(netsnap_parse(snapshot, &s), 0);
	trace[0] = '\0';
	missing_pci = 1;
	CHECK_EQ(netsnap_apply(&env, &s, restored, NULL), 1);
	CHECK(!strstr(trace, "enp2s0"));
	CHECK(restored[0]);
	CHECK(!restored[1]);
}

static int no_nic(const char *pci, unsigned int wait_ms, char *name, size_t len, int *ifindex)
{
	(void)pci; (void)wait_ms; (void)name; (void)len; (void)ifindex;
	return -ENODEV;
}

static int refuse_mac(void *ctx, struct rtnl_req *r)
{
	const struct ifinfomsg *ifi = rtnl_body(&r->hdr);

	return r->hdr.nlmsg_type == RTM_NEWLINK && !ifi->ifi_change ? -EBUSY : fake_talk(ctx, r);
}

static int refuse_addrs(void *ctx, struct rtnl_req *r)
{
	return r->hdr.nlmsg_type == RTM_NEWADDR ? -EPERM : fake_talk(ctx, r);
}

static void only_a_link_that_carried_something_is_an_error_when_lost(void)
{
	static struct netsnap s;
	struct netsnap_env bad = env;
	int error = 1;

	CHECK_EQ(netsnap_parse(snapshot, &s), 0);
	missing_pci = 1;
	CHECK_EQ(netsnap_apply(&env, &s, NULL, &error), 1);
	CHECK_EQ(error, 0);
	missing_pci = 0;

	bad.find = no_nic;
	CHECK_EQ(netsnap_apply(&bad, &s, NULL, &error), 0);
	CHECK_EQ(error, -ENODEV);

	bad = env;
	bad.talk = refuse_addrs;
	CHECK_EQ(netsnap_apply(&bad, &s, NULL, &error), 2);
	CHECK_EQ(error, -EPERM);

	bad.talk = refuse_mac;
	CHECK_EQ(netsnap_apply(&bad, &s, NULL, &error), 2);
	CHECK_EQ(error, -EBUSY);
}

static void only_a_link_that_carried_something_is_waited_for(void)
{
	static struct netsnap s;

	CHECK_EQ(netsnap_parse(snapshot, &s), 0);
	missing_pci = 0;
	finds = 0;
	netsnap_apply(&env, &s, NULL, NULL);
	CHECK_EQ(finds, 2);
	CHECK(find_waits[0] > 0);
	CHECK_EQ(find_waits[1], 0);
}

static void a_lease_keeps_only_what_is_left_of_it(void)
{
	static struct netsnap s;

	CHECK_EQ(netsnap_parse(snapshot, &s), 0);
	trace[0] = '\0';
	missing_pci = 0;
	clock_now = 1000002000;
	netsnap_apply(&env, &s, NULL, NULL);
	CHECK(strstr(trace, "addr 192.168.122.59/24 nodad 1600/0;"));
	clock_now = 1000003600;
	trace[0] = '\0';
	netsnap_apply(&env, &s, NULL, NULL);
	CHECK(!strstr(trace, "192.168.122.59"));
	CHECK(strstr(trace, "addr fd00::59/64"));
}

TEST_MAIN({
	RUN(a_snapshot_survives_formatting);
	RUN(malformed_lines_are_refused);
	RUN(each_link_is_named_raised_addressed_and_routed);
	RUN(a_nic_that_never_appears_is_skipped);
	RUN(only_a_link_that_carried_something_is_an_error_when_lost);
	RUN(only_a_link_that_carried_something_is_waited_for);
	RUN(a_lease_keeps_only_what_is_left_of_it);
})
