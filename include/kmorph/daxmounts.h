#ifndef KMORPH_DAXMOUNTS_H
#define KMORPH_DAXMOUNTS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "kmorph/ranges.h"

/*
 * The DAXFS filesystems whose memory region is known. Such a filesystem
 * keeps its names, sizes and data inside the region, so its files are the
 * same files to any kernel that mounts the region again. The successor
 * learns of each from a word on its command line, which says where the
 * region is, to leave it alone, and where to mount it.
 */

#define MOUNTINFO_PATH		"/proc/self/mountinfo"
#define DAXMOUNTS_MAX		16
/* What the multikernel heap calls a buffer in /proc/iomem */
#define DAXMOUNTS_HEAP_RESOURCE	"daxfs"

struct daxmount {
	uint64_t phys;
	uint64_t size;
	char options[600];	/* what mount -o takes to mount it again */
	char target[512];	/* escaped as in mountinfo */
};

struct daxmounts {
	struct daxmount m[DAXMOUNTS_MAX];
	size_t count;
};

/*
 * The DAXFS mounts in mountinfo text, each region once. One mounted from
 * a dma-buf that shows no address is the heap buffer of its size when
 * exactly one such mount and one buffer in heap have that size. A mount whose
 * region stays unknown goes to unaddressed (may be NULL), with only its
 * target set.
 */
int daxmounts_collect(const char *mountinfo, const struct rangelist *heap,
		      struct daxmounts *out, struct daxmounts *unaddressed);

/* daxmounts_collect on the mount table and on the heap buffers /proc/iomem lists. */
int daxmounts_read(const char *mountinfo_path, const char *iomem_path,
		   struct daxmounts *out, struct daxmounts *unaddressed);

/* The command line word for m; -EINVAL when its target cannot be written in one. */
int daxmounts_word(const struct daxmount *m, char *buf, size_t len);
bool daxmounts_is_word(const char *word);

/* The mounts the DAXFS words of a command line name. */
int daxmounts_from_cmdline(const char *cmdline, struct daxmounts *out);
int daxmounts_regions(const struct daxmounts *d, struct rangeset *out);

#endif
