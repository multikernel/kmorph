#include <errno.h>
#include <limits.h>
#include <net/if.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "kmorph/daxmounts.h"
#include "kmorph/dt.h"
#include "kmorph/dump.h"
#include "kmorph/file.h"
#include "kmorph/iomem.h"
#include "kmorph/log.h"
#include "kmorph/memblock.h"
#include "kmorph/mksys.h"
#include "kmorph/pci.h"
#include "kmorph/screen.h"
#include "ops.h"

/*
 * Every function of the machine this kernel was not booted with, but
 * bridges and IOMMUs. An x86 kernel finds these by itself and has them in
 * use when the fence returns, and elsewhere an adopted function sits on a
 * root bus of its own, with nothing to bridge.
 */
static int list_foreign(struct ops *o)
{
	char path[PATH_MAX];
	size_t i;

	o->foreign = calloc(o->host.devices.count + 1, sizeof(*o->foreign));
	o->undriven = calloc(o->host.devices.count + 1, sizeof(*o->undriven));
	if (!o->foreign || !o->undriven)
		return -ENOMEM;
	for (i = 0; i < o->host.devices.count; i++) {
		const struct pci_ids *d = &o->host.devices.devs[i];

		snprintf(path, sizeof(path), "%s/devices/%s", o->env.pci_bus, d->id);
		if (!pci_is_bridge(d) && !pci_is_iommu(d) && access(path, F_OK))
			o->foreign[o->foreign_count++] = d;
	}
	return 0;
}

/* Without them every region is adopted as it lies, so a line that cannot be read is fatal. */
static int read_daxfs(struct ops *o)
{
	static struct daxmounts named;
	char *cmdline;
	int ret;

	if (!o->env.cmdline_path)
		return 0;
	ret = file_read_string(o->env.cmdline_path, &cmdline);
	if (!ret) {
		ret = daxmounts_from_cmdline(cmdline, &named);
		free(cmdline);
	}
	if (!ret)
		ret = daxmounts_regions(&named, &o->daxfs);
	if (ret)
		log_err("cannot read the DAXFS regions from %s: %s", o->env.cmdline_path,
			strerror(-ret));
	else if (o->daxfs.count)
		log_info("%zu DAXFS to keep, %llu MB", named.count,
			 (unsigned long long)rangeset_total(&o->daxfs) >> 20);
	return ret;
}

int ops_init(struct ops *o, const struct ops_env *env)
{
	char path[PATH_MAX];
	int ret;

	memset(o, 0, sizeof(*o));
	o->env = *env;
	o->fs.root = env->sysfs_root;

	ret = devtree_read_self(env->devtree_root, &o->self);
	if (ret) {
		log_err("cannot read this kernel's boot tree under %s: %s",
			env->devtree_root, strerror(-ret));
		return ret;
	}
	snprintf(path, sizeof(path), "%s/chosen/%s", env->devtree_root, HOST_TREE_NODE);
	ret = host_tree_read(path, &o->host);
	if (ret) {
		log_err("no host tree at %s: %s; kmorphd runs inside a successor armed with "
			"'kmorph arm'", path, strerror(-ret));
		self_info_free(&o->self);
		return ret;
	}
	ret = list_foreign(o);
	if (!ret)
		ret = devtree_read_iommus(env->devtree_root, &o->iommus);
	if (!ret)
		ret = read_daxfs(o);
	if (ret) {
		ops_free(o);
		return ret;
	}
	log_info("instance %s (id %u): %zu own CPUs; host tree lists %zu CPUs, %zu RAM ranges, "
		 "%zu PCI functions; %zu reserved regions",
		 o->self.name, o->self.id, o->self.own_cpus.count, o->host.cpus.count,
		 o->host.ram.count, o->host.devices.count, o->self.reserved.count);
	return 0;
}

void ops_free(struct ops *o)
{
	free(o->foreign);
	free(o->undriven);
	rangelist_free(&o->iommus);
	rangeset_free(&o->adoptable);
	rangelist_free(&o->pool_claims);
	rangeset_free(&o->daxfs);
	takeable_free(&o->takeable);
	cpulist_free(&o->faulty_cpus);
	host_tree_free(&o->host);
	self_info_free(&o->self);
}

