#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>

#include "kmorph/daxmounts.h"
#include "kmorph/file.h"
#include "kmorph/iomem.h"
#include "kmorph/log.h"
#include "mount.h"

static int sys_mount(const char *target, bool ro, const char *data)
{
	return mount("none", target, "daxfs", ro ? MS_RDONLY : 0, data) < 0 ? -errno : 0;
}

const struct mount_env mount_default_env = {
	.cmdline_path = "/proc/cmdline",
	.mountinfo_path = MOUNTINFO_PATH,
	.iomem_path = IOMEM_PATH,
	.mount = sys_mount,
};

static bool is_mounted(const struct daxmounts *now, const struct daxmount *m)
{
	size_t i;

	for (i = 0; i < now->count; i++)
		if (now->m[i].phys == m->phys)
			return true;
	return false;
}

int mount_run(const struct mount_env *env)
{
	static struct daxmounts named, now;
	char *cmdline;
	size_t i;
	int ret, first = 0;

	ret = file_read_string(env->cmdline_path, &cmdline);
	if (!ret) {
		ret = daxmounts_from_cmdline(cmdline, &named);
		free(cmdline);
	}
	if (!ret)
		ret = daxmounts_read(env->mountinfo_path, env->iomem_path, &now, NULL);
	if (ret) {
		log_err("mount: cannot tell what to mount: %s", strerror(-ret));
		return ret;
	}
	for (i = 0; i < named.count; i++) {
		const struct daxmount *m = &named.m[i];
		bool ro = !strncmp(m->options, "ro,", 3);

		if (is_mounted(&now, m))
			continue;
		/* The options start with ro or rw, which mount(2) takes as a flag */
		ret = env->mount(m->target, ro, m->options + strcspn(m->options, ",") + 1);
		if (ret) {
			log_err("mount: %s: %s; its region is untouched", m->target, strerror(-ret));
			if (!first)
				first = ret;
		} else
			log_info("mount: %s is back", m->target);
	}
	return first;
}
