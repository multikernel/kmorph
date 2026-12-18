#ifndef KMORPH_DRAIN_H
#define KMORPH_DRAIN_H

#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>

#include "kmorph/config.h"
#include "kmorph/sockdiag.h"
#include "link.h"

/* Present while the standby services are drained, with the ports that listened here before */
#define DRAIN_STATE_PATH "/run/kmorph/standby-drain"

struct drain_env {
	const struct link_env *link;
	/* Calls fn on every TCP socket here in one of the states, on only's ports if set: 0 or -errno */
	int (*each_tcp)(unsigned int states, const struct tcp_ports *only, tcp_sock_fn *fn,
			void *arg);
	unsigned int settle_ms;		/* longest wait for connections still forming here */
	const char *state_path;
	/* The sockets of the processes this one runs under, which are not waited for */
	size_t (*own_sockets)(unsigned long *inodes, size_t max);
};

extern const struct drain_env drain_default_env;

/*
 * With the standby link live, hands every new connection to the
 * successor and waits for the ones still forming here. The caller then
 * stops whatever the successor's copies replace; stopping it is the
 * caller's business, not kmorph's.
 */
int drain_start(const struct kmorph_config *cfg, const char *instance,
		const struct drain_env *env);

/*
 * After drain_start: waits for the connections left open on the ports
 * nothing here listens on any more, which the takeover would cut.
 * SIGTERM or SIGINT returns -EINTR. 0 at once when nothing was drained.
 */
int drain_wait(const struct drain_env *env);

/* Undoes drain_start after an upgrade that did not happen */
void drain_stop(const struct kmorph_config *cfg, const char *instance,
		const struct drain_env *env);

/* What kmorph status says while drained: the connections the takeover would cut */
void drain_describe(const struct drain_env *env, FILE *out);

#endif
