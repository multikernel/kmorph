#include <elf.h>
#include <errno.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

#include "test.h"
#include "fdt_helpers.h"
#include "kmorph/dump.h"
#include "kmorph/file.h"
#include "kmorph/fdtutil.h"
#include "ops.h"

static char root[] = "/tmp/kmorph-test-ops-XXXXXX";
static char devtree[512], sysfs[512], iomem[512], dumpfile[512], blocksize[512];
static char poolclaim[512], cmdline[512], pending[512];
static char pci[512], screen_driver[512];
static int fenced_ids[8], fenced_count;

static int fake_fence(int mk_id)
{
	fenced_ids[fenced_count++] = mk_id;
	return 0;
}

static void put(const char *path, const void *data, size_t len)
{
	CHECK_EQ(file_write(path, data, len), 0);
}

static void put_rel(const char *base, const char *rel, const void *data, size_t len)
{
	char path[1024];

	snprintf(path, sizeof(path), "%s/%s", base, rel);
	put(path, data, len);
}

static void mkdir_rel(const char *base, const char *rel)
{
	char path[1024];

	snprintf(path, sizeof(path), "%s/%s", base, rel);
	mkdir(path, 0755);
}

static void put_host_device(const char *id, uint32_t class)
{
	char node[64], rel[128], *p;
	fdt32_t cell = cpu_to_fdt32(class);

	snprintf(node, sizeof(node), "chosen/multikernel,host-tree/devices/pci_%s", id);
	for (p = node + strlen("chosen/multikernel,host-tree/devices/"); *p; p++)
		if (*p == ':' || *p == '.')
			*p = '_';
	mkdir_rel(devtree, node);
	snprintf(rel, sizeof(rel), "%s/pci-id", node);
	put_rel(devtree, rel, id, strlen(id) + 1);
	snprintf(rel, sizeof(rel), "%s/class-code", node);
	put_rel(devtree, rel, &cell, sizeof(cell));
}

/*
 * Machine: RAM [0x1000, 0x10000) and [0x100000, 0x300000); the successor
 * owns [0x200000, 0x300000) and CPUs 4,5 of 0..5; control regions at
 * [0x8000, 0x9000). PCI: a root port at 00:01.0, a disk at 04:00.0 and
 * NICs at 05:00.0 and 09:00.0, the last the successor's own.
 */
static void populate(void)
{
	uint64_t own[] = { 4, 5 }, machine[] = { 0, 1, 2, 3, 4, 5 };
	fdt32_t id = cpu_to_fdt32(3);
	static const char iomem_text[] =
		"00001000-0000ffff : Reserved\n"
		"00200000-002fffff : System RAM\n";

	mkdir(devtree, 0755);
	mkdir_rel(devtree, "resources");
	mkdir_rel(devtree, "chosen");
	mkdir_rel(devtree, "chosen/multikernel,host-tree");
	mkdir_rel(devtree, "chosen/multikernel,host-tree/memory@1000");
	mkdir_rel(devtree, "chosen/multikernel,host-tree/memory@100000");
	mkdir_rel(devtree, "chosen/multikernel,host-tree/vmcore");
	mkdir_rel(devtree, "chosen/multikernel,host-tree/vmcore/cpu-notes");
	mkdir_rel(devtree, "chosen/multikernel,host-tree/devices");
	put_host_device("0000:00:01.0", 0x060400);
	put_host_device("0000:04:00.0", 0x010802);
	put_host_device("0000:05:00.0", 0x020000);
	put_host_device("0000:09:00.0", 0x020000);
	mkdir(pci, 0755);
	mkdir_rel(pci, "devices");
	mkdir_rel(pci, "devices/0000:09:00.0");
	put_rel(pci, "drivers_autoprobe", "1", 1);
	put_rel(pci, "drivers_probe", "", 0);
	put_rel(devtree, "model", "successor", 10);
	put_rel(devtree, "id", &id, 4);
	{
		fdt64_t cells[6];
		size_t i;

		for (i = 0; i < 2; i++)
			cells[i] = cpu_to_fdt64(own[i]);
		put_rel(devtree, "resources/cpus", cells, 16);
		cells[0] = cpu_to_fdt64(0x8000);
		cells[1] = cpu_to_fdt64(0x1000);
		put_rel(devtree, "chosen/multikernel,reserved-memory", cells, 16);
		for (i = 0; i < 6; i++)
			cells[i] = cpu_to_fdt64(machine[i]);
		put_rel(devtree, "chosen/multikernel,host-tree/cpus", cells, 48);
		cells[0] = cpu_to_fdt64(0x1000);
		cells[1] = cpu_to_fdt64(0xf000);
		put_rel(devtree, "chosen/multikernel,host-tree/memory@1000/reg", cells, 16);
		cells[0] = cpu_to_fdt64(0x100000);
		cells[1] = cpu_to_fdt64(0x200000);
		put_rel(devtree, "chosen/multikernel,host-tree/memory@100000/reg", cells, 16);
		cells[0] = cpu_to_fdt64(0x1000);
		cells[1] = cpu_to_fdt64(0x400);
		put_rel(devtree, "chosen/multikernel,host-tree/vmcore/cpu-notes/reg", cells, 16);
	}

	mkdir(sysfs, 0755);
	mkdir_rel(sysfs, "overlays");
	put_rel(sysfs, "overlays/new", "", 0);
	mkdir_rel(sysfs, "overlays/tx_1");
	put_rel(sysfs, "overlays/tx_1/status", "applied\n", 8);
	put_rel(sysfs, "device_tree", "", 0);

	put(iomem, iomem_text, sizeof(iomem_text) - 1);
	put(blocksize, "1000\n", 5);
}

