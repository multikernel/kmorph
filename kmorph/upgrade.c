#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "kmorph/file.h"
#include "kmorph/log.h"
#include "kmorph/parse.h"
#include "kmorph/request.h"
#include "client.h"
#include "drain.h"
#include "freeze.h"
#include "upgrade.h"
#include "watch.h"

#define REQUEST_TIMEOUT_MS	2000
#define FENCE_START_MS		10000
#define FENCE_STEP_MS		100

static int online_cpus(size_t *count)
{
	struct cpulist cpus;
	char *text;
	int ret;

	ret = file_read_string("/sys/devices/system/cpu/online", &text);
	if (ret)
		return ret;
	ret = parse_cpulist(text, &cpus);
	free(text);
	if (ret)
		return ret;
	*count = cpus.count;
	cpulist_free(&cpus);
	return 0;
}

static void nap(unsigned int ms)
{
	struct timespec ts = { ms / 1000, (ms % 1000) * 1000000L };

	nanosleep(&ts, NULL);
}

const struct fence_wait_env fence_wait_default_env = {
	.online = online_cpus,
	.nap = nap,
	.start_ms = FENCE_START_MS,
	.step_ms = FENCE_STEP_MS,
};

/*
 * A CPU the successor stops leaves this kernel's online mask on its way
 * off, whether SDEI or the stop SGI reached it, and the fence stops them
 * one at a time. However long the whole fence takes, the first CPU is
 * gone soon after it starts.
 */
int fence_wait(const struct fence_wait_env *env, size_t before)
{
	unsigned int waited;
	size_t now;

	for (waited = 0; waited < env->start_ms; waited += env->step_ms) {
		if (!env->online(&now) && now < before)
			return 0;
		env->nap(env->step_ms);
	}
	return -ETIMEDOUT;
}

/* Filesystems frozen now need no journal replay when the successor mounts them. */
static int freeze_filesystems(struct freeze_set *set)
{
	char *mountinfo;
	int ret;

	ret = file_read_string("/proc/self/mountinfo", &mountinfo);
	if (ret)
		return ret;
	ret = freeze_collect(mountinfo, set);
	free(mountinfo);
	if (!ret)
		ret = freeze_all(&freeze_default_ops, set);
	if (ret)
		freeze_set_free(set);
	return ret;
}

int upgrade_run(const struct kmorph_config *cfg, const char *name, const struct mkfs *fs)
{
	char other[64], reply[128], reason[96];
	struct freeze_set frozen;
	size_t online;
	uint32_t id;
	int ret;

	if (mkfs_instance_id(fs, name, &id)) {
		log_err("upgrade: %s is not armed", name);
		return -ENOENT;
	}
	ret = mkfs_other_running(fs, name, other, sizeof(other));
	if (ret > 0) {
		log_err("upgrade: %s runs under this kernel too and would lose its host", other);
		return -EBUSY;
	}
	if (ret) {
		log_err("upgrade: cannot list instances: %s", strerror(-ret));
		return ret;
	}

	/* Before the freeze, which would otherwise last as long as the connections do */
	ret = drain_wait(&drain_default_env);
	if (ret)
		return ret;
	ret = watch_push(id, &cfg->devices);
	if (ret)
		log_warn("upgrade: the successor keeps the last network identity it got: %s",
			 strerror(-ret));
	/* What is still only in memory here would be lost with this kernel */
	sync();
	ret = freeze_filesystems(&frozen);
	if (ret) {
		log_err("upgrade: cannot freeze the filesystems: %s", strerror(-ret));
		return ret;
	}
	log_info("upgrade: froze %zu filesystems", frozen.count);
	/* The CPUs the fence will take, counted once nothing else changes them */
	ret = fence_wait_default_env.online(&online);
	if (ret) {
		log_err("upgrade: cannot tell which CPUs are online: %s", strerror(-ret));
		goto thaw;
	}
	ret = client_request(id, "handover\n", REQUEST_TIMEOUT_MS, reply, sizeof(reply));
	if (ret) {
		log_err("upgrade: no answer from kmorphd in %s: %s", name, strerror(-ret));
		goto thaw;
	}
	ret = request_parse_handover(reply, reason, sizeof(reason));
	if (ret == -EBUSY) {
		log_err("upgrade: successor refused: %s", reason);
		goto thaw;
	}
	if (ret) {
		log_err("upgrade: kmorphd answered '%.*s'", (int)strcspn(reply, "\n"), reply);
		goto thaw;
	}
	log_info("upgrade: successor accepted; it fences this kernel now");
	ret = fence_wait(&fence_wait_default_env, online);
	if (!ret) {
		/*
		 * There is no way back from here: what the successor stopped
		 * is gone for good, and it mounts the filesystems next. They
		 * stay frozen until the fence reaches this CPU too.
		 */
		log_info("upgrade: the fence has begun; this kernel stops with it");
		for (;;)
			pause();
	}
	log_err("upgrade: not fenced within %d s; this kernel stays host", FENCE_START_MS / 1000);
thaw:
	thaw_all(&freeze_default_ops, &frozen);
	freeze_set_free(&frozen);
	return ret;
}
