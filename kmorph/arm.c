#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "kmorph/cmdline.h"
#include "kmorph/cpio.h"
#include "kmorph/crashinfo.h"
#include "kmorph/devname.h"
#include "kmorph/devtree.h"
#include "kmorph/dt.h"
#include "kmorph/dump.h"
#include "kmorph/log.h"
#include "kmorph/mksys.h"
#include "kmorph/pci.h"
#include "kmorph/file.h"
#include "kmorph/host_tree.h"
#include "kmorph/iomem.h"
#include "kmorph/iommu.h"
#include "kmorph/madt.h"
#include "kmorph/memblock.h"
#include "kmorph/netsnap.h"
#include "kmorph/screen.h"
#include "kmorph/stlink.h"
#include "kmorph/uart.h"
#include "kmorph/vmlinux.h"
#include "kmorph/vsock.h"
#include "arm.h"
#include "client.h"
#include "image.h"

static int net_snapshot(const struct strlist *skip, char **text)
{
	char buf[NETSNAP_TEXT_MAX];
	int ret = netsnap_text(skip, buf, sizeof(buf));

	if (ret < 0)
		return ret;
	*text = strdup(buf);
	return *text ? ret : -ENOMEM;
}

static uint64_t now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void nap(unsigned int ms)
{
	struct timespec ts = { ms / 1000, (ms % 1000) * 1000000L };

	nanosleep(&ts, NULL);
}

const struct arm_hooks arm_default_hooks = {
	.check_transport = vsock_multikernel_check,
	.open_kernel = vmlinux_open,
	.kexec_load = mksys_kexec_load,
	.start = mksys_start,
	.halt = mksys_halt,
	.unload = mksys_kexec_unload,
	.pci_root = PCI_SYSFS_ROOT,
	.block_size_path = MEMORY_BLOCK_SIZE_PATH,
	.madt_path = MADT_PATH,
	.iort_path = IORT_PATH,
	.ivrs_path = "/sys/firmware/acpi/tables/IVRS",
	.fdt_path = FDT_PATH,
	.iomem_path = IOMEM_PATH,
	.vmcoreinfo_path = VMCOREINFO_PATH,
	.cpu_root = CPU_SYSFS_ROOT,
	.kcore_path = KCORE_PATH,
	.load_image = image_load,
	.class_root = DEVNAME_CLASS_ROOT,
	.cmdline_path = "/proc/cmdline",
	.boot_params_path = "/sys/kernel/boot_params/data",
	.usb_root = DEVNAME_USB_ROOT,
	.own_host_tree = HOST_TREE_DIR,
	.dt_cpus = DEVTREE_CPUS,
	.pool_claim_path = POOL_CLAIM_PATH,
	.dump_pending_path = DUMP_PENDING_PATH,
	.net_snapshot = net_snapshot,
	.mountinfo_path = MOUNTINFO_PATH,
	.daemon_status = client_status,
	.now_ms = now_ms,
	.nap = nap,
	.link = &link_default_env,
};

static bool strlist_has(const struct strlist *l, const char *s)
{
	size_t i;

	for (i = 0; i < l->count; i++)
		if (!strcmp(l->items[i], s))
			return true;
	return false;
}

static size_t cpu_number(const struct cpulist *machine, uint64_t phys)
{
	size_t i;

	for (i = 0; i < machine->count && machine->ids[i] != phys; i++)
		;
	return i;
}

static int check_pool_fits(const struct pool_view *pool, const struct kmorph_config *cfg,
			   const struct cpulist *machine)
{
	size_t i;

	for (i = 0; i < cfg->cpus.count; i++) {
		if (!cpulist_has(&pool->free_cpus, cfg->cpus.ids[i])) {
			log_err("CPU %zu is not free in the pool",
				cpu_number(machine, cfg->cpus.ids[i]));
			return -ENOENT;
		}
	}
	if (cfg->memory > pool->free_bytes) {
		log_err("pool has %llu MB free, %llu MB requested",
			(unsigned long long)pool->free_bytes >> 20,
			(unsigned long long)cfg->memory >> 20);
		return -ENOSPC;
	}
	return 0;
}

#define SMMU_V3_PREFIX "smmu3."
#define VTD_PREFIX "dmar"
#define AMD_VI_PREFIX "ivhd"

/* As the drivers of the IOMMUs a multikernel kernel can take over name them in sysfs */
static bool iommu_takeable(const char *name)
{
	static const char *const prefixes[] = { SMMU_V3_PREFIX, VTD_PREFIX, AMD_VI_PREFIX };
	size_t i;

	for (i = 0; i < sizeof(prefixes) / sizeof(*prefixes); i++)
		if (!strncmp(name, prefixes[i], strlen(prefixes[i])))
			return true;
	return false;
}

/*
 * The successor learns of an SMMU this kernel drives; false if the firmware
 * does not tell. It finds the others by itself.
 */
static bool use_iommu(struct iommu_desc *d, const char *name)
{
	/* The kernel names an SMMU by its address */
	if (!strncmp(name, SMMU_V3_PREFIX, strlen(SMMU_V3_PREFIX)))
		return iommu_desc_use(d, strtoull(name + strlen(SMMU_V3_PREFIX), NULL, 16));
	return true;
}

static int read_iommus(const struct arm_hooks *h, struct iommu_desc *d)
{
	bool acpi = !access(h->madt_path, F_OK);
	int ret;

	ret = acpi ? iommu_read_acpi(h->iort_path, h->madt_path, d) :
		     iommu_read_fdt(h->fdt_path, d);
	if (ret == -ENOENT && !acpi)
		return 0;
	if (ret) {
		log_err("cannot tell the SMMUs and ITSes from %s: %s",
			acpi ? h->iort_path : h->fdt_path, strerror(-ret));
	}
	return ret;
}

/*
 * An IOMMU nobody takes over goes on translating through the dead kernel's
 * tables, and the devices behind it are lost to the successor.
 */
static int check_iommus(const struct kmorph_config *cfg, const char *pci_root,
			struct iommu_desc *described)
{
	struct pci_list all;
	size_t i;
	int ret;

