#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "libfdt.h"
#include "kmorph/fdtutil.h"
#include "kmorph/iommu.h"

#define TRY(expr) do { int _r = (expr); if (_r) return _r; } while (0)

/*
 * Older arm64 hosts also emit their own ITS nodes under /chosen at
 * 0x6d6b0100 + index. The whole boot tree shares one phandle space.
 * Keep the two MAX_UNITS ranges here clear of the old host's range.
 */
#define ITS_PHANDLE(i) (0x6d6b0300 + (uint32_t)(i))
#define UNIT_PHANDLE(i) (0x6d6b0200 + (uint32_t)(i))
#define MAX_UNITS 0x100
/* Every AMD IOMMU has these registers; the driver finds out about more */
#define AMD_UNIT_SIZE 0x4000
#define FULL_MASK 0xffffffff

int iommu_unit_index(struct iommu_units *l, const struct iommu_unit *u, size_t *index)
{
	struct iommu_unit *grown;
	size_t i;

	for (i = 0; i < l->count; i++) {
		if (l->u[i].base == u->base) {
			*index = i;
			return 0;
		}
	}
	if (l->count == MAX_UNITS)
		return -E2BIG;
	grown = realloc(l->u, (l->count + 1) * sizeof(*grown));
	if (!grown)
		return -ENOMEM;
	l->u = grown;
	l->u[l->count] = *u;
	*index = l->count++;
	return 0;
}

int id_map_add(struct id_map *m, uint32_t in, uint32_t out, uint32_t count, size_t unit)
{
	struct id_range *grown = realloc(m->r, (m->count + 1) * sizeof(*grown));

	if (!grown)
		return -ENOMEM;
	m->r = grown;
	m->r[m->count++] = (struct id_range){ in, out, count, unit };
	return 0;
}

struct pci_domain *iommu_desc_domain(struct iommu_desc *d, uint32_t nr)
{
	struct pci_domain *grown;
	size_t i;

	for (i = 0; i < d->domain_count; i++)
		if (d->domains[i].nr == nr)
			return &d->domains[i];
	grown = realloc(d->domains, (d->domain_count + 1) * sizeof(*grown));
	if (!grown)
		return NULL;
	d->domains = grown;
	grown[d->domain_count] = (struct pci_domain){
		.nr = nr, .iommu.mask = FULL_MASK, .msi.mask = FULL_MASK,
	};
	return &grown[d->domain_count++];
}

void iommu_desc_free(struct iommu_desc *d)
{
	size_t i;

	for (i = 0; i < d->domain_count; i++) {
		free(d->domains[i].iommu.r);
		free(d->domains[i].msi.r);
	}
	free(d->domains);
	free(d->units.u);
	free(d->itses.u);
	free(d->amd.ivrs);
	memset(d, 0, sizeof(*d));
}

bool iommu_desc_use(struct iommu_desc *d, uint64_t base)
{
	size_t i;

	for (i = 0; i < d->units.count; i++) {
		if (d->units.u[i].base == base) {
			d->units.u[i].in_use = true;
			return true;
		}
	}
	return false;
}

bool iommu_desc_has_vtd(const struct iommu_desc *d)
{
	size_t i;

	for (i = 0; i < d->units.count; i++)
		if (d->units.u[i].kind == IOMMU_VTD)
			return true;
	return false;
}

bool iommu_desc_use_amd(struct iommu_desc *d)
{
	d->amd.in_use = d->amd.ivrs;
	return d->amd.in_use;
}

static int emit_flag(void *fdt, const char *name, bool set)
{
	return set ? fdt_property(fdt, name, NULL, 0) : 0;
}

static int emit_unit(void *fdt, const struct iommu_unit *u, uint32_t phandle)
{
	char node[32];

	snprintf(node, sizeof(node), "iommu@%llx", (unsigned long long)u->base);
	TRY(fdt_begin_node(fdt, node));
	TRY(fdt_property_string(fdt, "compatible",
				u->kind == IOMMU_VTD ? VTD_COMPATIBLE : SMMU_V3_COMPATIBLE));
	TRY(fdtutil_prop_reg(fdt, u->base, u->size));
	TRY(fdt_property_u32(fdt, "#iommu-cells", 1));
	TRY(emit_flag(fdt, "dma-coherent", u->coherent));
	TRY(emit_flag(fdt, "hisilicon,broken-prefetch-cmd", u->broken_prefetch));
	TRY(emit_flag(fdt, "cavium,cn9900-broken-page1-regspace", u->broken_page1));
	TRY(fdt_property_u32(fdt, "phandle", phandle));
	return fdt_end_node(fdt);
}

