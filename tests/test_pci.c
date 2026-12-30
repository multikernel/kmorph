#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

#include "test.h"
#include "kmorph/file.h"
#include "kmorph/pci.h"

static char root[] = "/tmp/kmorph-test-pci-XXXXXX";

static void reads_vendor_and_device_from_sysfs(void)
{
	char path[512];
	struct pci_ids ids;

	snprintf(path, sizeof(path), "%s/0000:09:00.0", root);
	mkdir(path, 0755);
	snprintf(path, sizeof(path), "%s/0000:09:00.0/vendor", root);
	CHECK_EQ(file_write(path, "0x1af4\n", 7), 0);
	snprintf(path, sizeof(path), "%s/0000:09:00.0/device", root);
	CHECK_EQ(file_write(path, "0x1041\n", 7), 0);
	snprintf(path, sizeof(path), "%s/0000:09:00.0/class", root);
	CHECK_EQ(file_write(path, "0x020000\n", 9), 0);

	CHECK_EQ(pci_read_ids(root, "0000:09:00.0", &ids), 0);
	CHECK_STREQ(ids.id, "0000:09:00.0");
	CHECK_EQ(ids.vendor, 0x1af4);
	CHECK_EQ(ids.device, 0x1041);
	CHECK_EQ(ids.class, 0x020000);
	CHECK(!pci_is_bridge(&ids));
}

static void lists_every_device_in_sysfs_order(void)
{
	char path[512];
	struct pci_list all;

	snprintf(path, sizeof(path), "%s/0000:00:01.2", root);
	mkdir(path, 0755);
	snprintf(path, sizeof(path), "%s/0000:00:01.2/vendor", root);
	CHECK_EQ(file_write(path, "0x8086\n", 7), 0);
	snprintf(path, sizeof(path), "%s/0000:00:01.2/device", root);
	CHECK_EQ(file_write(path, "0x1234\n", 7), 0);
	snprintf(path, sizeof(path), "%s/0000:00:01.2/class", root);
	CHECK_EQ(file_write(path, "0x060400\n", 9), 0);
	snprintf(path, sizeof(path), "%s/not-a-device", root);
	mkdir(path, 0755);

	CHECK_EQ(pci_list_all(root, &all), 0);
	CHECK_EQ(all.count, 2);
	CHECK_STREQ(all.devs[0].id, "0000:00:01.2");
	CHECK_EQ(all.devs[0].vendor, 0x8086);
	CHECK(pci_is_bridge(&all.devs[0]));
	CHECK_STREQ(all.devs[1].id, "0000:09:00.0");
	CHECK_EQ(all.devs[1].device, 0x1041);
	pci_list_free(&all);
	CHECK_EQ(pci_list_all("/nonexistent/pci", &all), -ENOENT);
}

static void tells_the_iommu_a_function_is_behind(void)
{
	char path[512], name[32];

	CHECK_EQ(pci_iommu_name(root, "0000:09:00.0", name, sizeof(name)), -ENOENT);
	CHECK(!pci_iommu_passthrough(root, "0000:09:00.0"));

	snprintf(path, sizeof(path), "%s/0000:09:00.0/iommu", root);
	CHECK_EQ(symlink("../../platform/9050000.smmuv3/iommu/smmu3.0x9050000", path), 0);
	CHECK_EQ(pci_iommu_name(root, "0000:09:00.0", name, sizeof(name)), 0);
	CHECK_STREQ(name, "smmu3.0x9050000");

	snprintf(path, sizeof(path), "%s/0000:09:00.0/iommu_group", root);
	mkdir(path, 0755);
	snprintf(path, sizeof(path), "%s/0000:09:00.0/iommu_group/type", root);
	CHECK_EQ(file_write(path, "DMA-FQ\n", 7), 0);
	CHECK(!pci_iommu_passthrough(root, "0000:09:00.0"));
	CHECK_EQ(file_write(path, "identity\n", 9), 0);
	CHECK(pci_iommu_passthrough(root, "0000:09:00.0"));
}

static void a_function_that_is_an_iommu_is_behind_none(void)
{
	char path[512], name[32];

	snprintf(path, sizeof(path), "%s/0000:00:01.2/iommu", root);
	mkdir(path, 0755);
	CHECK_EQ(pci_iommu_name(root, "0000:00:01.2", name, sizeof(name)), -ENOENT);
}

static void the_list_names_the_driver_of_each_device(void)
{
	char path[512];
	struct pci_list all;

	snprintf(path, sizeof(path), "%s/0000:09:00.0/driver", root);
	CHECK_EQ(symlink("../../../bus/pci/drivers/virtio-pci", path), 0);
	CHECK_EQ(pci_list_all(root, &all), 0);
	CHECK_STREQ(all.devs[0].driver, "");
	CHECK_STREQ(all.devs[1].driver, "virtio-pci");
	pci_list_free(&all);

	snprintf(path, sizeof(path), "%s/0000:09:00.0/driver_override", root);
	CHECK_EQ(file_write(path, "(null)\n", 7), 0);
	CHECK_EQ(pci_list_all(root, &all), 0);
	CHECK_STREQ(all.devs[1].driver, "virtio-pci");
	pci_list_free(&all);

	CHECK_EQ(file_write(path, "vfio-pci\n", 9), 0);
	CHECK_EQ(pci_list_all(root, &all), 0);
	CHECK_STREQ(all.devs[1].driver, "");
	pci_list_free(&all);
}

static void unknown_device_is_enoent(void)
{
	struct pci_ids ids;

	CHECK_EQ(pci_read_ids(root, "0000:0a:00.0", &ids), -ENOENT);
}

static void malformed_id_is_rejected(void)
{
	struct pci_ids ids;

	CHECK(pci_read_ids(root, "../etc", &ids) < 0);
	CHECK(pci_read_ids(root, "09:00.0", &ids) < 0);
}

TEST_MAIN({
	if (!mkdtemp(root)) {
		perror("mkdtemp");
		return 1;
	}
	RUN(reads_vendor_and_device_from_sysfs);
	RUN(lists_every_device_in_sysfs_order);
	RUN(tells_the_iommu_a_function_is_behind);
	RUN(a_function_that_is_an_iommu_is_behind_none);
	RUN(the_list_names_the_driver_of_each_device);
	RUN(unknown_device_is_enoent);
	RUN(malformed_id_is_rejected);
})
