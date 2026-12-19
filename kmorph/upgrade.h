#ifndef KMORPH_UPGRADE_H
#define KMORPH_UPGRADE_H

#include <stddef.h>

#include "kmorph/config.h"
#include "kmorph/mkfs.h"

struct fence_wait_env {
	int (*online)(size_t *count);	/* CPUs online here now: 0 or -errno */
	void (*nap)(unsigned int ms);
	unsigned int start_ms;		/* how long the successor has to begin the fence */
	unsigned int step_ms;
};

extern const struct fence_wait_env fence_wait_default_env;

/*
 * After the successor accepted the handover: 0 once a CPU that was
 * online before the handover has left, -ETIMEDOUT if none left in start_ms.
 */
int fence_wait(const struct fence_wait_env *env, size_t before);

/*
 * Hand the machine to the armed successor. Returns only on failure, with
 * this kernel still host.
 */
int upgrade_run(const struct kmorph_config *cfg, const char *name, const struct mkfs *fs);

#endif