	ret = pci_list_all(pci_root, &all);
	if (ret) {
		log_err("cannot list the PCI devices in %s: %s", pci_root, strerror(-ret));
		return ret;
	}
	for (i = 0; !ret && i < all.count; i++) {
		const char *id = all.devs[i].id;
		char iommu[64];

		ret = pci_iommu_name(pci_root, id, iommu, sizeof(iommu));
		if (ret == -ENOENT) {
			ret = 0;
			continue;
		}
		if (ret) {
			log_err("cannot tell the IOMMU of %s: %s", id, strerror(-ret));
			break;
		}
		if (!use_iommu(described, iommu)) {
			log_err("the firmware does not describe %s, which %s is behind", iommu, id);
			ret = -ENOENT;
			break;
		}
		if (iommu_takeable(iommu))
			continue;
		/* A device lent to the successor is translated whatever this kernel's default */
		if (pci_iommu_passthrough(pci_root, id) && !strlist_has(&cfg->devices, id))
			continue;
		log_err("%s is behind IOMMU %s, which a successor cannot take over", id, iommu);
		ret = -EOPNOTSUPP;
	}
	pci_list_free(&all);
	return ret;
}

/* The baseline names devices by vendor and device id, read from sysfs. */
static int lookup_devices(const struct kmorph_config *cfg, const char *pci_root,
			  struct pci_list *out)
{
	size_t i;

	out->count = 0;
	out->devs = calloc(cfg->devices.count + 1, sizeof(*out->devs));
	if (!out->devs)
		return -ENOMEM;
	for (i = 0; i < cfg->devices.count; i++) {
		int ret = pci_read_ids(pci_root, cfg->devices.items[i], &out->devs[i]);

		if (ret) {
			log_err("PCI device %s: %s", cfg->devices.items[i], strerror(-ret));
			free(out->devs);
			out->devs = NULL;
			return ret;
		}
		out->count++;
	}
	return 0;
}

static int write_baseline(const struct kmorph_config *cfg, const struct mkfs *fs,
			  uint64_t pool_bytes, const struct rangelist *claims,
			  const struct pci_list *devices)
{
	void *dtb;
	size_t len;
	int ret;

	ret = dt_build_pool_baseline(&cfg->cpus, pool_bytes, claims, devices, &dtb, &len);
	if (!ret) {
		ret = mkfs_write_baseline(fs, dtb, len);
		free(dtb);
	}
	return ret;
}

/*
 * The successor switches a running AMD IOMMU to a device table of its own,
 * which is safe only below 4 GB. Without one it has fenced this kernel and
 * cannot use the machine.
 */
static bool needs_low_memory(const struct arm_hooks *h)
{
	return h->ivrs_path && !access(h->ivrs_path, F_OK);
}

/* Pinned pages defeat one range or another, and each try takes the kernel a while */
#define LOW_SEARCH_MS 10000

/*
 * A pool with a range below 4 GB in it, the highest this kernel can part
 * with. A pool with no room above that is down there anyway.
 */
static int init_pool_with_low(const struct kmorph_config *cfg, const struct mkfs *fs,
			      const struct arm_hooks *h, uint64_t granule,
			      const struct pci_list *devices)
{
	uint64_t size = low_memory_size(cfg->memory, granule), limit = LOW_MEMORY_END;
	uint64_t deadline = h->now_ms() + LOW_SEARCH_MS;
	struct rangeset ram = RANGESET_INIT;
	struct rangeset high = RANGESET_INIT;
	int ret = -ENOENT;
	struct range low;

	if (!size || iomem_system_ram(h->iomem_path, &ram) || rangeset_copy(&high, &ram) ||
	    rangeset_subtract(&high, 0, LOW_MEMORY_END) ||
	    rangeset_total(&high) < cfg->memory + granule ||
	    rangeset_total(&high) == rangeset_total(&ram))
		goto out;
	while (rangeset_highest(&ram, limit, size, granule, &low)) {
		struct rangelist claims = { &low, 1 };

		ret = write_baseline(cfg, fs, cfg->memory + granule, &claims, devices);
		if (ret != -EBUSY)
			break;
		limit = low.base;
		if (h->now_ms() >= deadline)
			break;
	}
	if (!ret)
		log_info("%llu MB of the pool at %#llx, for the successor's 32-bit devices",
			 (unsigned long long)low.size >> 20, (unsigned long long)low.base);
	else if (needs_low_memory(h))
		log_err("no %llu MB below 4 GB for the pool (%s); the successor cannot take over the AMD IOMMU without",
			(unsigned long long)size >> 20, strerror(-ret));
	else
		log_warn("no %llu MB below 4 GB for the pool (%s); 32-bit devices may not work after a takeover",
			 (unsigned long long)size >> 20, strerror(-ret));
out:
	rangeset_free(&high);
	rangeset_free(&ram);
	return ret;
}

/*
 * A new pool holds the successor's memory plus one memory granule: the
 * kernel keeps the instance's manifest and message ring in pool memory
 * beside it, so a pool sized exactly to the successor comes up short.
 * On a kernel that took the machine over, it starts from the memory
 * kmorphd kept out of this kernel for it.
 */
static int init_pool(const struct kmorph_config *cfg, const struct mkfs *fs,
		     const struct arm_hooks *h)
{
	struct rangelist claims = RANGELIST_INIT;
	struct pci_list devices;
	uint64_t granule, pool_bytes, kept = 0;
	bool claimed = false;
	int ret, claim_ret = 0;
	size_t i;

	if (memory_granule(fs, h->block_size_path, &granule))
		granule = MEMORY_BLOCK_SIZE_FALLBACK;
	pool_bytes = cfg->memory + granule;

	ret = lookup_devices(cfg, h->pci_root, &devices);
	if (ret)
		return ret;
	if (h->pool_claim_path && !pool_claim_read(h->pool_claim_path, &claims)) {
		for (i = 0; i < claims.count; i++)
			kept += claims.r[i].size;
		claim_ret = write_baseline(cfg, fs, pool_bytes, &claims, &devices);
		claimed = !claim_ret;
		/* Unclaimed, the memory is still free for the next arm to take. */
		if (claimed)
			unlink(h->pool_claim_path);
	}
	if (!claimed) {
		ret = init_pool_with_low(cfg, fs, h, granule, &devices);
		/* A pool without would stay, and fail the next arm as well */
		if (ret == -ENOENT || (ret && !needs_low_memory(h)))
			ret = write_baseline(cfg, fs, pool_bytes, NULL, &devices);
	}
	free(devices.devs);
	/* The claim is to blame only if the pool comes up without it */
	if (claim_ret && !ret)
		log_warn("cannot claim the %llu MB kept at %#llx for the pool (%s); took the pool from this kernel",
			 (unsigned long long)kept >> 20,
			 (unsigned long long)claims.r[0].base, strerror(-claim_ret));
	if (ret)
		log_err("pool initialisation failed: %s", strerror(-ret));
	else if (claimed)
		log_info("pool initialised with the successor's resources and the %llu MB kept at the takeover",
			 (unsigned long long)kept >> 20);
	else
		log_info("pool initialised with the successor's resources");
	rangelist_free(&claims);
	return ret;
}

