#include <errno.h>
#include <stdlib.h>
#include <string.h>

#include "libfdt.h"
#include "kmorph/fdtutil.h"
#include "kmorph/file.h"
#include "kmorph/iommu.h"

static uint64_t read_cells(const fdt32_t *p, int cells)
{
	uint64_t v = 0;

	while (cells--)
		v = v << 32 | fdt32_to_cpu(*p++);
	return v;
}

static bool cells_valid(int address, int size)
{
	return address >= 1 && address <= 2 && size >= 1 && size <= 2;
}

/* One step up: an address on the bus node, as the bus above sees it */
static int translate(const void *fdt, int bus, int above, uint64_t *addr)
{
	int ac = fdt_address_cells(fdt, bus), sc = fdt_size_cells(fdt, bus);
	int pac = fdt_address_cells(fdt, above), len, step;
	const fdt32_t *r = fdt_getprop(fdt, bus, "ranges", &len);

	if (!len)
		return 0;
	if (!cells_valid(ac, sc) || !cells_valid(pac, 1))
		return -EINVAL;
	step = ac + pac + sc;
	for (len /= sizeof(*r); len >= step; len -= step, r += step) {
		uint64_t base = read_cells(r, ac), size = read_cells(r + ac + pac, sc);

		if (*addr >= base && *addr - base < size) {
			*addr = *addr - base + read_cells(r + ac, pac);
			return 0;
		}
	}
	return -ERANGE;
}

/*
 * The first register range, as a physical address. A bus without ranges
 * ends the walk: above the nodes of a host tree there is only /chosen,
 * and their addresses are physical already.
 */
static int read_unit_reg(const void *fdt, int node, struct iommu_unit *u)
{
	int bus = fdt_parent_offset(fdt, node), ac, sc, len, ret = 0;
	const fdt32_t *reg = fdt_getprop(fdt, node, "reg", &len);

	if (!reg || bus < 0)
		return -EINVAL;
	ac = fdt_address_cells(fdt, bus);
	sc = fdt_size_cells(fdt, bus);
	if (!cells_valid(ac, sc) || len < (int)((ac + sc) * sizeof(*reg)))
		return -EINVAL;
	u->base = read_cells(reg, ac);
	u->size = read_cells(reg + ac, sc);
	while (!ret && bus > 0 && fdt_getprop(fdt, bus, "ranges", NULL)) {
		int above = fdt_parent_offset(fdt, bus);

		ret = above < 0 ? -EINVAL : translate(fdt, bus, above, &u->base);
		bus = above;
	}
	return ret;
}

/* As the kernel has it: the nearest of the node and those above that says */
static bool is_coherent(const void *fdt, int node)
{
	for (; node >= 0; node = fdt_parent_offset(fdt, node)) {
		if (fdt_getprop(fdt, node, "dma-coherent", NULL))
			return true;
		if (fdt_getprop(fdt, node, "dma-noncoherent", NULL))
			return false;
	}
	return false;
}

static int add_unit(const void *fdt, int node, struct iommu_units *units, size_t *index)
{
	bool vtd = !fdt_node_check_compatible(fdt, node, VTD_COMPATIBLE);
	struct iommu_unit u = {
		.kind = vtd ? IOMMU_VTD : IOMMU_SMMU_V3,
		.in_use = vtd,
		.coherent = is_coherent(fdt, node),
		.broken_prefetch = fdt_getprop(fdt, node, "hisilicon,broken-prefetch-cmd", NULL),
		.broken_page1 = fdt_getprop(fdt, node, "cavium,cn9900-broken-page1-regspace",
					    NULL),
	};
	int ret = read_unit_reg(fdt, node, &u);

	return ret ? ret : iommu_unit_index(units, &u, index);
}

/* Entries for a unit of another kind are left out */
static int read_map(const void *fdt, int pci, const char *name, const char *compatible,
		    struct iommu_units *units, struct id_map *out)
{
	int len, ret;
	const fdt32_t *c = fdt_getprop(fdt, pci, name, &len);

	if (!c)
		return 0;
	if (len % (4 * sizeof(*c)))
		return -EINVAL;
	for (len /= sizeof(*c); len; len -= 4, c += 4) {
		int node = fdt_node_offset_by_phandle(fdt, fdt32_to_cpu(c[1]));
		size_t unit;

		if (node < 0 || fdt_node_check_compatible(fdt, node, compatible))
			continue;
		ret = add_unit(fdt, node, units, &unit);
		if (!ret)
			ret = id_map_add(out, fdt32_to_cpu(c[0]), fdt32_to_cpu(c[2]),
					 fdt32_to_cpu(c[3]), unit);
		if (ret)
			return ret;
	}
	return 0;
}

