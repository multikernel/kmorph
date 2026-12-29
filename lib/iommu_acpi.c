#include <errno.h>
#include <stdlib.h>
#include <string.h>

#include "kmorph/file.h"
#include "kmorph/iommu.h"

/* The IO Remapping Table, Arm DEN 0049 */
#define IORT_HEADER_LEN 48
#define IORT_NODE_COUNT 36
#define IORT_NODES 40

#define NODE_LEN 1
#define NODE_MAP_COUNT 8
#define NODE_MAPS 12
#define NODE_HEADER_LEN 16

#define NODE_ITS_GROUP 0
#define NODE_PCI_ROOT 2
#define NODE_SMMU 3
#define NODE_SMMU_V3 4

#define ITS_GROUP_FIRST 20
#define PCI_ROOT_SEGMENT 28
#define SMMU_V3_BASE 16
#define SMMU_V3_FLAGS 24
#define SMMU_V3_MODEL 40
#define SMMU_V3_COHERENT 0x1
#define MODEL_HISILICON 1
#define MODEL_CAVIUM_CN99XX 2

#define MAP_LEN 20
#define MAP_SINGLE 0x1

#define MADT_HEADER_LEN 44
#define MADT_ENTRY_ITS 0x0f
#define MADT_ITS_LEN 20

#define UNIT_SIZE 0x20000
#define REQUESTER_IDS 0x10000

struct table {
	unsigned char *p;
	size_t len;
};

struct mapping {
	uint32_t in;
	uint64_t count;
	uint32_t out;
	uint32_t ref;
	bool single;
};

static uint32_t le32(const unsigned char *p)
{
	return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24;
}

static uint64_t le64(const unsigned char *p)
{
	return le32(p) | (uint64_t)le32(p + 4) << 32;
}

static int read_table(const char *path, const char *sig, size_t header, struct table *t)
{
	int ret = file_read(path, (void **)&t->p, &t->len);

	if (ret)
		return ret;
	if (t->len < header || memcmp(t->p, sig, 4) || le32(t->p + 4) > t->len ||
	    le32(t->p + 4) < header) {
		free(t->p);
		t->p = NULL;
		return -EINVAL;
	}
	t->len = le32(t->p + 4);
	return 0;
}

/* The node at an offset if all of it, len bytes at least, is in the table */
static const unsigned char *node_at(const struct table *iort, uint64_t off, size_t len)
{
	const unsigned char *n;
	size_t nlen;

	if (off < IORT_HEADER_LEN || off + NODE_HEADER_LEN > iort->len)
		return NULL;
	n = iort->p + off;
	nlen = n[NODE_LEN] | n[NODE_LEN + 1] << 8;
	if (nlen < len || nlen < NODE_HEADER_LEN || off + nlen > iort->len ||
	    (uint64_t)le32(n + NODE_MAPS) + (uint64_t)le32(n + NODE_MAP_COUNT) * MAP_LEN > nlen)
		return NULL;
	return n;
}

static void read_mapping(const unsigned char *node, uint32_t i, struct mapping *m)
{
	const unsigned char *e = node + le32(node + NODE_MAPS) + i * MAP_LEN;

	m->in = le32(e);
	m->count = (uint64_t)le32(e + 4) + 1;
	m->out = le32(e + 8);
	m->ref = le32(e + 12);
	m->single = le32(e + 16) & MAP_SINGLE;
}

/*
 * The table has the number of IDs minus one, and some firmware the number
 * itself. As in the kernel, an ID that ends one range and starts another
 * is the other's.
 */
static struct mapping mapping_at(const unsigned char *node, uint32_t i)
{
	struct mapping m, other;
	uint32_t j;

	read_mapping(node, i, &m);
	for (j = 0; m.count > 1 && j < le32(node + NODE_MAP_COUNT); j++) {
		read_mapping(node, j, &other);
		if (j != i && !other.single && other.in == m.in + m.count - 1) {
			m.count--;
			break;
		}
	}
	return m;
}

static int its_base(const struct table *madt, uint32_t id, uint64_t *base)
{
	size_t off;

	for (off = MADT_HEADER_LEN; off + 2 <= madt->len; off += madt->p[off + 1]) {
		const unsigned char *e = madt->p + off;

		if (e[1] < 2 || off + e[1] > madt->len)
			return -EINVAL;
		if (e[0] == MADT_ENTRY_ITS && e[1] >= MADT_ITS_LEN && le32(e + 4) == id) {
			*base = le64(e + 8);
			return 0;
		}
	}
	return -ENOENT;
}

/* The kernel routes a device's MSIs to the first ITS of its group */
static int add_msi_range(const struct table *madt, const unsigned char *group, uint32_t in,
			 uint32_t out, uint32_t count, struct iommu_desc *d, struct pci_domain *p)
{
	struct iommu_unit its = { .size = UNIT_SIZE, .in_use = true };
	size_t unit;
	int ret;

	/* Without an entry there the kernel has no such ITS either */
	ret = its_base(madt, le32(group + ITS_GROUP_FIRST), &its.base);
	if (ret == -ENOENT)
		return 0;
	if (!ret)
		ret = iommu_unit_index(&d->itses, &its, &unit);
	return ret ? ret : id_map_add(&p->msi, in, out, count, unit);
}

