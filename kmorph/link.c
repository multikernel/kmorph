#include <errno.h>
#include <limits.h>
#include <net/if.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "kmorph/file.h"
#include "kmorph/log.h"
#include "kmorph/netsnap.h"
#include "link.h"

static int default_talk(void *ctx, struct rtnl_req *r)
{
	static int fd = -1;

	(void)ctx;
	if (fd < 0)
		fd = rtnl_open();
	return fd < 0 ? fd : rtnl_talk(fd, r);
}

static int default_ifindex(const char *name)
{
	return if_nametoindex(name);
}

const struct link_env link_default_env = {
	default_talk, default_ifindex, "/proc/sys/net", "/sys/class/net", LINK_STATE_PATH, NULL,
};

static const struct netsnap_link *link_named(const struct netsnap *s, const char *name)
{
	size_t i;

	for (i = 0; i < s->count; i++)
		if (!strcmp(s->links[i].name, name))
			return &s->links[i];
	return NULL;
}

static const struct netsnap_link *default_route_link(const struct netsnap *s)
{
	const struct netsnap_link *found = NULL;
	size_t i, j;

	for (i = 0; i < s->count; i++) {
		for (j = 0; j < s->links[i].nroutes; j++) {
			if (s->links[i].routes[j].dst_len)
				continue;
			if (found && found != &s->links[i])
				return NULL;
			found = &s->links[i];
		}
	}
	return found;
}

static int add_lower(struct link_plan *p, const struct netsnap_link *l)
{
	size_t i;

	for (i = 0; i < p->link.count; i++)
		if (!strcmp(p->link.lower[i], l->name))
			return 0;
	if (p->link.count == STLINK_MAX)
		return -E2BIG;
	memcpy(p->link.lower[p->link.count], l->name, sizeof(l->name));
	p->mtu[p->link.count++] = l->mtu;
	return 0;
}

static void proc_path(const struct link_env *env, char *buf, size_t len, const char *rest)
{
	snprintf(buf, len, "%s/%s", env->proc_net, rest);
}

static int read_port_range(const struct link_env *env, unsigned int range[2])
{
	char path[PATH_MAX], *text;
	int ret;

	proc_path(env, path, sizeof(path), "ipv4/ip_local_port_range");
	ret = file_read_string(path, &text);
	if (ret)
		return ret;
	ret = sscanf(text, "%u %u", &range[0], &range[1]) == 2 ? 0 : -EINVAL;
	free(text);
	return ret;
}

static void plan_ports(const struct link_env *env, struct stlink *l)
{
	int ret = read_port_range(env, l->all_ports);

	if (!ret)
		ret = stlink_split_ports(l->all_ports, l->ports);
	if (ret) {
		log_warn("standby: no local ports kept for the successor: %s", strerror(-ret));
		memset(l->ports, 0, sizeof(l->ports));
		memset(l->all_ports, 0, sizeof(l->all_ports));
	}
}

int link_plan(const struct kmorph_config *cfg, const char *net_text, const struct link_env *env,
	      struct link_plan *p)
{
	static struct netsnap snap;
	const struct netsnap_link *l;
	size_t i;
	int ret;

	memset(p, 0, sizeof(*p));
	if (!cfg->standby.count)
		return 0;
	if (!net_text || netsnap_parse(net_text, &snap)) {
		log_err("standby: no network identity to share with the successor");
		return -ENOENT;
	}
	if (!cfg->standby_interfaces.count) {
		l = default_route_link(&snap);
		if (!l) {
			log_err("standby: no single interface holds the default route; "
				"name the shared ones in standby_interfaces");
			return -EINVAL;
		}
		ret = add_lower(p, l);
	} else {
		for (i = 0, ret = 0; i < cfg->standby_interfaces.count && !ret; i++) {
			const char *name = cfg->standby_interfaces.items[i];

			l = link_named(&snap, name);
			if (!l) {
				log_err("standby: %s is not a network interface this kernel keeps",
					name);
				return -ENODEV;
			}
			ret = add_lower(p, l);
		}
	}
	if (ret)
		return ret;
	plan_ports(env, &p->link);
	return 0;
}