/*
 * The successor's own NICs lose their drivers while an IOMMU changes
 * hands, and come back as new interfaces.
 */
static void note_own_network(struct ops *o)
{
	int ret = o->env.net_collect ? o->env.net_collect(&o->own_network) : 0;

	if (ret)
		log_warn("network: cannot read the successor's own interfaces: %s", strerror(-ret));
}

static void hold_drivers(struct ops *o)
{
	int ret = pci_set_autoprobe(o->env.pci_bus, false);

	if (ret)
		log_err("cannot hold off drivers on %s: %s", o->env.pci_bus, strerror(-ret));
	o->drivers_held = !ret;
}

static int release_drivers(struct ops *o)
{
	int ret = o->drivers_held ? pci_set_autoprobe(o->env.pci_bus, true) : 0;

	if (ret)
		log_err("drivers left held off on %s: %s", o->env.pci_bus, strerror(-ret));
	else
		o->drivers_held = false;
	return ret;
}

static void release_screen(struct ops *o, char *dev, size_t size)
{
	int ret;

	*dev = '\0';
	if (!o->env.screen_driver)
		return;
	ret = screen_unbind(o->env.screen_driver, dev, size);
	if (ret)
		log_err("cannot release the screen: %s", strerror(-ret));
}

static void restore_screen(struct ops *o, const char *dev)
{
	int ret = *dev ? screen_bind(o->env.screen_driver, dev) : 0;

	if (ret)
		log_err("cannot restore the screen: %s", strerror(-ret));
}

/*
 * An x86 kernel finds the predecessor's devices before the fence returns.
 * While the driver of the screen holds its memory, the kernel cannot claim
 * the window of the bridge above and closes it, and the next message drawn
 * hangs the machine.
 */
int ops_fence(struct ops *o)
{
	char screen[NAME_MAX + 1];
	int ret;

	note_own_network(o);
	hold_drivers(o);
	release_screen(o, screen, sizeof(screen));
	ret = o->env.fence_fn(MK_ID_PREDECESSOR);
	restore_screen(o, screen);

	if (ret) {
		log_err("fence of the predecessor failed: %s", strerror(-ret));
		release_drivers(o);
	}
	return ret;
}

/*
 * What the fenced predecessor leaves takeable, and the part of it the
 * kernel can hot-add: memory joins only in whole units of the kernel's
 * memory granule, so the slivers around control regions and the successor's
 * own RAM stay unclaimed, still readable through /dev/mem.
 */
static int keep_range(struct ops *o, const struct range *r)
{
	int ret = rangelist_add(&o->pool_claims, r->base, r->size);

	return ret ? ret : rangeset_subtract(&o->adoptable, r->base, r->size);
}

/*
 * A successor armed from here gets its pool as arm sizes a new one, its
 * memory and one granule, taken whole from the top of the largest range,
 * with a part below 4 GB if that range is above it. Hot-removing that much
 * from this kernel later fails once a single page of it is pinned, so it
 * never joins this kernel.
 */
