#include <stdlib.h>
#include <unistd.h>

#include "test.h"
#include "kmorph/file.h"
#include "kmorph/iomem.h"

static const char iomem[] =
	"00000000-00000fff : Reserved\n"
	"00001000-0009fbff : System RAM\n"
	"000a0000-000bffff : PCI Bus 0000:00\n"
	"00100000-7ffdbfff : System RAM\n"
	"  01000000-02000000 : Kernel code\n"
	"7ffdc000-7fffffff : Reserved\n"
	"80000000-8fffffff : Multikernel pool\n"
	"  80000000-87ffffff : Instance web\n"
	"90000000-97ffffff : System RAM (multikernel)\n"
	"98000000-9fffffff : System RAMdisk\n"
	"a0000000-a7ffffff : System RAM (kmem)\n"
	"fed00000-fed003ff : HPET 0\n";

/* RAM hot-added by a driver is named for it, as a kernel's adopted RAM is */
static void collects_system_ram_only(void)
{
	char path[] = "/tmp/kmorph-test-iomem-XXXXXX";
	struct rangeset ram = RANGESET_INIT;
	int fd = mkstemp(path);

	CHECK(fd >= 0);
	close(fd);
	CHECK_EQ(file_write(path, iomem, sizeof(iomem) - 1), 0);

	CHECK_EQ(iomem_system_ram(path, &ram), 0);
	CHECK_EQ(ram.count, 4);
	CHECK_EQ(ram.r[0].base, 0x1000);
	CHECK_EQ(ram.r[0].size, 0x9ec00);
	CHECK_EQ(ram.r[1].base, 0x100000);
	CHECK_EQ(ram.r[1].size, 0x7ffdc000 - 0x100000);
	CHECK_EQ(ram.r[2].base, 0x90000000);
	CHECK_EQ(ram.r[2].size, 0x8000000);
	CHECK_EQ(ram.r[3].base, 0xa0000000);

	rangeset_free(&ram);
	unlink(path);
}

static void missing_file_is_an_error(void)
{
	struct rangeset ram = RANGESET_INIT;

	CHECK(iomem_system_ram("/nonexistent/iomem", &ram) < 0);
}

/* Two buffers side by side are two buffers, not one of twice the size */
static void named_resources_are_kept_apart(void)
{
	static const char text[] =
		"80000000-8fffffff : Multikernel Memory Pool\n"
		"  80000000-80041fff : Multikernel Park Table\n"
		"  80042000-84041fff : daxfs\n"
		"  84042000-88041fff : daxfs\n"
		"90000000-97ffffff : System RAM\n";
	char path[] = "/tmp/kmorph-test-iomem-XXXXXX";
	struct rangelist l = RANGELIST_INIT;
	int fd = mkstemp(path);

	CHECK(fd >= 0);
	close(fd);
	CHECK_EQ(file_write(path, text, sizeof(text) - 1), 0);
	CHECK_EQ(iomem_named(path, "daxfs", &l), 0);
	CHECK_EQ(l.count, 2);
	CHECK_EQ(l.r[0].base, 0x80042000);
	CHECK_EQ(l.r[0].size, 64 << 20);
	CHECK_EQ(l.r[1].base, 0x84042000);
	rangelist_free(&l);
	CHECK(iomem_named("/nonexistent", "daxfs", &l) < 0);
	unlink(path);
}

TEST_MAIN({
	RUN(collects_system_ram_only);
	RUN(missing_file_is_an_error);
	RUN(named_resources_are_kept_apart);
})
