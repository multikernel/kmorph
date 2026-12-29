#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "kmorph/file.h"
#include "kmorph/log.h"
#include "kmorph/netsnap.h"
#include "kmorph/stlink.h"
#include "standby.h"
#include "standby_link.h"

static int sys_mount(const char *src, const char *target, const char *type,
		     unsigned long flags, const char *data)
{
	return mount(src, target, type, flags, data) < 0 ? -errno : 0;
}

static int sys_mkdir(const char *path)
{
	if (mkdir(path, 0755) < 0 && errno != EEXIST)
		return -errno;
	return 0;
}

static int sys_copy(const char *from, const char *to)
{
	void *buf;
	size_t len;
	int ret;

	ret = file_read(from, &buf, &len);
	if (ret)
		return ret;
	ret = file_write(to, buf, len);
	free(buf);
	return ret;
}

static int sys_write(const char *path, const char *text)
{
	return file_write(path, text, strlen(text));
}

static int sys_fork(void)
{
	pid_t pid = fork();

	return pid < 0 ? -errno : pid;
}

static int sys_exec(const char *path)
{
	char *argv[] = { (char *)path, NULL };

	execv(path, argv);
	return -errno;
}

static int sys_link_up(void)
{
	struct netsnap *s = calloc(1, sizeof(*s));
	struct stlink l;
	char *text = NULL;
	int ret = standby_link_load(STANDBY_LINK, &l);

	if (!ret && !s)
		ret = -ENOMEM;
	if (!ret)
		ret = file_read_string(STANDBY_NETWORK, &text);
	if (!ret)
		ret = netsnap_parse(text, s);
	if (!ret)
		ret = standby_link_up(&standby_link_default_env, &l, s);
	free(text);
	free(s);
	return ret;
}

static void sys_idle(void)
{
	for (;;)
		if (wait(NULL) < 0 && errno == ECHILD)
			pause();
}

const struct standby_env standby_default_env = {
	"/proc/self/mountinfo", sys_mount, sys_mkdir, sys_copy, sys_write, sys_fork, sys_exec,
	sys_link_up, sys_idle,
};

/*
 * pivot_root needs a mount below the one it replaces. Older kernels have
 * none below the initramfs, which mountinfo shows as its own parent.
 */
static int check_pivot(const struct standby_env *env)
{
	char *text, *line, *save;
	int ret = file_read_string(env->mountinfo_path, &text);

	if (ret)
		return ret;
	ret = -ENOENT;
	for (line = strtok_r(text, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
		char target[8];
		int id, parent;

		if (sscanf(line, "%d %d %*s %*s %7s", &id, &parent, target) == 3 &&
		    !strcmp(target, "/")) {
			ret = id == parent ? -EOPNOTSUPP : 0;
			break;
		}
	}
	free(text);
	return ret;
}

/* Without a link standby services still bind the machine's addresses, to serve from the takeover. */
static void allow_nonlocal_bind(const struct standby_env *env)
{
	int ret = env->write("/proc/sys/net/ipv4/ip_nonlocal_bind", "1");

	if (ret)
		log_warn("standby: cannot allow binding foreign addresses: %s", strerror(-ret));
	env->write("/proc/sys/net/ipv6/ip_nonlocal_bind", "1");
}

int standby_enter(const struct standby_env *env, const char *config_path)
{
	int ret, pid;

	ret = check_pivot(env);
	if (ret) {
		log_err("standby: this kernel cannot leave the initramfs at the takeover: %s",
			strerror(-ret));
		return ret;
	}

	ret = env->mkdir(STANDBY_RUN);
	if (!ret)
		ret = env->mount("tmpfs", "/tmp", "tmpfs", MS_NOSUID | MS_NODEV, "mode=1777");
	if (ret) {
		log_err("standby: cannot make room for what the services write: %s",
			strerror(-ret));
		return ret;
	}

	ret = env->copy(config_path, STANDBY_CONFIG);
	if (ret) {
		log_err("standby: cannot copy %s: %s", config_path, strerror(-ret));
		return ret;
	}
	/* Only the predecessor's arm hands over a network identity; an image may carry none. */
	ret = env->copy(NETSNAP_PATH, STANDBY_NETWORK);
	if (ret && ret != -ENOENT)
		log_warn("standby: cannot copy %s: %s", NETSNAP_PATH, strerror(-ret));
	ret = env->copy(STLINK_PATH, STANDBY_LINK);
	if (ret && ret != -ENOENT)
		log_warn("standby: cannot copy %s: %s", STLINK_PATH, strerror(-ret));

	/* A write that would be lost at the takeover has to fail, not to succeed in memory */
	ret = env->mount(NULL, "/", NULL, MS_REMOUNT | MS_BIND | MS_RDONLY, NULL);
	if (ret) {
		log_err("standby: cannot make the root read-only: %s", strerror(-ret));
		return ret;
	}

	if (env->link_up())
		allow_nonlocal_bind(env);

	/* kmorphd goes on probing in the child while the image's init starts its services */
	pid = env->fork();
	if (pid < 0) {
		log_err("standby: cannot fork: %s; kmorphd stays init, without the standby services",
			strerror(-pid));
		return 1;
	}
	if (!pid)
		return 0;
	log_info("standby: running %s from the standby image", STANDBY_INIT);
	ret = env->exec(STANDBY_INIT);
	log_err("standby: cannot execute %s: %s; kmorphd goes on without the standby services",
		STANDBY_INIT, strerror(-ret));
	env->idle();
	return ret;
}

static bool is_listed(const char *list, const char *unit)
{
	size_t len = strlen(unit);
	const char *at;

	for (at = list; (at = strstr(at, unit)); at++)
		if ((at == list || at[-1] == ',') && (at[len] == ',' || !at[len]))
			return true;
	return false;
}

void standby_failed_units(const char *path, char *buf, size_t len)
{
	char *text, *unit, *save;
	size_t used = 0;

	*buf = '\0';
	if (file_read_string(path, &text))
		return;
	for (unit = strtok_r(text, "\n", &save); unit; unit = strtok_r(NULL, "\n", &save)) {
		if (is_listed(buf, unit) || used + strlen(unit) + 2 > len)
			continue;
		used += snprintf(buf + used, len - used, "%s%s", used ? "," : "", unit);
	}
	free(text);
}