/* Reserved: the successor's GIC driver must not touch it while this kernel runs */
static int emit_its(void *fdt, const struct iommu_unit *u, uint32_t phandle)
{
	char node[40];

	snprintf(node, sizeof(node), "msi-controller@%llx", (unsigned long long)u->base);
	TRY(fdt_begin_node(fdt, node));
	TRY(fdt_property_string(fdt, "compatible", "arm,gic-v3-its"));
	TRY(fdt_property_string(fdt, "status", "reserved"));
	TRY(fdtutil_prop_reg(fdt, u->base, u->size));
	TRY(emit_flag(fdt, "msi-controller", true));
	TRY(fdt_property_u32(fdt, "#msi-cells", 1));
	TRY(fdt_property_u32(fdt, "phandle", phandle));
	return fdt_end_node(fdt);
}

static int emit_map(void *fdt, const char *name, const struct id_map *m,
		    const struct iommu_units *units, uint32_t phandles)
{
	char mask[32];
	fdt32_t *cells;
	size_t i, n = 0;
	int ret;

	cells = malloc((m->count + 1) * 4 * sizeof(*cells));
	if (!cells)
		return -ENOMEM;
	for (i = 0; i < m->count; i++) {
		if (!units->u[m->r[i].unit].in_use)
			continue;
		cells[n++] = cpu_to_fdt32(m->r[i].in);
		cells[n++] = cpu_to_fdt32(phandles + m->r[i].unit);
		cells[n++] = cpu_to_fdt32(m->r[i].out);
		cells[n++] = cpu_to_fdt32(m->r[i].count);
	}
	ret = n ? fdt_property(fdt, name, cells, n * sizeof(*cells)) : 0;
	free(cells);
	if (ret || !n || m->mask == FULL_MASK)
		return ret;
	snprintf(mask, sizeof(mask), "%s-mask", name);
	return fdt_property_u32(fdt, mask, m->mask);
}

static int emit_amd(void *fdt, const struct amd_iommus *amd)
{
	char node[32];

	snprintf(node, sizeof(node), "iommu@%llx", (unsigned long long)amd->base);
	TRY(fdt_begin_node(fdt, node));
	TRY(fdt_property_string(fdt, "compatible", AMD_VI_COMPATIBLE));
	TRY(fdtutil_prop_reg(fdt, amd->base, AMD_UNIT_SIZE));
	TRY(fdt_property(fdt, AMD_VI_IVRS, amd->ivrs, amd->len));
	return fdt_end_node(fdt);
}

int iommu_desc_emit(void *fdt, const struct iommu_desc *d)
{
	size_t i;

	if (d->amd.in_use)
		TRY(emit_amd(fdt, &d->amd));
	for (i = 0; i < d->units.count; i++)
		if (d->units.u[i].in_use)
			TRY(emit_unit(fdt, &d->units.u[i], UNIT_PHANDLE(i)));
	for (i = 0; i < d->itses.count; i++)
		TRY(emit_its(fdt, &d->itses.u[i], ITS_PHANDLE(i)));
	for (i = 0; i < d->domain_count; i++) {
		const struct pci_domain *p = &d->domains[i];
		char node[24];

		snprintf(node, sizeof(node), "pci@%x", p->nr);
		TRY(fdt_begin_node(fdt, node));
		TRY(fdt_property_u32(fdt, "linux,pci-domain", p->nr));
		TRY(emit_map(fdt, "iommu-map", &p->iommu, &d->units, UNIT_PHANDLE(0)));
		TRY(emit_map(fdt, "msi-map", &p->msi, &d->itses, ITS_PHANDLE(0)));
		TRY(fdt_end_node(fdt));
	}
	return 0;
}