static struct ops_env env;

static void setup_env(const char *dump)
{
	env.devtree_root = devtree;
	env.sysfs_root = sysfs;
	env.iomem_path = iomem;
	env.dump_path = dump;
	env.dump_pending_path = pending;
	env.block_size_path = blocksize;
	env.fence_fn = fake_fence;
	fenced_count = 0;
	env.pci_bus = pci;
	env.screen_driver = NULL;
	env.reset_devices = false;
}

static void *read_blob_at(const char *base, const char *rel, size_t *len)
{
	char path[1024];
	void *blob;

	snprintf(path, sizeof(path), "%s/%s", base, rel);
	CHECK_EQ(file_read(path, &blob, len), 0);
	return blob;
}

static void *read_blob(const char *rel, size_t *len)
{
	return read_blob_at(sysfs, rel, len);
}

static void init_reads_identity_and_host_tree(void)
{
	struct ops o;

	setup_env(NULL);
	CHECK_EQ(ops_init(&o, &env), 0);
	CHECK_STREQ(o.self.name, "successor");
	CHECK_EQ(o.self.id, 3);
	CHECK_EQ(o.host.ram.count, 2);
	CHECK_EQ(o.host.cpus.count, 6);
	CHECK_EQ(o.self.reserved.count, 1);
	ops_free(&o);
}

static void init_fails_without_host_tree(void)
{
	struct ops o;
	struct ops_env bad = env;

	bad.devtree_root = "/nonexistent";
	CHECK(ops_init(&o, &bad) < 0);
}

static void fence_targets_the_predecessor(void)
{
	struct ops o;

	setup_env(NULL);
	CHECK_EQ(ops_init(&o, &env), 0);
	CHECK_EQ(ops_fence(&o), 0);
	CHECK_EQ(fenced_count, 1);
	CHECK_EQ(fenced_ids[0], 0);
	ops_free(&o);
}

static void adopt_computes_takeable_and_aligns_to_blocks(void)
{
	struct ops o;
	void *dtbo;
	size_t len;
	int frag, ov, op, m;

	setup_env(NULL);
	put(blocksize, "100000\n", 7);
	CHECK_EQ(ops_init(&o, &env), 0);
	CHECK_EQ(ops_adopt(&o), 0);
	CHECK_EQ(o.takeable.cpus.count, 4);
	CHECK_EQ(o.takeable.memory.count, 3);
	CHECK_EQ(o.adoptable.count, 1);
	CHECK_EQ(o.adoptable.r[0].base, 0x100000);
	CHECK_EQ(o.adoptable.r[0].size, 0x100000);

	dtbo = read_blob("overlays/new", &len);
	frag = fdt_path_offset(dtbo, "/fragment@0");
	ov = fdt_subnode_offset(dtbo, frag, "__overlay__");
	op = fdt_subnode_offset(dtbo, ov, "cpu-add");
	CHECK(fdt_subnode_offset(dtbo, op, "cpu@3") >= 0);
	CHECK(fdt_subnode_offset(dtbo, op, "cpu@4") < 0);
	op = fdt_subnode_offset(dtbo, ov, "memory-add");
	m = fdt_subnode_offset(dtbo, op, "memory@0");
	CHECK_EQ(fdt_test_get_u64(dtbo, m, "reg", 0), 0x100000);
	CHECK_EQ(fdt_test_get_u64(dtbo, m, "reg", 1), 0x100000);
	CHECK(fdt_subnode_offset(dtbo, op, "memory@1") < 0);
	free(dtbo);
	ops_free(&o);
	put(blocksize, "1000\n", 5);
}

static bool overlay_adds_cpu(const char *cpu)
{
	size_t len;
	void *dtbo = read_blob("overlays/new", &len);
	int frag = fdt_path_offset(dtbo, "/fragment@0");
	int ov = fdt_subnode_offset(dtbo, frag, "__overlay__");
	int op = fdt_subnode_offset(dtbo, ov, "cpu-add");
	bool found = fdt_subnode_offset(dtbo, op, cpu) >= 0;

	free(dtbo);
	return found;
}

static void adopt_leaves_out_cpus_named_faulty(void)
{
	fdt64_t named[2] = { cpu_to_fdt64(1), cpu_to_fdt64(3) };
	char path[1024];
	struct ops o;

	mkdir_rel(devtree, "chosen/multikernel,faults");
	put_rel(devtree, "chosen/multikernel,faults/cpus", named, sizeof(named));

	setup_env(NULL);
	CHECK_EQ(ops_init(&o, &env), 0);
	CHECK_EQ(ops_adopt(&o), 0);
	CHECK_EQ(o.takeable.cpus.count, 2);
	CHECK(overlay_adds_cpu("cpu@0"));
	CHECK(!overlay_adds_cpu("cpu@1"));
	CHECK(overlay_adds_cpu("cpu@2"));
	CHECK(!overlay_adds_cpu("cpu@3"));
	ops_free(&o);

	snprintf(path, sizeof(path), "%s/chosen/multikernel,faults/cpus", devtree);
	unlink(path);
}

