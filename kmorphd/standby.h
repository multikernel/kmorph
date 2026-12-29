#ifndef KMORPHD_STANDBY_H
#define KMORPHD_STANDBY_H

#include <stddef.h>

/*
 * A standby image is a root filesystem the successor runs from its
 * initramfs before the takeover, so that chosen services are already up
 * when it happens.
 */
#define STANDBY_MARK	"/standby-root"
#define STANDBY_RUN	"/run/kmorph"
#define STANDBY_INIT	"/sbin/init"
#define STANDBY_CONFIG	STANDBY_RUN "/kmorph.conf"
#define STANDBY_NETWORK	STANDBY_RUN "/network"
/* A line for each standby unit that failed, written by kmorph-standby-failed@.service */
#define STANDBY_FAILED	STANDBY_RUN "/standby-failed"

struct standby_env {
	const char *mountinfo_path;
	int (*mount)(const char *src, const char *target, const char *type,
		     unsigned long flags, const char *data);
	int (*mkdir)(const char *path);
	int (*copy)(const char *from, const char *to);
	int (*write)(const char *path, const char *text);
	int (*fork)(void);
	int (*exec)(const char *path);
	/* 0 when the standby services share the predecessor's addresses */
	int (*link_up)(void);
	/* Never returns but in tests: what PID 1 does when its init cannot run */
	void (*idle)(void);
};

extern const struct standby_env standby_default_env;

/*
 * Makes the initramfs read-only but for /run and /tmp, and forks: PID 1
 * executes the image's init, the child returns 0 to go on as kmorphd,
 * reading STANDBY_CONFIG. 1 when the fork failed and the caller stays
 * init in the image; -errno when the image cannot serve as the root,
 * -EOPNOTSUPP when this kernel could not pivot away from it.
 */
int standby_enter(const struct standby_env *env, const char *config_path);

/* The units path lists, each once and separated by commas; "" when there are none. */
void standby_failed_units(const char *path, char *buf, size_t len);

#endif
