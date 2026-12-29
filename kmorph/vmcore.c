#include <errno.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "kmorph/devtree.h"
#include "kmorph/dt.h"
#include "kmorph/dump.h"
#include "kmorph/host_tree.h"
#include "kmorph/log.h"
#include "vmcore.h"

const struct vmcore_env vmcore_default_env = {
	.pending_path = DUMP_PENDING_PATH,
	.devtree_root = DEVTREE_ROOT,
	.mem_path = DUMP_MEM_PATH,
};

static int write_dump(const struct kmorph_config *cfg, const struct vmcore_env *env,
		      const struct rangeset *memory)
{
	struct host_tree host;
	struct dump_stats st;
	char path[PATH_MAX];
	int ret;

	snprintf(path, sizeof(path), "%s/chosen/%s", env->devtree_root, HOST_TREE_NODE);
	ret = host_tree_read(path, &host);
	if (ret) {
		log_err("no host tree at %s: %s", path, strerror(-ret));
		return ret;
	}
	/* A dump reader that goes away fails the dump, not this command */
	signal(SIGPIPE, SIG_IGN);
	ret = dump_vmcore(env->mem_path, memory, &host.vmcore, cfg->dump, &st);
	if (ret)
		log_err("dump to %s failed: %s; the memory stays unclaimed", cfg->dump,
			strerror(-ret));
	else
		log_info("predecessor memory dumped to %s: %llu MB in %zu ranges, %zu CPU notes, vmcoreinfo %s",
			 cfg->dump, (unsigned long long)rangeset_total(memory) >> 20,
			 memory->count, st.cpu_notes, st.vmcoreinfo ? "present" : "absent");
	host_tree_free(&host);
	return ret;
}

static int adopt(const struct mkfs *fs, const struct vmcore_env *env,
		 const struct rangeset *memory)
{
	struct cpulist none = { NULL, 0 };
	struct self_info self;
	void *dtbo;
	size_t len;
	int tx = -1, ret;

	ret = devtree_read_self(env->devtree_root, &self);
	if (ret) {
		log_err("cannot read this kernel's boot tree under %s: %s", env->devtree_root,
			strerror(-ret));
		return ret;
	}
	ret = dt_build_adopt(self.name, &none, memory, &dtbo, &len);
	if (!ret) {
		ret = mkfs_apply_overlay(fs, dtbo, len, &tx);
		free(dtbo);
	}
	if (ret)
		log_err("adopt overlay failed (tx %d): %s", tx, strerror(-ret));
	else
		log_info("adopted %llu MB (tx %d)",
			 (unsigned long long)rangeset_total(memory) >> 20, tx);
	self_info_free(&self);
	return ret;
}

int vmcore_run(const struct kmorph_config *cfg, const struct mkfs *fs,
	       const struct vmcore_env *env)
{
	struct rangeset memory = RANGESET_INIT, reap = RANGESET_INIT;
	int ret;

	ret = dump_pending_read(env->pending_path, &memory, &reap);
	if (ret == -ENOENT) {
		log_info("no dump is pending");
		return 0;
	}
	if (ret) {
		log_err("cannot read %s: %s", env->pending_path, strerror(-ret));
		return ret;
	}
	if (cfg->dump)
		ret = write_dump(cfg, env, &memory);
	else
		log_warn("dump is no longer set; adopting the memory without one");
	/* Arming waits for this, and must not wait for a dump that will not come */
	unlink(env->pending_path);
	if (!ret)
		ret = adopt(fs, env, &reap);
	rangeset_free(&memory);
	rangeset_free(&reap);
	return ret;
}