static void adopt_aligns_to_the_memory_granule(void)
{
	void *tree = fdt_test_granule_tree(0x1000);
	struct ops o;
	size_t i;

	setup_env(NULL);
	put(blocksize, "100000\n", 7);
	put_rel(sysfs, "device_tree", tree, fdt_totalsize(tree));
	CHECK_EQ(ops_init(&o, &env), 0);
	CHECK_EQ(ops_adopt(&o), 0);
	CHECK_EQ(o.adoptable.count, o.takeable.memory.count);
	for (i = 0; i < o.adoptable.count; i++) {
		CHECK_EQ(o.adoptable.r[i].base, o.takeable.memory.r[i].base);
		CHECK_EQ(o.adoptable.r[i].size, o.takeable.memory.r[i].size);
	}
	ops_free(&o);
	free(tree);
	put_rel(sysfs, "device_tree", "", 0);
	put(blocksize, "1000\n", 5);
}

static void the_next_pool_is_kept_out_of_the_adopted_memory(void)
{
	struct ops o;
	struct rangelist file;
	struct range kept;
	void *dtbo;
	size_t len, i;
	uint64_t top = 0;
	int frag, ov, op, m;

	setup_env(NULL);
	env.next_memory = 0x1800;
	env.pool_claim_path = poolclaim;
	CHECK_EQ(ops_init(&o, &env), 0);
	CHECK_EQ(ops_adopt(&o), 0);
	/* the successor's memory rounded up to the 4 KB granule, plus one granule */
	CHECK_EQ(pool_claim_read(poolclaim, &file), 0);
	CHECK_EQ(file.count, 1);
	kept = file.r[0];
	rangelist_free(&file);
	CHECK_EQ(kept.size, 0x3000);
	CHECK_EQ(kept.base, o.pool_claims.r[0].base);
	for (i = 0; i < o.takeable.memory.count; i++)
		if (o.takeable.memory.r[i].base + o.takeable.memory.r[i].size == kept.base + kept.size)
			top = kept.base + kept.size;
	CHECK_EQ(top, kept.base + kept.size);

	dtbo = read_blob("overlays/new", &len);
	frag = fdt_path_offset(dtbo, "/fragment@0");
	ov = fdt_subnode_offset(dtbo, frag, "__overlay__");
	op = fdt_subnode_offset(dtbo, ov, "memory-add");
	fdt_for_each_subnode(m, dtbo, op) {
		uint64_t base = fdt_test_get_u64(dtbo, m, "reg", 0);
		uint64_t size = fdt_test_get_u64(dtbo, m, "reg", 1);

		CHECK(base + size <= kept.base || base >= kept.base + kept.size);
	}
	free(dtbo);
	ops_free(&o);
	unlink(poolclaim);
	env.next_memory = 0;
	env.pool_claim_path = NULL;
}

static void the_next_pool_is_kept_a_part_below_4_gb(void)
{
	struct rangelist kept;
	struct ops o;

	setup_env(NULL);
	put(blocksize, "400000\n", 7);
	env.next_memory = 512ULL << 20;
	env.pool_claim_path = poolclaim;
	CHECK_EQ(ops_init(&o, &env), 0);
	CHECK_EQ(rangeset_add(&o.host.ram, 0x40000000, 0x40000000), 0);
	CHECK_EQ(rangeset_add(&o.host.ram, 0x100000000, 0x80000000), 0);
	CHECK_EQ(ops_adopt(&o), 0);
	CHECK_EQ(pool_claim_read(poolclaim, &kept), 0);
	CHECK_EQ(kept.count, 2);
	CHECK_EQ(kept.r[0].size, (512ULL - 48 + 4) << 20);
	CHECK_EQ(kept.r[0].base + kept.r[0].size, 0x180000000);
	CHECK_EQ(kept.r[1].size, 48ULL << 20);
	CHECK_EQ(kept.r[1].base + kept.r[1].size, 0x80000000);
	CHECK(!rangeset_contains(&o.adoptable, kept.r[0].base, kept.r[0].size));
	CHECK(!rangeset_contains(&o.adoptable, kept.r[1].base, kept.r[1].size));
	rangelist_free(&kept);
	ops_free(&o);
	unlink(poolclaim);
	put(blocksize, "1000\n", 5);
	env.next_memory = 0;
	env.pool_claim_path = NULL;
}

static void daxfs_regions_stay_out_of_the_adopted_memory(void)
{
	static const char line[] =
		"root=/dev/vda2 kmorph.daxfs=/a:rw,phys=0x140000,size=0x20000 "
		"kmorph.daxfs=/b:rw,phys=0x400000,size=4096\n";
	struct ops o;

	setup_env(NULL);
	put(cmdline, line, sizeof(line) - 1);
	env.cmdline_path = cmdline;
	CHECK_EQ(ops_init(&o, &env), 0);
	CHECK_EQ(o.daxfs.count, 2);
	CHECK_EQ(ops_adopt(&o), 0);
	CHECK_EQ(o.takeable.memory.count, 4);
	CHECK(!rangeset_contains(&o.takeable.memory, 0x140000, 0x1000));
	CHECK(!rangeset_contains(&o.adoptable, 0x15f000, 0x1000));
	CHECK(rangeset_contains(&o.adoptable, 0x100000, 0x40000));
	CHECK(rangeset_contains(&o.adoptable, 0x160000, 0xa0000));
	ops_free(&o);

	env.cmdline_path = "/nonexistent";
	CHECK(ops_init(&o, &env) < 0);
	env.cmdline_path = NULL;
}

