#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include <lz4.h>
#include <lzma.h>
#include <zlib.h>
#include <zstd.h>

#include "kmorph/log.h"
#include "decompress.h"

#define SIZE_LEN	4
#define LZ4_MAGIC	"\x02\x21\x4c\x18"

static uint32_t le32(const uint8_t *p)
{
	return p[0] | (p[1] << 8) | (p[2] << 16) | ((uint32_t)p[3] << 24);
}

static int gunzip(const uint8_t *src, size_t len, uint8_t *dst, size_t size)
{
	z_stream s = {
		.next_in = (uint8_t *)src,
		.avail_in = len,
		.next_out = dst,
		.avail_out = size,
	};
	int ret;

	/* 16 selects the gzip header */
	if (inflateInit2(&s, 16 + MAX_WBITS) != Z_OK)
		return -ENOMEM;
	ret = inflate(&s, Z_FINISH);
	inflateEnd(&s);
	if (ret == Z_MEM_ERROR)
		return -ENOMEM;
	return ret == Z_STREAM_END && s.total_out == size ? 0 : -EBADMSG;
}

static int unzstd(const uint8_t *src, size_t len, uint8_t *dst, size_t size)
{
	return ZSTD_decompress(dst, size, src, len) == size ? 0 : -EBADMSG;
}

/* Both .xz and the older .lzma */
static int unxz(const uint8_t *src, size_t len, uint8_t *dst, size_t size)
{
	lzma_stream s = LZMA_STREAM_INIT;
	uint8_t spare;
	lzma_ret ret;

	if (lzma_auto_decoder(&s, UINT64_MAX, 0) != LZMA_OK)
		return -ENOMEM;
	s.next_in = src;
	s.avail_in = len;
	s.next_out = dst;
	s.avail_out = size;
	ret = lzma_code(&s, LZMA_FINISH);
	if (ret == LZMA_OK && !s.avail_out) {
		/* The end marker of .lzma is read only while there is room for more */
		s.next_out = &spare;
		s.avail_out = 1;
		ret = lzma_code(&s, LZMA_FINISH);
	}
	lzma_end(&s);
	if (ret == LZMA_MEM_ERROR)
		return -ENOMEM;
	return ret == LZMA_STREAM_END && s.total_out == size ? 0 : -EBADMSG;
}

/* The kernel uses the legacy format, which liblz4 has no function for: blocks after their size. */
static int unlz4(const uint8_t *src, size_t len, uint8_t *dst, size_t size)
{
	size_t done = 0;

	src += strlen(LZ4_MAGIC);
	len -= strlen(LZ4_MAGIC);
	while (len) {
		size_t room = size - done;
		uint32_t block;
		int n;

		if (len < 4)
			return -EBADMSG;
		block = le32(src);
		src += 4;
		len -= 4;
		if (block > len || block > INT_MAX)
			return -EBADMSG;
		n = LZ4_decompress_safe((const char *)src, (char *)dst + done, block,
					room < INT_MAX ? room : INT_MAX);
		if (n < 0)
			return -EBADMSG;
		done += n;
		src += block;
		len -= block;
	}
	return done == size ? 0 : -EBADMSG;
}

static const struct format {
	const char *name;
	const char *magic;
	size_t magic_len;
	bool holds_size;
	int (*run)(const uint8_t *src, size_t len, uint8_t *dst, size_t size);
} formats[] = {
	{ "gzip", "\x1f\x8b", 2, true, gunzip },
	{ "zstd", "\x28\xb5\x2f\xfd", 4, false, unzstd },
	{ "xz", "\xfd" "7zXZ\x00", 6, false, unxz },
	{ "lzma", "\x5d\x00", 2, false, unxz },
	{ "lz4", LZ4_MAGIC, 4, false, unlz4 },
};

static const struct format *find_format(const void *payload, size_t len)
{
	size_t i;

	for (i = 0; i < sizeof(formats) / sizeof(*formats); i++)
		if (len >= formats[i].magic_len + SIZE_LEN &&
		    !memcmp(payload, formats[i].magic, formats[i].magic_len))
			return &formats[i];
	return NULL;
}

int decompress_payload(const void *payload, size_t len, int out_fd)
{
	const struct format *f = find_format(payload, len);
	uint32_t size;
	void *out;
	int ret;

	if (!f)
		return -ENOTSUP;
	/*
	 * Every payload ends in its uncompressed size: gzip has it in its
	 * trailer, and the kernel build appends it to the other formats,
	 * which do not expect it.
	 */
	size = le32((const uint8_t *)payload + len - SIZE_LEN);
	if (!f->holds_size)
		len -= SIZE_LEN;
	if (!size) {
		ret = -EBADMSG;
		goto out;
	}
	if (ftruncate(out_fd, size) < 0)
		return -errno;
	out = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, out_fd, 0);
	if (out == MAP_FAILED)
		return -errno;
	ret = f->run(payload, len, out, size);
	munmap(out, size);
out:
	if (ret == -EBADMSG)
		log_err("the %s data in the kernel image is corrupt", f->name);
	return ret;
}
