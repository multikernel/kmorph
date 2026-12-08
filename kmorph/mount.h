#ifndef KMORPH_MOUNT_H
#define KMORPH_MOUNT_H

#include <stdbool.h>

/* What mounting needs of the system, injectable for tests. */
struct mount_env {
	const char *cmdline_path;
	const char *mountinfo_path;
	const char *iomem_path;		/* tells where a DAXFS mounted from a heap buffer is */
	/* data is what follows ro or rw in the options */
	int (*mount)(const char *target, bool ro, const char *data);
};

extern const struct mount_env mount_default_env;

/*
 * Mounts every DAXFS this kernel's command line names and that is not
 * mounted yet, where its predecessor had it. One that fails does not stop
 * the others; the first error is returned.
 */
int mount_run(const struct mount_env *env);

#endif
