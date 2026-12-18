#include <limits.h>
#include <net/if.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

#include "test.h"
#include "kmorph/file.h"
#include "standby_link.h"

static char root[] = "/tmp/kmorph-test-stlink-XXXXXX";
static char class_net[256], proc_net[256], unbind[256];
static char trace[2048];

static int fake_talk(void *ctx, struct rtnl_req *r)
{
	char line[96];

	(void)ctx;
	if (r->hdr.nlmsg_type == RTM_NEWLINK) {
		const struct ifinfomsg *ifi = rtnl_body(&r->hdr);
		const struct rtattr *name = rtnl_attr(&r->hdr, sizeof(*ifi), IFLA_IFNAME);

		if (name)
			snprintf(line, sizeof(line), "name %d %s;", ifi->ifi_index,
				 (const char *)rtnl_attr_data(name));
		else
			snprintf(line, sizeof(line), "link %d %s%s;", ifi->ifi_index,
				 ifi->ifi_flags & IFF_UP ? "up" : "down",
				 ifi->ifi_flags & IFF_NOARP ? " noarp" : "");
	} else {
		const struct ifaddrmsg *ifa = rtnl_body(&r->hdr);
		const char *what = r->hdr.nlmsg_type == RTM_NEWADDR ? "addr" :
				   r->hdr.nlmsg_type == RTM_DELADDR ? "deladdr" : "route";

		snprintf(line, sizeof(line), "%s %d;", what,
			 r->hdr.nlmsg_type == RTM_NEWROUTE ? 0 : (int)ifa->ifa_index);
	}
	strcat(trace, line);
	return 0;
}

static time_t fake_now(void)
{
	return 1000;
}

static const struct netsnap_env net = { NULL, fake_talk, fake_now, NULL };
static struct standby_link_env env = { class_net, proc_net, &net, 0, unbind };

static void mkdirs(const char *rel)
{
	char path[PATH_MAX], *p;

	snprintf(path, sizeof(path), "%s/%s", root, rel);
	for (p = path + strlen(root) + 1; (p = strchr(p, '/')); p++) {
		*p = '\0';
		mkdir(path, 0755);
		*p = '/';
	}
	mkdir(path, 0755);
}

static void put_vnet(const char *name, const char *platform, const char *ifindex)
{
	char dev[PATH_MAX], link[PATH_MAX], rel[128];

	snprintf(rel, sizeof(rel), "devices/platform/%s/virtio0", platform);
	mkdirs(rel);
	mkdirs("bus/virtio");
	snprintf(dev, sizeof(dev), "%s/%s/subsystem", root, rel);
	snprintf(link, sizeof(link), "%s/bus/virtio", root);
	CHECK_EQ(symlink(link, dev), 0);
	snprintf(rel, sizeof(rel), "class/net/%s", name);
	mkdirs(rel);
	snprintf(dev, sizeof(dev), "%s/%s/device", root, rel);
	snprintf(link, sizeof(link), "%s/devices/platform/%s/virtio0", root, platform);
	CHECK_EQ(symlink(link, dev), 0);
	snprintf(dev, sizeof(dev), "%s/%s/ifindex", root, rel);
	CHECK_EQ(file_write(dev, ifindex, strlen(ifindex)), 0);
}

static void setup(void)
{
	char cmd[PATH_MAX + 16];

	snprintf(cmd, sizeof(cmd), "rm -rf %s/*", root);
	CHECK_EQ(system(cmd), 0);
	mkdirs("class/net/lo");
	mkdirs("net/ipv4");
	trace[0] = '\0';
	/* Out of address order, as readdir may list them */
	put_vnet("eth1", "virtio@10f000", "4");
	put_vnet("eth0", "virtio@10e000", "3");
}

