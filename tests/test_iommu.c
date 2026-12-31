#include <limits.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

#include "test.h"
#include "libfdt.h"
#include "iort_helpers.h"
#include "kmorph/fdtutil.h"
#include "kmorph/file.h"
#include "kmorph/iommu.h"

static char iort_path[] = "/tmp/kmorph-test-iort-XXXXXX";
static char madt_path[] = "/tmp/kmorph-test-madt-XXXXXX";
static char fdt_path[] = "/tmp/kmorph-test-fdt-XXXXXX";

static struct acpi_table iort, madt;

static int read_tables(struct iommu_desc *d)
{
	CHECK_EQ(file_write(iort_path, iort.b, iort.len), 0);
	CHECK_EQ(file_write(madt_path, madt.b, madt.len), 0);
	return iommu_read_acpi(iort_path, madt_path, d);
}

static void begin_tables(void)
{
	iort_begin(&iort);
	acpi_begin(&madt, "APIC", 44);
	madt_put_its(&madt, 0, 0x8080000);
	madt_put_its(&madt, 1, 0x90080000);
}

static void check_range(const struct id_map *m, size_t i, uint32_t in, uint32_t out,
			uint32_t count, size_t unit)
{
	CHECK(i < m->count);
	if (i >= m->count)
		return;
	CHECK_EQ(m->r[i].in, in);
	CHECK_EQ(m->r[i].out, out);
	CHECK_EQ(m->r[i].count, count);
	CHECK_EQ(m->r[i].unit, unit);
}

static void acpi_maps_requesters_through_the_smmu_to_the_its(void)
{
	struct iommu_desc d;
	uint32_t its, smmu, root;

	begin_tables();
	its = iort_its_group(&iort, 1);
	smmu = iort_smmu3(&iort, 0x9050000, 1, 0);
	iort_map(&iort, smmu, 0x10000, 0xffff, 0x50000, its, 0);
	iort_map(&iort, smmu, 0, 0, 0x7, its, 1);	/* the SMMU's own MSI */
	root = iort_pci_root(&iort, 2);
	iort_map(&iort, root, 0x100, 0xff, 0x10100, smmu, 0);

	CHECK_EQ(read_tables(&d), 0);
	CHECK_EQ(d.units.count, 1);
	CHECK_EQ(d.units.u[0].base, 0x9050000);
	CHECK_EQ(d.units.u[0].size, 0x20000);
	CHECK(d.units.u[0].coherent);
	CHECK(!d.units.u[0].broken_page1 && !d.units.u[0].broken_prefetch);
	CHECK_EQ(d.itses.count, 1);
	CHECK_EQ(d.itses.u[0].base, 0x90080000);
	CHECK_EQ(d.domain_count, 1);
	CHECK_EQ(d.domains[0].nr, 2);
	CHECK_EQ(d.domains[0].iommu.count, 1);
	check_range(&d.domains[0].iommu, 0, 0x100, 0x10100, 0x100, 0);
	CHECK_EQ(d.domains[0].msi.count, 1);
	check_range(&d.domains[0].msi, 0, 0x100, 0x50100, 0x100, 0);
	iommu_desc_free(&d);
}

static void acpi_splits_a_range_over_the_itses_behind_the_smmu(void)
{
	struct iommu_desc d;
	uint32_t a, b, smmu, root;

	begin_tables();
	a = iort_its_group(&iort, 0);
	b = iort_its_group(&iort, 1);
	smmu = iort_smmu3(&iort, 0x9050000, 0, 0);
	iort_map(&iort, smmu, 0, 0x7fff, 0, a, 0);
	iort_map(&iort, smmu, 0x8000, 0x7fff, 0x100000, b, 0);
	root = iort_pci_root(&iort, 0);
	iort_map(&iort, root, 0, 0xffff, 0, smmu, 0);

	CHECK_EQ(read_tables(&d), 0);
	CHECK(!d.units.u[0].coherent);
	CHECK_EQ(d.domains[0].msi.count, 2);
	check_range(&d.domains[0].msi, 0, 0, 0, 0x8000, 0);
	check_range(&d.domains[0].msi, 1, 0x8000, 0x100000, 0x8000, 1);
	iommu_desc_free(&d);
}