int arm_pool_add_devices(const struct kmorph_config *cfg, const struct mkfs *fs,
			 const struct pool_view *pool)
{
	struct strlist missing = { NULL, 0 };
	char **items;
	void *dtbo;
	size_t i, len;
	int tx, ret;

	items = calloc(cfg->devices.count + 1, sizeof(*items));
	if (!items)
		return -ENOMEM;
	missing.items = items;
	for (i = 0; i < cfg->devices.count; i++)
		if (!strlist_has(&pool->devices, cfg->devices.items[i]))
			items[missing.count++] = cfg->devices.items[i];
	if (!missing.count) {
		free(items);
		return 0;
	}

	ret = dt_build_pool_device_add(&missing, &dtbo, &len);
	if (!ret) {
		ret = mkfs_apply_overlay(fs, dtbo, len, &tx);
		free(dtbo);
	}
	if (ret)
		log_err("adding %zu device(s) to the pool failed (tx %d): %s",
			missing.count, tx, strerror(-ret));
	else
		log_info("%zu device(s) added to the pool", missing.count);
	ret = ret ? ret : (int)missing.count;
	free(items);
	return ret;
}

/* Use the pool when there is one, create it from the config when there is none. */
static int ensure_pool(const struct kmorph_config *cfg, const struct cpulist *machine,
		       const struct mkfs *fs, const struct arm_hooks *h)
{
	struct pool_view pool;
	void *tree;
	size_t len;
	int ret;

	ret = mkfs_read_root_tree(fs, &tree, &len);
	if (ret) {
		log_err("cannot read %s/device_tree: %s", fs->root, strerror(-ret));
		return ret;
	}
	ret = len ? dt_read_pool(tree, len, &pool) : -ENOENT;
	free(tree);
	if (ret == -ENOENT)
		return init_pool(cfg, fs, h);
	if (ret) {
		log_err("cannot parse the pool device tree: %s", strerror(-ret));
		return ret;
	}
	ret = check_pool_fits(&pool, cfg, machine);
	if (!ret)
		ret = arm_pool_add_devices(cfg, fs, &pool);
	pool_view_free(&pool);
	return ret < 0 ? ret : 0;
}

/* Absence only costs the dump its notes or direct map; arming goes on. */
static void read_crash_layout(const struct arm_hooks *h, struct vmcore_info *vi)
{
	int ret;

	ret = crashinfo_read_vmcoreinfo(h->vmcoreinfo_path, &vi->vmcoreinfo);
	if (ret)
		log_warn("no vmcoreinfo at %s (%s); the dump will carry none",
			 h->vmcoreinfo_path, strerror(-ret));
	ret = crashinfo_read_cpu_notes(h->cpu_root, &vi->cpu_notes);
	if (ret)
		log_warn("no crash_notes under %s (%s); the dump will carry no registers",
			 h->cpu_root, strerror(-ret));
	ret = crashinfo_read_page_offset(h->kcore_path, &vi->page_offset);
	if (ret)
		log_warn("no direct map in %s (%s); the dump will carry no virtual addresses",
			 h->kcore_path, strerror(-ret));
	else
		vi->has_page_offset = true;
}

/*
 * Every CPU on the machine, sorted by physical id: from the firmware's
 * MADT, else the host tree a kernel that took over booted from, else the
 * firmware device tree. Each kernel in a chain reads the same set, so a
 * CPU's position in it is the same in every generation.
 */
static int read_machine_cpus(const struct arm_hooks *h, struct cpulist *out)
{
	struct host_tree own;
	int ret;

	*out = (struct cpulist){ NULL, 0 };
	ret = madt_read_cpus(h->madt_path, out);
	if (ret == -ENOENT && h->own_host_tree && !host_tree_read(h->own_host_tree, &own)) {
		log_info("no ACPI tables; machine CPUs from %s", h->own_host_tree);
		*out = own.cpus;
		own.cpus = (struct cpulist){ NULL, 0 };
		host_tree_free(&own);
	}
	if (ret == -ENOENT && !out->count && h->dt_cpus && !devtree_read_cpus(h->dt_cpus, out))
		log_info("no ACPI tables; machine CPUs from %s", h->dt_cpus);
	if (!out->count) {
		log_err("no machine CPU list: %s unreadable (%s)", h->madt_path, strerror(-ret));
		cpulist_free(out);
		return -ENOENT;
	}
	cpulist_normalize(out);
	return 0;
}

/* The config numbers CPUs by their position in the machine's list; the kernel wants physical ids. */
static int resolve_cpus(const struct cpulist *numbers, const struct cpulist *machine,
			struct cpulist *out)
{
	char line[256];
	size_t i, n = 0;

	out->ids = calloc(numbers->count, sizeof(*out->ids));
	if (!out->ids)
		return -ENOMEM;
	out->count = numbers->count;
	for (i = 0; i < numbers->count; i++) {
		if (numbers->ids[i] >= machine->count) {
			log_err("no CPU %llu: the machine has CPUs 0-%zu",
				(unsigned long long)numbers->ids[i], machine->count - 1);
			cpulist_free(out);
			return -ENOENT;
		}
		out->ids[i] = machine->ids[numbers->ids[i]];
		if (n < sizeof(line))
			n += snprintf(line + n, sizeof(line) - n, "%s%llu=%#llx", i ? " " : "",
				      (unsigned long long)numbers->ids[i],
				      (unsigned long long)out->ids[i]);
	}
	log_info("successor CPUs by physical id: %s", line);
	return 0;
}

