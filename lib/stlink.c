#include <errno.h>
#include <stdio.h>
#include <string.h>

#include "kmorph/stlink.h"

int stlink_format(const struct stlink *l, char *buf, size_t len)
{
	size_t off = 0, i;
	int n;

	for (i = 0; i < l->count; i++) {
		n = snprintf(buf + off, len - off, "link %s\n", l->lower[i]);
		if (n < 0 || (size_t)n >= len - off)
			return -ENOSPC;
		off += n;
	}
	n = snprintf(buf + off, len - off, "ports %u %u\nall %u %u\n", l->ports[0], l->ports[1],
		     l->all_ports[0], l->all_ports[1]);
	if (n < 0 || (size_t)n >= len - off)
		return -ENOSPC;
	return off + n;
}

int stlink_parse(const char *text, struct stlink *l)
{
	const char *p = text;

	memset(l, 0, sizeof(*l));
	while (*p) {
		size_t n = strcspn(p, "\n");
		char line[64], name[16];
		unsigned int a, b;

		snprintf(line, sizeof(line), "%.*s", (int)n, p);
		p += n + (p[n] == '\n');
		if (!line[0])
			continue;
		if (sscanf(line, "link %15s", name) == 1) {
			if (l->count == STLINK_MAX)
				return -E2BIG;
			memcpy(l->lower[l->count++], name, sizeof(name));
		} else if (sscanf(line, "ports %u %u", &a, &b) == 2 && a <= b) {
			l->ports[0] = a;
			l->ports[1] = b;
		} else if (sscanf(line, "all %u %u", &a, &b) == 2 && a <= b) {
			l->all_ports[0] = a;
			l->all_ports[1] = b;
		} else {
			return -EINVAL;
		}
	}
	return 0;
}

void stlink_netdev_name(const char *instance, size_t index, char *buf, size_t len)
{
	snprintf(buf, len, "mk-%.9s-%zu", instance, index);
}

static int link_data_req(struct rtnl_req *r, int ifindex, uint16_t type, const void *value,
			 size_t len)
{
	struct ifinfomsg ifi = { .ifi_family = AF_UNSPEC, .ifi_index = ifindex };
	int info, data, ret;

	rtnl_req_init(r, RTM_NEWLINK, 0, &ifi, sizeof(ifi));
	info = rtnl_req_nest(r, IFLA_LINKINFO);
	if (info < 0)
		return info;
	ret = rtnl_req_attr(r, IFLA_INFO_KIND, "mk_vnet", sizeof("mk_vnet"));
	data = ret ? ret : rtnl_req_nest(r, IFLA_INFO_DATA);
	if (data < 0)
		return data;
	ret = rtnl_req_attr(r, type, value, len);
	if (ret)
		return ret;
	rtnl_req_nest_end(r, data);
	rtnl_req_nest_end(r, info);
	return 0;
}

int stlink_lower_req(struct rtnl_req *r, int ifindex, int lower)
{
	uint32_t value = lower;

	return link_data_req(r, ifindex, IFLA_MK_VNET_LOWER, &value, sizeof(value));
}

int stlink_drain_req(struct rtnl_req *r, int ifindex, bool on)
{
	uint8_t value = on;

	return link_data_req(r, ifindex, IFLA_MK_VNET_DRAIN, &value, sizeof(value));
}

int stlink_split_ports(const unsigned int range[2], unsigned int slice[2])
{
	unsigned int quarter;

	if (range[1] < range[0] || range[1] - range[0] < 7)
		return -EINVAL;
	quarter = (range[1] - range[0] + 1) / 4;
	slice[0] = range[1] - quarter + 1;
	slice[1] = range[1];
	return 0;
}
