#ifndef KMORPH_VMCORE_H
#define KMORPH_VMCORE_H

#include "kmorph/config.h"
#include "kmorph/mkfs.h"

/* What the dump needs of the system, injectable for tests. */
struct vmcore_env {
	const char *pending_path;
	const char *devtree_root;
	const char *mem_path;
};

extern const struct vmcore_env vmcore_default_env;

/*
 * Writes the memory a takeover left unclaimed to the dump file and adopts
 * it. With nothing left, it does nothing. A dump that fails leaves the
 * memory unclaimed rather than destroying it.
 */
int vmcore_run(const struct kmorph_config *cfg, const struct mkfs *fs,
	       const struct vmcore_env *env);

#endif