static int keep_for_pool(struct ops *o, uint64_t granule)
{
	struct range *largest = NULL, high, low;
	uint64_t want, low_size;
	bool has_low;
	size_t i;
	int ret;

	rangelist_free(&o->pool_claims);
	if (!o->env.next_memory || !o->env.pool_claim_path)
		return 0;
	want = (o->env.next_memory + granule - 1) / granule * granule + granule;
	low_size = low_memory_size(o->env.next_memory, granule);
	for (i = 0; i < o->adoptable.count; i++)
		if (!largest || o->adoptable.r[i].size > largest->size)
			largest = &o->adoptable.r[i];
	has_low = largest && low_size &&
		  largest->base + largest->size >= LOW_MEMORY_END + want &&
		  rangeset_highest(&o->adoptable, LOW_MEMORY_END, low_size, granule, &low);
	if (has_low)
		want -= low_size;
	if (!largest || largest->size < want) {
		log_warn("no adoptable range holds the %llu MB of a next pool; arm takes it from this kernel",
			 (unsigned long long)want >> 20);
		return 0;
	}
	high = (struct range){ largest->base + largest->size - want, want };
	ret = keep_range(o, &high);
	if (!ret && has_low)
		ret = keep_range(o, &low);
	if (ret)
		return ret;
	ret = pool_claim_write(o->env.pool_claim_path, &o->pool_claims);
	if (ret) {
		log_warn("cannot record the memory kept for the next pool in %s: %s",
			 o->env.pool_claim_path, strerror(-ret));
		for (i = 0, ret = 0; !ret && i < o->pool_claims.count; i++)
			ret = rangeset_add(&o->adoptable, o->pool_claims.r[i].base,
					   o->pool_claims.r[i].size);
		rangelist_free(&o->pool_claims);
	}
	return ret;
}

/*
 * The kernel shows what the predecessor's fatal hardware error condemns
 * once the fence is done; a generation before may have handed more down
 * in the host tree. Faulty hardware that cannot be read is adopted like
 * the rest: a takeover never fails over it.
 */
static void read_faults(struct ops *o)
{
	char path[PATH_MAX], list[256] = "";
	size_t i, n = 0;
	int ret;

	cpulist_free(&o->faulty_cpus);
	snprintf(path, sizeof(path), "%s/chosen/%s", o->env.devtree_root, FAULTS_NODE);
	ret = faults_read(path, &o->faulty_cpus);
	if (ret) {
		log_warn("cannot read the faulty hardware: %s; adopting everything",
			 strerror(-ret));
		cpulist_free(&o->faulty_cpus);
		return;
	}
	for (i = 0; i < o->faulty_cpus.count && n < sizeof(list) - 24; i++)
		n += snprintf(list + n, sizeof(list) - n, "%s%#llx", i ? ", " : "",
			      (unsigned long long)o->faulty_cpus.ids[i]);
	if (o->faulty_cpus.count)
		log_warn("leaving out %zu CPUs named faulty: %s", o->faulty_cpus.count, list);
}

static int plan_adoption(struct ops *o)
{
	struct rangeset own_ram = RANGESET_INIT;
	uint64_t granule;
	int ret;

	takeable_free(&o->takeable);
	rangeset_free(&o->adoptable);
	read_faults(o);

	ret = iomem_system_ram(o->env.iomem_path, &own_ram);
	if (!ret)
		ret = takeable_compute(&o->host, &own_ram, &o->self.reserved,
				       &o->self.own_cpus, &o->faulty_cpus, &o->takeable);
	/*
	 * A region in what the predecessor counted as RAM would be hot-added
	 * as free memory with its files in it. Out of the takeable memory,
	 * it is out of the dump as well.
	 */
	if (!ret && o->daxfs.count)
		ret = rangeset_subtract_set(&o->takeable.memory, &o->daxfs);
	rangeset_free(&own_ram);
	if (ret) {
		log_err("cannot compute the takeable resources: %s", strerror(-ret));
		return ret;
	}

	ret = memory_granule(&o->fs, o->env.block_size_path, &granule);
	if (!ret)
		ret = rangeset_align(&o->takeable.memory, granule, &o->adoptable);
	if (!ret)
		ret = keep_for_pool(o, granule);
	if (ret) {
		log_err("cannot align to the memory granule: %s", strerror(-ret));
		return ret;
	}
	return 0;
}