#define POOL_RESOURCE "Multikernel Memory Pool"

/*
 * The machine's RAM: what this kernel runs on and the pool it took out of
 * that, or the list it was handed if it took over. Such a kernel runs on
 * a part of the machine only, and naming just that part would hide the
 * rest, what its predecessors ran in and never gave it, from every kernel
 * after it.
 */
static int machine_ram(const struct arm_hooks *h, struct rangeset *ram)
{
	struct rangelist pool = RANGELIST_INIT;
	struct host_tree own;
	size_t i;
	int ret = 0;

	if (h->own_host_tree && !host_tree_read(h->own_host_tree, &own)) {
		ret = rangeset_copy(ram, &own.ram);
		host_tree_free(&own);
	}
	if (!ret && !ram->count)
		ret = iomem_system_ram(h->iomem_path, ram);
	if (!ret && !iomem_named(h->iomem_path, POOL_RESOURCE, &pool))
		for (i = 0; !ret && i < pool.count; i++)
			ret = rangeset_add(ram, pool.r[i].base, pool.r[i].size);
	rangelist_free(&pool);
	return ret;
}

/*
 * The host tree the successor boots with: every CPU on the machine, the
 * machine's RAM, and its PCI devices. The successor can only fence and
 * adopt what is named here.
 */
static int build_host_tree(const struct kmorph_config *cfg, const struct arm_hooks *h,
			   const struct cpulist *machine, const struct iommu_desc *iommus,
			   struct host_tree *ht)
{
	int ret;

	memset(ht, 0, sizeof(*ht));
	ht->iommus = iommus;
	ht->cpus.ids = malloc(machine->count * sizeof(*ht->cpus.ids));
	if (!ht->cpus.ids)
		return -ENOMEM;
	memcpy(ht->cpus.ids, machine->ids, machine->count * sizeof(*ht->cpus.ids));
	ht->cpus.count = machine->count;

	ret = machine_ram(h, &ht->ram);
	if (ret || !ht->ram.count) {
		log_err("no machine RAM map in %s", h->iomem_path);
		host_tree_free(ht);
		return ret ? ret : -ENOENT;
	}
	if (pci_list_all(h->pci_root, &ht->devices))
		log_warn("no PCI inventory under %s; host tree lists no devices", h->pci_root);
	/* The node tells the predecessor kernel to save registers when it stops. */
	if (cfg->dump)
		read_crash_layout(h, &ht->vmcore);

	log_info("host tree: %zu CPUs, %llu MB in %zu ranges, %zu PCI devices, %zu CPU notes",
		 ht->cpus.count, (unsigned long long)rangeset_total(&ht->ram) >> 20,
		 ht->ram.count, ht->devices.count, ht->vmcore.cpu_notes.count);
	return 0;
}

/*
 * The part of the successor's memory to name: what a pool that is above
 * 4 GB otherwise has below it. Another instance may already sit in there,
 * and the pool's tree does not tell where. None is named, with a size of 0,
 * if the successor gets low memory anyway or can do without.
 */
static int pool_low_range(const struct kmorph_config *cfg, const struct mkfs *fs,
			  const struct arm_hooks *h, struct range *low)
{
	bool above = false;
	struct pool_view pool;
	uint64_t granule, size;
	void *tree;
	size_t len, i;
	int ret;

	*low = (struct range){ 0, 0 };
	if (memory_granule(fs, h->block_size_path, &granule))
		granule = MEMORY_BLOCK_SIZE_FALLBACK;
	size = low_memory_size(cfg->memory, granule);
	ret = mkfs_read_root_tree(fs, &tree, &len);
	if (!ret) {
		ret = dt_read_pool(tree, len, &pool);
		free(tree);
	}
	if (ret)
		return needs_low_memory(h) ? ret : 0;
	for (i = 0; i < pool.chunks.count; i++) {
		const struct range *c = &pool.chunks.r[i];

		if (c->base >= LOW_MEMORY_END)
			above = true;
		else if (c->size >= size && c->base + size <= LOW_MEMORY_END)
			*low = (struct range){ c->base, size };
	}
	if (!above || pool.free_bytes != pool.total_bytes)
		low->size = 0;
	pool_view_free(&pool);
	if (above && !low->size && needs_low_memory(h)) {
		log_err("the pool has no memory below 4 GB to give; the successor cannot take over the AMD IOMMU without");
		return -ENOMEM;
	}
	return 0;
}

static int create_instance(const struct kmorph_config *cfg, const struct cpulist *machine,
			   const char *name, const struct mkfs *fs, const struct arm_hooks *h,
			   const struct screen *screen, const struct iommu_desc *iommus,
			   const struct range *low, size_t nets)
{
	struct host_tree ht;
	void *dtbo;
	size_t len;
	int tx, ret;

	ret = build_host_tree(cfg, h, machine, iommus, &ht);
	if (ret)
		return ret;
	ret = dt_build_instance_create(name, &cfg->cpus, cfg->memory, low->size ? low : NULL,
				       &cfg->devices, &ht, screen, nets, &dtbo, &len);
	host_tree_free(&ht);
	if (ret)
		return ret;
	ret = mkfs_apply_overlay(fs, dtbo, len, &tx);
	free(dtbo);
	if (ret)
		log_err("instance-create overlay failed (tx %d): %s", tx, strerror(-ret));
	return ret;
}

/*
 * The successor dumps through /dev/mem, and IO_STRICT_DEVMEM refuses the
 * busy "RAM buffer" its e820 code registers above its own RAM, which is
 * predecessor memory. iomem=relaxed lifts that without touching the
 * protection of the kernel's own pages.
 */
#define DUMP_CMDLINE_PARAM "iomem=relaxed"

/* earlyprintk is x86's own early console, earlycon any architecture's */
static bool has_early_console(const char *cmdline)
{
	static const char *const names[] = { "earlycon", "earlyprintk" };
	const char *p;
	size_t i, n;

	if (!cmdline)
		return false;
	for (i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
		n = strlen(names[i]);
		for (p = cmdline; (p = strstr(p, names[i])); p += n)
			if ((p == cmdline || p[-1] == ' ') &&
			    (p[n] == '\0' || p[n] == ' ' || p[n] == '='))
				return true;
	}
	return false;
}

