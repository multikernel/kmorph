#include <stdlib.h>
#include <unistd.h>

#include "test.h"
#include "kmorph/file.h"
#include "kmorph/vmlinux.h"

static char dir[] = "/tmp/kmorph-test-vmlinux-XXXXXX";

/* A minimal ELF64 with one program header and 16 bytes of payload,
 * followed by 8 bytes of trailing junk the loader should not see. */
static size_t fake_elf(unsigned char *buf)
{
	memset(buf, 0, 128);
	memcpy(buf, "\x7f" "ELF\x02\x01\x01", 7);
	*(uint64_t *)(buf + 32) = 64;	/* e_phoff */
	*(uint16_t *)(buf + 54) = 56;	/* e_phentsize */
	*(uint16_t *)(buf + 56) = 1;	/* e_phnum */
	*(uint64_t *)(buf + 64 + 8) = 120;	/* p_offset */
	*(uint64_t *)(buf + 64 + 32) = 16;	/* p_filesz */
	memset(buf + 120, 0xaa, 16);
	memset(buf + 136, 0xbb, 8);
	return 144;
}

static void elf_size_stops_at_last_segment(void)
{
	unsigned char elf[160];
	size_t len = fake_elf(elf);

	CHECK_EQ(vmlinux_elf_size(elf, len), 136);
	CHECK_EQ(vmlinux_elf_size("junk", 4), 0);
}

static size_t fake_bzimage(unsigned char *buf, const void *payload, size_t plen)
{
	size_t setup_sects = 4, header = (setup_sects + 1) * 512;

	memset(buf, 0, header);
	buf[0x1f1] = setup_sects;
	memcpy(buf + 0x202, "HdrS", 4);
	*(uint16_t *)(buf + 0x206) = 0x020f;
	*(uint32_t *)(buf + 0x248) = 0;	/* payload_offset */
	*(uint32_t *)(buf + 0x24c) = plen;
	memcpy(buf + header, payload, plen);
	return header + plen;
}

static void bzimage_payload_is_located_by_header_fields(void)
{
	unsigned char img[4096];
	size_t len = fake_bzimage(img, "\x1f\x8b" "gzipdata", 10);
	size_t off, plen;

	CHECK(vmlinux_is_bzimage(img, len));
	CHECK(!vmlinux_is_bzimage("\x7f" "ELF", 4));
	CHECK_EQ(vmlinux_locate_payload(img, len, &off, &plen), 0);
	CHECK_EQ(off, 5 * 512);
	CHECK_EQ(plen, 10);
	CHECK(vmlinux_locate_payload(img, len - 1, &off, &plen) < 0);
}

static void open_returns_elf_files_as_they_are(void)
{
	unsigned char elf[160], back[160];
	size_t len = fake_elf(elf);
	char path[256];
	int fd;

	snprintf(path, sizeof(path), "%s/vmlinux", dir);
	CHECK_EQ(file_write(path, elf, len), 0);
	fd = vmlinux_open(path);
	CHECK(fd >= 0);
	CHECK_EQ(read(fd, back, sizeof(back)), (ssize_t)len);
	CHECK(memcmp(back, elf, len) == 0);
	close(fd);
}

static void open_extracts_gzipped_bzimage_into_memfd(void)
{
	unsigned char elf[160], img[4096], back[256];
	size_t elf_len = fake_elf(elf), gz_len, img_len;
	char path[256], cmd[512];
	void *gz;
	int fd;

	snprintf(path, sizeof(path), "%s/payload", dir);
	CHECK_EQ(file_write(path, elf, elf_len), 0);
	snprintf(cmd, sizeof(cmd), "gzip -kf %s", path);
	CHECK_EQ(system(cmd), 0);
	snprintf(path, sizeof(path), "%s/payload.gz", dir);
	CHECK_EQ(file_read(path, &gz, &gz_len), 0);

	img_len = fake_bzimage(img, gz, gz_len);
	free(gz);
	snprintf(path, sizeof(path), "%s/vmlinuz", dir);
	CHECK_EQ(file_write(path, img, img_len), 0);

	fd = vmlinux_open(path);
	CHECK(fd >= 0);
	CHECK_EQ(read(fd, back, sizeof(back)), 136);
	CHECK(memcmp(back, elf, 136) == 0);
	close(fd);
}

