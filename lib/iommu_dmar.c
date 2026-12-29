#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "kmorph/file.h"
#include "kmorph/iommu.h"
#include "kmorph/pci.h"

/* The DMA Remapping table, Intel VT-d specification chapter 8 */
#define DMAR_HEADER_LEN 48
#define TABLE_LEN 4

#define ENTRY_HEADER_LEN 4
#define ENTRY_LEN 2
#define TYPE_DRHD 0

#define DRHD_FLAGS 4
#define DRHD_SIZE 5
#define DRHD_SEGMENT 6
#define DRHD_BASE 8
#define DRHD_SCOPES 16
#define DRHD_INCLUDE_ALL 0x1

#define SCOPE_LEN 1
#define SCOPE_BUS 5
#define SCOPE_PATH 6
#define SCOPE_ENDPOINT 1
#define SCOPE_BRIDGE 2

#define MAX_DEPTH 32
#define REQUESTER_IDS 0x10000

/* A function below the bridges above it, from the root bus down */
struct pci_path {
	uint32_t domain;
	int root_bus;			/* -1 when sysfs does not tell */
	uint16_t rid[MAX_DEPTH];
	size_t depth;
};

static uint32_t le16(const unsigned char *p)
{
	return p[0] | p[1] << 8;
}

static uint64_t le64(const unsigned char *p)
{
	return le16(p) | (uint64_t)le16(p + 2) << 16 | (uint64_t)le16(p + 4) << 32 |
	       (uint64_t)le16(p + 6) << 48;
}

static bool scopes_valid(const unsigned char *e, size_t len)
{
	size_t off;

	for (off = DRHD_SCOPES; off < len; off += e[off + SCOPE_LEN])
		if (len - off < SCOPE_PATH || e[off + SCOPE_LEN] < SCOPE_PATH ||
		    e[off + SCOPE_LEN] > len - off)
			return false;
	return true;
}

/* The kernel uses no unit of a table that is broken */
static bool table_valid(const unsigned char *t, size_t len)
{
	size_t off, n;

	for (off = DMAR_HEADER_LEN; off < len; off += n) {
		if (len - off < ENTRY_HEADER_LEN)
			return false;
		n = le16(t + off + ENTRY_LEN);
		if (n < ENTRY_HEADER_LEN || n > len - off)
			return false;
		if (le16(t + off) == TYPE_DRHD &&
		    (n < DRHD_SCOPES || !le64(t + off + DRHD_BASE) || !scopes_valid(t + off, n)))
			return false;
	}
	return true;
}

static uint16_t make_rid(unsigned int bus, unsigned int device, unsigned int function)
{
	return bus << 8 | device << 3 | function;
}

/* /sys/devices/pci0000:00/0000:00:1c.0/0000:03:00.0 */
static int read_pci_path(const char *pci_root, const char *id, struct pci_path *p)
{
	char link[PATH_MAX], real[PATH_MAX], *s, *save = NULL;
	unsigned int d, b, dev, fn;

	*p = (struct pci_path){ .root_bus = -1 };
	snprintf(link, sizeof(link), "%s/%s", pci_root, id);
	if (!realpath(link, real))
		return -errno;
	for (s = strtok_r(real, "/", &save); s; s = strtok_r(NULL, "/", &save)) {
		if (sscanf(s, "pci%x:%x", &d, &b) == 2) {
			p->root_bus = b;
			p->depth = 0;
		} else if (sscanf(s, "%x:%x:%x.%x", &d, &b, &dev, &fn) == 4) {
			if (p->depth == MAX_DEPTH)
				return -E2BIG;
			p->domain = d;
			p->rid[p->depth++] = make_rid(b, dev, fn);
		}
	}
	return p->depth ? 0 : -EINVAL;
}

static bool scope_names(const unsigned char *scope, const struct pci_path *p, size_t depth)
{
	size_t n = (scope[SCOPE_LEN] - SCOPE_PATH) / 2, i;
	const unsigned char *path = scope + SCOPE_PATH;

	if (scope[SCOPE_BUS] == p->root_bus && n == depth) {
		for (i = 0; i < n; i++)
			if ((p->rid[i] & 0xff) != (path[2 * i] << 3 | path[2 * i + 1]))
				break;
		if (i == n)
			return true;
	}
	/* Some firmware has the function's own bus there, which the kernel accepts */
	return n == 1 && p->rid[depth - 1] == make_rid(scope[SCOPE_BUS], path[0], path[1]);
}

