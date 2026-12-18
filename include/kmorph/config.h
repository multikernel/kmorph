#ifndef KMORPH_CONFIG_H
#define KMORPH_CONFIG_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#include "kmorph/parse.h"

#define KMORPH_CONFIG_PATH "/etc/kmorph/kmorph.conf"
#define KMORPH_INITRD_PATH "/var/lib/kmorph/successor.img"

struct kmorph_config {
	/* Successor to arm (predecessor side) */
	struct cpulist cpus;
	uint64_t memory;
	char *kernel;
	char *initrd;
	char *cmdline;		/* on top of this kernel's own command line */
	struct strlist cmdline_drop;	/* names left out of that copy; "*": copy nothing */
	struct strlist devices;	/* PCI ids handed to the successor */
	struct strlist modules;	/* kernel modules the image builders add; unused by kmorph itself */
	struct strlist standby;	/* units the successor runs before the takeover */
	struct strlist standby_files;	/* extra paths the standby image builder copies */
	struct strlist standby_interfaces;	/* whose addresses the standby services share */
	struct strlist daxfs;	/* mount points of the DAXFS to keep; empty or "all": each; "none" */
	bool network_root;	/* the image keeps dracut's networking for it; unused by kmorph itself */

	/* Detection (successor side) */
	uint64_t probe_interval_ms;
	unsigned int probe_timeouts;

	/* Takeover (successor side) */
	unsigned int fence_retries;
	char *dump;
	bool reset_devices;	/* reset each adopted device before its driver binds */

	/* Console the successor takes over: a serial line it is armed with */
	char *console;			/* e.g. ttyS0 */
	unsigned int console_baud;
	char *console_login;		/* program run on the line after the takeover; optional */
	char *text;			/* the parsed text, as arm forwards it to the successor */
};

int config_parse(const char *text, struct kmorph_config *c, char *err, size_t errlen);
int config_load(const char *path, struct kmorph_config *c, char *err, size_t errlen);
/* What the config sets key to, a list with spaces between its items; -ENOENT for an unknown key */
int config_print(const struct kmorph_config *c, const char *key, FILE *out);
void config_free(struct kmorph_config *c);

#endif