static int set_up(const struct link_env *env, int ifindex, unsigned int mtu)
{
	struct ifinfomsg ifi = {
		.ifi_family = AF_UNSPEC,
		.ifi_index = ifindex,
		.ifi_flags = IFF_UP,
		.ifi_change = IFF_UP,
	};
	struct rtnl_req r;

	rtnl_req_init(&r, RTM_NEWLINK, 0, &ifi, sizeof(ifi));
	if (mtu)
		rtnl_req_attr(&r, IFLA_MTU, &mtu, sizeof(mtu));
	return env->talk(env->ctx, &r);
}

static int set_lower(const struct link_env *env, int ifindex, int lower)
{
	struct rtnl_req r;
	int ret = stlink_lower_req(&r, ifindex, lower);

	return ret ? ret : env->talk(env->ctx, &r);
}

/* The predecessor's end carries the successor's packets only; it has no address of its own. */
static void make_inert(const struct link_env *env, const char *dev)
{
	char path[PATH_MAX], rest[64];

	snprintf(rest, sizeof(rest), "ipv6/conf/%s/disable_ipv6", dev);
	proc_path(env, path, sizeof(path), rest);
	file_write(path, "1", 1);
}

static void stop_steering(const char *instance, size_t count, const struct link_env *env)
{
	char dev[IFNAMSIZ];
	size_t i;
	int ifindex;

	for (i = 0; i < count; i++) {
		stlink_netdev_name(instance, i, dev, sizeof(dev));
		ifindex = env->ifindex(dev);
		if (ifindex > 0)
			set_lower(env, ifindex, 0);
	}
}

static int attach_one(const char *instance, const struct link_plan *p, size_t i,
		      const struct link_env *env)
{
	const char *lower_name = p->link.lower[i];
	char dev[IFNAMSIZ];
	int ifindex, lower, ret;

	stlink_netdev_name(instance, i, dev, sizeof(dev));
	ifindex = env->ifindex(dev);
	if (ifindex <= 0) {
		log_warn("standby: the kernel made no %s; it has no mk_vnet", dev);
		return -ENODEV;
	}
	lower = env->ifindex(lower_name);
	if (lower <= 0) {
		log_warn("standby: %s is gone", lower_name);
		return -ENODEV;
	}
	make_inert(env, dev);
	ret = set_up(env, ifindex, p->mtu[i]);
	if (ret == -EINVAL && p->mtu[i]) {
		log_warn("standby: %s cannot take the MTU %u of %s", dev, p->mtu[i], lower_name);
		ret = set_up(env, ifindex, 0);
	}
	if (ret) {
		log_warn("standby: cannot bring %s up: %s", dev, strerror(-ret));
		return ret;
	}
	ret = set_lower(env, ifindex, lower);
	if (ret == -EOPNOTSUPP)
		log_warn("standby: this kernel's mk_vnet cannot steer from %s", lower_name);
	else if (ret == -EBUSY)
		log_warn("standby: %s already hands its packets to something else, such as a bridge",
			 lower_name);
	else if (ret)
		log_warn("standby: cannot steer from %s: %s", lower_name, strerror(-ret));
	else
		log_info("standby: the successor shares %s through %s", lower_name, dev);
	return ret;
}

/* The operator's own reservation stays as it was, with the successor's slice added. */
static int reserve_ports(const struct link_env *env, const unsigned int ports[2], bool add)
{
	char path[PATH_MAX], slice[32], *text, *out, *tok, *save;
	size_t len;
	int ret;

	proc_path(env, path, sizeof(path), "ipv4/ip_local_reserved_ports");
	ret = file_read_string(path, &text);
	if (ret)
		return ret;
	snprintf(slice, sizeof(slice), "%u-%u", ports[0], ports[1]);
	len = strlen(text) + sizeof(slice) + 2;
	out = calloc(1, len);
	if (!out) {
		free(text);
		return -ENOMEM;
	}
	for (tok = strtok_r(text, ",\n", &save); tok; tok = strtok_r(NULL, ",\n", &save)) {
		if (!strcmp(tok, slice))
			continue;
		if (*out)
			strcat(out, ",");
		strcat(out, tok);
	}
	if (add) {
		if (*out)
			strcat(out, ",");
		strcat(out, slice);
	}
	/* A write of nothing would not reach the kernel to clear the list */
	ret = *out ? file_write(path, out, strlen(out)) : file_write(path, "\n", 1);
	free(text);
	free(out);
	return ret;
}