/* The successor draws the VT console on the screen the host's is seen on */
static bool console_on_screen(const struct kmorph_config *cfg)
{
	return cfg->console && !strcmp(cfg->console, "tty0");
}

static int read_screen(const struct kmorph_config *cfg, const struct arm_hooks *h,
		       struct screen *out)
{
	int ret = screen_read(h->class_root, out);

	if (ret == -ENOENT)
		log_err("%s has no framebuffer behind it", cfg->console);
	else if (ret == -EOPNOTSUPP)
		log_err("cannot tell where the display driver of %s keeps its picture", cfg->console);
	else if (ret)
		log_err("cannot read the framebuffer of %s: %s", cfg->console, strerror(-ret));
	else
		log_info("%s shows the successor's kernel messages on the %ux%u screen at 0x%" PRIx64,
			 cfg->console, out->width, out->height, out->addr);
	return ret;
}

/*
 * The earlycon that puts the successor's kernel messages on the console
 * line, or an empty one when the command line already has an early
 * console. A successor arming the next one may have no driver on the
 * UART and so no tty for it, or on x86 an empty slot in its place, but it
 * booted with the earlycon to hand on.
 */
static int console_earlycon(const struct kmorph_config *cfg, const struct arm_hooks *h,
			    char *out, size_t len)
{
	struct uart_line u;
	char *own;
	int ret;

	out[0] = '\0';
	if (!cfg->console)
		return 0;
	if (console_on_screen(cfg)) {
		if (!cfg->console_login)
			return 0;
		log_err("a login needs a serial line; %s shows only kernel messages", cfg->console);
		return -EOPNOTSUPP;
	}
	ret = uart_read(h->class_root, cfg->console, &u);
	if (ret == -ENODEV && h->own_host_tree && !access(h->own_host_tree, F_OK))
		ret = -ENOENT;
	if (ret == -ENODEV) {
		log_err("%s is a placeholder with no UART behind it", cfg->console);
		return ret;
	}
	if (cfg->console_login && (ret || u.family != UART_8250 || strcmp(u.access, "io"))) {
		if (ret)
			log_err("cannot read the UART behind %s: %s", cfg->console, strerror(-ret));
		else
			log_err("a login on %s needs an 8250 UART at an I/O port; without "
				"console_login the line still shows the successor's kernel messages",
				cfg->console);
		return ret ? ret : -EOPNOTSUPP;
	}
	if (has_early_console(cfg->cmdline))
		return 0;
	if (!ret)
		return uart_earlycon(&u, cfg->console_baud, out, len);
	if (ret == -ENOENT && h->cmdline_path && !file_read_string(h->cmdline_path, &own)) {
		ret = uart_cmdline_earlycon(own, out, len);
		free(own);
		if (!ret)
			return 0;
	}
	log_err("cannot find the UART behind %s; set earlycon= in cmdline", cfg->console);
	return -ENOENT;
}

/*
 * What the successor inherits of this kernel's command line: how to find
 * and start the root file system, what user space reads there and must
 * find unchanged after the takeover, and how the IOMMUs run, which the
 * successor takes over running and only in the mode it uses itself. The
 * rest describes this kernel's machine, resources and boot, which the
 * successor's own tree and configuration describe anew.
 */
static const char *const inherited_params[] = {
	"root", "rootfstype", "rootflags", "ro", "rw", "init", "rd.", "ip", "nfsroot",
	"systemd.", "net.ifnames", "biosdevname",
	"selinux", "enforcing", "apparmor", "security", "lsm", "audit",
	"intel_iommu", "intremap", "iommu", "iommu.",
};

/*
 * How long the initramfs waits for the root device, which is the
 * predecessor's until the takeover. The images kmorph builds count from
 * the takeover; one of the operator's own may count from its boot, and
 * so waits without end.
 */
static const char *const root_wait_params[] = {
	"rd.retry=2147483647", "rd.timeout=90", "rootdelay=90",
};
static const char *const own_image_root_wait_params[] = {
	"rd.retry=2147483647", "rd.timeout=0", "rootdelay=2147483647",
};
#define ROOT_WAIT_PARAMS (sizeof(root_wait_params) / sizeof(root_wait_params[0]))

static bool host_only(const char *word)
{
	size_t i;

	/* The successor waits for the takeover, however long the host waited */
	for (i = 0; i < ROOT_WAIT_PARAMS; i++)
		if (cmdline_named(word, root_wait_params[i]))
			return true;
	for (i = 0; i < sizeof(inherited_params) / sizeof(inherited_params[0]); i++)
		if (cmdline_named(word, inherited_params[i]))
			return false;
	return true;
}

static int copy_own_cmdline(const struct arm_hooks *h, struct cmdline *line)
{
	char *own;
	int ret;

	line->words = NULL;
	line->count = 0;
	if (!h->cmdline_path)
		return 0;
	ret = file_read_string(h->cmdline_path, &own);
	if (ret) {
		log_warn("cannot read %s (%s); the successor gets only the configured command line",
			 h->cmdline_path, strerror(-ret));
		return 0;
	}
	ret = cmdline_split(own, line);
	free(own);
	if (!ret)
		cmdline_remove_if(line, host_only);
	return ret;
}

/*
 * What the successor inherits of this kernel's command line, the configured
 * one on top, replacing words of the same name, and what the root wait, the
 * console and the dump need. NULL in out: an empty command line.
 */
static bool cmdline_has_word(const struct cmdline *line, const char *word)
{
	size_t i;

	for (i = 0; i < line->count; i++)
		if (!strcmp(line->words[i], word))
			return true;
	return false;
}

/* kmorphd keeps the regions these words name, and kmorph mount mounts them again. */
static int add_daxfs(struct cmdline *line, const struct daxmounts *dax)
{
	char word[sizeof(dax->m[0].options) + sizeof(dax->m[0].target) + 64];
	size_t i;
	int ret = 0;

	for (i = 0; i < dax->count && !ret; i++) {
		ret = daxmounts_word(&dax->m[i], word, sizeof(word));
		if (!ret && !cmdline_has_word(line, word))
			ret = cmdline_append(line, word);
	}
	return ret;
}

