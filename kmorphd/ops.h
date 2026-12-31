#ifndef KMORPHD_OPS_H
#define KMORPHD_OPS_H

#include <stdbool.h>

#include "kmorph/devtree.h"
#include "kmorph/mkfs.h"
#include "kmorph/takeable.h"
#include "takeover.h"

#include "kmorph/memblock.h"
#include "kmorph/netsnap.h"
#include "kmorph/stlink.h"
#include "standby_link.h"

/*
 * The takeover operations bound to the kernel interfaces. Every path the
 * daemon touches is injectable, so the sequence runs against a fake tree
 * in tests.
 */
struct ops_env {
	const char *devtree_root;
	const char *sysfs_root;
	const char *iomem_path;
	const char *block_size_path;	/* for a kernel that does not publish its memory granule */
	const char *dump_path;		/* NULL: adopt the predecessor's memory at once */
	const char *dump_pending_path;	/* where the memory left for kmorph dump is recorded */
	const char *pci_bus;		/* the PCI bus in sysfs */
	const char *screen_driver;	/* drives the screen this kernel was handed; NULL: none */
	bool reset_devices;		/* reset each adopted device before its driver binds */
	int (*fence_fn)(int mk_id);
	const struct netsnap *network;	/* identity of the NICs to adopt; NULL: none */
	const struct netsnap_env *net_env;
	int (*net_collect)(struct netsnap *s);	/* the NICs this kernel has; NULL: not asked */
	const char *net_restored_path;	/* lists the interfaces put back, for the network manager */
	const struct stlink *standby_link;	/* NULL: the standby services had none */
	const struct standby_link_env *link_env;
	uint64_t next_memory;		/* the memory of a successor armed from here; 0: none */
	const char *pool_claim_path;	/* where the memory kept for its pool is recorded */
	const char *cmdline_path;	/* this kernel's command line, for the DAXFS regions; NULL: none */
};

struct ops {
	struct ops_env env;
	struct mkfs fs;
	struct self_info self;
	struct host_tree host;
	struct rangelist iommus;	/* the host's SMMUs, claimed once its DMA is stopped */
	struct cpulist faulty_cpus;	/* named in the kernel's faults node */
	struct takeable takeable;
	struct rangeset adoptable;	/* takeable memory the kernel can hot-add */
	struct rangelist pool_claims;	/* takeable memory kept for the next pool */
	struct rangeset daxfs;		/* regions of the DAXFS to mount again, never adopted */
	const struct pci_ids **foreign;	/* the predecessor's devices */
	size_t foreign_count;
	const struct pci_ids **undriven;	/* those it drove that no driver has bound yet */
	size_t undriven_count;
	size_t devices_adopted;
	bool drivers_held;		/* the PCI bus probes no driver */
	struct netsnap own_network;	/* the NICs the successor had before the fence */
};

int ops_init(struct ops *o, const struct ops_env *env);
void ops_free(struct ops *o);

int ops_fence(struct ops *o);
int ops_adopt_devices(struct ops *o);
/* Adopts the devices and puts the network identity back; the first failure of either. */
int ops_devices(struct ops *o);
/* Forgets the devices a driver has bound since; whether there were any. */
bool ops_update_undriven(struct ops *o);
int ops_adopt(struct ops *o);

/* Adapters for the state machine; on_state is left for the daemon to set. */
extern const struct takeover_ops ops_takeover_base;

#endif
