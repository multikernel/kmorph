#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "kmorph/dt.h"
#include "kmorph/file.h"
#include "kmorph/memblock.h"

int memblock_size(const char *path, uint64_t *block)
{
	char *text, *end;
	int ret;

	ret = file_read_string(path, &text);
	if (ret)
		return ret;
	*block = strtoull(text, &end, 16);
	ret = (*end || !*block) ? -EINVAL : 0;
	free(text);
	return ret;
}

/*
 * A kernel that does not publish its granule takes memory in whole
 * blocks only, which is also a safe answer for any kernel that does.
 */
int memory_granule(const struct mkfs *fs, const char *block_size_path, uint64_t *granule)
{
	void *tree;
	size_t len;
	int ret;

	ret = mkfs_read_root_tree(fs, &tree, &len);
	if (!ret) {
		ret = len ? dt_read_memory_granule(tree, len, granule) : -ENOENT;
		free(tree);
	}
	if (!ret && *granule && !(*granule & (*granule - 1)))
		return 0;
	return memblock_size(block_size_path, granule);
}

/*
 * The bounce buffer asks for 64 MB and halves that until it fits, so a
 * power of two would all go to it and leave the DMA zone empty. This
 * leaves a third.
 */
#define LOW_MEMORY_MAX (48ULL << 20)

uint64_t low_memory_size(uint64_t memory, uint64_t granule)
{
	uint64_t size = LOW_MEMORY_MAX;

	/* A small successor needs most of its memory for its image */
	while (size > memory / 4)
		size /= 2;
	return size / granule * granule;
}

int pool_claim_write(const char *path, const struct rangelist *l)
{
	char text[256];
	size_t i, n = 0;

	for (i = 0; i < l->count; i++) {
		n += snprintf(text + n, sizeof(text) - n, "%#" PRIx64 " %#" PRIx64 "\n",
			      l->r[i].base, l->r[i].size);
		if (n >= sizeof(text))
			return -E2BIG;
	}
	return file_write(path, text, n);
}

int pool_claim_read(const char *path, struct rangelist *l)
{
	char *text, *line, *save;
	int ret;

	*l = (struct rangelist)RANGELIST_INIT;
	ret = file_read_string(path, &text);
	if (ret)
		return ret;
	for (line = strtok_r(text, "\n", &save); line && !ret; line = strtok_r(NULL, "\n", &save)) {
		struct range r;

		if (sscanf(line, "%" SCNx64 " %" SCNx64, &r.base, &r.size) != 2 || !r.size)
			ret = -EINVAL;
		else
			ret = rangelist_add(l, r.base, r.size);
	}
	if (!ret && !l->count)
		ret = -EINVAL;
	if (ret)
		rangelist_free(l);
	free(text);
	return ret;
}
