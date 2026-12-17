#ifndef KMORPH_DRAIN_H
#define KMORPH_DRAIN_H

#include <stdbool.h>

#include "kmorph/config.h"
#include "link.h"

struct drain_env {
	/* Runs argv to completion: its exit status, or -errno. */
	int (*run)(char *const argv[]);
	const struct link_env *link;
	const char *proc_net;		/* /proc/net */
	unsigned int settle_ms;		/* longest wait for connections still forming here */
};

extern const struct drain_env drain_default_env;

/*
 * With the standby link live, hands every new connection to the
 * successor, waits for the ones still forming here and stops the standby
 * units here, so that the successor's copies serve while these finish.
 * resume undoes it after an upgrade that did not happen.
 */
int drain_run(const struct kmorph_config *cfg, const char *instance, bool resume,
	      const struct drain_env *env);

#endif
