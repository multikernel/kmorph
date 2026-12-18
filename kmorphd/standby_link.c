#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <net/if.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "kmorph/file.h"
#include "kmorph/log.h"
#include "standby_link.h"

#define WAIT_STEP_MS	50

const struct standby_link_env standby_link_default_env = {
	"/sys/class/net", "/proc/sys/net", &netsnap_default_env, 3000,
	"/sys/bus/platform/drivers/virtio_mk/unbind",
};

struct vnet {
	unsigned long long phys;
	char name[IFNAMSIZ];
	char platform[64];
	int ifindex;
};

int standby_link_load(const char *path, struct stlink *l)
{
	char *text;
	int ret = file_read_string(path, &text);

	if (ret)
		return ret;
	ret = stlink_parse(text, l);
	free(text);
	return ret;
}

static int cmp_vnet(const void *a, const void *b)
{
	const struct vnet *x = a, *y = b;

	return x->phys < y->phys ? -1 : x->phys > y->phys;
}

/* The platform device of a multikernel virtio entry is named after the entry's address. */
static int entry_address(const char *platform, unsigned long long *phys)
{
	char *end;

	if (!strncmp(platform, "virtio@", 7)) {
		*phys = strtoull(platform + 7, &end, 16);
		return *end ? -EINVAL : 0;
	}
	*phys = strtoull(platform, &end, 16);
	return end != platform && !strcmp(end, ".virtio") ? 0 : -EINVAL;
}

static int read_vnet(const struct standby_link_env *env, const char *name, struct vnet *v)
{
	char path[PATH_MAX], real[PATH_MAX], *slash;
	uint32_t ifindex;
	ssize_t n;

	snprintf(path, sizeof(path), "%s/%s/device/subsystem", env->class_net, name);
	n = readlink(path, real, sizeof(real) - 1);
	if (n < 0)
		return -errno;
	real[n] = '\0';
	slash = strrchr(real, '/');
	if (strcmp(slash ? slash + 1 : real, "virtio"))
		return -ENODEV;
	snprintf(path, sizeof(path), "%s/%s/device", env->class_net, name);
	if (!realpath(path, real))
		return -errno;
	slash = strrchr(real, '/');
	if (!slash || slash == real)
		return -ENODEV;
	*slash = '\0';
	slash = strrchr(real, '/');
	slash = slash ? slash + 1 : real;
	if (entry_address(slash, &v->phys) || strlen(slash) >= sizeof(v->platform))
		return -ENODEV;
	memcpy(v->platform, slash, strlen(slash) + 1);
	snprintf(path, sizeof(path), "%s/%s/ifindex", env->class_net, name);
	if (file_read_u32(path, &ifindex))
		return -ENODEV;
	v->ifindex = ifindex;
	snprintf(v->name, sizeof(v->name), "%s", name);
	return 0;
}

static size_t scan_vnets(const struct standby_link_env *env, struct vnet *v, size_t max)
{
	struct dirent *e;
	size_t n = 0;
	DIR *d = opendir(env->class_net);

	if (!d)
		return 0;
	while ((e = readdir(d)) && n < max)
		if (e->d_name[0] != '.' && !read_vnet(env, e->d_name, &v[n]))
			n++;
	closedir(d);
	qsort(v, n, sizeof(*v), cmp_vnet);
	return n;
}

/* Entry i of the instance's virtio table is mk_vnet's device i on the predecessor. */
static int find_vnets(const struct standby_link_env *env, size_t count, struct vnet *v,
		      unsigned int wait_ms)
{
	unsigned int waited = 0;

	for (;;) {
		if (scan_vnets(env, v, STLINK_MAX) >= count)
			return 0;
		if (waited >= wait_ms)
			return -ENODEV;
		usleep(WAIT_STEP_MS * 1000);
		waited += WAIT_STEP_MS;
	}
}

static const struct netsnap_link *snap_link(const struct netsnap *s, const char *name)
{
	size_t i;

	for (i = 0; s && i < s->count; i++)
		if (!strcmp(s->links[i].name, name))
			return &s->links[i];
	return NULL;
}

static void write_conf(const struct standby_link_env *env, const char *dev, const char *key,
		       const char *value)
{
	char path[PATH_MAX];

	snprintf(path, sizeof(path), "%s/ipv6/conf/%s/%s", env->proc_net, dev, key);
	file_write(path, value, strlen(value));
}

static int talk_link(const struct standby_link_env *env, int ifindex, unsigned int flags,
		     unsigned int change, const char *name)
{
	struct ifinfomsg ifi = {
		.ifi_family = AF_UNSPEC,
		.ifi_index = ifindex,
		.ifi_flags = flags,
		.ifi_change = change,
	};
	struct rtnl_req r;

	rtnl_req_init(&r, RTM_NEWLINK, 0, &ifi, sizeof(ifi));
	if (name)
		rtnl_req_attr(&r, IFLA_IFNAME, name, strlen(name) + 1);
	return env->net->talk(env->net->ctx, &r);
}

