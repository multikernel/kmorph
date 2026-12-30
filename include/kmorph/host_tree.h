#ifndef KMORPH_HOST_TREE_H
#define KMORPH_HOST_TREE_H

#include "kmorph/crashinfo.h"
#include "kmorph/iommu.h"
#include "kmorph/parse.h"
#include "kmorph/pci.h"
#include "kmorph/ranges.h"

/*
 * The host tree: what the machine holds, as the predecessor's user space
 * sees it. It travels as the multikernel,host-tree node of the
 * instance-create overlay's chosen node, and the kernel places it under
 * the successor's boot /chosen. The successor kernel enumerates its
 * possible CPUs from cpus at boot; after a takeover the successor's user
 * space takes everything here it does not own.
 *
 *   multikernel,host-tree {
 *       #address-cells = <2>; #size-cells = <2>;
 *       cpus = <u64 ...>;
 *       memory@X { device_type = "memory"; reg = <base size>; } ...
 *       devices { pci_dddd_bb_ss_f { device-type = "pci"; pci-id;
 *                                   vendor-id; device-id; class-code;
 *                                   driver;    if one was bound
 *                                 } ... }
 *       iommu@X, msi-controller@X, pci@N    see iommu.h
 *       vmcore {                       optional: what a vmcore needs
 *           #address-cells = <2>; #size-cells = <2>;
 *           page-offset = <u64>;       beyond the memory itself
 *           vmcoreinfo { reg = <paddr size>; };
 *           cpu-notes  { reg = <paddr size> ...; };   entry i: Linux CPU i
 *       };
 *   }
 *
 * A kernel that fences a predecessor shows the CPUs a fatal hardware
 * error has condemned beside the host tree, as chosen/multikernel,faults
 * with a cpus property of the same shape.
 */

#define HOST_TREE_NODE "multikernel,host-tree"
#define HOST_TREE_DIR DEVTREE_CHOSEN "/" HOST_TREE_NODE
#define DEVTREE_CHOSEN "/proc/device-tree/chosen"
#define FAULTS_NODE "multikernel,faults"

struct host_tree {
	struct cpulist cpus;
	struct rangeset ram;
	struct pci_list devices;
	struct vmcore_info vmcore;
	const struct iommu_desc *iommus;	/* to emit; not owned, and not read back */
};

/* Properties and subnodes of the node, into a node open on fdt. */
int host_tree_emit(void *fdt, const struct host_tree *ht);
/* The node as /proc/device-tree exposes it: a directory of files. */
int host_tree_read(const char *dir, struct host_tree *ht);
void host_tree_free(struct host_tree *ht);

/* The CPUs a faults node names; a missing node names none. */
int faults_read(const char *dir, struct cpulist *cpus);

#endif
