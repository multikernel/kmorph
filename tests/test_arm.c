#include <elf.h>
#include <fcntl.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

#include "test.h"
#include "fdt_helpers.h"
#include "iort_helpers.h"
#include "kmorph/file.h"
#include "kmorph/fdtutil.h"
#include "kmorph/memblock.h"
#include "cpio_helpers.h"
#include "elf_helpers.h"
#include "kmorph/cpio.h"
#include "arm.h"

static char sysfs[] = "/tmp/kmorph-test-arm-XXXXXX";
static char iort_path[600], dmar_path[600], ivrs_path[600], fdt_path[600];
static char pci_root[600], block_size[600], madt_path[600], iomem_path[600], dt_cpus[600];
static char vmcoreinfo_path[600], cpu_root[600], kcore_path[600];
static char image_path[600], login_path[600], class_root[600], usb_root[600];
static char own_host_tree[600], own_cmdline[600], mountinfo_path[600];

struct calls {
	char seq[32];
	int loaded_id, mk_fd, started_fd, halt_id, unloaded_id;
	int kernel_fd, initrd_fd;
	char cmdline[256];
	unsigned char initrd[65536];
	size_t initrd_len;
};

static struct calls calls;

static void record(char c)
{
	size_t n = strlen(calls.seq);

	if (n + 1 < sizeof(calls.seq))
		calls.seq[n] = c;
}

static int transport_error;

static void put(const char *rel, const void *data, size_t len);
static void mkdir_rel(const char *rel);

static void put_successor(void)
{
	mkdir_rel("instances/generation-1");
	put("instances/generation-1/id", "5\n", 2);
	put("instances/generation-1/status", "active\n", 7);
}

static void remove_successor(void)
{
	char path[600];

	snprintf(path, sizeof(path), "%s/instances/generation-1/id", sysfs);
	unlink(path);
	snprintf(path, sizeof(path), "%s/instances/generation-1/status", sysfs);
	unlink(path);
	snprintf(path, sizeof(path), "%s/instances/generation-1", sysfs);
	rmdir(path);
}

/*
 * No kernel is there to create the instance when arm writes its overlay, so
 * it appears here, the first hook past the check for an existing one.
 */
static int fake_check_transport(void)
{
	if (!transport_error)
		put_successor();
	return transport_error;
}

static struct {
	uint64_t now;
	uint64_t answers_at, alive_at;
	unsigned int asked_id;
} daemon_fake;

static int fake_daemon_status(unsigned int cid, struct status_reply *r)
{
	daemon_fake.asked_id = cid;
	if (daemon_fake.now < daemon_fake.answers_at)
		return -ETIMEDOUT;
	memset(r, 0, sizeof(*r));
	strcpy(r->state, "ARMED");
	strcpy(r->predecessor, daemon_fake.now < daemon_fake.alive_at ? "error" : "alive");
	return 0;
}

static uint64_t fake_now_ms(void) { return daemon_fake.now; }
static void fake_nap(unsigned int ms) { daemon_fake.now += ms; }

static int fake_open_kernel(const char *path)
{
	(void)path;
	record('K');
	return 42;
}

static int fake_kexec_load(int kernel_fd, int initrd_fd, const char *cmdline, int mk_id)
{
	record('L');
	calls.kernel_fd = kernel_fd;
	calls.initrd_fd = initrd_fd;
	calls.loaded_id = mk_id;
	calls.initrd_len = 0;
	if (initrd_fd >= 0) {
		ssize_t n;

		lseek(initrd_fd, 0, SEEK_SET);
		n = read(initrd_fd, calls.initrd, sizeof(calls.initrd));
		calls.initrd_len = n > 0 ? (size_t)n : 0;
	}
	snprintf(calls.cmdline, sizeof(calls.cmdline), "%s", cmdline ? cmdline : "");
	calls.mk_fd = open("/dev/null", O_RDONLY);
	return calls.mk_fd;
}

static int fake_start(int fd) { record('E'); calls.started_fd = fd; return 0; }
static int fake_halt(int mk_id) { record('H'); calls.halt_id = mk_id; return 0; }
static int fake_unload(int mk_id) { record('U'); calls.unloaded_id = mk_id; return 0; }

static int fake_load_image(const char *kernel, void **image, size_t *len)
{
	(void)kernel;
	return file_read(image_path, image, len);
}

static const struct arm_hooks hooks = {
	.check_transport = fake_check_transport,
	.open_kernel = fake_open_kernel,
	.kexec_load = fake_kexec_load,
	.start = fake_start,
	.halt = fake_halt,
	.unload = fake_unload,
	.pci_root = pci_root,
	.block_size_path = block_size,
	.madt_path = madt_path,
	.iort_path = iort_path,
	.dmar_path = dmar_path,
	.ivrs_path = ivrs_path,
	.fdt_path = fdt_path,
	.iomem_path = iomem_path,
	.vmcoreinfo_path = vmcoreinfo_path,
	.cpu_root = cpu_root,
	.kcore_path = kcore_path,
	.load_image = fake_load_image,
	.class_root = class_root,
	.cmdline_path = own_cmdline,
	.usb_root = usb_root,
	.own_host_tree = own_host_tree,
	.dt_cpus = dt_cpus,
	.daemon_status = fake_daemon_status,
	.now_ms = fake_now_ms,
	.nap = fake_nap,
};

static void put(const char *rel, const void *data, size_t len)
{
	char path[512];

	snprintf(path, sizeof(path), "%s/%s", sysfs, rel);
	CHECK_EQ(file_write(path, data, len), 0);
}

static void mkdir_rel(const char *rel)
{
	char path[512];

	snprintf(path, sizeof(path), "%s/%s", sysfs, rel);
	mkdir(path, 0755);
}

static void put_root_tree(uint64_t free_bytes)
{
	void *fdt = fdt_test_begin(2048);
	uint64_t free_cpus[] = { 16, 32, 48, 64 };

	fdt_begin_node(fdt, "resources");
	fdt_test_u64_array(fdt, "cpus-available", free_cpus, 4);
	fdt_begin_node(fdt, "memory@100000000");
	fdt_test_reg(fdt, 0x100000000, free_bytes);
	fdt_end_node(fdt);
	fdt_end_node(fdt);
	fdt_test_finish(fdt);
	put("device_tree", fdt, fdt_totalsize(fdt));
	free(fdt);
}

static void *read_blob(const char *rel, size_t *len)
{
	char path[512];
	void *blob;

	snprintf(path, sizeof(path), "%s/%s", sysfs, rel);
	CHECK_EQ(file_read(path, &blob, len), 0);
	return blob;
}

static struct kmorph_config cfg;

static void put_pci_device(const char *id, const char *vendor, const char *device)
{
	char path[1024];

	snprintf(path, sizeof(path), "%s/%s", pci_root, id);
	mkdir(path, 0755);
	snprintf(path, sizeof(path), "%s/%s/vendor", pci_root, id);
	CHECK_EQ(file_write(path, vendor, strlen(vendor)), 0);
	snprintf(path, sizeof(path), "%s/%s/device", pci_root, id);
	CHECK_EQ(file_write(path, device, strlen(device)), 0);
	snprintf(path, sizeof(path), "%s/%s/class", pci_root, id);
	CHECK_EQ(file_write(path, "0x020000\n", 9), 0);
}


static const char image_init[] = "#!/bin/sh\necho init\n";
static unsigned char image[512];
static size_t image_len;

/* A static executable standing in for the console's login program. */
static void put_login(void)
{
	unsigned char elf[256];
	size_t len = fake_elf64(elf, 0);

	CHECK_EQ(file_write(login_path, elf, len), 0);
}

static void put_image(void)
{
	struct cpio c = CPIO_INIT;

	CHECK_EQ(cpio_add_file(&c, "init", image_init, sizeof(image_init) - 1, 0755), 0);
	CHECK_EQ(cpio_finish(&c), 0);
	CHECK(c.len <= sizeof(image));
	memcpy(image, c.data, c.len);
	image_len = c.len;
	CHECK_EQ(file_write(image_path, image, image_len), 0);
	cpio_free(&c);
}

/* The archive arm appended after the image; returns 1 with the entry named, or 0. */
static int appended_entry(const char *name, struct cpio_entry *e)
{
	size_t off = image_len;
	int ret;

	CHECK(calls.initrd_len > image_len);
	CHECK(memcmp(calls.initrd, image, image_len) == 0);
	while ((ret = cpio_next(calls.initrd, calls.initrd_len, &off, e)) == 1)
		if (!strcmp(e->name, name))
			return 1;
	return 0;
}

static void put_madt(const uint8_t *apic_ids, size_t n)
{
	unsigned char t[128];
	size_t off = 44, i;
	uint32_t len, one = 1;

	memset(t, 0, sizeof(t));
	memcpy(t, "APIC", 4);
	for (i = 0; i < n; i++) {
		t[off] = 0;
		t[off + 1] = 8;
		t[off + 2] = t[off + 3] = apic_ids[i];
		memcpy(t + off + 4, &one, 4);
		off += 8;
	}
	len = off;
	memcpy(t + 4, &len, 4);
	CHECK_EQ(file_write(madt_path, t, off), 0);
}


static void setup(void)
{
	char err[64];

	config_parse("cpus = 1-4\nmemory = 4GB\n"
		     "kernel = /boot/vmlinuz\ncmdline = quiet\n", &cfg, err, sizeof(err));
	memset(&calls, 0, sizeof(calls));
	put_image();
	put_login();
	mkdir_rel("overlays");
	put("overlays/new", "", 0);
	mkdir_rel("overlays/tx_7");
	put("overlays/tx_7/status", "applied\n", 8);
	mkdir_rel("instances");
	remove_successor();
	put_root_tree(8ULL << 30);
	{
		const uint8_t apics[] = { 64, 0, 16, 32, 48 };
		static const char iomem[] = "00100000-7ffdbfff : System RAM\n";

		put_madt(apics, 5);
		CHECK_EQ(file_write(iomem_path, iomem, sizeof(iomem) - 1), 0);
	}
}

static void arm_creates_loads_and_execs(void)
{
	struct mkfs fs = { sysfs };
	void *dtbo;
	size_t len;
	int frag, ov, op, res;

	setup();
	CHECK_EQ(arm_run(&cfg, "generation-1", &fs, &hooks), 0);
	CHECK_STREQ(calls.seq, "KLE");
	CHECK_EQ(calls.kernel_fd, 42);
	{
		struct cpio_entry e;

		CHECK(calls.initrd_fd >= 0);
		CHECK_EQ(appended_entry("etc/kmorph/kmorph.conf", &e), 1);
		CHECK_EQ(e.len, strlen(cfg.text));
		CHECK(memcmp(e.data, cfg.text, e.len) == 0);
	}
	CHECK_EQ(calls.loaded_id, 5);
	CHECK_EQ(calls.started_fd, calls.mk_fd);
	CHECK_STREQ(calls.cmdline, "quiet");

	dtbo = read_blob("overlays/new", &len);
	CHECK_EQ(fdtutil_check(dtbo, len), 0);
	frag = fdt_path_offset(dtbo, "/fragment@0");
	CHECK_STREQ(fdt_getprop(dtbo, frag, "target-path", NULL), "/instances");
	ov = fdt_subnode_offset(dtbo, frag, "__overlay__");
	op = fdt_subnode_offset(dtbo, ov, "instance-create");
	CHECK_STREQ(fdt_getprop(dtbo, op, "instance-name", NULL), "generation-1");
	res = fdt_subnode_offset(dtbo, op, "resources");
	CHECK_EQ(fdt_test_get_u64(dtbo, res, "memory-bytes", 0), 4ULL << 30);
	free(dtbo);
	config_free(&cfg);
}