static void adopt_without_dump_takes_everything(void)
{
	struct ops o;
	void *dtbo;
	size_t len;
	int frag, ov;

	setup_env(NULL);
	CHECK_EQ(ops_init(&o, &env), 0);
	CHECK_EQ(ops_adopt(&o), 0);

	dtbo = read_blob("overlays/new", &len);
	CHECK_EQ(fdtutil_check(dtbo, len), 0);
	frag = fdt_path_offset(dtbo, "/fragment@0");
	CHECK_STREQ(fdt_getprop(dtbo, frag, "target-path", NULL), "/instances/successor");
	ov = fdt_subnode_offset(dtbo, frag, "__overlay__");
	CHECK(fdt_subnode_offset(dtbo, ov, "cpu-add") >= 0);
	CHECK(fdt_subnode_offset(dtbo, ov, "memory-add") >= 0);
	CHECK(access(pending, F_OK) < 0);
	free(dtbo);
	ops_free(&o);
}

static void adopt_with_dump_leaves_the_memory_for_kmorph_dump(void)
{
	struct rangeset memory = RANGESET_INIT, reap = RANGESET_INIT;
	struct ops o;
	void *dtbo;
	size_t len;
	int frag, ov;

	setup_env(dumpfile);
	CHECK_EQ(ops_init(&o, &env), 0);
	CHECK_EQ(ops_adopt(&o), 0);

	dtbo = read_blob("overlays/new", &len);
	frag = fdt_path_offset(dtbo, "/fragment@0");
	ov = fdt_subnode_offset(dtbo, frag, "__overlay__");
	CHECK(fdt_subnode_offset(dtbo, ov, "cpu-add") >= 0);
	CHECK(fdt_subnode_offset(dtbo, ov, "memory-add") < 0);
	free(dtbo);
	CHECK(access(dumpfile, F_OK) < 0);

	CHECK_EQ(dump_pending_read(pending, &memory, &reap), 0);
	CHECK_EQ(memory.count, o.takeable.memory.count);
	CHECK_EQ(rangeset_total(&memory), rangeset_total(&o.takeable.memory));
	CHECK_EQ(reap.count, o.adoptable.count);
	CHECK_EQ(rangeset_total(&reap), rangeset_total(&o.adoptable));
	rangeset_free(&memory);
	rangeset_free(&reap);
	unlink(pending);
	ops_free(&o);
}

static void a_record_that_cannot_be_written_costs_the_dump_not_the_memory(void)
{
	struct ops o;
	struct ops_env bad;
	void *dtbo;
	size_t len;
	int frag, ov;

	setup_env(dumpfile);
	bad = env;
	bad.dump_pending_path = "/nonexistent/dump-pending";
	CHECK_EQ(ops_init(&o, &bad), 0);
	CHECK_EQ(ops_adopt(&o), 0);
	dtbo = read_blob("overlays/new", &len);
	frag = fdt_path_offset(dtbo, "/fragment@0");
	ov = fdt_subnode_offset(dtbo, frag, "__overlay__");
	CHECK(fdt_subnode_offset(dtbo, ov, "memory-add") >= 0);
	free(dtbo);
	ops_free(&o);
}

/* The PCI id named by the last overlay written, which adds one device. */
static void check_last_device_add(const char *id)
{
	void *dtbo;
	size_t len;
	int frag, ov, op, item;

	dtbo = read_blob("overlays/new", &len);
	frag = fdt_path_offset(dtbo, "/fragment@0");
	CHECK_STREQ(fdt_getprop(dtbo, frag, "target-path", NULL), "/instances/successor");
	ov = fdt_subnode_offset(dtbo, frag, "__overlay__");
	op = fdt_subnode_offset(dtbo, ov, "device-add");
	item = fdt_subnode_offset(dtbo, op, "pci@0");
	CHECK_STREQ(fdt_getprop(dtbo, item, "pci-id", NULL), id);
	free(dtbo);
}

static void adopt_devices_takes_every_function_it_lacks_but_bridges(void)
{
	struct ops o;

	setup_env(NULL);
	CHECK_EQ(ops_init(&o, &env), 0);
	CHECK_EQ(ops_adopt_devices(&o), 0);
	CHECK_EQ(o.devices_adopted, 2);
	check_last_device_add("0000:05:00.0");
	ops_free(&o);
}

static void a_device_that_fails_does_not_stop_the_others(void)
{
	struct ops o;

	setup_env(NULL);
	put_rel(sysfs, "overlays/tx_1/status", "failed\n", 7);
	CHECK_EQ(ops_init(&o, &env), 0);
	CHECK(ops_adopt_devices(&o) < 0);
	CHECK_EQ(o.devices_adopted, 0);
	check_last_device_add("0000:05:00.0");
	ops_free(&o);
	put_rel(sysfs, "overlays/tx_1/status", "applied\n", 8);
}

