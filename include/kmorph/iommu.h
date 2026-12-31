#ifndef KMORPH_IOMMU_H
#define KMORPH_IOMMU_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define IORT_PATH "/sys/firmware/acpi/tables/IORT"
#define FDT_PATH "/sys/firmware/fdt"

/*
 * The IOMMUs behind the PCI devices of an arm64 machine, for the successor
 * to take over. On x86 its kernel finds them in the firmware's tables.
 *
 * The SMMUv3s and GICv3 ITSes of an arm64 machine are in the host tree in
 * the bindings of a firmware's device tree:
 *
 *   iommu@X { compatible = "arm,smmu-v3"; reg; #iommu-cells = <1>; phandle; }
 *   msi-controller@X { compatible = "arm,gic-v3-its"; status = "reserved"; ... }
 *   pci@N { linux,pci-domain = <N>; iommu-map; msi-map; }
 *
 * so that one reader serves a firmware's tree and the host tree of a
 * kernel that took over.
 */

#define SMMU_V3_COMPATIBLE "arm,smmu-v3"

struct iommu_unit {
	uint64_t base;
	uint64_t size;
	bool in_use;			/* by this kernel; only an SMMU may not be */
	/* Of an SMMU, named by the properties its driver knows */
	bool coherent;
	bool broken_prefetch;
	bool broken_page1;
};

struct iommu_units {
	struct iommu_unit *u;
	size_t count;
};

/* IDs from in on, count of them, are out on at the unit of that index */
struct id_range {
	uint32_t in;
	uint32_t out;
	uint32_t count;
	size_t unit;
};

struct id_map {
	struct id_range *r;
	size_t count;
	uint32_t mask;			/* of the IDs looked up */
};

struct pci_domain {
	uint32_t nr;
	struct id_map iommu;		/* requester ID to StreamID */
	struct id_map msi;		/* requester ID to DeviceID */
};

struct iommu_desc {
	struct iommu_units units;
	struct iommu_units itses;
	struct pci_domain *domains;
	size_t domain_count;
};

/* From the tables of ACPI firmware; no IORT describes nothing, which is no error. */
int iommu_read_acpi(const char *iort_path, const char *madt_path, struct iommu_desc *d);
/* From a flattened device tree; -ENOTUNIQ when PCI domains cannot be told apart. */
int iommu_read_fdt(const char *path, struct iommu_desc *d);
void iommu_desc_free(struct iommu_desc *d);

/* This kernel drives the SMMU at base; false when it was not described. */
bool iommu_desc_use(struct iommu_desc *d, uint64_t base);

/* Into an open node with two address and two size cells; IOMMUs not in use are left out. */
int iommu_desc_emit(void *fdt, const struct iommu_desc *d);

/* For the readers */
int iommu_unit_index(struct iommu_units *l, const struct iommu_unit *u, size_t *index);
int id_map_add(struct id_map *m, uint32_t in, uint32_t out, uint32_t count, size_t unit);
struct pci_domain *iommu_desc_domain(struct iommu_desc *d, uint32_t nr);

#endif