/*
 * One DAXFS by address, one from a heap buffer, one from a dma-buf no
 * buffer answers for, one whose mount point has a blank in it; and on this
 * kernel's own command line the word for a mount that is gone.
 */
static void arm_names_the_daxfs_mounts_on_the_successors_command_line(void)
{
	static const char mounts[] =
		"22 1 252:2 / / rw,relatime shared:1 - xfs /dev/vda2 rw,attr2\n"
		"30 22 0:50 / /var/lib/store rw,relatime - daxfs none "
		"rw,phys=0x80000000,size=1073741824,overlay\n"
		"31 22 0:51 / /mnt/heap ro - daxfs none rw,source=dmabuf,size=67108864\n"
		"32 22 0:52 / /mnt/lost rw - daxfs none rw,source=dmabuf,size=4096\n"
		"33 22 0:53 / /mnt/my\\040files rw - daxfs none rw,phys=0x90000000,size=4096\n";
	static const char iomem[] =
		"00100000-7ffdbfff : System RAM\n"
		"100000000-2ffffffff : Multikernel Memory Pool\n"
		"  100042000-104041fff : daxfs\n";
	static const char own[] =
		"ro kmorph.daxfs=/gone:rw,phys=0x1000,size=4096 "
		"systemd.mount-extra=/dev/sdb1:/data:ext4\n";
	struct mkfs fs = { sysfs };
	struct arm_hooks h = hooks;

	setup();
	h.mountinfo_path = mountinfo_path;
	CHECK_EQ(file_write(mountinfo_path, mounts, sizeof(mounts) - 1), 0);
	CHECK_EQ(file_write(iomem_path, iomem, sizeof(iomem) - 1), 0);
	CHECK_EQ(file_write(own_cmdline, own, sizeof(own) - 1), 0);
	CHECK_EQ(arm_run(&cfg, "generation-1", &fs, &h), 0);
	CHECK_STREQ(calls.cmdline, "ro systemd.mount-extra=/dev/sdb1:/data:ext4 quiet "
		    "kmorph.daxfs=/var/lib/store:rw,phys=0x80000000,size=1073741824 "
		    "kmorph.daxfs=/mnt/heap:ro,phys=0x100042000,size=67108864");
	unlink(own_cmdline);
	config_free(&cfg);
}

static int arm_with_daxfs(const char *daxfs)
{
	static const char mounts[] =
		"30 22 0:50 / /var/lib/store rw - daxfs none rw,phys=0x80000000,size=4096\n"
		"31 22 0:51 / /mnt/scratch rw - daxfs none rw,phys=0x90000000,size=4096\n"
		"32 22 0:52 / /mnt/lost rw - daxfs none rw,source=dmabuf,size=4096\n";
	struct mkfs fs = { sysfs };
	struct arm_hooks h = hooks;
	char text[256], err[64];
	int ret;

	setup();
	h.mountinfo_path = mountinfo_path;
	CHECK_EQ(file_write(mountinfo_path, mounts, sizeof(mounts) - 1), 0);
	config_free(&cfg);
	snprintf(text, sizeof(text), "cpus = 1-4\nmemory = 512MB\nkernel = /boot/vmlinuz\n%s%s\n",
		 daxfs ? "daxfs = " : "", daxfs ? daxfs : "");
	CHECK_EQ(config_parse(text, &cfg, err, sizeof(err)), 0);
	calls.cmdline[0] = '\0';
	ret = arm_run(&cfg, "generation-1", &fs, &h);
	config_free(&cfg);
	return ret;
}

static void the_operator_says_which_daxfs_to_keep(void)
{
	CHECK_EQ(arm_with_daxfs(NULL), 0);
	CHECK(strstr(calls.cmdline, "kmorph.daxfs=/var/lib/store:"));
	CHECK(strstr(calls.cmdline, "kmorph.daxfs=/mnt/scratch:"));

	CHECK_EQ(arm_with_daxfs("all"), 0);
	CHECK(strstr(calls.cmdline, "kmorph.daxfs=/mnt/scratch:"));

	CHECK_EQ(arm_with_daxfs("/var/lib/store"), 0);
	CHECK(strstr(calls.cmdline, "kmorph.daxfs=/var/lib/store:"));
	CHECK(!strstr(calls.cmdline, "/mnt/scratch"));

	CHECK_EQ(arm_with_daxfs("none"), 0);
	CHECK(!strstr(calls.cmdline, "kmorph.daxfs"));
}

/* Named, it is relied on: better no successor than one that comes up without it */
static void a_named_daxfs_that_cannot_be_kept_fails_the_arm(void)
{
	CHECK(arm_with_daxfs("/var/lib/store,/mnt/lost") < 0);
	CHECK(arm_with_daxfs("/mnt/nothing") < 0);
	CHECK_STREQ(calls.cmdline, "");
}

static void dump_config_relaxes_the_successors_devmem(void)
{
	struct mkfs fs = { sysfs };
	char err[64];

	setup();
	config_free(&cfg);
	config_parse("cpus = 1\nmemory = 1GB\nkernel = /boot/vmlinuz\ncmdline = quiet\n"
		     "dump = /var/crash/vmcore\n", &cfg, err, sizeof(err));
	CHECK_EQ(arm_run(&cfg, "generation-1", &fs, &hooks), 0);
	CHECK_STREQ(calls.cmdline, "quiet iomem=relaxed");
	config_free(&cfg);

	setup();
	config_free(&cfg);
	config_parse("cpus = 1\nmemory = 1GB\nkernel = /boot/vmlinuz\ndump = /var/crash/vmcore\n",
		     &cfg, err, sizeof(err));
	CHECK_EQ(arm_run(&cfg, "generation-1", &fs, &hooks), 0);
	CHECK_STREQ(calls.cmdline, "iomem=relaxed");
	config_free(&cfg);

	setup();
	config_free(&cfg);
	config_parse("cpus = 1\nmemory = 1GB\nkernel = /boot/vmlinuz\n"
		     "cmdline = iomem=relaxed quiet\ndump = /var/crash/vmcore\n",
		     &cfg, err, sizeof(err));
	CHECK_EQ(arm_run(&cfg, "generation-1", &fs, &hooks), 0);
	CHECK_STREQ(calls.cmdline, "iomem=relaxed quiet");
	config_free(&cfg);
}

static void arm_passes_devices_to_the_instance(void)
{
	struct mkfs fs = { sysfs };
	char err[64];
	void *dtbo;
	size_t len;
	int frag, ov, op, item;

	setup();
	config_free(&cfg);
	config_parse("cpus = 1\nmemory = 1GB\nkernel = /boot/vmlinuz\ndevices = 0000:09:00.0\n",
		     &cfg, err, sizeof(err));
	CHECK_EQ(arm_run(&cfg, "generation-1", &fs, &hooks), 0);
	dtbo = read_blob("overlays/new", &len);
	frag = fdt_path_offset(dtbo, "/fragment@1");
	CHECK(frag >= 0);
	ov = fdt_subnode_offset(dtbo, frag, "__overlay__");
	op = fdt_subnode_offset(dtbo, ov, "device-add");
	item = fdt_subnode_offset(dtbo, op, "pci@0");
	CHECK_STREQ(fdt_getprop(dtbo, item, "pci-id", NULL), "0000:09:00.0");
	free(dtbo);
	config_free(&cfg);
}

static int chosen_host_tree(const void *dtbo)
{
	int frag = fdt_path_offset(dtbo, "/fragment@0");
	int ov = fdt_subnode_offset(dtbo, frag, "__overlay__");
	int op = fdt_subnode_offset(dtbo, ov, "instance-create");
	int chosen = fdt_subnode_offset(dtbo, op, "chosen");

	return chosen < 0 ? -1 : fdt_subnode_offset(dtbo, chosen, "multikernel,host-tree");
}

static void arm_hands_over_a_host_tree_from_firmware_and_sysfs(void)
{
	struct mkfs fs = { sysfs };
	static const char iomem[] = "00001000-0009fbff : System RAM\n00100000-7ffdbfff : System RAM\n";
	void *dtbo;
	size_t len;
	int ht, node, dev;

	setup();
	CHECK_EQ(file_write(iomem_path, iomem, sizeof(iomem) - 1), 0);
	put_pci_device("0000:09:00.0", "0x1af4\n", "0x1041\n");
	CHECK_EQ(arm_run(&cfg, "generation-1", &fs, &hooks), 0);
	dtbo = read_blob("overlays/new", &len);
	ht = chosen_host_tree(dtbo);
	CHECK(ht >= 0);
	CHECK_EQ(fdt_test_get_u64(dtbo, ht, "cpus", 4), 64);
	node = fdt_subnode_offset(dtbo, ht, "memory@100000");
	CHECK(node >= 0);
	CHECK_EQ(fdt_test_get_u64(dtbo, node, "reg", 1), 0x7ffdc000 - 0x100000);
	node = fdt_subnode_offset(dtbo, ht, "devices");
	dev = fdt_first_subnode(dtbo, node);
	CHECK_STREQ(fdt_getprop(dtbo, dev, "pci-id", NULL), "0000:09:00.0");
	free(dtbo);
	config_free(&cfg);
}

static void put_cpu_note(int n, const char *addr)
{
	char rel[64];

	snprintf(rel, sizeof(rel), "cpu/cpu%d", n);
	mkdir_rel(rel);
	snprintf(rel, sizeof(rel), "cpu/cpu%d/crash_notes", n);
	put(rel, addr, strlen(addr));
	snprintf(rel, sizeof(rel), "cpu/cpu%d/crash_notes_size", n);
	put(rel, "1024\n", 5);
}