static void write_ports(const struct standby_link_env *env, const unsigned int ports[2])
{
	char path[PATH_MAX], text[32];
	int ret;

	snprintf(path, sizeof(path), "%s/ipv4/ip_local_port_range", env->proc_net);
	snprintf(text, sizeof(text), "%u %u", ports[0], ports[1]);
	ret = file_write(path, text, strlen(text));
	if (ret)
		log_warn("standby: cannot set the local ports to %s: %s", text, strerror(-ret));
}

/*
 * The predecessor's mk_vnet sends what this side transmits on through
 * its own neighbour table, so neither ARP nor neighbour discovery is
 * needed here, and the predecessor answers for the addresses on the wire.
 */
static int vnet_up(const struct standby_link_env *env, struct vnet *v, const char *lower,
		   const struct netsnap_link *l)
{
	char name[IFNAMSIZ + 8];
	int ret;

	snprintf(name, sizeof(name), "kmorph-%s", lower);
	if (strlen(name) < IFNAMSIZ && strcmp(name, v->name)) {
		ret = talk_link(env, v->ifindex, 0, 0, name);
		if (ret)
			log_warn("standby: cannot rename %s to %s: %s", v->name, name, strerror(-ret));
		else
			memcpy(v->name, name, strlen(name) + 1);
	}
	write_conf(env, v->name, "addr_gen_mode", "1");
	write_conf(env, v->name, "accept_ra", "0");
	write_conf(env, v->name, "autoconf", "0");
	ret = talk_link(env, v->ifindex, IFF_UP | IFF_NOARP, IFF_UP | IFF_NOARP, NULL);
	if (ret) {
		log_warn("standby: cannot bring %s up: %s", v->name, strerror(-ret));
		return ret;
	}
	netsnap_apply_addrs(env->net, l, v->ifindex);
	log_info("standby: %s carries the addresses of %s", v->name, lower);
	return 0;
}

int standby_link_up(const struct standby_link_env *env, const struct stlink *l,
		    const struct netsnap *s)
{
	struct vnet v[STLINK_MAX];
	size_t i;
	int ret;

	if (!l->count)
		return -ENOENT;
	ret = find_vnets(env, l->count, v, env->wait_ms);
	if (ret) {
		log_warn("standby: fewer than %zu virtio-net interfaces", l->count);
		return ret;
	}
	for (i = 0; i < l->count; i++) {
		const struct netsnap_link *nl = snap_link(s, l->lower[i]);

		if (!nl) {
			log_warn("standby: no addresses of %s handed over", l->lower[i]);
			return -ENOENT;
		}
		ret = vnet_up(env, &v[i], l->lower[i], nl);
		if (ret)
			return ret;
	}
	if (l->ports[1])
		write_ports(env, l->ports);
	return 0;
}

static void del_addrs(const struct standby_link_env *env, const struct netsnap_link *l,
		      int ifindex)
{
	size_t i;

	for (i = 0; l && i < l->naddrs; i++) {
		const struct netsnap_addr *a = &l->addrs[i];
		struct ifaddrmsg ifa = {
			.ifa_family = a->family,
			.ifa_prefixlen = a->prefix,
			.ifa_index = ifindex,
		};
		struct rtnl_req r;

		rtnl_req_init(&r, RTM_DELADDR, 0, &ifa, sizeof(ifa));
		rtnl_req_attr(&r, IFA_LOCAL, a->addr, a->family == AF_INET ? 4 : 16);
		env->net->talk(env->net->ctx, &r);
	}
}

void standby_link_refresh(const struct standby_link_env *env, const struct stlink *l,
			  const struct netsnap *old, const struct netsnap *s)
{
	struct vnet v[STLINK_MAX];
	size_t i;

	if (!l->count || find_vnets(env, l->count, v, 0))
		return;
	for (i = 0; i < l->count; i++) {
		const struct netsnap_link *nl = snap_link(s, l->lower[i]);

		del_addrs(env, snap_link(old, l->lower[i]), v[i].ifindex);
		if (nl)
			netsnap_apply_addrs(env->net, nl, v[i].ifindex);
	}
}

void standby_link_down(const struct standby_link_env *env, const struct stlink *l,
		       const struct netsnap *s)
{
	struct vnet v[STLINK_MAX];
	size_t i, n;

	n = l->count ? scan_vnets(env, v, STLINK_MAX) : 0;
	for (i = 0; i < n && i < l->count; i++) {
		int ret = file_write(env->unbind, v[i].platform, strlen(v[i].platform));

		if (!ret)
			continue;
		log_warn("standby: cannot remove %s: %s; it stays down", v[i].name, strerror(-ret));
		del_addrs(env, snap_link(s, l->lower[i]), v[i].ifindex);
		talk_link(env, v[i].ifindex, 0, IFF_UP, NULL);
	}
	if (n)
		log_info("standby: %zu virtio-net links gone for the NICs", n);
}

void standby_link_all_ports(const struct standby_link_env *env, const struct stlink *l)
{
	if (l->all_ports[1])
		write_ports(env, l->all_ports);
}
