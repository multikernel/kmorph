#include <elf.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

#include "test.h"
#include "fdt_helpers.h"
#include "kmorph/dump.h"
#include "kmorph/fdtutil.h"
#include "kmorph/file.h"
#include "vmcore.h"

static char root[] = "/tmp/kmorph-test-vmcore-XXXXXX";
static char devtree[512], sysfs[512], mem[512], dumpfile[512], pending[512], overlay[600];
static struct mkfs fs;
static struct vmcore_env env;

static void put_rel(const char *base, const char *rel, const void *data, size_t len)
{
	char path[1024];

	snprintf(path, sizeof(path), "%s/%s", base, rel);
	CHECK_EQ(file_write(path, data, len), 0);
}

static void mkdir_rel(const char *base, const char *rel)
{
	char path[1024];

	snprintf(path, sizeof(path), "%s/%s", base, rel);
	mkdir(path, 0755);
}

/*
 * The predecessor had RAM at [0x1000, 0x10000) and [0x100000, 0x200000),
 * with a CPU's saved note at 0x1000. The takeover left all of it to dump
 * and the second range to adopt.
 */
static void populate(void)
{
	static unsigned char image[0x200000];
	Elf64_Nhdr nh = { 5, 8, NT_PRSTATUS };
	fdt32_t id = cpu_to_fdt32(3);
	fdt64_t cells[2];

	mkdir(devtree, 0755);
	mkdir_rel(devtree, "resources");
	mkdir_rel(devtree, "chosen");
	mkdir_rel(devtree, "chosen/multikernel,host-tree");
	mkdir_rel(devtree, "chosen/multikernel,host-tree/memory@1000");
	mkdir_rel(devtree, "chosen/multikernel,host-tree/vmcore");
	mkdir_rel(devtree, "chosen/multikernel,host-tree/vmcore/cpu-notes");
	put_rel(devtree, "model", "successor", 10);
	put_rel(devtree, "id", &id, 4);
	cells[0] = cpu_to_fdt64(4);
	put_rel(devtree, "resources/cpus", cells, 8);
	cells[0] = cpu_to_fdt64(0);
	put_rel(devtree, "chosen/multikernel,host-tree/cpus", cells, 8);
	cells[0] = cpu_to_fdt64(0x1000);
	cells[1] = cpu_to_fdt64(0x1ff000);
	put_rel(devtree, "chosen/multikernel,host-tree/memory@1000/reg", cells, 16);
	cells[1] = cpu_to_fdt64(0x400);
	put_rel(devtree, "chosen/multikernel,host-tree/vmcore/cpu-notes/reg", cells, 16);

	mkdir(sysfs, 0755);
	mkdir_rel(sysfs, "overlays");
	mkdir_rel(sysfs, "overlays/tx_1");
	put_rel(sysfs, "overlays/tx_1/status", "applied\n", 8);

	memset(image, 0x5a, sizeof(image));
	memset(image + 0x1000, 0, 0x400);
	memcpy(image + 0x1000, &nh, sizeof(nh));
	memcpy(image + 0x1000 + 12, "CORE", 5);
	memset(image + 0x1000 + 20, 0xab, 8);
	CHECK_EQ(file_write(mem, image, sizeof(image)), 0);
}

static void leave_pending(void)
{
	struct rangeset memory = RANGESET_INIT, reap = RANGESET_INIT;

	rangeset_add(&memory, 0x1000, 0xf000);
	rangeset_add(&memory, 0x100000, 0x100000);
	rangeset_add(&reap, 0x100000, 0x100000);
	CHECK_EQ(dump_pending_write(pending, &memory, &reap), 0);
	rangeset_free(&memory);
	rangeset_free(&reap);
	CHECK_EQ(file_write(overlay, "", 0), 0);
	unlink(dumpfile);
}

static bool adopted(void)
{
	void *dtbo;
	size_t len;
	bool yes = false;

	CHECK_EQ(file_read(overlay, &dtbo, &len), 0);
	if (len) {
		int ov = fdt_subnode_offset(dtbo, fdt_path_offset(dtbo, "/fragment@0"), "__overlay__");
		int add = fdt_subnode_offset(dtbo, ov, "memory-add");
		const fdt64_t *reg = fdt_getprop(dtbo, fdt_first_subnode(dtbo, add), "reg", NULL);

		CHECK_EQ(fdtutil_check(dtbo, len), 0);
		CHECK_STREQ(fdt_getprop(dtbo, fdt_path_offset(dtbo, "/fragment@0"), "target-path",
					NULL), "/instances/successor");
		CHECK(fdt_subnode_offset(dtbo, ov, "cpu-add") < 0);
		CHECK(reg && fdt64_to_cpu(reg[0]) == 0x100000 && fdt64_to_cpu(reg[1]) == 0x100000);
		yes = true;
	}
	free(dtbo);
	return yes;
}