static int apply_adopt(struct ops *o, const struct cpulist *cpus, const struct rangeset *memory)
{
	unsigned long long mb, takeable_mb, kept = 0;
	void *dtbo;
	size_t len, i;
	int tx, ret;

	ret = dt_build_adopt(o->self.name, cpus, memory, &dtbo, &len);
	if (ret)
		return ret;
	ret = mkfs_apply_overlay(&o->fs, dtbo, len, &tx);
	free(dtbo);
	if (ret) {
		log_err("adopt overlay failed (tx %d): %s", tx, strerror(-ret));
		return ret;
	}
	mb = rangeset_total(memory) >> 20;
	takeable_mb = rangeset_total(&o->takeable.memory) >> 20;
	for (i = 0; i < o->pool_claims.count; i++)
		kept += o->pool_claims.r[i].size;
	if (mb && kept)
		log_info("adopted %zu CPUs and %llu of %llu MB (tx %d), %llu MB in %zu ranges kept for the next pool",
			 cpus->count, mb, takeable_mb, tx, kept >> 20, o->pool_claims.count);
	else
		log_info("adopted %zu CPUs and %llu of %llu MB (tx %d)", cpus->count, mb,
			 takeable_mb, tx);
	return 0;
}

static int adopt_device(struct ops *o, const char *id)
{
	void *dtbo;
	size_t len;
	int tx = -1, ret;

	ret = dt_build_adopt_device(o->self.name, id, &dtbo, &len);
	if (!ret) {
		ret = mkfs_apply_overlay(&o->fs, dtbo, len, &tx);
		free(dtbo);
	}
	if (ret)
		log_err("device %s not adopted (tx %d): %s", id, tx, strerror(-ret));
	return ret;
}

enum reset_outcome { DEVICE_RESET, DEVICE_QUIESCED, DEVICE_LIVE };

/* A function the kernel cannot reset at least stops its DMA. */
static enum reset_outcome reset_device(const char *bus, const char *id, bool reset)
{
	int ret = reset ? pci_reset_function(bus, id) : -ENOENT;

	if (!ret)
		return DEVICE_RESET;
	if (ret != -ENOENT)
		log_warn("device %s not reset: %s", id, strerror(-ret));
	ret = pci_clear_bus_master(bus, id);
	if (!ret)
		return DEVICE_QUIESCED;
	log_err("device %s neither reset nor quiesced: %s", id, strerror(-ret));
	return DEVICE_LIVE;
}

/* Side by side, as a reset takes the function 100 ms or more. */
static void reset_devices(const char *bus, const char **ids, size_t n, bool reset,
			  size_t counts[3])
{
	pid_t *pids = calloc(n + 1, sizeof(*pids));
	size_t i;

	for (i = 0; i < n; i++) {
		pid_t pid = pids ? fork() : -1;

		if (!pid)
			_exit(reset_device(bus, ids[i], reset));
		if (pid < 0)
			counts[reset_device(bus, ids[i], reset)]++;
		if (pids)
			pids[i] = pid;
	}
	for (i = 0; pids && i < n; i++) {
		int status;

		if (pids[i] < 0)
			continue;
		if (waitpid(pids[i], &status, 0) == pids[i] && WIFEXITED(status) &&
		    WEXITSTATUS(status) <= DEVICE_LIVE)
			counts[WEXITSTATUS(status)]++;
		else
			counts[DEVICE_LIVE]++;
	}
	free(pids);
}

/*
 * The dead host's IOMMU units would translate the successor's DMA through
 * the host's page tables. A unit is claimed only once no function it may
 * still guard runs DMA the host set up, as the successor's tables would
 * let such a function write anywhere.
 */
static int claim_iommu(struct ops *o, uint64_t base)
{
	void *dtbo;
	size_t len;
	int ret, tx;

	ret = dt_build_iommu_add(o->self.name, base, &dtbo, &len);
	if (ret)
		return ret;
	ret = mkfs_apply_overlay(&o->fs, dtbo, len, &tx);
	free(dtbo);
	if (ret)
		log_err("IOMMU %#llx not claimed (tx %d): %s", (unsigned long long)base,
			tx, strerror(-ret));
	return ret;
}

/* Whether the successor now drives every unit. */
static bool claim_iommus(struct ops *o, bool all_quiet)
{
	const struct rangelist *units = &o->iommus;
	size_t i, claimed = 0;

	if (!all_quiet) {
		log_err("devices left untaken or live; %zu IOMMUs stay the dead host's",
			units->count);
		return false;
	}
	for (i = 0; i < units->count; i++)
		if (!claim_iommu(o, units->r[i].base))
			claimed++;
	log_info("claimed %zu of %zu IOMMUs", claimed, units->count);
	return claimed == units->count;
}