static void read_mask(const void *fdt, int pci, const char *name, struct id_map *m)
{
	int len;
	const fdt32_t *c = fdt_getprop(fdt, pci, name, &len);

	if (c && len == sizeof(*c))
		m->mask = fdt32_to_cpu(*c);
}

/* An msi-parent takes every requester ID for the DeviceID */
static int read_msi_parent(const void *fdt, int pci, struct iommu_units *units,
			   struct id_map *out)
{
	int len, node, ret;
	const fdt32_t *c = fdt_getprop(fdt, pci, "msi-parent", &len);
	size_t unit;

	if (!c || len < (int)sizeof(*c))
		return 0;
	node = fdt_node_offset_by_phandle(fdt, fdt32_to_cpu(*c));
	if (node < 0 || fdt_node_check_compatible(fdt, node, "arm,gic-v3-its"))
		return 0;
	ret = add_unit(fdt, node, units, &unit);
	return ret ? ret : id_map_add(out, 0, 0, 0x10000, unit);
}

static bool is_pci(const void *fdt, int node)
{
	const char *type = fdt_getprop(fdt, node, "device_type", NULL);
	const char *status = fdt_getprop(fdt, node, "status", NULL);

	if (status && strcmp(status, "okay") && strcmp(status, "ok"))
		return false;
	return (type && !strcmp(type, "pci")) || fdt_getprop(fdt, node, "linux,pci-domain", NULL);
}

static int read_pci(const void *fdt, int node, struct iommu_desc *d, bool *unnumbered)
{
	int len, ret;
	const fdt32_t *nr = fdt_getprop(fdt, node, "linux,pci-domain", &len);
	struct pci_domain *p;

	if (!fdt_getprop(fdt, node, "iommu-map", NULL) &&
	    !fdt_getprop(fdt, node, "msi-map", NULL) &&
	    !fdt_getprop(fdt, node, "msi-parent", NULL))
		return 0;
	/* The kernel numbers them as it finds them, which for one alone is 0 */
	if (!nr || len != sizeof(*nr)) {
		if (*unnumbered || d->domain_count)
			return -ENOTUNIQ;
		*unnumbered = true;
	} else if (*unnumbered) {
		return -ENOTUNIQ;
	}
	p = iommu_desc_domain(d, nr ? fdt32_to_cpu(*nr) : 0);
	if (!p)
		return -ENOMEM;
	ret = read_map(fdt, node, "iommu-map", SMMU_V3_COMPATIBLE, &d->units, &p->iommu);
	if (!ret)
		ret = read_map(fdt, node, "iommu-map", VTD_COMPATIBLE, &d->units, &p->iommu);
	if (!ret && fdt_getprop(fdt, node, "msi-map", NULL))
		ret = read_map(fdt, node, "msi-map", "arm,gic-v3-its", &d->itses, &p->msi);
	else if (!ret)
		ret = read_msi_parent(fdt, node, &d->itses, &p->msi);
	read_mask(fdt, node, "iommu-map-mask", &p->iommu);
	read_mask(fdt, node, "msi-map-mask", &p->msi);
	return ret;
}

static int read_amd(const void *fdt, struct iommu_desc *d)
{
	int len, node = fdt_node_offset_by_compatible(fdt, -1, AMD_VI_COMPATIBLE);
	const void *ivrs = node < 0 ? NULL : fdt_getprop(fdt, node, AMD_VI_IVRS, &len);

	return ivrs ? iommu_desc_set_ivrs(d, ivrs, len) : 0;
}

int iommu_read_fdt(const char *path, struct iommu_desc *d)
{
	bool unnumbered = false;
	void *fdt;
	size_t len, i;
	int node, ret;

	memset(d, 0, sizeof(*d));
	ret = file_read(path, &fdt, &len);
	if (ret)
		return ret;
	ret = fdtutil_check(fdt, len);
	for (node = 0; !ret && node >= 0; node = fdt_next_node(fdt, node, NULL))
		if (is_pci(fdt, node))
			ret = read_pci(fdt, node, d, &unnumbered);
	if (!ret)
		ret = read_amd(fdt, d);
	free(fdt);
	for (i = 0; i < d->itses.count; i++)
		d->itses.u[i].in_use = true;
	if (ret)
		iommu_desc_free(d);
	return ret;
}
