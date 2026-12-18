#ifndef KMORPHD_STANDBY_LINK_H
#define KMORPHD_STANDBY_LINK_H

#include "kmorph/netsnap.h"
#include "kmorph/stlink.h"

/* Under /run, which moves into the standby root */
#define STANDBY_LINK	"/run/kmorph/standby-link"

struct standby_link_env {
	const char *class_net;		/* /sys/class/net */
	const char *proc_net;		/* /proc/sys/net */
	const struct netsnap_env *net;
	unsigned int wait_ms;		/* for the virtio-net driver to make the interfaces */
	const char *unbind;		/* the multikernel virtio driver's unbind file */
};

extern const struct standby_link_env standby_link_default_env;

int standby_link_load(const char *path, struct stlink *l);

/*
 * Brings each virtio-net interface up with the addresses of the standby
 * interface it stands for, as s has them, and keeps this kernel's local
 * ports to its slice. 0 when the standby services can serve on them.
 */
int standby_link_up(const struct standby_link_env *env, const struct stlink *l,
		    const struct netsnap *s);

/* The predecessor's addresses changed from old to s. */
void standby_link_refresh(const struct standby_link_env *env, const struct stlink *l,
			  const struct netsnap *old, const struct netsnap *s);

/*
 * At the takeover: removes the links, whose other end went with the
 * predecessor, for the NICs to carry the addresses in s, and gives this
 * kernel every local port.
 */
void standby_link_down(const struct standby_link_env *env, const struct stlink *l,
		       const struct netsnap *s);
void standby_link_all_ports(const struct standby_link_env *env, const struct stlink *l);

#endif