static void put_kcore_with_direct_map(void)
{
	unsigned char blob[sizeof(Elf64_Ehdr) + 2 * sizeof(Elf64_Phdr)];
	Elf64_Ehdr eh;
	Elf64_Phdr ph[2];

	memset(&eh, 0, sizeof(eh));
	memset(ph, 0, sizeof(ph));
	memcpy(eh.e_ident, ELFMAG, SELFMAG);
	eh.e_ident[EI_CLASS] = ELFCLASS64;
	eh.e_phoff = sizeof(eh);
	eh.e_phentsize = sizeof(ph[0]);
	eh.e_phnum = 2;
	ph[0].p_type = PT_LOAD;			/* kernel image */
	ph[0].p_vaddr = 0xffffffff81000000ULL;
	ph[0].p_paddr = 0x1000000;
	ph[0].p_memsz = 0x2000000;
	ph[1].p_type = PT_LOAD;			/* direct map */
	ph[1].p_vaddr = 0xffff888000100000ULL;
	ph[1].p_paddr = 0x100000;
	ph[1].p_memsz = 0x7ff00000;
	memcpy(blob, &eh, sizeof(eh));
	memcpy(blob + sizeof(eh), ph, sizeof(ph));
	put("kcore", blob, sizeof(blob));
}

static void arm_records_the_crash_layout_in_the_host_tree(void)
{
	struct mkfs fs = { sysfs };
	char err[64];
	void *dtbo;
	size_t len;
	int ht, vm, sub, plen;

	setup();
	config_free(&cfg);
	config_parse("cpus = 1-4\nmemory = 4GB\nkernel = /boot/vmlinuz\ndump = /var/crash/vmcore\n",
		     &cfg, err, sizeof(err));
	put("vmcoreinfo", "0x000000007ffd1000 1000\n", 24);
	put_cpu_note(0, "7fc01000\n");
	put_cpu_note(1, "7fc01400\n");
	put_kcore_with_direct_map();
	CHECK_EQ(arm_run(&cfg, "generation-1", &fs, &hooks), 0);
	dtbo = read_blob("overlays/new", &len);
	ht = chosen_host_tree(dtbo);
	vm = fdt_subnode_offset(dtbo, ht, "vmcore");
	CHECK(vm >= 0);
	CHECK_EQ(fdt_test_get_u64(dtbo, vm, "page-offset", 0), 0xffff888000000000ULL);
	sub = fdt_subnode_offset(dtbo, vm, "vmcoreinfo");
	CHECK_EQ(fdt_test_get_u64(dtbo, sub, "reg", 0), 0x7ffd1000);
	sub = fdt_subnode_offset(dtbo, vm, "cpu-notes");
	CHECK(fdt_getprop(dtbo, sub, "reg", &plen) != NULL);
	CHECK_EQ(plen, 32);
	CHECK_EQ(fdt_test_get_u64(dtbo, sub, "reg", 2), 0x7fc01400);
	free(dtbo);
	config_free(&cfg);
}

static void arm_without_a_dump_omits_the_vmcore_node(void)
{
	struct mkfs fs = { sysfs };
	void *dtbo;
	size_t len;
	int ht;

	setup();
	CHECK_EQ(arm_run(&cfg, "generation-1", &fs, &hooks), 0);
	dtbo = read_blob("overlays/new", &len);
	ht = chosen_host_tree(dtbo);
	CHECK(ht >= 0);
	CHECK(fdt_subnode_offset(dtbo, ht, "vmcore") < 0);
	free(dtbo);
	config_free(&cfg);
}

static void arm_without_crash_support_omits_the_vmcore_node(void)
{
	struct mkfs fs = { sysfs };
	char err[64];
	void *dtbo;
	size_t len;
	int ht;

	setup();
	config_free(&cfg);
	config_parse("cpus = 1-4\nmemory = 4GB\nkernel = /boot/vmlinuz\ndump = /var/crash/vmcore\n",
		     &cfg, err, sizeof(err));
	unlink(vmcoreinfo_path);
	unlink(kcore_path);
	{
		char path[1024];

		snprintf(path, sizeof(path), "%s/cpu0/crash_notes", cpu_root);
		unlink(path);
		snprintf(path, sizeof(path), "%s/cpu1/crash_notes", cpu_root);
		unlink(path);
	}
	CHECK_EQ(arm_run(&cfg, "generation-1", &fs, &hooks), 0);
	dtbo = read_blob("overlays/new", &len);
	ht = chosen_host_tree(dtbo);
	CHECK(ht >= 0);
	CHECK(fdt_subnode_offset(dtbo, ht, "vmcore") < 0);
	free(dtbo);
	config_free(&cfg);
}

static void arm_refuses_to_proceed_without_a_host_tree(void)
{
	struct mkfs fs = { sysfs };

	setup();
	unlink(madt_path);
	unlink(iomem_path);
	CHECK(arm_run(&cfg, "generation-1", &fs, &hooks) < 0);
	CHECK_STREQ(calls.seq, "");
	config_free(&cfg);
}

static void put_own_host_tree(void)
{
	fdt64_t cpus[] = { cpu_to_fdt64(0), cpu_to_fdt64(16), cpu_to_fdt64(32), cpu_to_fdt64(48),
			   cpu_to_fdt64(64) };
	char path[700];

	mkdir(own_host_tree, 0755);
	snprintf(path, sizeof(path), "%s/cpus", own_host_tree);
	CHECK_EQ(file_write(path, cpus, sizeof(cpus)), 0);
}

static void remove_own_host_tree(void)
{
	char path[700];

	snprintf(path, sizeof(path), "%s/cpus", own_host_tree);
	unlink(path);
	rmdir(own_host_tree);
}

/*
 * A kernel that took over boots without ACPI, from the host tree its own
 * host handed it; the machine is still the one that tree describes.
 */
static void arm_without_acpi_hands_over_its_own_host_tree(void)
{
	struct mkfs fs = { sysfs };
	void *dtbo;
	size_t size;
	int ht, len;

	setup();
	unlink(madt_path);
	put_own_host_tree();
	CHECK_EQ(arm_run(&cfg, "generation-1", &fs, &hooks), 0);
	remove_own_host_tree();
	dtbo = read_blob("overlays/new", &size);
	ht = chosen_host_tree(dtbo);
	CHECK_EQ(fdt_getprop(dtbo, ht, "cpus", &len) ? len : 0, 40);
	CHECK_EQ(fdt_test_get_u64(dtbo, ht, "cpus", 2), 32);
	free(dtbo);
	config_free(&cfg);
}

/*
 * A kernel that took over runs on a part of the machine; the successor it
 * arms still hears of all of it, and of the pool a first kernel took out.
 */
static void arm_hands_the_machines_ram_on(void)
{
	static const char own_iomem[] =
		"00400000-37ffffff : System RAM (multikernel)\n"
		"39000000-58ffffff : System RAM\n";
	static const char first_iomem[] =
		"00100000-593fffff : System RAM\n"
		"59400000-797fffff : Multikernel Memory Pool\n"
		"79800000-7ffdbfff : System RAM\n";
	fdt64_t reg[] = { cpu_to_fdt64(0x100000), cpu_to_fdt64(0x7fedc000) };
	struct mkfs fs = { sysfs };
	char path[700];
	void *dtbo;
	size_t size;
	int ht, node;

	setup();
	unlink(madt_path);
	put_own_host_tree();
	snprintf(path, sizeof(path), "%s/memory@100000", own_host_tree);
	mkdir(path, 0755);
	snprintf(path, sizeof(path), "%s/memory@100000/reg", own_host_tree);
	CHECK_EQ(file_write(path, reg, sizeof(reg)), 0);
	CHECK_EQ(file_write(iomem_path, own_iomem, sizeof(own_iomem) - 1), 0);
	CHECK_EQ(arm_run(&cfg, "generation-1", &fs, &hooks), 0);
	unlink(path);
	snprintf(path, sizeof(path), "%s/memory@100000", own_host_tree);
	rmdir(path);
	remove_own_host_tree();
	dtbo = read_blob("overlays/new", &size);
	ht = chosen_host_tree(dtbo);
	node = fdt_subnode_offset(dtbo, ht, "memory@100000");
	CHECK(node >= 0);
	CHECK_EQ(fdt_test_get_u64(dtbo, node, "reg", 1), 0x7fedc000);
	CHECK(fdt_subnode_offset(dtbo, ht, "memory@400000") < 0);
	free(dtbo);
	config_free(&cfg);

	setup();
	CHECK_EQ(file_write(iomem_path, first_iomem, sizeof(first_iomem) - 1), 0);
	CHECK_EQ(arm_run(&cfg, "generation-1", &fs, &hooks), 0);
	dtbo = read_blob("overlays/new", &size);
	ht = chosen_host_tree(dtbo);
	node = fdt_subnode_offset(dtbo, ht, "memory@100000");
	CHECK(node >= 0);
	CHECK_EQ(fdt_test_get_u64(dtbo, node, "reg", 1), 0x7ffdc000 - 0x100000);
	free(dtbo);
	config_free(&cfg);
}

static void put_dt_cpu(const char *node, const char *type, const void *reg, size_t reg_len)
{
	char rel[128];

	snprintf(rel, sizeof(rel), "dtcpus/%s", node);
	mkdir_rel(rel);
	snprintf(rel, sizeof(rel), "dtcpus/%s/device_type", node);
	put(rel, type, strlen(type) + 1);
	if (reg) {
		snprintf(rel, sizeof(rel), "dtcpus/%s/reg", node);
		put(rel, reg, reg_len);
	}
}

/* A firmware tree without ACPI names its CPUs under /cpus, by their reg. */
static void arm_without_acpi_reads_the_firmware_tree_cpus(void)
{
	fdt32_t one = cpu_to_fdt32(1), two = cpu_to_fdt32(2);
	fdt32_t r0 = cpu_to_fdt32(0), r1 = cpu_to_fdt32(1);
	fdt32_t r100[2] = { cpu_to_fdt32(0), cpu_to_fdt32(0x100) };
	struct mkfs fs = { sysfs };
	char cmd[700], err[64];
	void *dtbo;
	size_t size;
	int ht, len;

	setup();
	config_free(&cfg);
	config_parse("cpus = 1\nmemory = 1GB\nkernel = /boot/vmlinuz\n", &cfg, err, sizeof(err));
	put("device_tree", "", 0);
	unlink(madt_path);
	mkdir_rel("dtcpus");
	put("dtcpus/#address-cells", &one, sizeof(one));
	put_dt_cpu("cpu@1", "cpu", &r1, sizeof(r1));
	put_dt_cpu("cpu@0", "cpu", &r0, sizeof(r0));
	put_dt_cpu("l2-cache0", "cache", &r0, sizeof(r0));
	mkdir_rel("dtcpus/cpu-map");
	CHECK_EQ(arm_run(&cfg, "generation-1", &fs, &hooks), 0);
	dtbo = read_blob("overlays/new", &size);
	ht = chosen_host_tree(dtbo);
	CHECK_EQ(fdt_getprop(dtbo, ht, "cpus", &len) ? len : 0, 16);
	CHECK_EQ(fdt_test_get_u64(dtbo, ht, "cpus", 0), 0);
	CHECK_EQ(fdt_test_get_u64(dtbo, ht, "cpus", 1), 1);
	free(dtbo);
	config_free(&cfg);

	setup();
	config_free(&cfg);
	config_parse("cpus = 0\nmemory = 1GB\nkernel = /boot/vmlinuz\n", &cfg, err, sizeof(err));
	put("device_tree", "", 0);
	unlink(madt_path);
	put("dtcpus/#address-cells", &two, sizeof(two));
	put_dt_cpu("cpu@0", "cpu", r100, sizeof(r100));
	put_dt_cpu("cpu@1", "cpu", r100, sizeof(r1));
	CHECK(arm_run(&cfg, "generation-1", &fs, &hooks) < 0);
	put_dt_cpu("cpu@1", "cpu", NULL, 0);
	put("dtcpus/cpu@1/reg", r100, sizeof(r100));
	remove_successor();
	CHECK_EQ(arm_run(&cfg, "generation-1", &fs, &hooks), 0);
	dtbo = read_blob("overlays/new", &size);
	ht = chosen_host_tree(dtbo);
	CHECK_EQ(fdt_getprop(dtbo, ht, "cpus", &len) ? len : 0, 8);
	CHECK_EQ(fdt_test_get_u64(dtbo, ht, "cpus", 0), 0x100);
	free(dtbo);
	config_free(&cfg);
	snprintf(cmd, sizeof(cmd), "rm -rf %s", dt_cpus);
	CHECK_EQ(system(cmd), 0);
}