static int write_state(const char *path, const char *text, size_t len)
{
	char dir[PATH_MAX], *slash;

	snprintf(dir, sizeof(dir), "%s", path);
	slash = strrchr(dir, '/');
	if (slash && slash != dir) {
		*slash = '\0';
		if (mkdir(dir, 0755) && errno != EEXIST)
			return -errno;
	}
	return file_write(path, text, len);
}

int link_attach(const char *instance, const struct link_plan *p, const struct link_env *env)
{
	char text[STLINK_TEXT_MAX];
	size_t i;
	int ret = 0;

	if (!p->link.count)
		return 0;
	for (i = 0; i < p->link.count && !ret; i++)
		ret = attach_one(instance, p, i, env);
	if (ret) {
		stop_steering(instance, i, env);
		log_warn("standby: the services stay offline until the takeover");
		return ret;
	}
	if (p->link.ports[1]) {
		ret = reserve_ports(env, p->link.ports, true);
		if (ret)
			log_warn("standby: ports %u-%u not kept from this kernel: %s",
				 p->link.ports[0], p->link.ports[1], strerror(-ret));
	}
	ret = stlink_format(&p->link, text, sizeof(text));
	if (ret > 0)
		ret = write_state(env->state_path, text, ret);
	if (ret)
		log_warn("standby: cannot record the link in %s: %s", env->state_path,
			 strerror(-ret));
	return 0;
}

int link_state(const struct link_env *env, struct stlink *l)
{
	char *text;
	int ret = file_read_string(env->state_path, &text);

	if (ret)
		return ret;
	ret = stlink_parse(text, l);
	free(text);
	return ret;
}

int link_drain(const char *instance, const struct link_env *env, bool on)
{
	char dev[IFNAMSIZ];
	struct rtnl_req r;
	struct stlink l;
	size_t i;
	int ifindex, ret = link_state(env, &l);

	for (i = 0; !ret && i < l.count; i++) {
		stlink_netdev_name(instance, i, dev, sizeof(dev));
		ifindex = env->ifindex(dev);
		ret = ifindex > 0 ? stlink_drain_req(&r, ifindex, on) : -ENODEV;
		if (!ret)
			ret = env->talk(env->ctx, &r);
	}
	return ret;
}

void link_detach(const char *instance, const struct link_env *env)
{
	struct stlink l;

	if (link_state(env, &l))
		return;
	stop_steering(instance, l.count, env);
	if (l.ports[1] && reserve_ports(env, l.ports, false))
		log_warn("standby: ports %u-%u still kept from this kernel", l.ports[0], l.ports[1]);
	unlink(env->state_path);
}

static unsigned long long counter(const struct link_env *env, const char *dev, const char *name)
{
	char path[PATH_MAX], *text;
	unsigned long long v = 0;

	snprintf(path, sizeof(path), "%s/%s/statistics/%s", env->class_net, dev, name);
	if (!file_read_string(path, &text)) {
		v = strtoull(text, NULL, 10);
		free(text);
	}
	return v;
}

void link_describe(const char *instance, const struct link_env *env, FILE *out)
{
	char dev[IFNAMSIZ];
	struct stlink l;
	size_t i;

	if (link_state(env, &l)) {
		fprintf(out, "standby services: offline until the takeover\n");
		return;
	}
	fprintf(out, "standby services: live, local ports %u-%u\n", l.ports[0], l.ports[1]);
	for (i = 0; i < l.count; i++) {
		stlink_netdev_name(instance, i, dev, sizeof(dev));
		fprintf(out, "  %s through %s: %llu packets to the successor, %llu from it\n",
			l.lower[i], dev, counter(env, dev, "tx_packets"),
			counter(env, dev, "rx_packets"));
	}
}