/* A unit has the functions its scopes name, and those below the bridges they name */
static bool unit_has(const unsigned char *drhd, const struct pci_path *p)
{
	size_t len = le16(drhd + ENTRY_LEN), off, depth;

	if (drhd[DRHD_FLAGS] & DRHD_INCLUDE_ALL)
		return true;
	for (off = DRHD_SCOPES; off < len; off += drhd[off + SCOPE_LEN]) {
		if (drhd[off] != SCOPE_ENDPOINT && drhd[off] != SCOPE_BRIDGE)
			continue;
		for (depth = 1; depth <= p->depth; depth++)
			if (scope_names(drhd + off, p, depth))
				return true;
	}
	return false;
}

/* The firmware lists the unit that takes the rest of a segment last */
static const unsigned char *unit_of(const unsigned char *t, size_t len, const struct pci_path *p)
{
	size_t off;

	for (off = DMAR_HEADER_LEN; off < len; off += le16(t + off + ENTRY_LEN))
		if (le16(t + off) == TYPE_DRHD && le16(t + off + DRHD_SEGMENT) == p->domain &&
		    unit_has(t + off, p))
			return t + off;
	return NULL;
}

static int add_rid(struct id_map *m, uint32_t rid, size_t unit)
{
	struct id_range *last = m->count ? &m->r[m->count - 1] : NULL;

	if (last && last->unit == unit && last->in + last->count == rid) {
		last->count++;
		return 0;
	}
	return id_map_add(m, rid, rid, 1, unit);
}

static uint32_t read_attr(const char *pci_root, const char *id, const char *attr)
{
	char path[PATH_MAX];
	uint32_t v;

	snprintf(path, sizeof(path), "%s/%s/%s", pci_root, id, attr);
	return file_read_u32(path, &v) ? 0 : v;
}

/* All it can have, enabled or not: the successor may enable them */
static int add_virtual_functions(const char *pci_root, const char *id, uint32_t rid,
				 struct id_map *m, size_t unit)
{
	uint32_t total = read_attr(pci_root, id, "sriov_totalvfs");
	uint32_t offset = read_attr(pci_root, id, "sriov_offset");
	uint32_t stride = read_attr(pci_root, id, "sriov_stride");
	int ret = 0;

	if (!offset)
		return 0;
	for (rid += offset; !ret && total-- && rid < REQUESTER_IDS; rid += stride)
		ret = add_rid(m, rid, unit);
	return ret;
}

static int add_function(const unsigned char *t, size_t len, const char *pci_root, const char *id,
			struct iommu_desc *d)
{
	struct iommu_unit u = { .kind = IOMMU_VTD, .in_use = true };
	const unsigned char *drhd;
	struct pci_domain *domain;
	char physfn[PATH_MAX];
	struct pci_path p;
	uint32_t rid;
	size_t unit;
	int ret;

	/* A virtual function is behind the unit of its physical function */
	snprintf(physfn, sizeof(physfn), "%s/%s/physfn", pci_root, id);
	if (!access(physfn, F_OK))
		return 0;
	ret = read_pci_path(pci_root, id, &p);
	if (ret)
		return ret;
	drhd = unit_of(t, len, &p);
	if (!drhd)
		return 0;
	u.base = le64(drhd + DRHD_BASE);
	u.size = 0x1000ULL << (drhd[DRHD_SIZE] & 0xf);
	ret = iommu_unit_index(&d->units, &u, &unit);
	if (ret)
		return ret;
	domain = iommu_desc_domain(d, p.domain);
	if (!domain)
		return -ENOMEM;
	rid = p.rid[p.depth - 1];
	ret = add_rid(&domain->iommu, rid, unit);
	return ret ? ret : add_virtual_functions(pci_root, id, rid, &domain->iommu, unit);
}

int iommu_read_dmar(const char *path, const char *pci_root, struct iommu_desc *d)
{
	struct pci_list all = { NULL, 0 };
	unsigned char *t;
	size_t len, i;
	int ret;

	ret = file_read(path, (void **)&t, &len);
	if (ret)
		return ret == -ENOENT ? 0 : ret;
	if (len < DMAR_HEADER_LEN || memcmp(t, "DMAR", 4) ||
	    (le16(t + TABLE_LEN) | (size_t)le16(t + TABLE_LEN + 2) << 16) > len)
		goto out;
	len = le16(t + TABLE_LEN) | (size_t)le16(t + TABLE_LEN + 2) << 16;
	if (!table_valid(t, len))
		goto out;
	ret = pci_list_all(pci_root, &all);
	for (i = 0; !ret && i < all.count; i++)
		ret = add_function(t, len, pci_root, all.devs[i].id, d);
	pci_list_free(&all);
out:
	free(t);
	return ret;
}