static void put_tty(const char *tty, const char *type, const char *io_type, const char *base)
{
	char rel[128];

	mkdir_rel("class");
	mkdir_rel("class/tty");
	snprintf(rel, sizeof(rel), "class/tty/%s", tty);
	mkdir_rel(rel);
#define PUT(attr, value) do { \
	snprintf(rel, sizeof(rel), "class/tty/%s/" attr, tty); \
	put(rel, value, strlen(value)); \
} while (0)
	PUT("type", type);
	PUT("io_type", io_type);
	PUT("iomem_base", base);
	PUT("port", base);
#undef PUT
}

static void parse_console_config(void)
{
	char text[1024], err[64];

	config_free(&cfg);
	snprintf(text, sizeof(text),
		 "cpus = 1\nmemory = 1GB\nkernel = /boot/vmlinuz\nconsole = ttyS0\nconsole_login = %s\n",
		 login_path);
	CHECK_EQ(config_parse(text, &cfg, err, sizeof(err)), 0);
	put_tty("ttyS0", "4\n", "0\n", "0x3F8\n");
}

static void parse_config(const char *text)
{
	char err[64];

	config_free(&cfg);
	CHECK_EQ(config_parse(text, &cfg, err, sizeof(err)), 0);
}

static void console_puts_kernel_messages_on_the_line_through_earlycon(void)
{
	struct mkfs fs = { sysfs };

	setup();
	parse_config("cpus = 1\nmemory = 1GB\nkernel = /boot/vmlinuz\ncmdline = quiet\n"
		     "console = ttyAMA0\n");
	put_tty("ttyAMA0", "32\n", "3\n", "0x9000000\n");
	CHECK_EQ(arm_run(&cfg, "generation-1", &fs, &hooks), 0);
	CHECK_STREQ(calls.cmdline, "quiet earlycon=pl011,mmio32,0x9000000,115200 keep_bootcon");
	config_free(&cfg);
}

static void an_early_console_in_cmdline_wins(void)
{
	struct mkfs fs = { sysfs };

	setup();
	parse_config("cpus = 1\nmemory = 1GB\nkernel = /boot/vmlinuz\n"
		     "cmdline = earlyprintk=serial,ttyS0,115200 keep_bootcon\nconsole = ttyAMA0\n");
	put_tty("ttyAMA0", "32\n", "3\n", "0x9000000\n");
	CHECK_EQ(arm_run(&cfg, "generation-1", &fs, &hooks), 0);
	CHECK_STREQ(calls.cmdline, "earlyprintk=serial,ttyS0,115200 keep_bootcon");
	config_free(&cfg);
}

static void console_refuses_a_placeholder_port(void)
{
	struct mkfs fs = { sysfs };

	setup();
	parse_config("cpus = 1\nmemory = 1GB\nkernel = /boot/vmlinuz\nconsole = ttyS1\n");
	put_tty("ttyS1", "0\n", "0\n", "0x0\n");
	CHECK_EQ(arm_run(&cfg, "generation-1", &fs, &hooks), -ENODEV);
	CHECK_STREQ(calls.seq, "");
	config_free(&cfg);
}

static void a_login_needs_no_device_in_the_pool(void)
{
	struct mkfs fs = { sysfs };
	void *dtbo;
	size_t len;
	int op, res;

	setup();
	parse_console_config();
	CHECK_EQ(arm_run(&cfg, "generation-1", &fs, &hooks), 0);
	CHECK_STREQ(calls.cmdline, "earlycon=uart8250,io,0x3f8,115200 keep_bootcon");
	dtbo = read_blob("overlays/new", &len);
	op = fdt_subnode_offset(dtbo, fdt_subnode_offset(dtbo, fdt_path_offset(dtbo, "/fragment@0"),
							   "__overlay__"), "instance-create");
	res = fdt_subnode_offset(dtbo, op, "resources");
	CHECK(res >= 0);
	CHECK(fdt_subnode_offset(dtbo, res, "devices") < 0);
	free(dtbo);
	config_free(&cfg);
}

static void a_login_needs_an_8250_uart(void)
{
	struct mkfs fs = { sysfs };
	char text[1024];

	setup();
	snprintf(text, sizeof(text), "cpus = 1\nmemory = 1GB\nkernel = /boot/vmlinuz\n"
		 "console = ttyAMA0\nconsole_login = %s\n", login_path);
	parse_config(text);
	put_tty("ttyAMA0", "32\n", "3\n", "0x9000000\n");
	CHECK_EQ(arm_run(&cfg, "generation-1", &fs, &hooks), -EOPNOTSUPP);
	CHECK_STREQ(calls.seq, "");
	config_free(&cfg);
}

static void a_login_needs_an_io_port(void)
{
	struct mkfs fs = { sysfs };
	char text[1024];

	setup();
	snprintf(text, sizeof(text), "cpus = 1\nmemory = 1GB\nkernel = /boot/vmlinuz\n"
		 "console = ttyS4\nconsole_login = %s\n", login_path);
	parse_config(text);
	put_tty("ttyS4", "4\n", "3\n", "0xfe000000\n");
	CHECK_EQ(arm_run(&cfg, "generation-1", &fs, &hooks), -EOPNOTSUPP);
	CHECK_STREQ(calls.seq, "");
	config_free(&cfg);
}

static void put_ast_screen(void)
{
	static const char resource[] = "0x0000000180000000 0x0000000181ffffff 0x0000000000140204\n";
	char target[700], link[700];

	mkdir_rel("class/graphics");
	mkdir_rel("class/graphics/fb0");
	put("class/graphics/fb0/virtual_size", "1024,768\n", 9);
	put("class/graphics/fb0/bits_per_pixel", "32\n", 3);
	put("class/graphics/fb0/stride", "4096\n", 5);
	mkdir_rel("vga");
	mkdir_rel("ast");
	put("vga/resource", resource, sizeof(resource) - 1);
	snprintf(target, sizeof(target), "%s/ast", sysfs);
	snprintf(link, sizeof(link), "%s/vga/driver", sysfs);
	unlink(link);
	CHECK_EQ(symlink(target, link), 0);
	snprintf(target, sizeof(target), "%s/vga", sysfs);
	snprintf(link, sizeof(link), "%s/class/graphics/fb0/device", sysfs);
	unlink(link);
	CHECK_EQ(symlink(target, link), 0);
}

static void tty0_puts_kernel_messages_on_the_screen(void)
{
	struct mkfs fs = { sysfs };
	int frag, ov, op, chosen, fb;
	void *dtbo;
	size_t len;

	setup();
	parse_config("cpus = 1\nmemory = 1GB\nkernel = /boot/vmlinuz\ncmdline = quiet\n"
		     "console = tty0\n");
	put_ast_screen();
	CHECK_EQ(arm_run(&cfg, "generation-1", &fs, &hooks), 0);
	CHECK_STREQ(calls.cmdline, "quiet console=tty0");
	dtbo = read_blob("overlays/new", &len);
	frag = fdt_path_offset(dtbo, "/fragment@0");
	ov = fdt_subnode_offset(dtbo, frag, "__overlay__");
	op = fdt_subnode_offset(dtbo, ov, "instance-create");
	chosen = fdt_subnode_offset(dtbo, op, "chosen");
	fb = fdt_subnode_offset(dtbo, chosen, "framebuffer");
	CHECK(fb >= 0);
	CHECK_EQ(fdt_test_get_u64(dtbo, fb, "reg", 0), 0x180000000ULL);
	CHECK_EQ(fdt_test_get_u64(dtbo, fb, "reg", 1), 4096ULL * 768);
	free(dtbo);
	config_free(&cfg);
}

static void tty0_takes_no_login(void)
{
	struct mkfs fs = { sysfs };
	char text[1024];

	setup();
	snprintf(text, sizeof(text), "cpus = 1\nmemory = 1GB\nkernel = /boot/vmlinuz\n"
		 "console = tty0\nconsole_login = %s\n", login_path);
	parse_config(text);
	put_ast_screen();
	CHECK_EQ(arm_run(&cfg, "generation-1", &fs, &hooks), -EOPNOTSUPP);
	CHECK_STREQ(calls.seq, "");
	config_free(&cfg);
}

static void a_successor_without_the_tty_hands_on_its_own_earlycon(void)
{
	static const char own[] = "root=/dev/vda earlycon=pl011,mmio32,0x9000000,115200 keep_bootcon\n";
	struct mkfs fs = { sysfs };

	setup();
	parse_config("cpus = 1\nmemory = 1GB\nkernel = /boot/vmlinuz\nconsole = ttyAMA7\n");
	unlink(own_cmdline);
	CHECK_EQ(arm_run(&cfg, "generation-1", &fs, &hooks), -ENOENT);
	CHECK_STREQ(calls.seq, "");
	CHECK_EQ(file_write(own_cmdline, own, sizeof(own) - 1), 0);
	remove_successor();
	CHECK_EQ(arm_run(&cfg, "generation-1", &fs, &hooks), 0);
	CHECK_STREQ(calls.cmdline, "root=/dev/vda rd.retry=2147483647 rd.timeout=90 "
		    "rootdelay=90 earlycon=pl011,mmio32,0x9000000,115200 keep_bootcon");
	unlink(own_cmdline);
	config_free(&cfg);
}

