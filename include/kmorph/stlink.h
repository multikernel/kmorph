#ifndef KMORPH_STLINK_H
#define KMORPH_STLINK_H

#include <stdbool.h>
#include <stddef.h>

#include "kmorph/netsnap.h"
#include "kmorph/rtnl.h"

/*
 * The standby link: one virtio-net device of the successor per standby
 * interface, through which the successor shares that interface's
 * addresses while it is armed. The kernel's mk_vnet hands it every
 * packet for them that no socket of the predecessor owns.
 */

#define STLINK_PATH	"/etc/kmorph/standby-link"
#define STLINK_MAX	NETSNAP_MAX_LINKS
#define STLINK_TEXT_MAX	1024

#ifndef IFLA_MK_VNET_LOWER
#define IFLA_MK_VNET_LOWER	1
#define IFLA_MK_VNET_DRAIN	2
#endif

struct stlink {
	char lower[STLINK_MAX][16];	/* the standby interface of virtio-net device i */
	size_t count;
	/* Local ports the successor takes while both kernels run, and all of them after */
	unsigned int ports[2];
	unsigned int all_ports[2];
};

int stlink_format(const struct stlink *l, char *buf, size_t len);
int stlink_parse(const char *text, struct stlink *l);

/* The name mk_vnet gives this side of virtio-net device index of an instance */
void stlink_netdev_name(const char *instance, size_t index, char *buf, size_t len);

/* Points the mk_vnet device at ifindex to steer from lower; 0 stops it. */
int stlink_lower_req(struct rtnl_req *r, int ifindex, int lower);

/* While on, the mk_vnet device at ifindex hands the successor every new connection. */
int stlink_drain_req(struct rtnl_req *r, int ifindex, bool on);

/* The top quarter of a local port range, which the successor takes; -EINVAL if too small. */
int stlink_split_ports(const unsigned int range[2], unsigned int slice[2]);

#endif
