#include <errno.h>
#include <stdlib.h>
#include <string.h>

#include "kmorph/file.h"
#include "kmorph/iommu.h"

/* The I/O Virtualization Reporting Structure, AMD 48882 */
#define IVRS_HEADER_LEN 48
#define IVRS_LEN 4

#define BLOCK_LEN 2
#define BLOCK_HEADER_LEN 4
#define IVHD_BASE 8
#define IVHD_MIN_LEN 24

static uint32_t le32(const unsigned char *p)
{
	return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24;
}

static bool is_ivhd(unsigned char type)
{
	return type == 0x10 || type == 0x11 || type == 0x40;
}

/* The address of the first unit, which the driver starts first too */
static bool first_unit(const unsigned char *t, size_t len, uint64_t *base)
{
	size_t off, n;

	for (off = IVRS_HEADER_LEN; off + BLOCK_HEADER_LEN <= len; off += n) {
		n = t[off + BLOCK_LEN] | t[off + BLOCK_LEN + 1] << 8;
		if (n < BLOCK_HEADER_LEN || n > len - off)
			return false;
		if (is_ivhd(t[off]) && n >= IVHD_MIN_LEN) {
			*base = le32(t + off + IVHD_BASE) |
				(uint64_t)le32(t + off + IVHD_BASE + 4) << 32;
			return true;
		}
	}
	return false;
}

int iommu_desc_set_ivrs(struct iommu_desc *d, const void *table, size_t len)
{
	const unsigned char *t = table;
	uint64_t base;

	if (len < IVRS_HEADER_LEN || memcmp(t, "IVRS", 4) || le32(t + IVRS_LEN) > len)
		return 0;
	len = le32(t + IVRS_LEN);
	if (!first_unit(t, len, &base))
		return 0;
	d->amd.ivrs = malloc(len);
	if (!d->amd.ivrs)
		return -ENOMEM;
	memcpy(d->amd.ivrs, t, len);
	d->amd.len = len;
	d->amd.base = base;
	return 0;
}

int iommu_read_ivrs(const char *path, struct iommu_desc *d)
{
	void *table;
	size_t len;
	int ret = file_read(path, &table, &len);

	if (ret)
		return ret == -ENOENT ? 0 : ret;
	ret = iommu_desc_set_ivrs(d, table, len);
	free(table);
	return ret;
}