/* On x86 the 8250 driver registers ttyS0 with or without a UART. */
static void a_successor_with_an_empty_tty_slot_hands_on_its_own_earlycon(void)
{
	static const char own[] = "earlycon=uart8250,io,0x3f8,115200 keep_bootcon\n";
	struct mkfs fs = { sysfs };

	setup();
	parse_config("cpus = 1\nmemory = 1GB\nkernel = /boot/vmlinuz\nconsole = ttyS0\n");
	put_tty("ttyS0", "0\n", "0\n", "0x0\n");
	CHECK_EQ(file_write(own_cmdline, own, sizeof(own) - 1), 0);
	put_own_host_tree();
	CHECK_EQ(arm_run(&cfg, "generation-1", &fs, &hooks), 0);
	CHECK_STREQ(calls.cmdline, "earlycon=uart8250,io,0x3f8,115200 keep_bootcon");
	remove_own_host_tree();
	remove_successor();
	CHECK_EQ(arm_run(&cfg, "generation-1", &fs, &hooks), -ENODEV);
	unlink(own_cmdline);
	config_free(&cfg);
}

static void arm_inherits_root_and_user_space_words_under_the_configured_ones(void)
{
	static const char own[] = "BOOT_IMAGE=/vmlinuz root=UUID=1234 ro quiet splash "
				  "crashkernel=512M console=tty0 isolcpus=2-3 net.ifnames=0 loglevel=0 "
				  "acpi=force nvme.io_queue_depth=64 "
				  "rd.lvm.lv=vg/root rd.timeout=5 systemd.unit=multi-user.target\n";
	struct mkfs fs = { sysfs };

	setup();
	parse_config("cpus = 1\nmemory = 1GB\nkernel = /boot/vmlinuz\n"
		     "cmdline = loglevel=7 nvme.io_queue_depth=64\n");
	CHECK_EQ(file_write(own_cmdline, own, sizeof(own) - 1), 0);
	CHECK_EQ(arm_run(&cfg, "generation-1", &fs, &hooks), 0);
	CHECK_STREQ(calls.cmdline, "root=UUID=1234 ro net.ifnames=0 rd.lvm.lv=vg/root "
		    "systemd.unit=multi-user.target loglevel=7 nvme.io_queue_depth=64 "
		    "rd.retry=2147483647 rd.timeout=90 rootdelay=90");
	unlink(own_cmdline);
	config_free(&cfg);
}

static void the_wait_for_the_root_is_the_operators_to_set(void)
{
	static const char own[] = "root=/dev/vda\n";
	struct mkfs fs = { sysfs };

	setup();
	parse_config("cpus = 1\nmemory = 1GB\nkernel = /boot/vmlinuz\n"
		     "cmdline = rd.timeout=300\n");
	CHECK_EQ(file_write(own_cmdline, own, sizeof(own) - 1), 0);
	CHECK_EQ(arm_run(&cfg, "generation-1", &fs, &hooks), 0);
	CHECK_STREQ(calls.cmdline, "root=/dev/vda rd.timeout=300 rd.retry=2147483647 rootdelay=90");
	config_free(&cfg);

	/* Not known to count from the takeover */
	remove_successor();
	parse_config("cpus = 1\nmemory = 1GB\nkernel = /boot/vmlinuz\n");
	cfg.initrd = strdup(own_cmdline);
	CHECK_EQ(arm_run(&cfg, "generation-1", &fs, &hooks), 0);
	CHECK_STREQ(calls.cmdline, "root=/dev/vda rd.retry=2147483647 rd.timeout=0 "
		    "rootdelay=2147483647");
	unlink(own_cmdline);
	config_free(&cfg);
}

static void arm_inherits_how_the_iommu_runs_under_the_configured_words(void)
{
	static const char own[] = "intel_iommu=on,sm_on intremap=nosid iommu=pt iommu.strict=1 "
				  "iommu.passthrough=0 iommufd.allow_unsafe_interrupts=1\n";
	struct mkfs fs = { sysfs };

	setup();
	parse_config("cpus = 1\nmemory = 1GB\nkernel = /boot/vmlinuz\n"
		     "cmdline = iommu.strict=0\n");
	CHECK_EQ(file_write(own_cmdline, own, sizeof(own) - 1), 0);
	CHECK_EQ(arm_run(&cfg, "generation-1", &fs, &hooks), 0);
	CHECK_STREQ(calls.cmdline, "intel_iommu=on,sm_on intremap=nosid iommu=pt "
		    "iommu.passthrough=0 iommu.strict=0");
	unlink(own_cmdline);
	config_free(&cfg);
}

static void arm_refuses_cpus_outside_the_pool(void)
{
	struct mkfs fs = { sysfs };
	char err[64];

	setup();
	config_free(&cfg);
	config_parse("cpus = 0-4\nmemory = 1GB\nkernel = /boot/vmlinuz\n", &cfg, err, sizeof(err));
	CHECK_EQ(arm_run(&cfg, "generation-1", &fs, &hooks), -ENOENT);
	CHECK_STREQ(calls.seq, "");
	config_free(&cfg);
}

static void arm_refuses_cpus_the_machine_lacks(void)
{
	struct mkfs fs = { sysfs };

	setup();
	parse_config("cpus = 4-5\nmemory = 1GB\nkernel = /boot/vmlinuz\n");
	CHECK_EQ(arm_run(&cfg, "generation-1", &fs, &hooks), -ENOENT);
	CHECK_STREQ(calls.seq, "");
	config_free(&cfg);
}

static void arm_refuses_more_memory_than_free(void)
{
	struct mkfs fs = { sysfs };

	setup();
	put_root_tree(1ULL << 30);
	CHECK_EQ(arm_run(&cfg, "generation-1", &fs, &hooks), -ENOSPC);
	CHECK_STREQ(calls.seq, "");
	config_free(&cfg);
}

static void arm_initialises_the_pool_when_there_is_none(void)
{
	struct mkfs fs = { sysfs };
	char err[64];
	void *dtb;
	size_t len;
	int res, devs, dev, plen;

	setup();
	config_free(&cfg);
	config_parse("cpus = 1-4\nmemory = 4GB\nkernel = /boot/vmlinuz\ndevices = 0000:09:00.0\n",
		     &cfg, err, sizeof(err));
	put_pci_device("0000:09:00.0", "0x1af4\n", "0x1041\n");
	put("device_tree", "", 0);
	CHECK_EQ(arm_run(&cfg, "generation-1", &fs, &hooks), 0);
	CHECK_STREQ(calls.seq, "KLE");
	dtb = read_blob("device_tree", &len);
	CHECK_EQ(fdtutil_check(dtb, len), 0);
	res = fdt_path_offset(dtb, "/resources");
	CHECK(res >= 0);
	CHECK_EQ(fdt_test_get_u64(dtb, res, "cpus", 0), 16);
	/* A kernel publishing no memory granule gets a memory block of headroom. */
	CHECK_EQ(fdt_test_get_u64(dtb, fdt_subnode_offset(dtb, res, "memory@0"), "size", 0),
		 (4ULL << 30) + (128ULL << 20));
	devs = fdt_subnode_offset(dtb, res, "devices");
	CHECK(devs >= 0);
	dev = fdt_first_subnode(dtb, devs);
	CHECK_STREQ(fdt_getprop(dtb, dev, "pci-id", NULL), "0000:09:00.0");
	CHECK_EQ(fdt32_to_cpu(*(const fdt32_t *)fdt_getprop(dtb, dev, "vendor-id", &plen)), 0x1af4);
	free(dtb);
	config_free(&cfg);
}

static void new_pool_headroom_is_one_memory_granule(void)
{
	void *tree = fdt_test_granule_tree(4ULL << 20);
	struct mkfs fs = { sysfs };
	char err[64];
	void *dtb;
	size_t len;
	int res;

	setup();
	config_free(&cfg);
	config_parse("cpus = 1-4\nmemory = 4GB\nkernel = /boot/vmlinuz\n", &cfg, err, sizeof(err));
	put("device_tree", tree, fdt_totalsize(tree));
	free(tree);
	CHECK_EQ(arm_run(&cfg, "generation-1", &fs, &hooks), 0);
	dtb = read_blob("device_tree", &len);
	res = fdt_path_offset(dtb, "/resources");
	CHECK_EQ(fdt_test_get_u64(dtb, fdt_subnode_offset(dtb, res, "memory@0"), "size", 0),
		 (4ULL << 30) + (4ULL << 20));
	free(dtb);
	config_free(&cfg);
}

static void a_new_pool_claims_the_memory_kept_at_the_takeover(void)
{
	void *tree = fdt_test_granule_tree(4ULL << 20);
	struct range kept = { 0x40000000, 0x20400000 };
	struct rangelist kept_list = { &kept, 1 };
	struct arm_hooks h = hooks;
	struct mkfs fs = { sysfs };
	char err[64], claim[512];
	void *dtb;
	size_t len;
	int res, mem;

	setup();
	snprintf(claim, sizeof(claim), "%s/pool-memory", sysfs);
	h.pool_claim_path = claim;
	CHECK_EQ(pool_claim_write(claim, &kept_list), 0);
	config_free(&cfg);
	config_parse("cpus = 1-4\nmemory = 512MB\nkernel = /boot/vmlinuz\n", &cfg, err, sizeof(err));
	put("device_tree", tree, fdt_totalsize(tree));
	free(tree);
	CHECK_EQ(arm_run(&cfg, "generation-1", &fs, &h), 0);
	dtb = read_blob("device_tree", &len);
	res = fdt_path_offset(dtb, "/resources");
	mem = fdt_subnode_offset(dtb, res, "memory@0");
	CHECK_EQ(fdt_test_get_u64(dtb, mem, "reg", 0), 0x40000000);
	CHECK_EQ(fdt_test_get_u64(dtb, mem, "reg", 1), 0x20400000);
	CHECK(fdt_subnode_offset(dtb, res, "memory@1") < 0);
	CHECK(access(claim, F_OK) < 0);
	free(dtb);
	config_free(&cfg);
}

static int low_baseline(const char *iomem, const char *memory, uint64_t reg[2], uint64_t *grow)
{
	void *tree = fdt_test_granule_tree(4ULL << 20), *dtb;
	struct mkfs fs = { sysfs };
	char err[64], conf[128];
	int res, mem;
	size_t len;

	setup();
	CHECK_EQ(file_write(iomem_path, iomem, strlen(iomem)), 0);
	config_free(&cfg);
	snprintf(conf, sizeof(conf), "cpus = 1-4\nmemory = %s\nkernel = /boot/vmlinuz\n", memory);
	config_parse(conf, &cfg, err, sizeof(err));
	put("device_tree", tree, fdt_totalsize(tree));
	free(tree);
	CHECK_EQ(arm_run(&cfg, "generation-1", &fs, &hooks), 0);
	config_free(&cfg);
	dtb = read_blob("device_tree", &len);
	res = fdt_path_offset(dtb, "/resources");
	mem = fdt_subnode_offset(dtb, res, "memory@1");
	if (mem >= 0) {
		*grow = fdt_test_get_u64(dtb, mem, "size", 0);
		mem = fdt_subnode_offset(dtb, res, "memory@0");
		reg[0] = fdt_test_get_u64(dtb, mem, "reg", 0);
		reg[1] = fdt_test_get_u64(dtb, mem, "reg", 1);
	}
	free(dtb);
	return mem >= 0;
}

