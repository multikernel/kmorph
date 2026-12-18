#ifndef KMORPH_DRAIN_H
#define KMORPH_DRAIN_H

#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>

#include "kmorph/config.h"
#include "link.h"

/* Present while an upgrade waits for the connections here, with the ports they are on */
#define DRAIN_STATE_PATH "/run/kmorph/standby-drain"

struct drain_env {
	/* Runs argv to completion: its exit status, or -errno. */
	int (*run)(char *const argv[]);
	const struct link_env *link;
	const char *proc_net;		/* /proc/net */
	unsigned int settle_ms;		/* longest wait for connections still forming here */
	const char *state_path;
	/* The sockets of the processes this one runs under, which are not waited for */
	size_t (*own_sockets)(unsigned long *inodes, size_t max);
};

extern const struct drain_env drain_default_env;

/*
 * With the standby link live, hands every new connection to the
 * successor, waits for the ones still forming here, stops the standby
 * units here and waits for the connections they leave open to end, so
 * that the successor's copies serve while these finish. SIGTERM or
 * SIGINT during that wait returns -EINTR. resume undoes it after an
 * upgrade that did not happen.
 */
int drain_run(const struct kmorph_config *cfg, const char *instance, bool resume,
	      const struct drain_env *env);

/* What kmorph status says while an upgrade waits: the connections the takeover would cut */
void drain_describe(const struct drain_env *env, FILE *out);

#endif