static bool has_driver(const struct ops *o, const struct pci_ids *d)
{
	char root[PATH_MAX], driver[32];

	snprintf(root, sizeof(root), "%s/devices", o->env.pci_bus);
	return !pci_driver_name(root, d->id, driver, sizeof(driver));
}

/*
 * The predecessor's devices, and on x86 also the bridges and this kernel's
 * own devices, which came back in their place below these.
 */
static int probe_drivers(struct ops *o)
{
	int first = 0, ret;
	size_t i;

	for (i = 0; i < o->host.devices.count; i++) {
		const struct pci_ids *d = &o->host.devices.devs[i];
		char path[PATH_MAX];

		snprintf(path, sizeof(path), "%s/devices/%s", o->env.pci_bus, d->id);
		if (access(path, F_OK) || has_driver(o, d))
			continue;
		ret = pci_probe_driver(o->env.pci_bus, d->id);
		if (!ret)
			continue;
		log_warn("no driver probed for %s: %s", d->id, strerror(-ret));
		if (!first)
			first = ret;
	}
	return first;
}

/*
 * A device that cannot be taken leaves the others and the takeover to go
 * on. The bus has probed no driver since before the fence, so each driver
 * meets its device reset or quiesced rather than as the crash left it,
 * and behind IOMMUs the successor drives.
 *
 * Behind an IOMMU the successor does not drive, a device's interrupts are
 * remapped by the dead host's tables and never arrive, and a driver that
 * waits for one in its probe never returns. So unless every unit was
 * claimed, the bus goes on probing no driver, also for a module loaded
 * later, and the takeover goes on with the devices the successor had.
 */
int ops_adopt_devices(struct ops *o)
{
	const char **adopted = calloc(o->foreign_count + 1, sizeof(*adopted));
	size_t iommus = o->iommus.count, counts[3] = { 0 }, i;
	int first = 0, ret;

	if (!adopted)
		return -ENOMEM;
	for (i = 0; i < o->foreign_count; i++) {
		ret = adopt_device(o, o->foreign[i]->id);
		if (ret && !first)
			first = ret;
		if (!ret)
			adopted[o->devices_adopted++] = o->foreign[i]->id;
	}
	/* A device that may have a driver is not to be reset under it */
	if (!o->drivers_held) {
		log_info("adopted %zu devices", o->devices_adopted);
		if (iommus && !claim_iommus(o, false) && !first)
			first = -EIO;
		goto out;
	}

	if (o->env.reset_devices || iommus)
		reset_devices(o->env.pci_bus, adopted, o->devices_adopted, o->env.reset_devices,
			      counts);
	if (iommus && !claim_iommus(o, !first && !counts[DEVICE_LIVE])) {
		log_err("%zu adopted devices left without a driver on %s",
			o->devices_adopted, o->env.pci_bus);
		if (!first)
			first = -EIO;
		goto out;
	}
	ret = release_drivers(o);
	if (ret && !first)
		first = ret;
	ret = probe_drivers(o);
	if (ret && !first)
		first = ret;
	log_info("adopted %zu devices: %zu reset, %zu quiesced", o->devices_adopted,
		 counts[DEVICE_RESET], counts[DEVICE_QUIESCED]);
out:
	free(adopted);
	return first;
}

bool ops_update_undriven(struct ops *o)
{
	size_t i, left = 0, before = o->undriven_count;

	for (i = 0; i < before; i++) {
		const struct pci_ids *d = o->undriven[i];

		if (has_driver(o, d))
			log_info("device %s has a driver now", d->id);
		else
			o->undriven[left++] = d;
	}
	o->undriven_count = left;
	return left != before;
}