static void a_new_pool_has_a_part_below_4_gb(void)
{
	static const char big[] =
		"00100000-bffdafff : System RAM\n"
		"100000000-43fffffff : System RAM\n";
	uint64_t reg[2], grow;

	CHECK_EQ(low_baseline(big, "1GB", reg, &grow), 1);
	CHECK_EQ(reg[0], 0xbcc00000);
	CHECK_EQ(reg[1], 48ULL << 20);
	CHECK_EQ(grow, (1024ULL - 48 + 4) << 20);
	/* A small successor keeps most of its memory for its image */
	CHECK_EQ(low_baseline(big, "128MB", reg, &grow), 1);
	CHECK_EQ(reg[1], 24ULL << 20);
	CHECK_EQ(grow, (128ULL - 24 + 4) << 20);
}

static void a_pool_that_cannot_miss_low_memory_does_not_name_any(void)
{
	uint64_t reg[2], grow;

	CHECK_EQ(low_baseline("00100000-7ffdbfff : System RAM\n", "1GB", reg, &grow), 0);
	/* No room above 4 GB for the pool */
	CHECK_EQ(low_baseline("00100000-bffdafff : System RAM\n"
			      "100000000-11fffffff : System RAM\n", "1GB", reg, &grow), 0);
	CHECK_EQ(low_baseline("8000000000-80ffffffff : System RAM\n", "1GB", reg, &grow), 0);
}

static void put_two_chunk_pool(uint64_t used)
{
	uint64_t free_cpus[] = { 16, 32, 48, 64 };
	void *fdt = fdt_test_begin(2048);

	fdt_property_u64(fdt, "memory-granule", 4ULL << 20);
	fdt_begin_node(fdt, "resources");
	fdt_test_u64_array(fdt, "cpus-available", free_cpus, 4);
	fdt_begin_node(fdt, "memory@100000000");
	fdt_test_reg(fdt, 0x100000000, 8ULL << 30);
	fdt_end_node(fdt);
	fdt_begin_node(fdt, "memory@b0000000");
	fdt_test_reg(fdt, 0xb0000000, 48ULL << 20);
	fdt_end_node(fdt);
	fdt_end_node(fdt);
	if (used) {
		fdt_begin_node(fdt, "instances");
		fdt_begin_node(fdt, "other");
		fdt_begin_node(fdt, "resources");
		fdt_property_u64(fdt, "memory-bytes", used);
		fdt_end_node(fdt);
		fdt_end_node(fdt);
		fdt_end_node(fdt);
	}
	fdt_test_finish(fdt);
	put("device_tree", fdt, fdt_totalsize(fdt));
	free(fdt);
}

static void check_low_part_named(uint64_t used, bool named)
{
	struct mkfs fs = { sysfs };
	void *dtbo;
	size_t len;
	int node;

	setup();
	put_two_chunk_pool(used);
	CHECK_EQ(arm_run(&cfg, "generation-1", &fs, &hooks), 0);
	config_free(&cfg);
	dtbo = read_blob("overlays/new", &len);
	node = fdt_path_offset(dtbo, "/fragment@1/__overlay__/memory-add/memory@0");
	CHECK_EQ(node >= 0, named);
	if (node >= 0) {
		CHECK_EQ(fdt_test_get_u64(dtbo, node, "reg", 0), 0xb0000000);
		CHECK_EQ(fdt_test_get_u64(dtbo, node, "reg", 1), 48ULL << 20);
	}
	free(dtbo);
}

static void the_successor_is_given_the_low_part_of_the_pool(void)
{
	check_low_part_named(0, true);
	/* Another instance may have it */
	check_low_part_named(1ULL << 30, false);
}

static void arm_waits_for_the_dump_of_the_predecessor(void)
{
	struct arm_hooks h = hooks;
	struct mkfs fs = { sysfs };
	char pending[512];

	setup();
	snprintf(pending, sizeof(pending), "%s/dump-pending", sysfs);
	h.dump_pending_path = pending;
	CHECK_EQ(file_write(pending, "dump 0x1000 0x1000\n", 19), 0);
	CHECK_EQ(arm_run(&cfg, "generation-1", &fs, &h), -EBUSY);
	unlink(pending);
	CHECK_EQ(arm_run(&cfg, "generation-1", &fs, &h), 0);
	config_free(&cfg);
}

/* A baseline refused for any reason, a CPU the kernel keeps for instance, must not lose the memory. */
static void a_failed_pool_keeps_the_record_of_the_kept_memory(void)
{
	void *tree = fdt_test_granule_tree(4ULL << 20);
	struct range kept = { 0x40000000, 0x20400000 };
	struct rangelist kept_list = { &kept, 1 }, back;
	struct arm_hooks h = hooks;
	struct mkfs fs = { sysfs };
	char err[64], claim[512], path[512];

	if (geteuid() == 0)
		return;
	setup();
	snprintf(claim, sizeof(claim), "%s/pool-memory", sysfs);
	snprintf(path, sizeof(path), "%s/device_tree", sysfs);
	h.pool_claim_path = claim;
	CHECK_EQ(pool_claim_write(claim, &kept_list), 0);
	config_free(&cfg);
	config_parse("cpus = 1-4\nmemory = 512MB\nkernel = /boot/vmlinuz\n", &cfg, err, sizeof(err));
	put("device_tree", tree, fdt_totalsize(tree));
	free(tree);
	CHECK_EQ(chmod(path, 0444), 0);
	CHECK(arm_run(&cfg, "generation-1", &fs, &h) < 0);
	CHECK_EQ(chmod(path, 0644), 0);
	CHECK_EQ(pool_claim_read(claim, &back), 0);
	CHECK_EQ(back.count, 1);
	CHECK_EQ(back.r[0].base, kept.base);
	CHECK_EQ(back.r[0].size, kept.size);
	rangelist_free(&back);
	unlink(claim);
	config_free(&cfg);
}

static void arm_refuses_a_pool_baseline_with_an_unknown_device(void)
{
	struct mkfs fs = { sysfs };
	char err[64];

	setup();
	config_free(&cfg);
	config_parse("cpus = 1\nmemory = 1GB\nkernel = /boot/vmlinuz\ndevices = 0000:0b:00.0\n",
		     &cfg, err, sizeof(err));
	put("device_tree", "", 0);
	CHECK_EQ(arm_run(&cfg, "generation-1", &fs, &hooks), -ENOENT);
	CHECK_STREQ(calls.seq, "");
	config_free(&cfg);
}

static void put_iommu(const char *id, const char *iommu, const char *type)
{
	char path[1024], target[128];

	snprintf(target, sizeof(target), "../../iommu/%s", iommu);
	snprintf(path, sizeof(path), "%s/%s/iommu", pci_root, id);
	unlink(path);
	CHECK_EQ(symlink(target, path), 0);
	snprintf(path, sizeof(path), "%s/%s/iommu_group", pci_root, id);
	mkdir(path, 0755);
	snprintf(path, sizeof(path), "%s/%s/iommu_group/type", pci_root, id);
	CHECK_EQ(file_write(path, type, strlen(type)), 0);
}

static void drop_iommu(const char *id)
{
	char path[1024];

	snprintf(path, sizeof(path), "%s/%s/iommu", pci_root, id);
	unlink(path);
}

static int arm_behind(const char *devices, const char *iommu, const char *type)
{
	struct mkfs fs = { sysfs };
	char text[256], err[64];
	int ret;

	setup();
	config_free(&cfg);
	snprintf(text, sizeof(text), "cpus = 1\nmemory = 1GB\nkernel = /boot/vmlinuz\n%s", devices);
	config_parse(text, &cfg, err, sizeof(err));
	put_pci_device("0000:09:00.0", "0x1af4\n", "0x1041\n");
	put_iommu("0000:09:00.0", iommu, type);
	ret = arm_run(&cfg, "generation-1", &fs, &hooks);
	drop_iommu("0000:09:00.0");
	config_free(&cfg);
	return ret;
}

static void arm_refuses_an_iommu_no_successor_can_take_over(void)
{
	CHECK_EQ(arm_behind("", "smmu.0x2b400000", "DMA\n"), -EOPNOTSUPP);
	CHECK_STREQ(calls.seq, "");
	CHECK_EQ(arm_behind("", "virtio0", "DMA-FQ\n"), -EOPNOTSUPP);
	CHECK_STREQ(calls.seq, "");
}

static void put_iort_with_smmu(uint64_t base)
{
	struct acpi_table t;
	uint32_t smmu, root;

	iort_begin(&t);
	smmu = iort_smmu3(&t, base, 1, 0);
	root = iort_pci_root(&t, 0);
	iort_map(&t, root, 0, 0xffff, 0, smmu, 0);
	CHECK_EQ(file_write(iort_path, t.b, t.len), 0);
}

static void arm_describes_the_smmu_in_the_host_tree(void)
{
	void *dtbo;
	size_t len;
	int ht, pci, n;

	put_iort_with_smmu(0x9050000);
	CHECK_EQ(arm_behind("", "smmu3.0x0000000009050000", "DMA\n"), 0);
	unlink(iort_path);
	dtbo = read_blob("overlays/new", &len);
	ht = chosen_host_tree(dtbo);
	CHECK(fdt_subnode_offset(dtbo, ht, "iommu@9050000") >= 0);
	pci = fdt_subnode_offset(dtbo, ht, "pci@0");
	CHECK(pci >= 0);
	CHECK(fdt_getprop(dtbo, pci, "iommu-map", &n) && n == 16);
	free(dtbo);
}

static void arm_refuses_an_smmu_the_firmware_does_not_describe(void)
{
	put_iort_with_smmu(0x9060000);
	CHECK_EQ(arm_behind("", "smmu3.0x0000000009050000", "DMA\n"), -ENOENT);
	CHECK_STREQ(calls.seq, "");
	unlink(iort_path);
}

static void arm_describes_the_vtd_units_of_an_intel_machine(void)
{
	struct acpi_table t;
	void *dtbo;
	size_t len;
	int ht, pci, n;

	acpi_begin(&t, "DMAR", 48);
	dmar_unit(&t, 1, 0, 0, 0xfed90000);
	CHECK_EQ(file_write(dmar_path, t.b, t.len), 0);
	CHECK_EQ(arm_behind("", "dmar0", "DMA-FQ\n"), 0);
	unlink(dmar_path);
	dtbo = read_blob("overlays/new", &len);
	ht = chosen_host_tree(dtbo);
	CHECK(fdt_subnode_offset(dtbo, ht, "iommu@fed90000") >= 0);
	pci = fdt_subnode_offset(dtbo, ht, "pci@0");
	CHECK(pci >= 0);
	CHECK(fdt_getprop(dtbo, pci, "iommu-map", &n) && n >= 16);
	free(dtbo);

	CHECK_EQ(arm_behind("", "dmar0", "DMA-FQ\n"), -ENOENT);
	CHECK_STREQ(calls.seq, "");
}