static void acpi_without_an_smmu_maps_to_the_its(void)
{
	struct iommu_desc d;
	uint32_t its, root;

	begin_tables();
	its = iort_its_group(&iort, 0);
	root = iort_pci_root(&iort, 0);
	iort_map(&iort, root, 0, 0xffffffff, 0, its, 0);
	CHECK_EQ(read_tables(&d), 0);
	CHECK_EQ(d.units.count, 0);
	CHECK_EQ(d.domains[0].iommu.count, 0);
	check_range(&d.domains[0].msi, 0, 0, 0, 0x10000, 0);
	iommu_desc_free(&d);
}

static void acpi_describes_no_smmuv2_but_the_its_behind_it(void)
{
	struct iommu_desc d;
	uint32_t its, smmu, root;

	begin_tables();
	its = iort_its_group(&iort, 0);
	smmu = iort_node(&iort, 3, 76);
	iort_map(&iort, smmu, 0, 0xffff, 0x20000, its, 0);
	root = iort_pci_root(&iort, 0);
	iort_map(&iort, root, 0, 0xffff, 0, smmu, 0);
	CHECK_EQ(read_tables(&d), 0);
	CHECK_EQ(d.units.count, 0);
	CHECK_EQ(d.domains[0].iommu.count, 0);
	check_range(&d.domains[0].msi, 0, 0, 0x20000, 0x10000, 0);
	iommu_desc_free(&d);
}

static void acpi_names_the_quirks_of_a_model(void)
{
	struct iommu_desc d;
	uint32_t hisi, cavium, root;

	begin_tables();
	hisi = iort_smmu3(&iort, 0xa0000000, 0, 1);
	cavium = iort_smmu3(&iort, 0xb0000000, 0, 2);
	root = iort_pci_root(&iort, 0);
	iort_map(&iort, root, 0, 0xff, 0, hisi, 0);
	iort_map(&iort, root, 0x100, 0xff, 0, cavium, 0);
	CHECK_EQ(read_tables(&d), 0);
	CHECK_EQ(d.units.count, 2);
	CHECK(d.units.u[0].broken_prefetch && !d.units.u[0].broken_page1);
	CHECK(d.units.u[1].broken_page1 && !d.units.u[1].broken_prefetch);
	CHECK_EQ(d.units.u[1].size, 0x10000);
	iommu_desc_free(&d);
}

/* Firmware that gives the number of IDs, where the table wants it minus one */
static void acpi_gives_a_disputed_id_to_the_range_it_starts(void)
{
	struct iommu_desc d;
	uint32_t its, root;

	begin_tables();
	its = iort_its_group(&iort, 0);
	root = iort_pci_root(&iort, 0);
	iort_map(&iort, root, 0, 0x100, 0, its, 0);
	iort_map(&iort, root, 0x100, 0x100, 0x5000, its, 0);
	CHECK_EQ(read_tables(&d), 0);
	check_range(&d.domains[0].msi, 0, 0, 0, 0x100, 0);
	check_range(&d.domains[0].msi, 1, 0x100, 0x5000, 0x101, 0);
	iommu_desc_free(&d);
}

static void acpi_skips_an_its_the_madt_lacks(void)
{
	struct iommu_desc d;
	uint32_t its, root;

	begin_tables();
	its = iort_its_group(&iort, 9);
	root = iort_pci_root(&iort, 0);
	iort_map(&iort, root, 0, 0xffff, 0, its, 0);
	CHECK_EQ(read_tables(&d), 0);
	CHECK_EQ(d.itses.count, 0);
	CHECK_EQ(d.domains[0].msi.count, 0);
	iommu_desc_free(&d);
}