/* Writing drivers_probe succeeds even when the probe fails or no driver matches. */
static void watch_undriven(struct ops *o)
{
	size_t i;

	for (i = 0; i < o->foreign_count; i++) {
		const struct pci_ids *d = o->foreign[i];

		if (!*d->driver || has_driver(o, d))
			continue;
		o->undriven[o->undriven_count++] = d;
		log_warn("device %s has no driver yet; the predecessor's was %s", d->id, d->driver);
	}
}

static int restore_network(struct ops *o)
{
	const struct netsnap *s = o->env.network;
	bool restored[NETSNAP_MAX_LINKS];
	char list[NETSNAP_MAX_LINKS * 17] = "";
	int error;
	size_t i;

	if (netsnap_apply(o->env.net_env, s, restored, &error) <= 0 || !o->env.net_restored_path)
		return error;
	for (i = 0; i < s->count; i++) {
		if (!restored[i])
			continue;
		strcat(list, s->links[i].name);
		strcat(list, "\n");
	}
	if (file_write(o->env.net_restored_path, list, strlen(list)))
		log_warn("network: cannot record the restored interfaces in %s",
			 o->env.net_restored_path);
	return error;
}

/* Only what came back as a new interface: one that ran on has it all still. */
static int restore_own_network(struct ops *o)
{
	const struct netsnap_env *env = o->env.net_env;
	struct netsnap *s = &o->own_network;
	size_t i, n = 0;
	int error;

	for (i = 0; i < s->count; i++) {
		char name[IFNAMSIZ];
		int ifindex;

		if (!env->find(s->links[i].pci, 0, name, sizeof(name), &ifindex) &&
		    ifindex == s->links[i].ifindex)
			continue;
		s->links[n++] = s->links[i];
	}
	s->count = n;
	/* The machine's own routes, back by now, go before these */
	netsnap_apply_keep_routes(env, s, NULL, &error);
	return error;
}

/*
 * Before the memory, so that whatever DMA the predecessor left running is
 * stopped by the time it is hot-added, and the machine answers on its
 * addresses again as early as it can.
 */
int ops_devices(struct ops *o)
{
	int ret = ops_adopt_devices(o), net = 0, own = 0;

	if (o->env.network && o->env.net_env)
		net = restore_network(o);
	/* After the machine's NICs, which may hold the names of these until then */
	if (o->env.net_env)
		own = restore_own_network(o);
	/* After the wait for the NICs, which gives modules time to load */
	watch_undriven(o);
	if (o->env.standby_link)
		standby_link_all_ports(o->env.link_env, o->env.standby_link);
	return ret ? ret : net ? net : own;
}

/*
 * With a dump configured the memory stays unclaimed for kmorph dump, which
 * writes it out and adopts it once the machine's root is there to hold the
 * file. Memory nobody is told about would be lost, so a record that cannot
 * be written costs the dump instead.
 */
static bool leave_for_dump(struct ops *o)
{
	int ret;

	if (!o->env.dump_path || !o->adoptable.count)
		return false;
	ret = dump_pending_write(o->env.dump_pending_path, &o->takeable.memory, &o->adoptable);
	if (ret) {
		log_err("cannot record the dump in %s: %s; adopting the memory without one",
			o->env.dump_pending_path, strerror(-ret));
		unlink(o->env.dump_pending_path);
		return false;
	}
	log_info("%llu MB left unclaimed until it is dumped to %s",
		 (unsigned long long)rangeset_total(&o->takeable.memory) >> 20, o->env.dump_path);
	return true;
}

int ops_adopt(struct ops *o)
{
	struct rangeset none = RANGESET_INIT;
	int ret;

	ret = plan_adoption(o);
	if (ret)
		return ret;
	return apply_adopt(o, &o->takeable.cpus, leave_for_dump(o) ? &none : &o->adoptable);
}

static int tk_fence(void *ctx) { return ops_fence(ctx); }
static int tk_devices(void *ctx) { return ops_devices(ctx); }
static int tk_adopt(void *ctx) { return ops_adopt(ctx); }

const struct takeover_ops ops_takeover_base = {
	.fence = tk_fence,
	.devices = tk_devices,
	.adopt = tk_adopt,
};