/* The NIC lookup runs after the device overlays; what follows them is made to succeed. */
static int find_no_nic(const char *id, unsigned int wait_ms, char *name, size_t len, int *ifindex)
{
	(void)id; (void)wait_ms; (void)name; (void)len; (void)ifindex;
	put_rel(sysfs, "overlays/tx_1/status", "applied\n", 8);
	return -ENODEV;
}

static void ignore_state(struct takeover *t, enum takeover_state s) { (void)t; (void)s; }

static void take_over_without_a_nic(const char *device_status, int error)
{
	static struct netsnap snap;
	const struct netsnap_env no_nic = { .find = find_no_nic };
	struct takeover_ops tk_ops = ops_takeover_base;
	struct takeover t;
	struct ops o;

	snap.count = 1;
	strcpy(snap.links[0].pci, "0000:05:00.0");
	strcpy(snap.links[0].name, "eth0");
	snap.links[0].naddrs = 1;
	tk_ops.on_state = ignore_state;
	setup_env(NULL);
	env.network = &snap;
	env.net_env = &no_nic;
	put_rel(sysfs, "overlays/tx_1/status", device_status, strlen(device_status));
	CHECK_EQ(ops_init(&o, &env), 0);
	takeover_init(&t, &tk_ops, &o, 1, 0);
	takeover_handle(&t, TK_EV_PROBE_SILENT);
	CHECK_EQ(t.state, TK_TAKEN_OVER);
	CHECK_EQ(takeover_error(&t), error);
	ops_free(&o);
	env.network = NULL;
	env.net_env = NULL;
}

static void a_takeover_reports_the_devices_it_did_without(void)
{
	take_over_without_a_nic("failed\n", -EIO);
	take_over_without_a_nic("applied\n", -ENODEV);
}

/* The NIC on bus 6 ran on through the takeover; the one on bus 9 came back as interface 12. */
static char net_trace[256];

static int own_nics(struct netsnap *s)
{
	return netsnap_parse("link 0000:06:00.0 eth0 52:54:00:00:00:06 1500\n"
			     "addr 0000:06:00.0 10.0.6.1/24 - forever forever\n"
			     "link 0000:09:00.0 eth1 52:54:00:00:00:09 1500\n"
			     "addr 0000:09:00.0 10.0.9.1/24 - forever forever\n"
			     "route 0000:09:00.0 0.0.0.0/0 10.0.9.254 0 3 0\n", s) ||
	       (s->links[0].ifindex = 2, s->links[1].ifindex = 3, 0);
}

static int find_own_nic(const char *id, unsigned int wait_ms, char *name, size_t len, int *ifindex)
{
	bool ran_on = !strcmp(id, "0000:06:00.0");

	(void)wait_ms;
	snprintf(name, len, "%s", ran_on ? "eth0" : "eth2");
	*ifindex = ran_on ? 2 : 12;
	return 0;
}

static int trace_talk(void *ctx, struct rtnl_req *r)
{
	const int *index = rtnl_body(&r->hdr);
	char line[32];

	(void)ctx;
	if (r->hdr.nlmsg_type == RTM_NEWROUTE) {
		snprintf(line, sizeof(line), "route%s;",
			 r->hdr.nlmsg_flags & NLM_F_REPLACE ? " replaces" : "");
		strcat(net_trace, line);
		return -EEXIST;
	}
	/* The interface index is the second word of both messages */
	snprintf(line, sizeof(line), "%s %d;",
		 r->hdr.nlmsg_type == RTM_NEWADDR ? "addr" : "link", index[1]);
	strcat(net_trace, line);
	return 0;
}

static time_t any_time(void)
{
	return 1;
}

static void the_successors_own_nic_gets_its_addresses_back(void)
{
	static const struct netsnap_env nics = { find_own_nic, trace_talk, any_time, NULL };
	struct ops o;

	setup_env(NULL);
	env.net_collect = own_nics;
	env.net_env = &nics;
	net_trace[0] = '\0';
	CHECK_EQ(ops_init(&o, &env), 0);
	CHECK_EQ(ops_fence(&o), 0);
	CHECK_STREQ(net_trace, "");
	CHECK_EQ(ops_devices(&o), 0);
	CHECK_STREQ(net_trace, "link 12;link 12;addr 12;route;");
	ops_free(&o);
	env.net_collect = NULL;
	env.net_env = NULL;
}

static char *read_text(const char *base, const char *rel)
{
	char path[1024], *text;

	snprintf(path, sizeof(path), "%s/%s", base, rel);
	CHECK_EQ(file_read_string(path, &text), 0);
	return text;
}

static void remove_rel(const char *base, const char *rel)
{
	char path[1024];

	snprintf(path, sizeof(path), "%s/%s", base, rel);
	CHECK_EQ(remove(path), 0);
}

/*
 * The kernel would create each adopted function under devices; here
 * 04:00.0 can be reset and 05:00.0 cannot, so it is only quiesced.
 */