/*
 * As the kernel build does it: every format but gzip gets the uncompressed
 * size appended. Large enough for more than one block of lz4.
 */
static void every_format_of_a_bzimage_is_extracted(void)
{
	static const char *const tools[] = {
		"gzip", "zstd", "xz --check=crc32 --x86 --lzma2=dict=32MiB",
		"xz --format=lzma", "lz4 -l",
	};
	size_t payload_off = 9 << 20, elf_len = payload_off + 16;
	unsigned char *elf = calloc(1, elf_len + 8), *back = malloc(elf_len);
	uint32_t size = elf_len + 8;
	char path[256], packed[256], cmd[1024];
	size_t i;

	fake_elf(elf);
	*(uint64_t *)(elf + 64 + 8) = payload_off;	/* p_offset */
	memset(elf + payload_off, 0xaa, 16);
	snprintf(path, sizeof(path), "%s/sized", dir);
	snprintf(packed, sizeof(packed), "%s/sized.packed", dir);
	for (i = 0; i < sizeof(tools) / sizeof(*tools); i++) {
		size_t len, img_len;
		unsigned char *img, *data;
		int fd;

		snprintf(cmd, sizeof(cmd), "%s --version >/dev/null 2>&1", tools[i]);
		if (system(cmd)) {
			printf("    skipped: no %s\n", tools[i]);
			continue;
		}
		CHECK_EQ(file_write(path, elf, size), 0);
		snprintf(cmd, sizeof(cmd), "%s -c < %s > %s", tools[i], path, packed);
		CHECK_EQ(system(cmd), 0);
		CHECK_EQ(file_read(packed, (void **)&data, &len), 0);
		img = malloc(5 * 512 + len + sizeof(size));
		img_len = fake_bzimage(img, data, len);
		free(data);
		if (i) {
			memcpy(img + img_len, &size, sizeof(size));
			img_len += sizeof(size);
			*(uint32_t *)(img + 0x24c) = len + sizeof(size);
		}

		CHECK_EQ(file_write(path, img, img_len), 0);
		fd = vmlinux_open(path);
		CHECK(fd >= 0);
		CHECK_EQ(lseek(fd, 0, SEEK_END), elf_len);
		CHECK_EQ(pread(fd, back, elf_len, 0), elf_len);
		CHECK(memcmp(back, elf, elf_len) == 0);
		close(fd);

		/* Cut short, with the size still in place */
		memmove(img + img_len - 24, img + img_len - 4, 4);
		*(uint32_t *)(img + 0x24c) -= 20;
		CHECK_EQ(file_write(path, img, img_len - 20), 0);
		CHECK_EQ(vmlinux_open(path), -EBADMSG);
		free(img);
	}
	free(back);
	free(elf);
}

static void open_refuses_an_unknown_compression(void)
{
	unsigned char img[4096];
	size_t len = fake_bzimage(img, "\x89LZO compressed", 15);
	char path[256];

	snprintf(path, sizeof(path), "%s/lzo", dir);
	CHECK_EQ(file_write(path, img, len), 0);
	CHECK_EQ(vmlinux_open(path), -ENOTSUP);
}

/* Real kernels are far larger than the head the trimmer inspects. */
static void open_keeps_an_elf_larger_than_the_inspected_head(void)
{
	size_t payload_off = 200 * 1024, elf_len = payload_off + 16;
	unsigned char *elf = calloc(1, elf_len + 8);
	char path[256], cmd[512];
	void *gz, *img;
	size_t gz_len, img_len;
	int fd;

	fake_elf(elf);
	*(uint64_t *)(elf + 64 + 8) = payload_off;	/* p_offset */
	memset(elf + payload_off, 0xaa, 16);
	memset(elf + elf_len, 0xbb, 8);

	snprintf(path, sizeof(path), "%s/bigpayload", dir);
	CHECK_EQ(file_write(path, elf, elf_len + 8), 0);
	snprintf(cmd, sizeof(cmd), "gzip -kf %s", path);
	CHECK_EQ(system(cmd), 0);
	snprintf(path, sizeof(path), "%s/bigpayload.gz", dir);
	CHECK_EQ(file_read(path, &gz, &gz_len), 0);

	img = malloc(5 * 512 + gz_len);
	img_len = fake_bzimage(img, gz, gz_len);
	free(gz);
	snprintf(path, sizeof(path), "%s/bigvmlinuz", dir);
	CHECK_EQ(file_write(path, img, img_len), 0);
	free(img);

	fd = vmlinux_open(path);
	CHECK(fd >= 0);
	CHECK_EQ(lseek(fd, 0, SEEK_END), (off_t)elf_len);
	close(fd);
	free(elf);
}

