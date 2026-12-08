#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "kmorph/cmdline.h"
#include "kmorph/daxmounts.h"
#include "kmorph/file.h"
#include "kmorph/iomem.h"

#define FSTYPE "daxfs"
#define WORD "kmorph.daxfs="

static const char *next_option(const char *p)
{
	p += strcspn(p, ",");
	return *p ? p + 1 : p;
}

static bool has_flag(const char *opts, const char *flag)
{
	size_t n = strlen(flag);
	const char *p;

	for (p = opts; *p; p = next_option(p))
		if (!strncmp(p, flag, n) && (p[n] == ',' || p[n] == '\0'))
			return true;
	return false;
}

static const char *option_value(const char *opts, const char *key, size_t *len)
{
	size_t n = strlen(key);
	const char *p;

	for (p = opts; *p; p = next_option(p)) {
		if (!strncmp(p, key, n) && p[n] == '=') {
			*len = strcspn(p + n + 1, ",");
			return p + n + 1;
		}
	}
	return NULL;
}

static int option_u64(const char *opts, const char *key, uint64_t *v)
{
	size_t len;
	const char *s = option_value(opts, key, &len);
	char *end;

	if (!s || !len)
		return -ENOENT;
	errno = 0;
	*v = strtoull(s, &end, 0);
	return errno || end != s + len ? -EINVAL : 0;
}

/* A DAXFS mount as the mount table shows it */
struct seen {
	char dev[16];
	char target[512];
	char name[512];
	bool ro;
	bool dmabuf;
	uint64_t phys;
	uint64_t size;
};

static size_t count_size(const struct range *r, size_t n, uint64_t size)
{
	size_t i, found = 0;

	for (i = 0; i < n; i++)
		found += r[i].size == size;
	return found;
}

/*
 * For a daxfs that does not show the address of its dma-buf. The buffers
 * hold no word of who mounted them, so only a size that is one of a kind
 * tells.
 */
static void find_in_heap(struct seen *s, size_t n, const struct rangelist *heap)
{
	struct range sizes[DAXMOUNTS_MAX * 2];
	size_t i, j;

	for (i = 0; i < n; i++) {
		sizes[i].base = 0;
		sizes[i].size = s[i].dmabuf && !s[i].phys ? s[i].size : 0;
	}
	for (i = 0; i < n; i++) {
		if (!s[i].dmabuf || s[i].phys || !s[i].size ||
		    count_size(sizes, n, s[i].size) != 1 ||
		    count_size(heap->r, heap->count, s[i].size) != 1)
			continue;
		for (j = 0; heap->r[j].size != s[i].size; j++)
			;
		s[i].phys = heap->r[j].base;
	}
}

/*
 * The kernel shows more than mount takes back, so the options are built
 * from the ones that say where the filesystem is and how it was mounted.
 */
static void describe(const struct seen *s, struct daxmount *m)
{
	memset(m, 0, sizeof(*m));
	m->phys = s->phys;
	m->size = s->size;
	snprintf(m->target, sizeof(m->target), "%s", s->target);
	snprintf(m->options, sizeof(m->options), "%s,phys=0x%" PRIx64 ",size=%" PRIu64 "%s%s",
		 s->ro ? "ro" : "rw", s->phys, s->size, s->name[0] ? ",name=" : "", s->name);
}

static bool has_region(const struct daxmounts *d, uint64_t phys)
{
	size_t i;

	for (i = 0; i < d->count; i++)
		if (d->m[i].phys == phys)
			return true;
	return false;
}

static bool seen_dev(const struct seen *s, size_t n, const char *dev)
{
	size_t i;

	for (i = 0; i < n; i++)
		if (!strcmp(s[i].dev, dev))
			return true;
	return false;
}

int daxmounts_collect(const char *mountinfo, const struct rangelist *heap,
		      struct daxmounts *out, struct daxmounts *unaddressed)
{
	static const struct rangelist none = RANGELIST_INIT;
	struct seen *seen = calloc(DAXMOUNTS_MAX * 2, sizeof(*seen));
	const char *p = mountinfo;
	size_t n = 0, i;
	char line[4096];
	int ret = 0;

