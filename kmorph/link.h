#ifndef KMORPH_LINK_H
#define KMORPH_LINK_H

#include "kmorph/config.h"
#include "kmorph/rtnl.h"
#include "kmorph/stlink.h"

/* Where the predecessor records the link of the successor it armed, while it is live */
#define LINK_STATE_PATH "/run/kmorph/standby-link"

struct link_env {
	int (*talk)(void *ctx, struct rtnl_req *r);
	int (*ifindex)(const char *name);	/* 0 when there is none */
	const char *proc_net;			/* /proc/sys/net */
	const char *state_path;
	void *ctx;
};

extern const struct link_env link_default_env;

struct link_plan {
	struct stlink link;
	unsigned int mtu[STLINK_MAX];
};

/*
 * The interfaces the standby services share, from the network identity
 * the successor gets: standby_interfaces, or the one holding the default
 * route. Empty without standby services.
 */
int link_plan(const struct kmorph_config *cfg, const char *net_text, const struct link_env *env,
	      struct link_plan *p);

/*
 * Points each mk_vnet device of the instance at its standby interface
 * and keeps the successor's ports from this kernel. 0 once the link is
 * live; -errno, with nothing left steering, when the standby services
 * stay offline until the takeover.
 */
int link_attach(const char *instance, const struct link_plan *p, const struct link_env *env);
void link_detach(const char *instance, const struct link_env *env);

/* The link of the armed successor; -ENOENT when there is none or it is offline. */
int link_state(const struct link_env *env, struct stlink *l);

#endif
