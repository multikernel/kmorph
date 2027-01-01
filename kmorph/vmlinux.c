#include <ctype.h>
#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include "kmorph/file.h"
#include "kmorph/vmlinux.h"
#include "decompress.h"

/* x86 boot protocol header fields (Documentation/arch/x86/boot.rst) */
#define BZ_SETUP_SECTS		0x1f1
#define BZ_HEADER_MAGIC		0x202
#define BZ_VERSION		0x206
#define BZ_KERNEL_VERSION	0x20e
#define BZ_PAYLOAD_OFFSET	0x248
#define BZ_PAYLOAD_LENGTH	0x24c
#define BZ_HEADER_END		0x250
#define BZ_MIN_VERSION		0x0208

static uint16_t le16(const unsigned char *p)
{
	return p[0] | (p[1] << 8);
}

static uint32_t le32(const unsigned char *p)
{
	return le16(p) | ((uint32_t)le16(p + 2) << 16);
}

bool vmlinux_is_bzimage(const void *image, size_t len)
{
	const unsigned char *p = image;

	return len >= BZ_HEADER_END && !memcmp(p + BZ_HEADER_MAGIC, "HdrS", 4);
}

int vmlinux_locate_payload(const void *image, size_t len, size_t *offset, size_t *payload_len)
{
	const unsigned char *p = image;
	size_t setup_sects, start;

	if (!vmlinux_is_bzimage(image, len) || le16(p + BZ_VERSION) < BZ_MIN_VERSION)
		return -EINVAL;

	setup_sects = p[BZ_SETUP_SECTS] ? p[BZ_SETUP_SECTS] : 4;
	start = (setup_sects + 1) * 512 + le32(p + BZ_PAYLOAD_OFFSET);
	*payload_len = le32(p + BZ_PAYLOAD_LENGTH);
	if (start > len || *payload_len > len - start)
		return -EINVAL;
	*offset = start;
	return 0;
}

/* arm64 boot header (Documentation/arch/arm64/booting.rst) */
#define ARM64_IMAGE_MAGIC_OFFSET	0x38

bool vmlinux_is_arm64_image(const void *image, size_t len)
{
	const unsigned char *p = image;

	return len >= ARM64_IMAGE_MAGIC_OFFSET + 4 &&
	       !memcmp(p + ARM64_IMAGE_MAGIC_OFFSET, "ARM\x64", 4);
}

/*
 * A relocatable kernel appends its relocation table after the ELF image;
 * the loader wants the image alone.
 */
size_t vmlinux_elf_size(const void *elf, size_t len)
{
	const Elf64_Ehdr *eh = elf;
	size_t end, i;

	if (len < sizeof(*eh) || memcmp(eh->e_ident, ELFMAG, SELFMAG) ||
	    eh->e_ident[EI_CLASS] != ELFCLASS64)
		return 0;

	end = sizeof(*eh);
	if (eh->e_phoff + (size_t)eh->e_phentsize * eh->e_phnum > end)
		end = eh->e_phoff + (size_t)eh->e_phentsize * eh->e_phnum;
	if (eh->e_shoff + (size_t)eh->e_shentsize * eh->e_shnum > end)
		end = eh->e_shoff + (size_t)eh->e_shentsize * eh->e_shnum;
	for (i = 0; i < eh->e_phnum; i++) {
		const Elf64_Phdr *ph;

		if (eh->e_phoff + (i + 1) * sizeof(*ph) > len)
			return 0;
		ph = (const Elf64_Phdr *)((const char *)elf + eh->e_phoff + i * eh->e_phentsize);
		if (ph->p_offset + ph->p_filesz > end)
			end = ph->p_offset + ph->p_filesz;
	}
	return end;
}

static int trim_to_elf(int fd)
{
	unsigned char head[64 * 1024];
	off_t total = lseek(fd, 0, SEEK_END);
	ssize_t n = pread(fd, head, sizeof(head), 0);
	size_t elf_len;

	if (total <= 0 || n <= 0)
		return -EINVAL;
	elf_len = vmlinux_elf_size(head, n);
	if (!elf_len || (off_t)elf_len > total)
		return -EINVAL;
	if ((off_t)elf_len < total && ftruncate(fd, elf_len) < 0)
		return -errno;
	lseek(fd, 0, SEEK_SET);
	return 0;
}

static int extract_vmlinux(const unsigned char *image, size_t len)
{
	size_t off, plen;
	int fd, ret;

	ret = vmlinux_locate_payload(image, len, &off, &plen);
	if (ret)
		return ret;
	fd = memfd_create("kmorph-vmlinux", MFD_CLOEXEC);
	if (fd < 0)
		return -errno;
	ret = decompress_payload(image + off, plen, fd);
	if (!ret)
		ret = trim_to_elf(fd);
	if (ret) {
		close(fd);
		return ret;
	}
	return fd;
}

static const char *bzimage_version(const char *image, size_t len)
{
	size_t off = le16((const unsigned char *)image + BZ_KERNEL_VERSION);

	/* The field is relative to the end of the boot sector, 0 when unset */
	return off && off + 0x200 < len ? image + off + 0x200 : NULL;
}

static const char *banner_version(const char *image, size_t len)
{
	static const char banner[] = "Linux version ";
	const char *p = image, *end = image + len;

	while ((p = memmem(p, end - p, banner, sizeof(banner) - 1))) {
		p += sizeof(banner) - 1;
		if (isdigit((unsigned char)*p))
			return p;
	}
	return NULL;
}

int vmlinux_version(const char *path, char **version)
{
	const char *v = NULL;
	void *image;
	size_t len;
	int ret;

	/* The buffer ends in a NUL, and so does a string cut off by the end of the file */
	ret = file_read(path, &image, &len);
	if (ret)
		return ret;
	if (vmlinux_is_bzimage(image, len))
		v = bzimage_version(image, len);
	else if (vmlinux_elf_size(image, len) || vmlinux_is_arm64_image(image, len))
		v = banner_version(image, len);
	if (!v || !isdigit((unsigned char)*v)) {
		ret = -EINVAL;
	} else {
		*version = strndup(v, strcspn(v, "\n"));
		if (!*version)
			ret = -ENOMEM;
	}
	free(image);
	return ret;
}

int vmlinux_open(const char *path)
{
	void *image;
	size_t len;
	int ret, fd;

	ret = file_read(path, &image, &len);
	if (ret)
		return ret;

	if (vmlinux_is_bzimage(image, len))
		fd = extract_vmlinux(image, len);
	else if (vmlinux_elf_size(image, len) || vmlinux_is_arm64_image(image, len))
		fd = open(path, O_RDONLY | O_CLOEXEC);
	else
		fd = -EINVAL;
	if (fd == -1)
		fd = -errno;

	free(image);
	return fd;
}