static void reset_devices_resets_each_before_its_driver_probes(void)
{
	uint8_t config[64] = { [4] = 0x07, [5] = 0x01 }, *after;
	struct ops o;
	size_t len;
	char *text;

	setup_env(NULL);
	env.reset_devices = true;
	put_rel(pci, "drivers_autoprobe", "1", 1);
	CHECK_EQ(ops_init(&o, &env), 0);
	CHECK_EQ(o.foreign_count, 2);
	mkdir_rel(pci, "devices/0000:04:00.0");
	put_rel(pci, "devices/0000:04:00.0/reset", "", 0);
	mkdir_rel(pci, "devices/0000:05:00.0");
	put_rel(pci, "devices/0000:05:00.0/config", config, sizeof(config));

	CHECK_EQ(ops_fence(&o), 0);
	text = read_text(pci, "drivers_autoprobe");
	CHECK_STREQ(text, "0");
	free(text);
	CHECK_EQ(ops_adopt_devices(&o), 0);
	CHECK_EQ(o.devices_adopted, 2);
	text = read_text(pci, "devices/0000:04:00.0/reset");
	CHECK_STREQ(text, "1");
	free(text);
	after = read_blob_at(pci, "devices/0000:05:00.0/config", &len);
	CHECK_EQ(after[4], 0x03);
	CHECK_EQ(after[5], 0x01);
	free(after);
	text = read_text(pci, "drivers_autoprobe");
	CHECK_STREQ(text, "1");
	free(text);
	/* The last one is this kernel's own, which is back without a driver */
	text = read_text(pci, "drivers_probe");
	CHECK_STREQ(text, "0000:09:00.0");
	free(text);
	ops_free(&o);

	remove_rel(pci, "devices/0000:04:00.0/reset");
	remove_rel(pci, "devices/0000:04:00.0");
	remove_rel(pci, "devices/0000:05:00.0/config");
	remove_rel(pci, "devices/0000:05:00.0");
	put_rel(pci, "drivers_probe", "", 0);
}

static void put_live_function(const char *id)
{
	uint8_t config[64] = { [4] = 0x07, [5] = 0x01 };
	char rel[128];

	snprintf(rel, sizeof(rel), "devices/%s", id);
	mkdir_rel(pci, rel);
	snprintf(rel, sizeof(rel), "devices/%s/config", id);
	put_rel(pci, rel, config, sizeof(config));
}

static void remove_function(const char *id)
{
	char rel[128];

	snprintf(rel, sizeof(rel), "devices/%s/config", id);
	remove_rel(pci, rel);
	snprintf(rel, sizeof(rel), "devices/%s", id);
	remove_rel(pci, rel);
}

static void without_reset_devices_are_left_as_they_are(void)
{
	struct ops o;
	uint8_t *after;
	size_t len;
	char *text;

	setup_env(NULL);
	CHECK_EQ(ops_init(&o, &env), 0);
	put_live_function("0000:04:00.0");
	CHECK_EQ(ops_fence(&o), 0);
	CHECK_EQ(ops_adopt_devices(&o), 0);
	after = read_blob_at(pci, "devices/0000:04:00.0/config", &len);
	CHECK_EQ(after[4], 0x07);
	free(after);
	text = read_text(pci, "drivers_autoprobe");
	CHECK_STREQ(text, "1");
	free(text);
	ops_free(&o);

	remove_function("0000:04:00.0");
	put_rel(pci, "drivers_probe", "", 0);
}

static int failing_fence(int mk_id)
{
	(void)mk_id;
	return -ETIMEDOUT;
}

static void a_failed_fence_lets_drivers_bind_again(void)
{
	struct ops o;
	char *text;

	setup_env(NULL);
	env.fence_fn = failing_fence;
	CHECK_EQ(ops_init(&o, &env), 0);
	CHECK_EQ(ops_fence(&o), -ETIMEDOUT);
	text = read_text(pci, "drivers_autoprobe");
	CHECK_STREQ(text, "1");
	free(text);
	ops_free(&o);
}

static int screen_fence_result;

static int fence_without_a_screen(int mk_id)
{
	char *text = read_text(screen_driver, "unbind");

	(void)mk_id;
	CHECK_STREQ(text, "94000000.framebuffer");
	free(text);
	text = read_text(screen_driver, "bind");
	CHECK_STREQ(text, "");
	free(text);
	return screen_fence_result;
}

static void check_screen_across_fence(int result)
{
	struct ops o;
	char *text;

	setup_env(NULL);
	env.fence_fn = fence_without_a_screen;
	env.screen_driver = screen_driver;
	screen_fence_result = result;
	put_rel(screen_driver, "bind", "", 0);
	put_rel(screen_driver, "unbind", "", 0);
	CHECK_EQ(ops_init(&o, &env), 0);
	CHECK_EQ(ops_fence(&o), result);
	text = read_text(screen_driver, "bind");
	CHECK_STREQ(text, "94000000.framebuffer");
	free(text);
	ops_free(&o);
}

static void the_screen_has_no_driver_during_the_fence(void)
{
	char path[1024];

	mkdir(screen_driver, 0755);
	snprintf(path, sizeof(path), "%s/module", screen_driver);
	CHECK_EQ(symlink("../simplefb", path), 0);
	snprintf(path, sizeof(path), "%s/94000000.framebuffer", screen_driver);
	CHECK_EQ(symlink("../94000000.framebuffer", path), 0);
	check_screen_across_fence(0);
	check_screen_across_fence(-ETIMEDOUT);
}