static void open_returns_arm64_images_as_they_are(void)
{
	unsigned char img[128] = { 0 };
	char path[256];
	int fd;

	memcpy(img + 0x38, "ARM\x64", 4);
	CHECK(vmlinux_is_arm64_image(img, sizeof(img)));
	CHECK(!vmlinux_is_arm64_image(img, 0x3b));
	snprintf(path, sizeof(path), "%s/Image", dir);
	CHECK_EQ(file_write(path, img, sizeof(img)), 0);
	fd = vmlinux_open(path);
	CHECK(fd >= 0);
	CHECK_EQ(lseek(fd, 0, SEEK_END), (off_t)sizeof(img));
	close(fd);
}

static int version_of(const void *image, size_t len, char **version)
{
	char path[256];

	snprintf(path, sizeof(path), "%s/versioned", dir);
	CHECK_EQ(file_write(path, image, len), 0);
	return vmlinux_version(path, version);
}

static void version_of_a_bzimage_comes_from_its_header(void)
{
	static const char v[] = "7.0.0-mk7+ (me@host) #3 SMP Tue Dec 29";
	unsigned char img[4096];
	size_t len = fake_bzimage(img, "\x1f\x8b" "gzipdata", 10);
	char *version;

	CHECK(version_of(img, len, &version) < 0);
	memcpy(img + 0x400, v, sizeof(v));
	*(uint16_t *)(img + 0x20e) = 0x200;
	CHECK_EQ(version_of(img, len, &version), 0);
	CHECK_STREQ(version, v);
	free(version);
	*(uint16_t *)(img + 0x20e) = 0xf000;
	CHECK(version_of(img, len, &version) < 0);
}

static void version_of_other_images_comes_from_their_banner(void)
{
	static const char text[] = "Linux version %s\0Linux version 6.1.0 (me@host) #1\n";
	unsigned char elf[256], img[256] = { 0 };
	size_t len = fake_elf(elf);
	char *version;

	CHECK(version_of(elf, len, &version) < 0);
	memcpy(elf + len, text, sizeof(text));
	CHECK_EQ(version_of(elf, len + sizeof(text), &version), 0);
	CHECK_STREQ(version, "6.1.0 (me@host) #1");
	free(version);

	memcpy(img + 0x38, "ARM\x64", 4);
	memcpy(img + 0x40, text, sizeof(text));
	CHECK_EQ(version_of(img, sizeof(img), &version), 0);
	CHECK_STREQ(version, "6.1.0 (me@host) #1");
	free(version);
	CHECK(version_of(text, sizeof(text), &version) < 0);
}

static void open_rejects_missing_or_bogus_images(void)
{
	char path[256];

	CHECK(vmlinux_open("/nonexistent/vmlinuz") < 0);
	snprintf(path, sizeof(path), "%s/bogus", dir);
	CHECK_EQ(file_write(path, "not a kernel", 12), 0);
	CHECK(vmlinux_open(path) < 0);
}

TEST_MAIN({
	if (!mkdtemp(dir)) {
		perror("mkdtemp");
		return 1;
	}
	RUN(elf_size_stops_at_last_segment);
	RUN(bzimage_payload_is_located_by_header_fields);
	RUN(open_returns_elf_files_as_they_are);
	RUN(open_extracts_gzipped_bzimage_into_memfd);
	RUN(every_format_of_a_bzimage_is_extracted);
	RUN(open_refuses_an_unknown_compression);
	RUN(open_keeps_an_elf_larger_than_the_inspected_head);
	RUN(open_returns_arm64_images_as_they_are);
	RUN(version_of_a_bzimage_comes_from_its_header);
	RUN(version_of_other_images_comes_from_their_banner);
	RUN(open_rejects_missing_or_bogus_images);
})
