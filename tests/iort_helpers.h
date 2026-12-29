#ifndef IORT_HELPERS_H
#define IORT_HELPERS_H

#include <stdint.h>
#include <string.h>

/* An IORT, DMAR, IVRS or MADT under construction */
struct acpi_table {
	unsigned char b[1024];
	size_t len;
};

static inline void acpi_put32(struct acpi_table *t, size_t off, uint32_t v)
{
	memcpy(t->b + off, &v, sizeof(v));
}

static inline void acpi_put64(struct acpi_table *t, size_t off, uint64_t v)
{
	memcpy(t->b + off, &v, sizeof(v));
}

static inline void acpi_begin(struct acpi_table *t, const char *sig, size_t header)
{
	memset(t, 0, sizeof(*t));
	memcpy(t->b, sig, 4);
	t->len = header;
	acpi_put32(t, 4, t->len);
}

static inline void madt_put_its(struct acpi_table *t, uint32_t id, uint64_t base)
{
	t->b[t->len] = 0x0f;
	t->b[t->len + 1] = 20;
	acpi_put32(t, t->len + 4, id);
	acpi_put64(t, t->len + 8, base);
	t->len += 20;
	acpi_put32(t, 4, t->len);
}

/* A block of the IVRS, which for an IVHD begins with its unit's address */
static inline void ivrs_block(struct acpi_table *t, uint8_t type, uint16_t size, uint64_t base)
{
	t->b[t->len] = type;
	memcpy(t->b + t->len + 2, &size, 2);
	acpi_put64(t, t->len + 8, base);
	t->len += size;
	acpi_put32(t, 4, t->len);
}

/* A unit of 4K << order; scopes are to follow */
static inline uint32_t dmar_unit(struct acpi_table *t, uint8_t flags, uint8_t order,
				 uint16_t segment, uint64_t base)
{
	uint32_t at = t->len;

	t->b[at + 2] = 16;
	t->b[at + 4] = flags;
	t->b[at + 5] = order;
	memcpy(t->b + at + 6, &segment, 2);
	acpi_put64(t, at + 8, base);
	t->len += 16;
	acpi_put32(t, 4, t->len);
	return at;
}

/* A scope of the last unit: n steps of device and function from the bus */
static inline void dmar_scope(struct acpi_table *t, uint32_t unit, uint8_t type, uint8_t bus,
			      const uint8_t *path, uint8_t n)
{
	t->b[t->len] = type;
	t->b[t->len + 1] = 6 + 2 * n;
	t->b[t->len + 5] = bus;
	memcpy(t->b + t->len + 6, path, 2 * n);
	t->len += 6 + 2 * n;
	t->b[unit + 2] += 6 + 2 * n;
	acpi_put32(t, 4, t->len);
}

static inline void iort_begin(struct acpi_table *t)
{
	acpi_begin(t, "IORT", 48);
	acpi_put32(t, 40, 48);
}

/* A node with size bytes ahead of its mappings, which are to follow */
static inline uint32_t iort_node(struct acpi_table *t, uint8_t type, uint16_t size)
{
	uint32_t at = t->len, count;

	t->b[at] = type;
	memcpy(t->b + at + 1, &size, 2);
	acpi_put32(t, at + 12, size);
	t->len += size;
	acpi_put32(t, 4, t->len);
	memcpy(&count, t->b + 36, 4);
	acpi_put32(t, 36, count + 1);
	return at;
}

/* A mapping of the last node; ids is the number of IDs minus one */
static inline void iort_map(struct acpi_table *t, uint32_t node, uint32_t in, uint32_t ids,
			    uint32_t out, uint32_t ref, uint32_t flags)
{
	uint32_t count;
	uint16_t len;

	acpi_put32(t, t->len, in);
	acpi_put32(t, t->len + 4, ids);
	acpi_put32(t, t->len + 8, out);
	acpi_put32(t, t->len + 12, ref);
	acpi_put32(t, t->len + 16, flags);
	t->len += 20;
	acpi_put32(t, 4, t->len);
	memcpy(&count, t->b + node + 8, 4);
	acpi_put32(t, node + 8, count + 1);
	memcpy(&len, t->b + node + 1, 2);
	len += 20;
	memcpy(t->b + node + 1, &len, 2);
}

static inline uint32_t iort_its_group(struct acpi_table *t, uint32_t id)
{
	uint32_t n = iort_node(t, 0, 24);

	acpi_put32(t, n + 16, 1);
	acpi_put32(t, n + 20, id);
	return n;
}

static inline uint32_t iort_smmu3(struct acpi_table *t, uint64_t base, uint32_t flags,
				  uint32_t model)
{
	uint32_t n = iort_node(t, 4, 68);

	acpi_put64(t, n + 16, base);
	acpi_put32(t, n + 24, flags);
	acpi_put32(t, n + 40, model);
	return n;
}

static inline uint32_t iort_pci_root(struct acpi_table *t, uint32_t segment)
{
	uint32_t n = iort_node(t, 2, 36);

	acpi_put32(t, n + 28, segment);
	return n;
}

#endif
