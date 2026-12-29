#ifndef KMORPH_IOMMU_H
#define KMORPH_IOMMU_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define IORT_PATH "/sys/firmware/acpi/tables/IORT"
#define DMAR_PATH "/sys/firmware/acpi/tables/DMAR"
#define IVRS_PATH "/sys/firmware/acpi/tables/IVRS"
#define FDT_PATH "/sys/firmware/fdt"

/*
 * The IOMMUs behind the machine's PCI devices, for the successor to take
 * over.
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
 *
 * Intel's VT-d units have a map too. It takes a requester ID to itself, as
 * the firmware's table names functions by the bridges above them, which a
 * successor does not have:
 *
 *   iommu@X { compatible = "multikernel,vtd"; reg; #iommu-cells = <1>; phandle; }
 *
 * AMD's are one node for all, at the address of the first. The successor's
 * driver parses the firmware's table itself:
 *
 *   iommu@X { compatible = "multikernel,amd-vi"; reg; multikernel,ivrs = [...]; }
 */

#define SMMU_V3_COMPATIBLE "arm,smmu-v3"
#define VTD_COMPATIBLE "multikernel,vtd"
#define AMD_VI_COMPATIBLE "multikernel,amd-vi"
#define AMD_VI_IVRS "multikernel,ivrs"

enum iommu_kind {
	IOMMU_SMMU_V3,
	IOMMU_VTD,
};

struct iommu_unit {
	enum iommu_kind kind;		/* of no meaning for an ITS */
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
	struct id_map iommu;		/* requester ID to StreamID, or to itself */
	struct id_map msi;		/* requester ID to DeviceID */
};

struct amd_iommus {
	void *ivrs;			/* NULL when the machine has none */
	size_t len;
	uint64_t base;
	bool in_use;
};

struct iommu_desc {
	struct iommu_units units;
	struct iommu_units itses;
	struct pci_domain *domains;
	size_t domain_count;
	struct amd_iommus amd;
};

/* From the tables of ACPI firmware; no IORT describes nothing, which is no error. */
int iommu_read_acpi(const char *iort_path, const char *madt_path, struct iommu_desc *d);
/*
 * Adds Intel's with the functions under pci_root; a table that is missing
 * or broken describes nothing.
 */
int iommu_read_dmar(const char *path, const char *pci_root, struct iommu_desc *d);
/* Adds AMD's; a table that is missing or names no unit describes nothing. */
int iommu_read_ivrs(const char *path, struct iommu_desc *d);
/* From a flattened device tree; -ENOTUNIQ when PCI domains cannot be told apart. */
int iommu_read_fdt(const char *path, struct iommu_desc *d);
void iommu_desc_free(struct iommu_desc *d);

/* This kernel drives the SMMU at base; false when it was not described. */
bool iommu_desc_use(struct iommu_desc *d, uint64_t base);

/* This kernel drives a VT-d unit; false when none was described. */
bool iommu_desc_has_vtd(const struct iommu_desc *d);
/* This kernel drives AMD's; false when they were not described. */
bool iommu_desc_use_amd(struct iommu_desc *d);

/* Into an open node with two address and two size cells; IOMMUs not in use are left out. */
int iommu_desc_emit(void *fdt, const struct iommu_desc *d);

/* For the readers */
int iommu_unit_index(struct iommu_units *l, const struct iommu_unit *u, size_t *index);
int id_map_add(struct id_map *m, uint32_t in, uint32_t out, uint32_t count, size_t unit);
int iommu_desc_set_ivrs(struct iommu_desc *d, const void *table, size_t len);
struct pci_domain *iommu_desc_domain(struct iommu_desc *d, uint32_t nr);

#endif