static void the_memory_is_dumped_and_then_adopted(void)
{
	struct kmorph_config cfg = { .dump = dumpfile };
	Elf64_Ehdr *eh;
	Elf64_Phdr *ph;
	void *data;
	size_t len;

	leave_pending();
	CHECK_EQ(vmcore_run(&cfg, &fs, &env), 0);

	CHECK_EQ(file_read(dumpfile, &data, &len), 0);
	eh = data;
	ph = (Elf64_Phdr *)((char *)data + eh->e_phoff);
	CHECK_EQ(memcmp(eh->e_ident, ELFMAG, SELFMAG), 0);
	CHECK_EQ(eh->e_phnum, 3);
	CHECK_EQ(ph[0].p_type, PT_NOTE);
	CHECK_EQ(ph[0].p_filesz, 28);
	CHECK_EQ(ph[1].p_paddr, 0x1000);
	CHECK_EQ(ph[2].p_paddr, 0x100000);
	CHECK_EQ(((unsigned char *)data)[ph[2].p_offset], 0x5a);
	free(data);

	CHECK(adopted());
	CHECK(access(pending, F_OK) < 0);
}

static void a_failed_dump_leaves_the_memory_unclaimed(void)
{
	struct kmorph_config cfg = { .dump = "/nonexistent/dir/vmcore" };

	leave_pending();
	CHECK(vmcore_run(&cfg, &fs, &env) < 0);
	CHECK(!adopted());
	CHECK(access(pending, F_OK) < 0);
}

static void without_a_dump_file_the_memory_is_adopted_at_once(void)
{
	struct kmorph_config cfg = { .dump = NULL };

	leave_pending();
	CHECK_EQ(vmcore_run(&cfg, &fs, &env), 0);
	CHECK(access(dumpfile, F_OK) < 0);
	CHECK(adopted());
	CHECK(access(pending, F_OK) < 0);
}

static void nothing_pending_is_no_error(void)
{
	struct kmorph_config cfg = { .dump = dumpfile };

	unlink(pending);
	unlink(dumpfile);
	CHECK_EQ(file_write(overlay, "", 0), 0);
	CHECK_EQ(vmcore_run(&cfg, &fs, &env), 0);
	CHECK(access(dumpfile, F_OK) < 0);
	CHECK(!adopted());
}

static void a_garbled_record_is_refused(void)
{
	struct kmorph_config cfg = { .dump = dumpfile };

	unlink(dumpfile);
	CHECK_EQ(file_write(overlay, "", 0), 0);
	CHECK_EQ(file_write(pending, "dump 0x1000\n", 12), 0);
	CHECK(vmcore_run(&cfg, &fs, &env) < 0);
	CHECK(access(dumpfile, F_OK) < 0);
	CHECK(!adopted());
	unlink(pending);
}

TEST_MAIN({
	if (!mkdtemp(root)) {
		perror("mkdtemp");
		return 1;
	}
	snprintf(devtree, sizeof(devtree), "%s/device-tree", root);
	snprintf(sysfs, sizeof(sysfs), "%s/multikernel", root);
	snprintf(mem, sizeof(mem), "%s/mem", root);
	snprintf(dumpfile, sizeof(dumpfile), "%s/dump", root);
	snprintf(pending, sizeof(pending), "%s/dump-pending", root);
	snprintf(overlay, sizeof(overlay), "%s/overlays/new", sysfs);
	fs.root = sysfs;
	env.pending_path = pending;
	env.devtree_root = devtree;
	env.mem_path = mem;
	populate();
	RUN(the_memory_is_dumped_and_then_adopted);
	RUN(a_failed_dump_leaves_the_memory_unclaimed);
	RUN(without_a_dump_file_the_memory_is_adopted_at_once);
	RUN(nothing_pending_is_no_error);
	RUN(a_garbled_record_is_refused);
})
