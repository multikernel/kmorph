#ifndef KMORPH_DECOMPRESS_H
#define KMORPH_DECOMPRESS_H

#include <stddef.h>

/*
 * Writes the kernel in the compressed payload of a bzImage to out_fd, an
 * empty file. Returns 0, -ENOTSUP for a format it does not know,
 * -EBADMSG for corrupt data, or another -errno.
 */
int decompress_payload(const void *payload, size_t len, int out_fd);

#endif