/*
 * An x86 successor starts ACPI when it takes over, with init code. ACPI must
 * not add the machine's memory: kmorphd moves it. Only x86 kernels have
 * boot_params.
 */
static int add_late_acpi(struct cmdline *line, const char *boot_params_path)
{
	int ret;

	if (access(boot_params_path, F_OK))
		return 0;
	ret = cmdline_add(line, "retain_initmem");
	return ret ? ret : cmdline_add(line, "acpi_no_memhotplug");
}

static int successor_cmdline(const struct kmorph_config *cfg, const struct arm_hooks *h,
			     const char *earlycon, const struct daxmounts *dax, char **out)
{
	const char *const *root_wait = cfg->initrd ? own_image_root_wait_params : root_wait_params;
	struct cmdline line, mine = { 0 };
	size_t i;
	int ret;

	ret = copy_own_cmdline(h, &line);
	if (!ret && cfg->cmdline)
		ret = cmdline_split(cfg->cmdline, &mine);
	for (i = 0; !ret && i < mine.count; i++)
		cmdline_remove(&line, mine.words[i]);
	for (i = 0; !ret && i < mine.count; i++)
		ret = cmdline_append(&line, mine.words[i]);
	if (!ret && cmdline_has(&line, "root"))
		for (i = 0; !ret && i < ROOT_WAIT_PARAMS; i++)
			ret = cmdline_add(&line, root_wait[i]);
	if (!ret && *earlycon) {
		ret = cmdline_add(&line, earlycon);
		if (!ret)
			ret = cmdline_add(&line, "keep_bootcon");
	}
	if (!ret && console_on_screen(cfg))
		ret = cmdline_add(&line, "console=tty0");
	if (!ret && cfg->dump)
		ret = cmdline_add(&line, DUMP_CMDLINE_PARAM);
	if (!ret)
		ret = add_daxfs(&line, dax);
	if (!ret)
		ret = add_late_acpi(&line, h->boot_params_path);
	*out = NULL;
	if (!ret && line.count && !(*out = cmdline_join(&line)))
		ret = -ENOMEM;
	cmdline_free(&line);
	cmdline_free(&mine);
	return ret;
}

static int write_all(int fd, const void *buf, size_t len)
{
	const char *p = buf;

	while (len) {
		ssize_t n = write(fd, p, len);

		if (n < 0) {
			if (errno == EINTR)
				continue;
			return -errno;
		}
		p += n;
		len -= n;
	}
	return 0;
}

bool arm_memory_fits(uint64_t memory, size_t image_len)
{
	return memory / 3 >= image_len;
}

/*
 * The successor gives the NICs it adopts the addresses and routes they
 * have now; a NIC it owns from boot is not the predecessor's to describe.
 */
static char *network_identity(const struct kmorph_config *cfg, const struct arm_hooks *h)
{
	char *text = NULL;
	int ret;

	if (!h->net_snapshot)
		return NULL;
	ret = h->net_snapshot(&cfg->devices, &text);
	if (ret < 0) {
		log_warn("no network identity for the successor: %s", strerror(-ret));
		return NULL;
	}
	if (ret > 0)
		log_info("network identity of %d interfaces handed to the successor", ret);
	return text;
}

static int add_network(const char *net_text, const struct link_plan *plan, struct cpio *extra)
{
	char text[STLINK_TEXT_MAX];
	int ret = 0;

	if (net_text)
		ret = cpio_add_file(extra, NETSNAP_PATH, net_text, strlen(net_text), 0644);
	if (ret || !plan->link.count)
		return ret;
	ret = stlink_format(&plan->link, text, sizeof(text));
	return ret < 0 ? ret : cpio_add_file(extra, STLINK_PATH, text, ret, 0644);
}

/*
 * The image, then the one thing only arm knows: the config. The kernel
 * takes a cpio header only at a 4-byte aligned offset and skips zeros
 * to reach one, so an image of odd length is padded.
 */
static int successor_initrd(const struct kmorph_config *cfg, const struct arm_hooks *h,
			    const char *net_text, const struct link_plan *plan)
{
	static const char zeros[3];
	struct cpio extra = CPIO_INIT;
	void *image;
	size_t len;
	int fd, ret;

	if (cfg->initrd) {
		ret = file_read(cfg->initrd, &image, &len);
		if (ret)
			log_err("cannot read successor image %s: %s", cfg->initrd, strerror(-ret));
	} else
		ret = h->load_image(cfg->kernel, &image, &len);
	if (ret)
		return ret;
	if (!arm_memory_fits(cfg->memory, len))
		log_warn("memory = %llu MB may not hold the %zu MB image once unpacked",
			 (unsigned long long)cfg->memory >> 20, len >> 20);
	ret = cpio_add_file(&extra, KMORPH_CONFIG_PATH, cfg->text, strlen(cfg->text), 0644);
	if (!ret)
		ret = add_network(net_text, plan, &extra);
	if (!ret)
		ret = cpio_finish(&extra);
	if (ret)
		goto out;

	fd = memfd_create("kmorph-initrd", MFD_CLOEXEC);
	if (fd < 0) {
		ret = -errno;
		goto out;
	}
	ret = write_all(fd, image, len);
	if (!ret)
		ret = write_all(fd, zeros, (4 - (len & 3)) & 3);
	if (!ret)
		ret = write_all(fd, extra.data, extra.len);
	if (ret) {
		log_err("cannot assemble the successor initrd: %s", strerror(-ret));
		close(fd);
		goto out;
	}
	lseek(fd, 0, SEEK_SET);
	ret = fd;
out:
	free(image);
	cpio_free(&extra);
	return ret;
}

static int load_and_exec(const struct kmorph_config *cfg, const struct arm_hooks *h, int id,
			 int initrd_fd, const char *earlycon, const struct daxmounts *dax)
{
	int kernel_fd, mk_fd, ret;
	char *cmdline;

	kernel_fd = h->open_kernel(cfg->kernel);
	if (kernel_fd < 0) {
		log_err("cannot open kernel %s: %s", cfg->kernel, strerror(-kernel_fd));
		return kernel_fd;
	}

	ret = successor_cmdline(cfg, h, earlycon, dax, &cmdline);
	if (ret) {
		close(kernel_fd);
		log_err("cannot build the successor's command line: %s", strerror(-ret));
		return ret;
	}
	log_info("successor command line: %s", cmdline ? cmdline : "(empty)");

	mk_fd = h->kexec_load(kernel_fd, initrd_fd, cmdline, id);
	close(kernel_fd);
	free(cmdline);
	if (mk_fd < 0) {
		log_err("kexec_file_load failed: %s", strerror(-mk_fd));
		return mk_fd;
	}

	ret = h->start(mk_fd);
	close(mk_fd);
	if (ret)
		log_err("start of instance %d failed: %s", id, strerror(-ret));
	return ret;
}