static void arm_passes_on_the_ivrs_of_an_amd_machine(void)
{
	struct acpi_table t;
	const void *ivrs;
	void *dtbo;
	size_t len;
	int node, n;

	acpi_begin(&t, "IVRS", 48);
	ivrs_block(&t, 0x11, 40, 0xfedc0000);
	CHECK_EQ(file_write(ivrs_path, t.b, t.len), 0);
	CHECK_EQ(arm_behind("", "ivhd0", "DMA-FQ\n"), 0);
	unlink(ivrs_path);
	dtbo = read_blob("overlays/new", &len);
	node = fdt_subnode_offset(dtbo, chosen_host_tree(dtbo), "iommu@fedc0000");
	CHECK(node >= 0);
	ivrs = fdt_getprop(dtbo, node, "multikernel,ivrs", &n);
	CHECK(ivrs && n == (int)t.len && !memcmp(ivrs, t.b, t.len));
	free(dtbo);

	CHECK_EQ(arm_behind("", "ivhd0", "DMA-FQ\n"), -ENOENT);
	CHECK_STREQ(calls.seq, "");
}

static void a_passthrough_iommu_matters_only_to_a_lent_device(void)
{
	CHECK_EQ(arm_behind("", "smmu.0x2b400000", "identity\n"), 0);
	CHECK_EQ(arm_behind("devices = 0000:09:00.0\n", "smmu.0x2b400000", "identity\n"),
		 -EOPNOTSUPP);
	CHECK_STREQ(calls.seq, "");
}

static void missing_pool_devices_are_added_by_overlay(void)
{
	struct mkfs fs = { sysfs };
	const char *present[] = { "0000:09:00.0" };
	struct pool_view pool = { .devices = { (char **)present, 1 } };
	char err[64];
	void *dtbo;
	size_t len;
	int frag, ov, op, item;

	setup();
	config_free(&cfg);
	config_parse("cpus = 1\nmemory = 1GB\nkernel = /boot/vmlinuz\n"
		     "devices = 0000:09:00.0, 0000:0a:00.0\n", &cfg, err, sizeof(err));
	CHECK_EQ(arm_pool_add_devices(&cfg, &fs, &pool), 1);
	dtbo = read_blob("overlays/new", &len);
	frag = fdt_path_offset(dtbo, "/fragment@0");
	CHECK_STREQ(fdt_getprop(dtbo, frag, "target-path", NULL), "/resources");
	ov = fdt_subnode_offset(dtbo, frag, "__overlay__");
	op = fdt_subnode_offset(dtbo, ov, "device-add");
	item = fdt_subnode_offset(dtbo, op, "pci@0");
	CHECK_STREQ(fdt_getprop(dtbo, item, "pci-id", NULL), "0000:0a:00.0");
	CHECK(fdt_subnode_offset(dtbo, op, "pci@1") < 0);
	free(dtbo);

	put("overlays/new", "", 0);
	config_free(&cfg);
	config_parse("cpus = 1\nmemory = 1GB\nkernel = /boot/vmlinuz\ndevices = 0000:09:00.0\n",
		     &cfg, err, sizeof(err));
	CHECK_EQ(arm_pool_add_devices(&cfg, &fs, &pool), 0);
	dtbo = read_blob("overlays/new", &len);
	CHECK_EQ(len, 0);
	free(dtbo);
	config_free(&cfg);
}

static void arm_uses_the_configured_initrd_over_the_default(void)
{
	struct mkfs fs = { sysfs };
	char other[700];
	struct cpio_entry e;

	setup();
	snprintf(other, sizeof(other), "%s/other.img", sysfs);
	CHECK_EQ(file_write(other, "OTHER-IMAGE-BYTES", 17), 0);
	cfg.initrd = strdup(other);
	CHECK_EQ(arm_run(&cfg, "generation-1", &fs, &hooks), 0);
	CHECK(calls.initrd_len > 17);
	CHECK(memcmp(calls.initrd, "OTHER-IMAGE-BYTES", 17) == 0);
	CHECK(memcmp(calls.initrd + 17, "\0\0\0", 3) == 0);
	{
		size_t off = 20;

		CHECK_EQ(cpio_next(calls.initrd, calls.initrd_len, &off, &e), 1);
		CHECK_STREQ(e.name, "etc");
	}
	config_free(&cfg);
}

static void arm_refuses_a_missing_image_before_creating_the_instance(void)
{
	struct mkfs fs = { sysfs };
	void *dtbo;
	size_t dtbo_len;

	setup();
	unlink(image_path);
	CHECK_EQ(arm_run(&cfg, "generation-1", &fs, &hooks), -ENOENT);
	CHECK_STREQ(calls.seq, "");
	dtbo = read_blob("overlays/new", &dtbo_len);
	CHECK_EQ(dtbo_len, 0);
	free(dtbo);
	config_free(&cfg);
}

static void device_names_resolve_to_pci_addresses(void)
{
	struct mkfs fs = { sysfs };
	char err[64], path[1400], target[1400];
	void *dtbo;
	size_t len;
	int frag, ov, op, item;

	setup();
	put_pci_device("0000:09:00.0", "0x1af4\n", "0x1041\n");
	mkdir_rel("class");
	mkdir_rel("class/net");
	mkdir_rel("devices");
	mkdir_rel("devices/pci0000:00");
	mkdir_rel("devices/pci0000:00/0000:09:00.0");
	mkdir_rel("devices/pci0000:00/0000:09:00.0/net");
	mkdir_rel("devices/pci0000:00/0000:09:00.0/net/eth9");
	snprintf(target, sizeof(target), "%s/devices/pci0000:00/0000:09:00.0/net/eth9", sysfs);
	snprintf(path, sizeof(path), "%s/class/net/eth9", sysfs);
	unlink(path);
	CHECK_EQ(symlink(target, path), 0);
	config_free(&cfg);
	config_parse("cpus = 1\nmemory = 1GB\nkernel = /boot/vmlinuz\ndevices = eth9\n",
		     &cfg, err, sizeof(err));
	CHECK_EQ(arm_run(&cfg, "generation-1", &fs, &hooks), 0);
	CHECK_STREQ(cfg.devices.items[0], "eth9");
	dtbo = read_blob("overlays/new", &len);
	frag = fdt_path_offset(dtbo, "/fragment@1");
	ov = fdt_subnode_offset(dtbo, frag, "__overlay__");
	op = fdt_subnode_offset(dtbo, ov, "device-add");
	item = fdt_subnode_offset(dtbo, op, "pci@0");
	CHECK_STREQ(fdt_getprop(dtbo, item, "pci-id", NULL), "0000:09:00.0");
	free(dtbo);

	config_free(&cfg);
	remove_successor();
	memset(&calls, 0, sizeof(calls));
	config_parse("cpus = 1\nmemory = 1GB\nkernel = /boot/vmlinuz\ndevices = nosuch0\n",
		     &cfg, err, sizeof(err));
	CHECK_EQ(arm_run(&cfg, "generation-1", &fs, &hooks), -ENOENT);
	CHECK_STREQ(calls.seq, "");
	config_free(&cfg);
}

static void arm_needs_kernel_cpus_and_memory(void)
{
	struct mkfs fs = { sysfs };
	char err[64];

	setup();
	config_free(&cfg);
	config_parse("cpus = 1\nmemory = 1GB\n", &cfg, err, sizeof(err));
	CHECK_EQ(arm_run(&cfg, "generation-1", &fs, &hooks), -EINVAL);
	config_free(&cfg);
}

static void arm_waits_until_the_successor_sees_this_kernel_alive(void)
{
	struct mkfs fs = { sysfs };

	setup();
	memset(&daemon_fake, 0, sizeof(daemon_fake));
	daemon_fake.answers_at = 5000;
	daemon_fake.alive_at = 7000;
	CHECK_EQ(arm_run(&cfg, "generation-1", &fs, &hooks), 0);
	CHECK_EQ(daemon_fake.asked_id, 5);
	CHECK(daemon_fake.now >= 7000 && daemon_fake.now < 8000);
	memset(&daemon_fake, 0, sizeof(daemon_fake));
	config_free(&cfg);
}

static void arm_fails_when_kmorphd_never_answers(void)
{
	struct mkfs fs = { sysfs };

	setup();
	memset(&daemon_fake, 0, sizeof(daemon_fake));
	daemon_fake.answers_at = UINT64_MAX;
	CHECK_EQ(arm_run(&cfg, "generation-1", &fs, &hooks), -ETIMEDOUT);
	CHECK_STREQ(calls.seq, "KLE");
	memset(&daemon_fake, 0, sizeof(daemon_fake));
	config_free(&cfg);
}

static void arm_fails_when_the_successor_never_sees_this_kernel(void)
{
	struct mkfs fs = { sysfs };

	setup();
	memset(&daemon_fake, 0, sizeof(daemon_fake));
	daemon_fake.alive_at = UINT64_MAX;
	CHECK_EQ(arm_run(&cfg, "generation-1", &fs, &hooks), -ETIMEDOUT);
	memset(&daemon_fake, 0, sizeof(daemon_fake));
	config_free(&cfg);
}

static void arm_refuses_a_host_without_the_vsock_transport(void)
{
	struct mkfs fs = { sysfs };
	char created[600];

	setup();
	snprintf(created, sizeof(created), "%s/overlays/new", sysfs);
	unlink(created);
	transport_error = -ENODEV;
	CHECK_EQ(arm_run(&cfg, "generation-1", &fs, &hooks), -ENODEV);
	transport_error = 0;
	CHECK_STREQ(calls.seq, "");
	CHECK(access(created, F_OK) < 0);
	config_free(&cfg);
}

static void arm_leaves_an_existing_successor_alone(void)
{
	struct mkfs fs = { sysfs };
	void *overlay;
	size_t len;

	setup();
	put_successor();
	CHECK_EQ(arm_run(&cfg, "generation-1", &fs, &hooks), -EEXIST);
	CHECK_STREQ(calls.seq, "");
	overlay = read_blob("overlays/new", &len);
	CHECK_EQ(len, 0);
	free(overlay);
	config_free(&cfg);
}

static void disarm_of_a_loaded_instance_skips_the_halt(void)
{
	struct mkfs fs = { sysfs };

	setup();
	put_successor();
	put("instances/generation-1/status", "loaded\n", 7);
	CHECK_EQ(disarm_run("generation-1", &fs, &hooks), 0);
	CHECK_STREQ(calls.seq, "U");
	config_free(&cfg);
}

static void disarm_of_a_bare_instance_only_removes_it(void)
{
	struct mkfs fs = { sysfs };

	setup();
	put_successor();
	put("instances/generation-1/status", "ready\n", 6);
	CHECK_EQ(disarm_run("generation-1", &fs, &hooks), 0);
	CHECK_STREQ(calls.seq, "");
	config_free(&cfg);
}