static void a_screen_driver_without_a_screen_is_left_alone(void)
{
	char path[1024], *text;
	struct ops o;

	setup_env(NULL);
	env.screen_driver = screen_driver;
	snprintf(path, sizeof(path), "%s/94000000.framebuffer", screen_driver);
	CHECK_EQ(unlink(path), 0);
	put_rel(screen_driver, "bind", "", 0);
	put_rel(screen_driver, "unbind", "", 0);
	CHECK_EQ(ops_init(&o, &env), 0);
	CHECK_EQ(ops_fence(&o), 0);
	text = read_text(screen_driver, "unbind");
	CHECK_STREQ(text, "");
	free(text);
	text = read_text(screen_driver, "bind");
	CHECK_STREQ(text, "");
	free(text);
	ops_free(&o);
}

static void the_iommus_of_the_machine_are_not_adopted(void)
{
	struct ops o;

	setup_env(NULL);
	put_host_device("0000:05:00.0", 0x080600);
	CHECK_EQ(ops_init(&o, &env), 0);
	CHECK_EQ(o.foreign_count, 1);
	ops_free(&o);
	put_host_device("0000:05:00.0", 0x020000);
}

#define HOST_DEVICES "chosen/multikernel,host-tree/devices/"

static void bind_driver(const char *id, const char *driver)
{
	char path[1024], target[64];

	snprintf(path, sizeof(path), "%s/devices/%s/driver", pci, id);
	snprintf(target, sizeof(target), "../../../bus/pci/drivers/%s", driver);
	CHECK_EQ(symlink(target, path), 0);
}

/* The NIC at 05:00.0 had no driver on the predecessor, so it needs none here. */
static void devices_the_predecessor_drove_are_watched_until_bound(void)
{
	struct ops o;

	setup_env(NULL);
	put_rel(devtree, HOST_DEVICES "pci_0000_04_00_0/driver", "nvme", 5);
	CHECK_EQ(ops_init(&o, &env), 0);
	mkdir_rel(pci, "devices/0000:04:00.0");
	mkdir_rel(pci, "devices/0000:05:00.0");
	CHECK_EQ(o.undriven_count, 0);

	CHECK_EQ(ops_devices(&o), 0);
	CHECK_EQ(o.undriven_count, 1);
	CHECK_STREQ(o.undriven[0]->id, "0000:04:00.0");
	CHECK(!ops_update_undriven(&o));

	bind_driver("0000:04:00.0", "nvme");
	CHECK(ops_update_undriven(&o));
	CHECK_EQ(o.undriven_count, 0);

	/* An administrator may unbind it later */
	remove_rel(pci, "devices/0000:04:00.0/driver");
	CHECK(!ops_update_undriven(&o));
	CHECK_EQ(o.undriven_count, 0);
	ops_free(&o);

	remove_rel(pci, "devices/0000:04:00.0");
	remove_rel(pci, "devices/0000:05:00.0");
	remove_rel(devtree, HOST_DEVICES "pci_0000_04_00_0/driver");
}

#define HOST_IOMMU "chosen/multikernel,host-tree/iommu@fed90000"

static void put_host_iommu(uint64_t base)
{
	fdt64_t reg[2] = { cpu_to_fdt64(base), cpu_to_fdt64(0x1000) };

	mkdir_rel(devtree, HOST_IOMMU);
	put_rel(devtree, HOST_IOMMU "/reg", reg, sizeof(reg));
}

static void remove_host_iommu(void)
{
	remove_rel(devtree, HOST_IOMMU "/reg");
	remove_rel(devtree, HOST_IOMMU);
}

static void check_last_iommu_add(uint64_t base)
{
	void *dtbo;
	size_t len;
	int frag, ov, op, item;

	dtbo = read_blob("overlays/new", &len);
	frag = fdt_path_offset(dtbo, "/fragment@0");
	CHECK_STREQ(fdt_getprop(dtbo, frag, "target-path", NULL), "/instances/successor");
	ov = fdt_subnode_offset(dtbo, frag, "__overlay__");
	op = fdt_subnode_offset(dtbo, ov, "iommu-add");
	CHECK(op >= 0);
	item = fdt_subnode_offset(dtbo, op, "dmar@0");
	CHECK_EQ(fdt_test_get_u64(dtbo, item, "reg", 0), base);
	free(dtbo);
}

/*
 * The dead host's IOMMU would translate the successor's DMA through the
 * host's page tables, so the successor claims it once nothing the host
 * set up can still reach memory: every function adopted and quiesced.
 */
static void quiesced_devices_let_the_successor_claim_the_iommu(void)
{
	struct ops o;
	uint8_t *after;
	size_t len;
	char *text;

	setup_env(NULL);
	put_host_iommu(0xfed90000);
	CHECK_EQ(ops_init(&o, &env), 0);
	put_live_function("0000:04:00.0");
	put_live_function("0000:05:00.0");

	CHECK_EQ(ops_fence(&o), 0);
	CHECK_EQ(ops_adopt_devices(&o), 0);
	after = read_blob_at(pci, "devices/0000:04:00.0/config", &len);
	CHECK_EQ(after[4], 0x03);
	free(after);
	check_last_iommu_add(0xfed90000);
	text = read_text(pci, "drivers_autoprobe");
	CHECK_STREQ(text, "1");
	free(text);
	/* The last one is this kernel's own, which is back without a driver */
	text = read_text(pci, "drivers_probe");
	CHECK_STREQ(text, "0000:09:00.0");
	free(text);
	ops_free(&o);

	remove_function("0000:04:00.0");
	remove_function("0000:05:00.0");
	remove_host_iommu();
	put_rel(pci, "drivers_probe", "", 0);
}