/* Names from sysfs become the PCI addresses the kernel wants; the config itself is untouched. */
static int resolve_devices(const struct kmorph_config *cfg, const struct arm_hooks *h,
			   struct strlist *out)
{
	size_t i;

	out->items = calloc(cfg->devices.count + 1, sizeof(*out->items));
	if (!out->items)
		return -ENOMEM;
	out->count = 0;
	for (i = 0; i < cfg->devices.count; i++) {
		const char *name = cfg->devices.items[i];
		char id[16];
		int ret = 0;

		if (!devname_is_pci_id(name)) {
			ret = devname_resolve(h->class_root, h->usb_root, name, id, sizeof(id));
			if (ret == -ENOENT)
				log_err("no device named %s under %s or %s", name, h->class_root,
					h->usb_root);
			else if (ret == -EEXIST)
				log_err("%s names more than one device; use its PCI address", name);
			else if (ret == -ENODEV)
				log_err("%s is not a PCI device; only PCI functions can be handed over",
					name);
			else if (ret)
				log_err("cannot resolve %s: %s", name, strerror(-ret));
			else
				log_info("%s is %s", name, id);
			name = id;
		}
		if (!ret) {
			out->items[out->count] = strdup(name);
			if (!out->items[out->count])
				ret = -ENOMEM;
		}
		if (ret) {
			strlist_free(out);
			return ret;
		}
		out->count++;
	}
	return 0;
}

static bool overlaps(const struct rangeset *s, const struct daxmount *m)
{
	size_t i;

	for (i = 0; i < s->count; i++)
		if (m->phys < s->r[i].base + s->r[i].size && s->r[i].base < m->phys + m->size)
			return true;
	return false;
}

/*
 * The successor adopts no region it is told of, so one that lies in this
 * kernel's RAM is kept, at the price of that RAM for every generation
 * from here on. Memory is adopted in whole granules, so a region off
 * their bounds takes the RAM beside it along.
 */
static void warn_of_ram(const struct daxmount *m, const struct rangeset *ram, uint64_t granule)
{
	if (!overlaps(ram, m))
		return;
	log_warn("daxfs: %s at 0x%" PRIx64 " lies in this kernel's RAM; it is kept, and the "
		 "machine has %" PRIu64 " MB less RAM from the takeover on",
		 m->target, m->phys, m->size >> 20);
	if (granule && (m->phys % granule || m->size % granule))
		log_warn("daxfs: %s is not aligned to the %" PRIu64 " MB memory granule; RAM "
			 "beside it stays unadopted", m->target, granule >> 20);
}

/* The DAXFS mounts the successor can be told of, with a word on why another is not kept. */
static bool daxfs_listed(const struct strlist *want)
{
	return want->count && strcmp(want->items[0], "all");
}

/* A mount the operator named is one they rely on, so arm fails where it would warn. */
static int check_listed(const struct strlist *want, const struct daxmounts *dax)
{
	size_t i, j;

	for (i = 0; i < want->count; i++) {
		for (j = 0; j < dax->count && strcmp(dax->m[j].target, want->items[i]); j++)
			;
		if (j == dax->count) {
			log_err("daxfs: %s cannot be kept: it is not a DAXFS mount whose region "
				"and mount point fit on a command line", want->items[i]);
			return -ENOENT;
		}
	}
	return 0;
}

static int collect_daxfs(const struct kmorph_config *cfg, const struct mkfs *fs,
			 const struct arm_hooks *h, struct daxmounts *dax)
{
	bool listed = daxfs_listed(&cfg->daxfs);
	static struct daxmounts found, unaddressed;
	struct rangeset ram = RANGESET_INIT;
	uint64_t granule = 0;
	char word[8];
	size_t i;
	int ret;

	memset(dax, 0, sizeof(*dax));
	if (!h->mountinfo_path || strlist_has(&cfg->daxfs, "none"))
		return 0;
	ret = daxmounts_read(h->mountinfo_path, h->iomem_path, &found, &unaddressed);
	if (ret) {
		log_err("daxfs: cannot list the mounts in %s: %s", h->mountinfo_path,
			strerror(-ret));
		return ret;
	}
	for (i = 0; i < unaddressed.count && !listed; i++)
		log_warn("daxfs: %s is not kept: its memory region cannot be told from its mount",
			 unaddressed.m[i].target);
	if (!found.count)
		return listed ? check_listed(&cfg->daxfs, dax) : 0;
	if (iomem_system_ram(h->iomem_path, &ram))
		rangeset_free(&ram);
	if (memory_granule(fs, h->block_size_path, &granule))
		granule = 0;
	for (i = 0; i < found.count; i++) {
		if (listed && !strlist_has(&cfg->daxfs, found.m[i].target))
			continue;
		if (daxmounts_word(&found.m[i], word, sizeof(word)) == -EINVAL) {
			if (!listed)
				log_warn("daxfs: %s is not kept: its mount point cannot be "
					 "written on a command line", found.m[i].target);
			continue;
		}
		warn_of_ram(&found.m[i], &ram, granule);
		dax->m[dax->count++] = found.m[i];
	}
	rangeset_free(&ram);
	if (dax->count)
		log_info("daxfs: %zu mounts named on the successor's command line", dax->count);
	return listed ? check_listed(&cfg->daxfs, dax) : 0;
}

#define READY_TIMEOUT_MS	60000
#define READY_STEP_MS		200

/*
 * A running kernel is no successor yet: only kmorphd takes over, and only
 * once it has seen this kernel alive does it accept a handover.
 */