static void disarm_halts_then_removes_the_instance(void)
{
	struct mkfs fs = { sysfs };
	void *dtbo;
	size_t len;
	int frag, ov, op;

	setup();
	put_successor();
	CHECK_EQ(disarm_run("generation-1", &fs, &hooks), 0);
	CHECK_STREQ(calls.seq, "HU");
	CHECK_EQ(calls.halt_id, 5);
	CHECK_EQ(calls.unloaded_id, 5);
	dtbo = read_blob("overlays/new", &len);
	frag = fdt_path_offset(dtbo, "/fragment@0");
	ov = fdt_subnode_offset(dtbo, frag, "__overlay__");
	op = fdt_subnode_offset(dtbo, ov, "instance-remove");
	CHECK_STREQ(fdt_getprop(dtbo, op, "instance-name", NULL), "generation-1");
	free(dtbo);
	config_free(&cfg);
}

static void memory_must_hold_three_times_the_image(void)
{
	CHECK(arm_memory_fits(512ULL << 20, 100 << 20));
	CHECK(!arm_memory_fits(128ULL << 20, 60 << 20));
	CHECK(arm_memory_fits(3, 1));
	CHECK(!arm_memory_fits(2, 1));
}

static char snapshot_skipped[32];

static int fake_net_snapshot(const struct strlist *skip, char **text)
{
	snprintf(snapshot_skipped, sizeof(snapshot_skipped), "%s", skip->count ? skip->items[0] : "");
	*text = strdup("link 0000:01:00.0 enp1s0 52:54:00:12:34:56 1500\n");
	return 1;
}

static void arm_hands_the_network_identity_to_the_successor(void)
{
	struct arm_hooks h = hooks;
	struct mkfs fs = { sysfs };
	struct cpio_entry e;
	char err[64];

	setup();
	config_free(&cfg);
	config_parse("cpus = 1-4\nmemory = 4GB\n"
		     "kernel = /boot/vmlinuz\ndevices = 0000:00:1f.6\n", &cfg, err, sizeof(err));
	put_pci_device("0000:00:1f.6", "0x8086", "0x15b8");
	h.net_snapshot = fake_net_snapshot;
	CHECK_EQ(arm_run(&cfg, "generation-1", &fs, &h), 0);
	CHECK_STREQ(snapshot_skipped, "0000:00:1f.6");
	CHECK_EQ(appended_entry("etc/kmorph/network", &e), 1);
	CHECK(e.len && !memcmp(e.data, "link 0000:01:00.0 enp1s0", 24));
	config_free(&cfg);
}

static int steered_from;

static int fake_link_talk(void *ctx, struct rtnl_req *r)
{
	(void)ctx;
	if (rtnl_attr(&r->hdr, sizeof(struct ifinfomsg), IFLA_LINKINFO | NLA_F_NESTED))
		steered_from = ((struct ifinfomsg *)rtnl_body(&r->hdr))->ifi_index;
	return 0;
}

static int fake_link_ifindex(const char *name)
{
	return !strcmp(name, "mk-generatio-0") ? 9 : !strcmp(name, "enp1s0") ? 2 : 0;
}

static int fake_routed_snapshot(const struct strlist *skip, char **text)
{
	(void)skip;
	*text = strdup("link 0000:01:00.0 enp1s0 52:54:00:12:34:56 1500\n"
		       "route 0000:01:00.0 0.0.0.0/0 192.168.122.1 100 4 0\n");
	return 1;
}

static void arm_shares_the_default_route_interface_with_standby_services(void)
{
	char state[PATH_MAX];
	struct link_env env = { fake_link_talk, fake_link_ifindex, sysfs, sysfs, state, NULL };
	struct arm_hooks h = hooks;
	struct mkfs fs = { sysfs };
	struct cpio_entry e;
	char err[64];

	setup();
	snprintf(state, sizeof(state), "%s/standby-link", sysfs);
	config_free(&cfg);
	config_parse("cpus = 1-4\nmemory = 4GB\nkernel = /boot/vmlinuz\nstandby = nginx.service\n",
		     &cfg, err, sizeof(err));
	h.net_snapshot = fake_routed_snapshot;
	h.link = &env;
	steered_from = 0;
	CHECK_EQ(arm_run(&cfg, "generation-1", &fs, &h), 0);
	CHECK_EQ(appended_entry("etc/kmorph/standby-link", &e), 1);
	CHECK(e.len && !memcmp(e.data, "link enp1s0\n", 12));
	CHECK_EQ(steered_from, 9);
	CHECK_EQ(access(state, F_OK), 0);
	unlink(state);
	config_free(&cfg);
}

TEST_MAIN({
	if (!mkdtemp(sysfs)) {
		perror("mkdtemp");
		return 1;
	}
	snprintf(pci_root, sizeof(pci_root), "%s/pci", sysfs);
	mkdir(pci_root, 0755);
	snprintf(block_size, sizeof(block_size), "%s/block_size_bytes", sysfs);
	snprintf(madt_path, sizeof(madt_path), "%s/APIC", sysfs);
	snprintf(iort_path, sizeof(iort_path), "%s/IORT", sysfs);
	snprintf(dmar_path, sizeof(dmar_path), "%s/DMAR", sysfs);
	snprintf(ivrs_path, sizeof(ivrs_path), "%s/IVRS", sysfs);
	snprintf(fdt_path, sizeof(fdt_path), "%s/fdt", sysfs);
	snprintf(iomem_path, sizeof(iomem_path), "%s/iomem", sysfs);
	snprintf(vmcoreinfo_path, sizeof(vmcoreinfo_path), "%s/vmcoreinfo", sysfs);
	snprintf(cpu_root, sizeof(cpu_root), "%s/cpu", sysfs);
	snprintf(kcore_path, sizeof(kcore_path), "%s/kcore", sysfs);
	snprintf(image_path, sizeof(image_path), "%s/successor.img", sysfs);
	snprintf(login_path, sizeof(login_path), "%s/sh", sysfs);
	snprintf(class_root, sizeof(class_root), "%s/class", sysfs);
	snprintf(usb_root, sizeof(usb_root), "%s/usb", sysfs);
	snprintf(own_host_tree, sizeof(own_host_tree), "%s/host-tree", sysfs);
	snprintf(own_cmdline, sizeof(own_cmdline), "%s/cmdline", sysfs);
	snprintf(dt_cpus, sizeof(dt_cpus), "%s/dtcpus", sysfs);
	snprintf(mountinfo_path, sizeof(mountinfo_path), "%s/mountinfo", sysfs);
	mkdir(cpu_root, 0755);
	CHECK_EQ(file_write(block_size, "8000000\n", 8), 0);
	RUN(arm_creates_loads_and_execs);
	RUN(arm_names_the_daxfs_mounts_on_the_successors_command_line);
	RUN(the_operator_says_which_daxfs_to_keep);
	RUN(a_named_daxfs_that_cannot_be_kept_fails_the_arm);
	RUN(dump_config_relaxes_the_successors_devmem);
	RUN(arm_passes_devices_to_the_instance);
	RUN(arm_hands_over_a_host_tree_from_firmware_and_sysfs);
	RUN(arm_records_the_crash_layout_in_the_host_tree);
	RUN(arm_without_a_dump_omits_the_vmcore_node);
	RUN(arm_without_crash_support_omits_the_vmcore_node);
	RUN(arm_refuses_to_proceed_without_a_host_tree);
	RUN(arm_without_acpi_hands_over_its_own_host_tree);
	RUN(arm_hands_the_machines_ram_on);
	RUN(arm_without_acpi_reads_the_firmware_tree_cpus);
	RUN(console_puts_kernel_messages_on_the_line_through_earlycon);
	RUN(an_early_console_in_cmdline_wins);
	RUN(console_refuses_a_placeholder_port);
	RUN(a_login_needs_no_device_in_the_pool);
	RUN(a_login_needs_an_8250_uart);
	RUN(a_login_needs_an_io_port);
	RUN(tty0_puts_kernel_messages_on_the_screen);
	RUN(tty0_takes_no_login);
	RUN(a_successor_without_the_tty_hands_on_its_own_earlycon);
	RUN(a_successor_with_an_empty_tty_slot_hands_on_its_own_earlycon);
	RUN(arm_inherits_root_and_user_space_words_under_the_configured_ones);
	RUN(the_wait_for_the_root_is_the_operators_to_set);
	RUN(arm_inherits_how_the_iommu_runs_under_the_configured_words);
	RUN(arm_refuses_cpus_outside_the_pool);
	RUN(arm_refuses_cpus_the_machine_lacks);
	RUN(arm_refuses_more_memory_than_free);
	RUN(arm_initialises_the_pool_when_there_is_none);
	RUN(new_pool_headroom_is_one_memory_granule);
	RUN(a_new_pool_claims_the_memory_kept_at_the_takeover);
	RUN(a_new_pool_has_a_part_below_4_gb);
	RUN(a_pool_that_cannot_miss_low_memory_does_not_name_any);
	RUN(the_successor_is_given_the_low_part_of_the_pool);
	RUN(arm_waits_for_the_dump_of_the_predecessor);
	RUN(a_failed_pool_keeps_the_record_of_the_kept_memory);
	RUN(arm_refuses_a_pool_baseline_with_an_unknown_device);
	RUN(arm_refuses_an_iommu_no_successor_can_take_over);
	RUN(arm_describes_the_smmu_in_the_host_tree);
	RUN(arm_refuses_an_smmu_the_firmware_does_not_describe);
	RUN(arm_describes_the_vtd_units_of_an_intel_machine);
	RUN(arm_passes_on_the_ivrs_of_an_amd_machine);
	RUN(a_passthrough_iommu_matters_only_to_a_lent_device);
	RUN(missing_pool_devices_are_added_by_overlay);
	RUN(arm_uses_the_configured_initrd_over_the_default);
	RUN(arm_refuses_a_missing_image_before_creating_the_instance);
	RUN(device_names_resolve_to_pci_addresses);
	RUN(arm_needs_kernel_cpus_and_memory);
	RUN(arm_waits_until_the_successor_sees_this_kernel_alive);
	RUN(arm_fails_when_kmorphd_never_answers);
	RUN(arm_fails_when_the_successor_never_sees_this_kernel);
	RUN(arm_refuses_a_host_without_the_vsock_transport);
	RUN(memory_must_hold_three_times_the_image);
	RUN(arm_leaves_an_existing_successor_alone);
	RUN(disarm_of_a_loaded_instance_skips_the_halt);
	RUN(disarm_of_a_bare_instance_only_removes_it);
	RUN(disarm_halts_then_removes_the_instance);
	RUN(arm_hands_the_network_identity_to_the_successor);
	RUN(arm_shares_the_default_route_interface_with_standby_services);
})