static void the_host_keeps_the_iommu_while_a_device_is_not_adopted(void)
{
	struct ops o;
	char *text;

	setup_env(NULL);
	put_host_iommu(0xfed90000);
	put_rel(sysfs, "overlays/tx_1/status", "failed\n", 7);
	CHECK_EQ(ops_init(&o, &env), 0);
	CHECK_EQ(ops_fence(&o), 0);
	CHECK(ops_adopt_devices(&o) < 0);
	check_last_device_add("0000:05:00.0");
	text = read_text(pci, "drivers_autoprobe");
	CHECK_STREQ(text, "0");
	free(text);
	ops_free(&o);

	put_rel(sysfs, "overlays/tx_1/status", "applied\n", 8);
	remove_host_iommu();
	put_rel(pci, "drivers_autoprobe", "1", 1);
	put_rel(pci, "drivers_probe", "", 0);
}

/*
 * 04:00.0 has no config space to quiesce it through, so the host's IOMMU
 * is not claimed. A driver bound behind it would wait for interrupts that
 * the dead host's tables do not deliver.
 */
static void no_driver_is_probed_behind_an_iommu_left_to_the_host(void)
{
	struct ops o;
	char *text;

	setup_env(NULL);
	put_host_iommu(0xfed90000);
	CHECK_EQ(ops_init(&o, &env), 0);
	mkdir_rel(pci, "devices/0000:04:00.0");
	put_live_function("0000:05:00.0");

	CHECK_EQ(ops_fence(&o), 0);
	CHECK(ops_adopt_devices(&o) < 0);
	CHECK_EQ(o.devices_adopted, 2);
	check_last_device_add("0000:05:00.0");
	text = read_text(pci, "drivers_probe");
	CHECK_STREQ(text, "");
	free(text);
	text = read_text(pci, "drivers_autoprobe");
	CHECK_STREQ(text, "0");
	free(text);
	ops_free(&o);

	remove_rel(pci, "devices/0000:04:00.0");
	remove_function("0000:05:00.0");
	remove_host_iommu();
	put_rel(pci, "drivers_autoprobe", "1", 1);
}

TEST_MAIN({
	if (!mkdtemp(root)) {
		perror("mkdtemp");
		return 1;
	}
	snprintf(devtree, sizeof(devtree), "%s/device-tree", root);
	snprintf(sysfs, sizeof(sysfs), "%s/multikernel", root);
	snprintf(iomem, sizeof(iomem), "%s/iomem", root);
	snprintf(dumpfile, sizeof(dumpfile), "%s/dump", root);
	snprintf(blocksize, sizeof(blocksize), "%s/block_size_bytes", root);
	snprintf(poolclaim, sizeof(poolclaim), "%s/pool-memory", root);
	snprintf(cmdline, sizeof(cmdline), "%s/cmdline", root);
	snprintf(pending, sizeof(pending), "%s/dump-pending", root);
	snprintf(pci, sizeof(pci), "%s/pci", root);
	snprintf(screen_driver, sizeof(screen_driver), "%s/simple-framebuffer", root);
	populate();
	RUN(init_reads_identity_and_host_tree);
	RUN(init_fails_without_host_tree);
	RUN(fence_targets_the_predecessor);
	RUN(adopt_computes_takeable_and_aligns_to_blocks);
	RUN(adopt_aligns_to_the_memory_granule);
	RUN(adopt_without_dump_takes_everything);
	RUN(daxfs_regions_stay_out_of_the_adopted_memory);
	RUN(the_next_pool_is_kept_out_of_the_adopted_memory);
	RUN(the_next_pool_is_kept_a_part_below_4_gb);
	RUN(adopt_with_dump_leaves_the_memory_for_kmorph_dump);
	RUN(a_record_that_cannot_be_written_costs_the_dump_not_the_memory);
	RUN(adopt_devices_takes_every_function_it_lacks_but_bridges);
	RUN(a_device_that_fails_does_not_stop_the_others);
	RUN(a_takeover_reports_the_devices_it_did_without);
	RUN(the_successors_own_nic_gets_its_addresses_back);
	RUN(reset_devices_resets_each_before_its_driver_probes);
	RUN(adopt_leaves_out_cpus_named_faulty);
	RUN(without_reset_devices_are_left_as_they_are);
	RUN(a_failed_fence_lets_drivers_bind_again);
	RUN(the_screen_has_no_driver_during_the_fence);
	RUN(a_screen_driver_without_a_screen_is_left_alone);
	RUN(the_iommus_of_the_machine_are_not_adopted);
	RUN(devices_the_predecessor_drove_are_watched_until_bound);
	RUN(quiesced_devices_let_the_successor_claim_the_iommu);
	RUN(the_host_keeps_the_iommu_while_a_device_is_not_adopted);
	RUN(no_driver_is_probed_behind_an_iommu_left_to_the_host);
})