static void parse_link(struct stlink *l, struct netsnap *s)
{
	CHECK_EQ(stlink_parse("link enp1s0\nlink enp9s0\nports 53942 60999\nall 32768 60999\n", l),
		 0);
	CHECK_EQ(netsnap_parse("link 0000:01:00.0 enp1s0 52:54:00:00:00:01 1500\n"
			       "addr 0000:01:00.0 192.168.122.59/24 192.168.122.255 forever forever\n"
			       "route 0000:01:00.0 0.0.0.0/0 192.168.122.1 100 4 0\n"
			       "link 0000:09:00.0 enp9s0 52:54:00:00:00:09 1500\n"
			       "addr 0000:09:00.0 10.0.0.2/24 - forever forever\n", s), 0);
}

static void links_come_up_in_the_order_of_their_entries(void)
{
	static struct netsnap s;
	struct stlink l;
	char path[PATH_MAX], *ports = NULL;

	setup();
	parse_link(&l, &s);
	CHECK_EQ(standby_link_up(&env, &l, &s), 0);
	CHECK_STREQ(trace,
		    "name 3 kmorph-enp1s0;link 3 up noarp;addr 3;route 0;"
		    "name 4 kmorph-enp9s0;link 4 up noarp;addr 4;");
	snprintf(path, sizeof(path), "%s/ipv4/ip_local_port_range", proc_net);
	CHECK_EQ(file_read_string(path, &ports), 0);
	CHECK_STREQ(ports, "53942 60999");
	free(ports);
}

static void too_few_links_leave_the_services_offline(void)
{
	static struct netsnap s;
	struct stlink l;

	setup();
	parse_link(&l, &s);
	CHECK_EQ(stlink_parse("link enp1s0\nlink enp9s0\nlink enp10s0\n", &l), 0);
	CHECK_EQ(standby_link_up(&env, &l, &s), -ENODEV);
	CHECK_STREQ(trace, "");
}

static void the_takeover_removes_the_links(void)
{
	static struct netsnap s;
	struct stlink l;
	char path[PATH_MAX], *ports = NULL, *last = NULL;

	setup();
	mkdirs("bus/platform/drivers/virtio_mk");
	parse_link(&l, &s);
	standby_link_down(&env, &l, &s);
	CHECK_STREQ(trace, "");
	CHECK_EQ(file_read_string(unbind, &last), 0);
	CHECK_STREQ(last, "virtio@10f000");
	free(last);
	standby_link_all_ports(&env, &l);
	snprintf(path, sizeof(path), "%s/ipv4/ip_local_port_range", proc_net);
	CHECK_EQ(file_read_string(path, &ports), 0);
	CHECK_STREQ(ports, "32768 60999");
	free(ports);
}

static void links_that_stay_carry_no_addresses(void)
{
	static struct netsnap s;
	struct stlink l;

	setup();
	parse_link(&l, &s);
	standby_link_down(&env, &l, &s);
	CHECK_STREQ(trace, "deladdr 3;link 3 down;deladdr 4;link 4 down;");
}

static void new_addresses_replace_the_old(void)
{
	static struct netsnap old, s;
	struct stlink l;

	setup();
	parse_link(&l, &old);
	CHECK_EQ(netsnap_parse("link 0000:01:00.0 enp1s0 52:54:00:00:00:01 1500\n"
			       "addr 0000:01:00.0 192.168.122.60/24 - forever forever\n", &s), 0);
	standby_link_refresh(&env, &l, &old, &s);
	CHECK_STREQ(trace, "deladdr 3;addr 3;deladdr 4;");
}

TEST_MAIN({
	if (!mkdtemp(root)) {
		perror("mkdtemp");
		return 1;
	}
	snprintf(class_net, sizeof(class_net), "%s/class/net", root);
	snprintf(proc_net, sizeof(proc_net), "%s/net", root);
	snprintf(unbind, sizeof(unbind), "%s/bus/platform/drivers/virtio_mk/unbind", root);
	RUN(links_come_up_in_the_order_of_their_entries);
	RUN(too_few_links_leave_the_services_offline);
	RUN(the_takeover_removes_the_links);
	RUN(links_that_stay_carry_no_addresses);
	RUN(new_addresses_replace_the_old);
})
