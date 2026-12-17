#include "test.h"
#include "kmorph/stlink.h"

static void the_link_file_round_trips(void)
{
	struct stlink l = { .count = 2, .ports = { 53942, 60999 }, .all_ports = { 32768, 60999 } }, back;
	char buf[STLINK_TEXT_MAX];

	strcpy(l.lower[0], "enp1s0");
	strcpy(l.lower[1], "bond0.10");
	CHECK(stlink_format(&l, buf, sizeof(buf)) > 0);
	CHECK_STREQ(buf, "link enp1s0\nlink bond0.10\nports 53942 60999\nall 32768 60999\n");
	CHECK_EQ(stlink_parse(buf, &back), 0);
	CHECK_EQ(back.count, 2);
	CHECK_STREQ(back.lower[1], "bond0.10");
	CHECK_EQ(back.ports[0], 53942);
	CHECK_EQ(back.all_ports[1], 60999);
	CHECK_EQ(stlink_parse("link a\nbogus\n", &back), -EINVAL);
	CHECK_EQ(stlink_parse("ports 9 1\n", &back), -EINVAL);
}

static void the_netdev_name_is_the_kernels(void)
{
	char name[16];

	stlink_netdev_name("generation-12", 0, name, sizeof(name));
	CHECK_STREQ(name, "mk-generatio-0");
	stlink_netdev_name("steer", 3, name, sizeof(name));
	CHECK_STREQ(name, "mk-steer-3");
}

static void the_lower_request_nests_the_kind_and_its_data(void)
{
	const struct rtattr *info, *kind, *data, *lower;
	struct rtnl_req r;

	CHECK_EQ(stlink_lower_req(&r, 7, 2), 0);
	CHECK_EQ(r.hdr.nlmsg_type, RTM_NEWLINK);
	CHECK_EQ(((struct ifinfomsg *)rtnl_body(&r.hdr))->ifi_index, 7);
	info = rtnl_attr(&r.hdr, sizeof(struct ifinfomsg), IFLA_LINKINFO | NLA_F_NESTED);
	CHECK(info != NULL);
	if (!info)
		return;
	kind = rtnl_attr_data(info);
	CHECK_STREQ((const char *)rtnl_attr_data(kind), "mk_vnet");
	data = (const struct rtattr *)((const char *)kind + ((kind->rta_len + 3) & ~3));
	CHECK_EQ(data->rta_type, IFLA_INFO_DATA | NLA_F_NESTED);
	lower = rtnl_attr_data(data);
	CHECK_EQ(lower->rta_type, IFLA_MK_VNET_LOWER);
	CHECK_EQ(*(const uint32_t *)rtnl_attr_data(lower), 2);
	CHECK_EQ(info->rta_len, 4 + 12 + 4 + 8);
}

static void the_drain_request_carries_one_byte(void)
{
	const struct rtattr *info, *data, *drain;
	struct rtnl_req r;

	CHECK_EQ(stlink_drain_req(&r, 7, true), 0);
	info = rtnl_attr(&r.hdr, sizeof(struct ifinfomsg), IFLA_LINKINFO | NLA_F_NESTED);
	CHECK(info != NULL);
	if (!info)
		return;
	data = (const struct rtattr *)((const char *)rtnl_attr_data(info) + 12);
	drain = rtnl_attr_data(data);
	CHECK_EQ(drain->rta_type, IFLA_MK_VNET_DRAIN);
	CHECK_EQ(drain->rta_len, 5);
	CHECK_EQ(*(const uint8_t *)rtnl_attr_data(drain), 1);
}

static void the_successor_takes_the_top_quarter_of_the_ports(void)
{
	unsigned int range[2] = { 32768, 60999 }, slice[2];

	CHECK_EQ(stlink_split_ports(range, slice), 0);
	CHECK_EQ(slice[0], 53942);
	CHECK_EQ(slice[1], 60999);
	range[1] = 32770;
	CHECK_EQ(stlink_split_ports(range, slice), -EINVAL);
}

TEST_MAIN(
	RUN(the_link_file_round_trips);
	RUN(the_netdev_name_is_the_kernels);
	RUN(the_lower_request_nests_the_kind_and_its_data);
	RUN(the_drain_request_carries_one_byte);
	RUN(the_successor_takes_the_top_quarter_of_the_ports);
)