static void acpi_without_an_iort_describes_nothing(void)
{
	struct iommu_desc d;

	CHECK_EQ(iommu_read_acpi("/nonexistent", madt_path, &d), 0);
	CHECK_EQ(d.domain_count, 0);
}

static void a_malformed_iort_is_rejected(void)
{
	struct iommu_desc d;
	uint32_t its, root;
	size_t full;

	begin_tables();
	its = iort_its_group(&iort, 0);
	root = iort_pci_root(&iort, 0);
	iort_map(&iort, root, 0, 0xffff, 0, its, 0);
	full = iort.len;
	iort.len = full - 1;			/* shorter than it says */
	CHECK_EQ(read_tables(&d), -EINVAL);
	acpi_put32(&iort, 4, iort.len);		/* a node past the end */
	CHECK_EQ(read_tables(&d), -EINVAL);
	iort.len = full;
	acpi_put32(&iort, 4, full);
	acpi_put32(&iort, root + 8, 0x10000000);	/* more mappings than fit */
	CHECK_EQ(read_tables(&d), -EINVAL);
	acpi_put32(&iort, root + 8, 1);
	CHECK_EQ(read_tables(&d), 0);
	iommu_desc_free(&d);
}

static int put_u32s(void *fdt, const char *name, const uint32_t *v, size_t n)
{
	fdt32_t cells[16];
	size_t i;

	for (i = 0; i < n; i++)
		cells[i] = cpu_to_fdt32(v[i]);
	return fdt_property(fdt, name, cells, n * sizeof(*cells));
}

#define PUT_U32S(fdt, name, ...) do {						\
	uint32_t v_[] = { __VA_ARGS__ };					\
	CHECK_EQ(put_u32s(fdt, name, v_, sizeof(v_) / sizeof(*v_)), 0);	\
} while (0)

/* An SMMU on a bus with an offset, and an ITS in the GIC's node */
static int build_firmware_tree(void *fdt, void *arg)
{
	int bridges = *(int *)arg, i;

	CHECK_EQ(fdt_begin_node(fdt, ""), 0);
	PUT_U32S(fdt, "#address-cells", 2);
	PUT_U32S(fdt, "#size-cells", 2);

	CHECK_EQ(fdt_begin_node(fdt, "soc"), 0);
	PUT_U32S(fdt, "#address-cells", 1);
	PUT_U32S(fdt, "#size-cells", 1);
	PUT_U32S(fdt, "ranges", 0x0, 0x1, 0x40000000, 0x10000000);
	CHECK_EQ(fdt_begin_node(fdt, "iommu@50000"), 0);
	CHECK_EQ(fdt_property_string(fdt, "compatible", "arm,smmu-v3"), 0);
	PUT_U32S(fdt, "reg", 0x50000, 0x20000);
	CHECK_EQ(fdt_property(fdt, "dma-coherent", NULL, 0), 0);
	PUT_U32S(fdt, "phandle", 5);
	CHECK_EQ(fdt_end_node(fdt), 0);
	CHECK_EQ(fdt_begin_node(fdt, "iommu@90000"), 0);
	CHECK_EQ(fdt_property_string(fdt, "compatible", "arm,mmu-500"), 0);
	PUT_U32S(fdt, "reg", 0x90000, 0x10000);
	PUT_U32S(fdt, "phandle", 7);
	CHECK_EQ(fdt_end_node(fdt), 0);
	CHECK_EQ(fdt_end_node(fdt), 0);

	CHECK_EQ(fdt_begin_node(fdt, "intc@8000000"), 0);
	PUT_U32S(fdt, "#address-cells", 2);
	PUT_U32S(fdt, "#size-cells", 2);
	CHECK_EQ(fdt_property(fdt, "ranges", NULL, 0), 0);
	CHECK_EQ(fdt_begin_node(fdt, "its@8080000"), 0);
	CHECK_EQ(fdt_property_string(fdt, "compatible", "arm,gic-v3-its"), 0);
	PUT_U32S(fdt, "reg", 0, 0x8080000, 0, 0x20000);
	PUT_U32S(fdt, "phandle", 6);
	CHECK_EQ(fdt_end_node(fdt), 0);
	CHECK_EQ(fdt_end_node(fdt), 0);

	CHECK_EQ(fdt_begin_node(fdt, "pcie@1"), 0);
	CHECK_EQ(fdt_property_string(fdt, "device_type", "pci"), 0);
	PUT_U32S(fdt, "linux,pci-domain", 3);
	PUT_U32S(fdt, "iommu-map", 0, 5, 0x100, 0x8000, 0x8000, 7, 0, 0x8000);
	PUT_U32S(fdt, "iommu-map-mask", 0xfff8);
	PUT_U32S(fdt, "msi-map", 0, 6, 0x200, 0x10000);
	CHECK_EQ(fdt_end_node(fdt), 0);
	for (i = 0; i < bridges; i++) {
		char node[16];

		snprintf(node, sizeof(node), "pcie@%d", i + 2);
		CHECK_EQ(fdt_begin_node(fdt, node), 0);
		CHECK_EQ(fdt_property_string(fdt, "device_type", "pci"), 0);
		PUT_U32S(fdt, "msi-parent", 6);
		CHECK_EQ(fdt_end_node(fdt), 0);
	}
	return fdt_end_node(fdt);
}

