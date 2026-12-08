#include <stdlib.h>
#include <unistd.h>

#include "test.h"
#include "kmorph/file.h"
#include "mount.h"

static char cmdline_path[] = "/tmp/kmorph-test-mount-cmdline-XXXXXX";
static char mountinfo_path[] = "/tmp/kmorph-test-mount-info-XXXXXX";
static char iomem_path[] = "/tmp/kmorph-test-mount-iomem-XXXXXX";
static char trace[512];
static const char *fail_target;

static int fake_mount(const char *target, bool ro, const char *data)
{
	char line[256];

	snprintf(line, sizeof(line), "%s %s %s;", target, ro ? "ro" : "rw", data);
	strncat(trace, line, sizeof(trace) - strlen(trace) - 1);
	return fail_target && !strcmp(target, fail_target) ? -ENODEV : 0;
}

static const struct mount_env env = { cmdline_path, mountinfo_path, iomem_path, fake_mount };

static void put(const char *path, const char *text)
{
	CHECK_EQ(file_write(path, text, strlen(text)), 0);
}

static void every_named_daxfs_is_mounted_where_it_was(void)
{
	put(cmdline_path, "root=/dev/vda2 ro kmorph.daxfs=/var/lib/store:rw,phys=0x1000,size=4096 "
			  "kmorph.daxfs=/mnt/models:ro,phys=0x4000,size=8192,name=m\n");
	put(mountinfo_path, "22 1 252:2 / / rw - xfs /dev/vda2 rw\n");
	trace[0] = '\0';
	CHECK_EQ(mount_run(&env), 0);
	CHECK_STREQ(trace, "/var/lib/store rw phys=0x1000,size=4096;"
		    "/mnt/models ro phys=0x4000,size=8192,name=m;");
}

static void one_that_is_mounted_is_left_alone(void)
{
	put(mountinfo_path, "22 1 252:2 / / rw - xfs /dev/vda2 rw\n"
			    "30 22 0:50 / /elsewhere rw - daxfs none rw,phys=0x1000,size=4096\n");
	trace[0] = '\0';
	CHECK_EQ(mount_run(&env), 0);
	CHECK_STREQ(trace, "/mnt/models ro phys=0x4000,size=8192,name=m;");
}

/* Armed and then asked to mount in the same kernel, where the buffer is still mounted */
static void one_mounted_from_its_heap_buffer_is_left_alone(void)
{
	put(mountinfo_path, "30 22 0:50 / /var/lib/store rw - daxfs none rw,source=dmabuf,size=4096\n");
	put(iomem_path, "00001000-00001fff : daxfs\n");
	trace[0] = '\0';
	CHECK_EQ(mount_run(&env), 0);
	CHECK_STREQ(trace, "/mnt/models ro phys=0x4000,size=8192,name=m;");
	put(iomem_path, "");
}

static void a_failed_mount_does_not_stop_the_others(void)
{
	put(mountinfo_path, "22 1 252:2 / / rw - xfs /dev/vda2 rw\n");
	trace[0] = '\0';
	fail_target = "/var/lib/store";
	CHECK_EQ(mount_run(&env), -ENODEV);
	CHECK_STREQ(trace, "/var/lib/store rw phys=0x1000,size=4096;"
		    "/mnt/models ro phys=0x4000,size=8192,name=m;");
	fail_target = NULL;
}

static void a_command_line_without_a_daxfs_mounts_nothing(void)
{
	put(cmdline_path, "root=/dev/vda2 ro quiet\n");
	trace[0] = '\0';
	CHECK_EQ(mount_run(&env), 0);
	CHECK_STREQ(trace, "");
}

TEST_MAIN({
	CHECK(mkstemp(cmdline_path) >= 0);
	CHECK(mkstemp(mountinfo_path) >= 0);
	CHECK(mkstemp(iomem_path) >= 0);
	RUN(every_named_daxfs_is_mounted_where_it_was);
	RUN(one_that_is_mounted_is_left_alone);
	RUN(one_mounted_from_its_heap_buffer_is_left_alone);
	RUN(a_failed_mount_does_not_stop_the_others);
	RUN(a_command_line_without_a_daxfs_mounts_nothing);
	unlink(cmdline_path);
	unlink(mountinfo_path);
	unlink(iomem_path);
})