static int wait_ready(const struct arm_hooks *h, uint32_t id)
{
	uint64_t deadline = h->now_ms() + READY_TIMEOUT_MS;
	struct status_reply r;
	int ret;

	log_info("waiting for kmorphd in the successor");
	for (;;) {
		ret = h->daemon_status(id, &r);
		if (!ret && !strcmp(r.state, "ARMED") && !strcmp(r.predecessor, "alive"))
			return 0;
		if (h->now_ms() >= deadline)
			break;
		h->nap(READY_STEP_MS);
	}
	if (ret)
		log_err("no answer from kmorphd within %d s: %s", READY_TIMEOUT_MS / 1000,
			strerror(-ret));
	else
		log_err("kmorphd does not see this kernel alive after %d s: %s predecessor=%s",
			READY_TIMEOUT_MS / 1000, r.state, r.predecessor);
	return -ETIMEDOUT;
}

int arm_run(const struct kmorph_config *cfg, const char *name, const struct mkfs *fs,
	    const struct arm_hooks *h)
{
	static struct daxmounts dax;
	static struct link_plan plan;
	struct kmorph_config resolved;
	struct cpulist machine, cpus = { NULL, 0 };
	struct screen screen, *shown = NULL;
	struct iommu_desc iommus = { 0 };
	struct strlist devices;
	struct range low;
	char earlycon[128], *net_text = NULL;
	uint32_t id;
	int initrd_fd = -1, ret;

	if (!cfg->kernel || !cfg->cpus.count || !cfg->memory) {
		log_err("config needs kernel, cpus and memory to arm a successor");
		return -EINVAL;
	}
	if (!mkfs_instance_id(fs, name, &id)) {
		log_err("successor %s already exists; run 'kmorph disarm' first", name);
		return -EEXIST;
	}
	/* The pool and the successor loaded into it would overwrite memory still to be dumped */
	if (h->dump_pending_path && !access(h->dump_pending_path, F_OK)) {
		log_err("the predecessor's memory is not dumped yet; kmorph-dump.service does that");
		return -EBUSY;
	}
	/* A successor whose probes go unanswered takes this kernel for dead */
	ret = h->check_transport();
	if (ret) {
		log_err("this kernel has no multikernel vsock transport (%s); is mk_transport loaded?",
			strerror(-ret));
		return ret;
	}
	ret = console_earlycon(cfg, h, earlycon, sizeof(earlycon));
	if (ret)
		return ret;
	if (*earlycon)
		log_info("%s shows the successor's kernel messages through %s", cfg->console, earlycon);
	if (console_on_screen(cfg)) {
		ret = read_screen(cfg, h, &screen);
		if (ret)
			return ret;
		shown = &screen;
	}
	ret = read_machine_cpus(h, &machine);
	if (ret)
		return ret;
	ret = resolve_devices(cfg, h, &devices);
	if (ret) {
		cpulist_free(&machine);
		return ret;
	}
	ret = resolve_cpus(&cfg->cpus, &machine, &cpus);
	if (ret)
		goto out;
	resolved = *cfg;
	resolved.devices = devices;
	resolved.cpus = cpus;
	cfg = &resolved;

	ret = read_iommus(h, &iommus);
	if (!ret)
		ret = check_iommus(cfg, h->pci_root, &iommus);
	if (ret)
		goto out;
	ret = ensure_pool(cfg, &machine, fs, h);
	if (ret)
		goto out;
	ret = pool_low_range(cfg, fs, h, &low);
	if (ret)
		goto out;
	ret = collect_daxfs(cfg, fs, h, &dax);
	if (ret)
		goto out;
	net_text = network_identity(cfg, h);
	memset(&plan, 0, sizeof(plan));
	if (h->link) {
		ret = link_plan(cfg, net_text, h->link, &plan);
		if (ret)
			goto out;
	}
	initrd_fd = successor_initrd(cfg, h, net_text, &plan);
	if (initrd_fd < 0) {
		ret = initrd_fd;
		goto out;
	}
	ret = create_instance(cfg, &machine, name, fs, h, shown, &iommus, &low,
			      plan.link.count);
	if (ret)
		goto out;
	ret = mkfs_instance_id(fs, name, &id);
	if (ret) {
		log_err("instance %s has no id after creation: %s", name, strerror(-ret));
		goto out;
	}
	log_info("instance %s created with id %u", name, id);
	if (plan.link.count)
		link_attach(name, &plan, h->link);

	ret = load_and_exec(cfg, h, id, initrd_fd, earlycon, &dax);
	if (!ret)
		ret = wait_ready(h, id);
	if (ret) {
		log_err("successor left in place; run 'kmorph disarm' to remove it");
		goto out;
	}
	log_info("successor %s armed", name);
out:
	if (initrd_fd >= 0)
		close(initrd_fd);
	free(net_text);
	iommu_desc_free(&iommus);
	strlist_free(&devices);
	cpulist_free(&cpus);
	cpulist_free(&machine);
	return ret;
}

int disarm_run(const char *name, const struct mkfs *fs, const struct arm_hooks *h)
{
	char status[32];
	void *dtbo;
	size_t len;
	uint32_t id;
	int tx, ret;

	ret = mkfs_instance_id(fs, name, &id);
	if (ret) {
		log_err("no instance named %s", name);
		return ret;
	}
	if (mkfs_instance_status(fs, name, status, sizeof(status)))
		snprintf(status, sizeof(status), "unknown");
	if (!strcmp(status, "active")) {
		ret = h->halt(id);
		if (ret) {
			log_err("halt of instance %u failed: %s", id, strerror(-ret));
			return ret;
		}
	}
	/* A halted instance keeps its image; the kernel refuses to remove it loaded. */
	if (!strcmp(status, "active") || !strcmp(status, "loaded")) {
		ret = h->unload(id);
		if (ret) {
			log_err("unload of instance %u failed: %s", id, strerror(-ret));
			return ret;
		}
	}

	if (h->link)
		link_detach(name, h->link);
	ret = dt_build_instance_remove(name, &dtbo, &len);
	if (ret)
		return ret;
	ret = mkfs_apply_overlay(fs, dtbo, len, &tx);
	free(dtbo);
	if (ret)
		log_err("instance-remove overlay failed (tx %d): %s", tx, strerror(-ret));
	else
		log_info("successor %s disarmed", name);
	return ret;
}