static void put_firmware_tree(int unnumbered)
{
	void *fdt;
	size_t len;

	CHECK_EQ(fdtutil_build(build_firmware_tree, &unnumbered, &fdt, &len), 0);
	CHECK_EQ(file_write(fdt_path, fdt, len), 0);
	free(fdt);
}

static void check_firmware_desc(const struct iommu_desc *d)
{
	CHECK_EQ(d->units.count, 1);
	CHECK_EQ(d->units.u[0].base, 0x140050000);
	CHECK_EQ(d->units.u[0].size, 0x20000);
	CHECK(d->units.u[0].coherent);
	CHECK_EQ(d->itses.count, 1);
	CHECK_EQ(d->itses.u[0].base, 0x8080000);
	CHECK_EQ(d->domain_count, 1);
	CHECK_EQ(d->domains[0].nr, 3);
	CHECK_EQ(d->domains[0].iommu.count, 1);	/* not the SMMUv2's */
	check_range(&d->domains[0].iommu, 0, 0, 0x100, 0x8000, 0);
	CHECK_EQ(d->domains[0].iommu.mask, 0xfff8);
	CHECK_EQ(d->domains[0].msi.mask, 0xffffffff);
	check_range(&d->domains[0].msi, 0, 0, 0x200, 0x10000, 0);
}

static void a_firmware_tree_gives_physical_addresses_and_its_maps(void)
{
	struct iommu_desc d;

	put_firmware_tree(0);
	CHECK_EQ(iommu_read_fdt(fdt_path, &d), 0);
	check_firmware_desc(&d);
	iommu_desc_free(&d);
	CHECK_EQ(iommu_read_fdt("/nonexistent", &d), -ENOENT);
}

static void bridges_without_a_domain_cannot_be_told_apart(void)
{
	struct iommu_desc d;

	put_firmware_tree(1);
	CHECK_EQ(iommu_read_fdt(fdt_path, &d), -ENOTUNIQ);
}

static int build_host_tree(void *fdt, void *arg)
{
	CHECK_EQ(fdt_begin_node(fdt, ""), 0);
	CHECK_EQ(fdt_begin_node(fdt, "chosen"), 0);
	CHECK_EQ(fdt_begin_node(fdt, "multikernel,host-tree"), 0);
	PUT_U32S(fdt, "#address-cells", 2);
	PUT_U32S(fdt, "#size-cells", 2);
	if (iommu_desc_emit(fdt, arg))
		return -FDT_ERR_NOSPACE;
	CHECK_EQ(fdt_end_node(fdt), 0);
	CHECK_EQ(fdt_end_node(fdt), 0);
	return fdt_end_node(fdt);
}

