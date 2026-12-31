#ifndef KMORPH_ARM_H
#define KMORPH_ARM_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "kmorph/config.h"
#include "kmorph/daxmounts.h"
#include "kmorph/dt.h"
#include "kmorph/mkfs.h"
#include "kmorph/request.h"
#include "link.h"

/* The syscalls and paths arming needs, injectable for tests. */
struct arm_hooks {
	/* 0 when this kernel can answer the successor's probes, or -errno. */
	int (*check_transport)(void);
	int (*open_kernel)(const char *path);
	/* Returns the instance's descriptor, which start takes. */
	int (*kexec_load)(int kernel_fd, int initrd_fd, const char *cmdline, int mk_id);
	int (*start)(int fd);
	int (*halt)(int mk_id);
	int (*unload)(int mk_id);
	const char *pci_root;		/* /sys/bus/pci/devices */
	const char *block_size_path;	/* memory block size, hex */
	const char *madt_path;		/* ACPI MADT, for the machine CPU list */
	const char *iort_path;		/* ACPI IORT, for the SMMUs and ITSes */
	const char *ivrs_path;		/* ACPI IVRS, only on machines with AMD IOMMUs */
	const char *fdt_path;		/* the tree this kernel booted from, for them without ACPI */
	const char *iomem_path;		/* /proc/iomem, for the machine RAM map */
	const char *vmcoreinfo_path;	/* /sys/kernel/vmcoreinfo */
	const char *cpu_root;		/* /sys/devices/system/cpu, for crash_notes */
	const char *kcore_path;		/* /proc/kcore, for the direct-map base */
	/* The image to load when initrd is unset; the caller frees it. */
	int (*load_image)(const char *kernel, void **image, size_t *len);
	const char *class_root;		/* /sys/class, to resolve device names */
	const char *cmdline_path;	/* /proc/cmdline, for the earlycon this kernel booted with */
	const char *boot_params_path;	/* only x86 kernels have it */
	const char *usb_root;		/* /sys/bus/usb/devices, for usbN names */
	const char *own_host_tree;	/* the host tree this kernel booted with, if a spawn */
	const char *dt_cpus;		/* the firmware tree's /cpus, without ACPI */
	const char *pool_claim_path;	/* memory kmorphd kept for the pool, if this kernel took over */
	const char *dump_pending_path;	/* there while the predecessor's memory waits for kmorph dump */
	/* The network identity of the NICs but those in skip, as text; NULL: none is handed over. */
	int (*net_snapshot)(const struct strlist *skip, char **text);
	const char *mountinfo_path;	/* the mount table, for the DAXFS to keep; NULL: none is kept */
	int (*daemon_status)(unsigned int cid, struct status_reply *reply);
	uint64_t (*now_ms)(void);
	void (*nap)(unsigned int ms);
	const struct link_env *link;	/* for the standby link; NULL: standby services stay offline */
};

extern const struct arm_hooks arm_default_hooks;

/* Pool devices the config names but the pool lacks; returns how many were added. */
int arm_pool_add_devices(const struct kmorph_config *cfg, const struct mkfs *fs,
			 const struct pool_view *pool);

/* An initramfs unpacks into the successor's RAM; three times its size is the floor. */
bool arm_memory_fits(uint64_t memory, size_t image_len);

int arm_run(const struct kmorph_config *cfg, const char *name, const struct mkfs *fs,
	    const struct arm_hooks *h);
int disarm_run(const char *name, const struct mkfs *fs, const struct arm_hooks *h);

#endif
