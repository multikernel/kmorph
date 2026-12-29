#include <sys/mount.h>

#include <unistd.h>

#include "test.h"
#include "kmorph/file.h"
#include "standby.h"

static char trace[2048];
static const char *fail_at;
static int fail_err;
static int fork_result;

static int note(const char *fmt, const char *a, const char *b)
{
	char line[256];

	snprintf(line, sizeof(line), fmt, a, b);
	strncat(trace, line, sizeof(trace) - strlen(trace) - 1);
	if (fail_at && !strcmp(line, fail_at))
		return fail_err;
	return 0;
}

static int fake_mount(const char *src, const char *target, const char *type,
		      unsigned long flags, const char *data)
{
	(void)data;
	if (flags & MS_REMOUNT) {
		CHECK(flags & MS_BIND);
		CHECK(flags & MS_RDONLY);
		return note("read-only %s%s;", target, "");
	}
	CHECK_STREQ(src, type);
	CHECK(!(flags & MS_RDONLY));
	return note("mount %s %s;", type, target);
}

static int fake_mkdir(const char *path) { return note("mkdir %s%s;", path, ""); }
static int fake_copy(const char *from, const char *to) { return note("copy %s %s;", from, to); }
static int fake_write(const char *path, const char *text) { return note("write %s %s;", path, text); }
static int fake_fork(void) { note("fork%s%s;", "", ""); return fork_result; }
static int fake_exec(const char *path) { note("exec %s%s;", path, ""); return -ENOENT; }
static void fake_idle(void) { note("idle%s%s;", "", ""); }
static int link_result;
static int fake_link_up(void) { note("link_up%s%s;", "", ""); return link_result; }

static char mountinfo_path[] = "/tmp/kmorph-test-standby-mountinfo-XXXXXX";

static const struct standby_env env = {
	mountinfo_path, fake_mount, fake_mkdir, fake_copy, fake_write, fake_fork, fake_exec, fake_link_up,
	fake_idle,
};

static void put_mountinfo(const char *text)
{
	CHECK_EQ(file_write(mountinfo_path, text, strlen(text)), 0);
}

static void run(const char *fail, int err)
{
	put_mountinfo("2 1 0:3 / / rw - rootfs rootfs rw\n"
		      "23 2 0:21 / /proc rw - proc proc rw\n");
	trace[0] = '\0';
	fail_at = fail;
	fail_err = err;
	fork_result = 1;
	link_result = -ENOENT;
}

static void the_root_is_read_only_before_its_init_runs(void)
{
	run(NULL, 0);
	CHECK_EQ(standby_enter(&env, "/etc/kmorph/kmorph.conf"), -ENOENT);
	CHECK_STREQ(trace,
		    "mkdir /run/kmorph;mount tmpfs /tmp;"
		    "copy /etc/kmorph/kmorph.conf /run/kmorph/kmorph.conf;"
		    "copy /etc/kmorph/network /run/kmorph/network;"
		    "copy /etc/kmorph/standby-link /run/kmorph/standby-link;"
		    "read-only /;link_up;"
		    "write /proc/sys/net/ipv4/ip_nonlocal_bind 1;"
		    "write /proc/sys/net/ipv6/ip_nonlocal_bind 1;"
		    "fork;exec /sbin/init;idle;");
}

static void services_on_a_live_link_bind_only_their_own_addresses(void)
{
	run(NULL, 0);
	link_result = 0;
	CHECK_EQ(standby_enter(&env, "/etc/kmorph/kmorph.conf"), -ENOENT);
	CHECK(strstr(trace, "read-only /;link_up;fork;"));
	CHECK(!strstr(trace, "nonlocal"));
}

static void the_child_goes_on_as_kmorphd(void)
{
	run(NULL, 0);
	fork_result = 0;
	CHECK_EQ(standby_enter(&env, "/etc/kmorph/kmorph.conf"), 0);
	CHECK(strstr(trace, "read-only /;"));
	CHECK(!strstr(trace, "exec"));
}

static void without_a_fork_kmorphd_stays_init_in_the_image(void)
{
	run(NULL, 0);
	fork_result = -EAGAIN;
	CHECK_EQ(standby_enter(&env, "/etc/kmorph/kmorph.conf"), 1);
	CHECK(!strstr(trace, "exec"));
}

static void nothing_starts_when(const char *step)
{
	run(step, -EINVAL);
	CHECK_EQ(standby_enter(&env, "/etc/kmorph/kmorph.conf"), -EINVAL);
	CHECK(strstr(trace, step));
	CHECK(!strstr(trace, "fork"));
}

static void a_root_that_cannot_serve_starts_nothing(void)
{
	nothing_starts_when("mount tmpfs /tmp;");
	nothing_starts_when("copy /etc/kmorph/kmorph.conf /run/kmorph/kmorph.conf;");
	nothing_starts_when("read-only /;");
}

static void a_kernel_that_cannot_pivot_from_the_initramfs_starts_nothing(void)
{
	run(NULL, 0);
	put_mountinfo("1 1 0:2 / / rw - rootfs rootfs rw\n"
		      "20 1 0:19 / /proc rw - proc proc rw\n");
	CHECK_EQ(standby_enter(&env, "/etc/kmorph/kmorph.conf"), -EOPNOTSUPP);
	CHECK_STREQ(trace, "");
}

static void an_image_without_a_network_identity_still_switches(void)
{
	run("copy /etc/kmorph/network /run/kmorph/network;", -ENOENT);
	CHECK_EQ(standby_enter(&env, "/etc/kmorph/kmorph.conf"), -ENOENT);
	CHECK(strstr(trace, "exec /sbin/init;"));
}

static void failed_units_are_listed_once(void)
{
	char units[32];

	put_mountinfo("web.service\nb.service\nweb.service\neb.service\n");
	standby_failed_units(mountinfo_path, units, sizeof(units));
	CHECK_STREQ(units, "web.service,b.service");
	put_mountinfo("web.service\neb.service\n");
	standby_failed_units(mountinfo_path, units, sizeof(units));
	CHECK_STREQ(units, "web.service,eb.service");
	standby_failed_units("/nonexistent", units, sizeof(units));
	CHECK_STREQ(units, "");
}

TEST_MAIN({
	CHECK(mkstemp(mountinfo_path) >= 0);
	RUN(the_root_is_read_only_before_its_init_runs);
	RUN(services_on_a_live_link_bind_only_their_own_addresses);
	RUN(the_child_goes_on_as_kmorphd);
	RUN(without_a_fork_kmorphd_stays_init_in_the_image);
	RUN(a_root_that_cannot_serve_starts_nothing);
	RUN(a_kernel_that_cannot_pivot_from_the_initramfs_starts_nothing);
	RUN(an_image_without_a_network_identity_still_switches);
	RUN(failed_units_are_listed_once);
	unlink(mountinfo_path);
})