static void write_host_tree(struct iommu_desc *d)
{
	void *fdt;
	size_t len;

	CHECK_EQ(fdtutil_build(build_host_tree, d, &fdt, &len), 0);
	CHECK_EQ(file_write(fdt_path, fdt, len), 0);
	free(fdt);
}

static void its_handles_avoid_the_predecessors_range(void)
{
	struct iommu_desc d;
	const fdt32_t *map;
	void *fdt;
	size_t len;
	int node, bytes, found = 0;

	put_firmware_tree(0);
	CHECK_EQ(iommu_read_fdt(fdt_path, &d), 0);
	CHECK_EQ(fdtutil_build(build_host_tree, &d, &fdt, &len), 0);
	for (node = 0; node >= 0; node = fdt_next_node(fdt, node, NULL)) {
		map = fdt_getprop(fdt, node, "msi-map", &bytes);
		if (!map)
			continue;
		CHECK_EQ(bytes % 16, 0);
		for (int i = 0; i < bytes / 16; i++) {
			uint32_t h = fdt32_to_cpu(map[4 * i + 1]);
			int its = fdt_node_offset_by_phandle(fdt, h);

			CHECK(h < 0x6d6b0100 || h >= 0x6d6b0200);
			CHECK(its >= 0);
			CHECK_EQ(fdt_node_check_compatible(fdt, its, "arm,gic-v3-its"), 0);
			found++;
		}
	}
	CHECK(found > 0);
	free(fdt);
	iommu_desc_free(&d);
}

/* What a successor passes on is what it was told */
static void a_host_tree_reads_back_as_it_was_written(void)
{
	struct iommu_desc d, again;

	put_firmware_tree(0);
	CHECK_EQ(iommu_read_fdt(fdt_path, &d), 0);
	CHECK(iommu_desc_use(&d, 0x140050000));
	write_host_tree(&d);
	iommu_desc_free(&d);
	CHECK_EQ(iommu_read_fdt(fdt_path, &again), 0);
	check_firmware_desc(&again);
	iommu_desc_free(&again);
}

static void an_smmu_this_kernel_does_not_drive_is_left_out(void)
{
	struct iommu_desc d, again;

	put_firmware_tree(0);
	CHECK_EQ(iommu_read_fdt(fdt_path, &d), 0);
	CHECK(!iommu_desc_use(&d, 0x50000));
	write_host_tree(&d);
	iommu_desc_free(&d);
	CHECK_EQ(iommu_read_fdt(fdt_path, &again), 0);
	CHECK_EQ(again.units.count, 0);
	CHECK_EQ(again.domains[0].iommu.count, 0);
	CHECK_EQ(again.domains[0].msi.count, 1);
	iommu_desc_free(&again);
}

TEST_MAIN({
	close(mkstemp(iort_path));
	close(mkstemp(madt_path));
	close(mkstemp(fdt_path));
	RUN(acpi_maps_requesters_through_the_smmu_to_the_its);
	RUN(acpi_splits_a_range_over_the_itses_behind_the_smmu);
	RUN(acpi_without_an_smmu_maps_to_the_its);
	RUN(acpi_describes_no_smmuv2_but_the_its_behind_it);
	RUN(acpi_names_the_quirks_of_a_model);
	RUN(acpi_gives_a_disputed_id_to_the_range_it_starts);
	RUN(acpi_skips_an_its_the_madt_lacks);
	RUN(acpi_without_an_iort_describes_nothing);
	RUN(a_malformed_iort_is_rejected);
	RUN(a_firmware_tree_gives_physical_addresses_and_its_maps);
	RUN(bridges_without_a_domain_cannot_be_told_apart);
	RUN(its_handles_avoid_the_predecessors_range);
	RUN(a_host_tree_reads_back_as_it_was_written);
	RUN(an_smmu_this_kernel_does_not_drive_is_left_out);
	unlink(iort_path);
	unlink(madt_path);
	unlink(fdt_path);
})
