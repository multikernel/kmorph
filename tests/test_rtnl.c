#include "test.h"
#include "kmorph/rtnl.h"

static void a_nest_spans_the_attributes_added_inside_it(void)
{
	struct ifinfomsg ifi = { 0 };
	const struct rtattr *info, *kind;
	struct rtnl_req r;
	uint32_t v = 7;
	int nest;

	rtnl_req_init(&r, RTM_NEWLINK, 0, &ifi, sizeof(ifi));
	nest = rtnl_req_nest(&r, IFLA_LINKINFO);
	CHECK(nest > 0);
	CHECK_EQ(rtnl_req_attr(&r, IFLA_INFO_KIND, "mk_vnet", 8), 0);
	CHECK_EQ(rtnl_req_attr(&r, IFLA_INFO_DATA, &v, sizeof(v)), 0);
	rtnl_req_nest_end(&r, nest);
	CHECK_EQ(rtnl_req_attr(&r, IFLA_MTU, &v, sizeof(v)), 0);

	info = rtnl_attr(&r.hdr, sizeof(ifi), IFLA_LINKINFO | NLA_F_NESTED);
	CHECK(info != NULL);
	if (!info)
		return;
	CHECK_EQ(info->rta_len, 4 + 12 + 8);
	kind = rtnl_attr_data(info);
	CHECK_EQ(kind->rta_type, IFLA_INFO_KIND);
	CHECK_STREQ((const char *)rtnl_attr_data(kind), "mk_vnet");
	CHECK(rtnl_attr(&r.hdr, sizeof(ifi), IFLA_MTU) != NULL);
}

static void a_nest_that_does_not_fit_fails(void)
{
	struct ifinfomsg ifi = { 0 };
	struct rtnl_req r;
	char big[RTNL_REQ_MAX];

	rtnl_req_init(&r, RTM_NEWLINK, 0, &ifi, sizeof(ifi));
	CHECK_EQ(rtnl_req_attr(&r, IFLA_IFNAME, big, RTNL_REQ_MAX - 36), 0);
	CHECK_EQ(rtnl_req_nest(&r, IFLA_LINKINFO), -E2BIG);
}

TEST_MAIN(
	RUN(a_nest_spans_the_attributes_added_inside_it);
	RUN(a_nest_that_does_not_fit_fails);
)