/* An SMMU's own mappings take StreamIDs to DeviceIDs */
static int add_msis_behind(const struct table *iort, const struct table *madt,
			   const unsigned char *smmu, const struct mapping *rids,
			   struct iommu_desc *d, struct pci_domain *p)
{
	uint32_t i;
	int ret = 0;

	for (i = 0; !ret && i < le32(smmu + NODE_MAP_COUNT); i++) {
		struct mapping m = mapping_at(smmu, i);
		const unsigned char *group = node_at(iort, m.ref, ITS_GROUP_FIRST + 4);
		uint64_t first = rids->out > m.in ? rids->out : m.in;
		uint64_t end = rids->out + rids->count < m.in + m.count ?
			       rids->out + rids->count : m.in + m.count;

		if (m.single || !group || group[0] != NODE_ITS_GROUP || first >= end)
			continue;
		ret = add_msi_range(madt, group, rids->in + (first - rids->out),
				    m.out + (first - m.in), end - first, d, p);
	}
	return ret;
}

static int add_smmu_range(const unsigned char *node, const struct mapping *m,
			  struct iommu_desc *d, struct pci_domain *p)
{
	uint32_t model = le32(node + SMMU_V3_MODEL);
	struct iommu_unit smmu = {
		.base = le64(node + SMMU_V3_BASE),
		.size = model == MODEL_CAVIUM_CN99XX ? UNIT_SIZE / 2 : UNIT_SIZE,
		.coherent = le32(node + SMMU_V3_FLAGS) & SMMU_V3_COHERENT,
		.broken_prefetch = model == MODEL_HISILICON,
		.broken_page1 = model == MODEL_CAVIUM_CN99XX,
	};
	size_t unit;
	int ret = iommu_unit_index(&d->smmus, &smmu, &unit);

	return ret ? ret : id_map_add(&p->iommu, m->in, m->out, m->count, unit);
}

static int read_root(const struct table *iort, const struct table *madt,
		     const unsigned char *root, struct iommu_desc *d)
{
	uint32_t segment = le32(root + PCI_ROOT_SEGMENT), i;
	size_t known = d->domain_count;
	struct pci_domain *p = iommu_desc_domain(d, segment);
	int ret = 0;

	if (!p)
		return -ENOMEM;
	/* The kernel looks at the first node of a segment only */
	if (d->domain_count == known)
		return 0;
	for (i = 0; !ret && i < le32(root + NODE_MAP_COUNT); i++) {
		struct mapping m = mapping_at(root, i);
		const unsigned char *to = node_at(iort, m.ref, ITS_GROUP_FIRST + 4);

		if (!to || m.single || m.in >= REQUESTER_IDS)
			continue;
		if (m.count > REQUESTER_IDS - m.in)
			m.count = REQUESTER_IDS - m.in;
		if (to[0] == NODE_ITS_GROUP)
			ret = add_msi_range(madt, to, m.in, m.out, m.count, d, p);
		if (to[0] == NODE_SMMU_V3 && !node_at(iort, m.ref, SMMU_V3_MODEL + 4))
			ret = -EINVAL;
		else if (to[0] == NODE_SMMU_V3)
			ret = add_smmu_range(to, &m, d, p);
		if (!ret && (to[0] == NODE_SMMU || to[0] == NODE_SMMU_V3))
			ret = add_msis_behind(iort, madt, to, &m, d, p);
	}
	return ret;
}

int iommu_read_acpi(const char *iort_path, const char *madt_path, struct iommu_desc *d)
{
	struct table iort = { NULL, 0 }, madt = { NULL, 0 };
	uint64_t off;
	uint32_t i;
	int ret;

	memset(d, 0, sizeof(*d));
	ret = read_table(iort_path, "IORT", IORT_HEADER_LEN, &iort);
	if (ret)
		return ret == -ENOENT ? 0 : ret;
	ret = read_table(madt_path, "APIC", MADT_HEADER_LEN, &madt);
	off = le32(iort.p + IORT_NODES);
	for (i = 0; !ret && i < le32(iort.p + IORT_NODE_COUNT); i++) {
		const unsigned char *n = node_at(&iort, off, NODE_HEADER_LEN);

		if (!n) {
			ret = -EINVAL;
			break;
		}
		if (n[0] == NODE_PCI_ROOT)
			ret = node_at(&iort, off, PCI_ROOT_SEGMENT + 4) ?
			      read_root(&iort, &madt, n, d) : -EINVAL;
		off += n[NODE_LEN] | n[NODE_LEN + 1] << 8;
	}
	free(iort.p);
	free(madt.p);
	if (ret)
		iommu_desc_free(d);
	return ret;
}