	memset(out, 0, sizeof(*out));
	if (unaddressed)
		memset(unaddressed, 0, sizeof(*unaddressed));
	if (!seen)
		return -ENOMEM;
	while (*p) {
		char root[1024], opts[512], fstype[64], super[512];
		size_t len = strcspn(p, "\n"), name_len = 0;
		struct seen cur, *s = &cur;
		const char *sep, *name;

		snprintf(line, sizeof(line), "%.*s", (int)len, p);
		p += len + (p[len] == '\n');
		sep = strstr(line, " - ");
		if (!sep || sscanf(line, "%*s %*s %15s %1023s %511s %511s", s->dev, root,
				   s->target, opts) != 4 ||
		    sscanf(sep + 3, "%63s %*s %511s", fstype, super) != 2)
			continue;
		/* A bind mount of a subtree comes back with the filesystem it is part of */
		if (strcmp(fstype, FSTYPE) || strcmp(root, "/") || seen_dev(seen, n, s->dev))
			continue;
		if (n == DAXMOUNTS_MAX * 2) {
			ret = -E2BIG;
			goto out;
		}
		s->ro = has_flag(opts, "ro") || has_flag(super, "ro");
		s->dmabuf = has_flag(super, "source=dmabuf");
		s->phys = s->size = 0;
		option_u64(super, "size", &s->size);
		if (option_u64(super, "phys", &s->phys) && !s->dmabuf)
			s->size = 0;
		name = option_value(super, "name", &name_len);
		snprintf(s->name, sizeof(s->name), "%.*s", (int)name_len, name ? name : "");
		seen[n++] = cur;
	}
	find_in_heap(seen, n, heap ? heap : &none);
	for (i = 0; i < n; i++) {
		bool known = seen[i].size && (seen[i].phys || !seen[i].dmabuf);
		struct daxmounts *to = known ? out : unaddressed;

		if (!to || (known && has_region(out, seen[i].phys)))
			continue;
		if (to->count == DAXMOUNTS_MAX) {
			ret = -E2BIG;
			goto out;
		}
		describe(&seen[i], &to->m[to->count++]);
	}
out:
	free(seen);
	return ret;
}

int daxmounts_read(const char *mountinfo_path, const char *iomem_path,
		   struct daxmounts *out, struct daxmounts *unaddressed)
{
	struct rangelist heap = RANGELIST_INIT;
	char *mountinfo;
	int ret;

	ret = file_read_string(mountinfo_path, &mountinfo);
	if (ret)
		return ret;
	/* Without the buffers, a mount from one is reported as any whose region is unknown */
	if (iomem_path && iomem_named(iomem_path, DAXMOUNTS_HEAP_RESOURCE, &heap))
		rangelist_free(&heap);
	ret = daxmounts_collect(mountinfo, &heap, out, unaddressed);
	rangelist_free(&heap);
	free(mountinfo);
	return ret;
}

/* A word is split from the next at a blank and its fields at a colon. */
int daxmounts_word(const struct daxmount *m, char *buf, size_t len)
{
	int n;

	if (strpbrk(m->target, "\\:\""))
		return -EINVAL;
	n = snprintf(buf, len, WORD "%s:%s", m->target, m->options);
	return n >= (int)len ? -ENOSPC : 0;
}

bool daxmounts_is_word(const char *word)
{
	return !strncmp(word, WORD, strlen(WORD));
}

static int parse_word(const char *word, struct daxmount *m)
{
	memset(m, 0, sizeof(*m));
	if (!daxmounts_is_word(word) ||
	    sscanf(word + strlen(WORD), "%511[^:]:%599s", m->target, m->options) != 2 ||
	    m->target[0] != '/' || option_u64(m->options, "phys", &m->phys) ||
	    option_u64(m->options, "size", &m->size) || !m->size || m->phys + m->size < m->phys)
		return -EINVAL;
	return 0;
}

int daxmounts_from_cmdline(const char *cmdline, struct daxmounts *out)
{
	struct cmdline line;
	size_t i;
	int ret;

	memset(out, 0, sizeof(*out));
	ret = cmdline_split(cmdline, &line);
	for (i = 0; !ret && i < line.count; i++) {
		struct daxmount m;

		if (parse_word(line.words[i], &m))
			continue;
		if (out->count == DAXMOUNTS_MAX)
			ret = -E2BIG;
		else
			out->m[out->count++] = m;
	}
	cmdline_free(&line);
	return ret;
}

int daxmounts_regions(const struct daxmounts *d, struct rangeset *out)
{
	size_t i;
	int ret = 0;

	for (i = 0; i < d->count && !ret; i++)
		ret = rangeset_add(out, d->m[i].phys, d->m[i].size);
	return ret;
}
