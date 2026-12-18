#include <unistd.h>

#include "test.h"
#include "kmorph/config.h"

static void defaults_apply_when_keys_are_absent(void)
{
	struct kmorph_config c;
	char err[128];

	CHECK_EQ(config_parse("", &c, err, sizeof(err)), 0);
	CHECK_EQ(c.probe_interval_ms, 100);
	CHECK_EQ(c.probe_timeouts, 5);
	CHECK_EQ(c.fence_retries, 3);
	CHECK(c.dump == NULL);
	CHECK(c.kernel == NULL);
	CHECK_EQ(c.cpus.count, 0);
	CHECK_EQ(c.devices.count, 0);
	CHECK(c.console == NULL);
	CHECK_EQ(c.console_baud, 115200);
	CHECK(c.console_login == NULL);
	config_free(&c);
}

static void parses_every_key_with_comments_and_spacing(void)
{
	const char *text =
		"# successor\n"
		"cpus=12-15,20\n"
		"  memory   = 4GB  \n"
		"kernel = /boot/vmlinuz\n"
		"initrd = /boot/successor.img\n"
		"cmdline = console=ttyS0 quiet\n"
		"\n"
		"probe_interval = 250ms\n"
		"probe_timeouts = 8\n"
		"fence_retries = 1\n"
		"dump = /var/crash/predecessor.raw\n"
		"devices = 0000:09:00.0, 0000:0a:00.0\n"
		"console = ttyS0\n"
		"console_baud = 9600\n"
		"console_login = /bin/sh\n";
	struct kmorph_config c;
	char err[128];

	CHECK_EQ(config_parse(text, &c, err, sizeof(err)), 0);
	CHECK_EQ(c.cpus.count, 5);
	CHECK_EQ(c.cpus.ids[4], 20);
	CHECK_EQ(c.memory, 4ULL << 30);
	CHECK_STREQ(c.kernel, "/boot/vmlinuz");
	CHECK_STREQ(c.initrd, "/boot/successor.img");
	CHECK_STREQ(c.cmdline, "console=ttyS0 quiet");
	CHECK_EQ(c.probe_interval_ms, 250);
	CHECK_EQ(c.probe_timeouts, 8);
	CHECK_EQ(c.fence_retries, 1);
	CHECK_STREQ(c.dump, "/var/crash/predecessor.raw");
	CHECK_EQ(c.devices.count, 2);
	CHECK_STREQ(c.devices.items[0], "0000:09:00.0");
	CHECK_STREQ(c.devices.items[1], "0000:0a:00.0");
	CHECK_STREQ(c.console, "ttyS0");
	CHECK_EQ(c.console_baud, 9600);
	CHECK_STREQ(c.console_login, "/bin/sh");
	config_free(&c);
}

static void empty_value_means_unset(void)
{
	struct kmorph_config c;
	char err[128];

	CHECK_EQ(config_parse("cmdline =\ndump=\n", &c, err, sizeof(err)), 0);
	CHECK(c.cmdline == NULL);
	CHECK(c.dump == NULL);
	config_free(&c);
}

static void unknown_key_is_reported_with_line(void)
{
	struct kmorph_config c;
	char err[128];

	CHECK(config_parse("cpus = 1\nbogus = 1\n", &c, err, sizeof(err)) < 0);
	CHECK(strstr(err, "line 2") != NULL);
	CHECK(strstr(err, "bogus") != NULL);
}

static void bad_value_is_reported_with_line(void)
{
	struct kmorph_config c;
	char err[128];

	CHECK(config_parse("memory = lots\n", &c, err, sizeof(err)) < 0);
	CHECK(strstr(err, "line 1") != NULL);
	CHECK(strstr(err, "memory") != NULL);
}

static void line_without_equals_is_an_error(void)
{
	struct kmorph_config c;
	char err[128];

	CHECK(config_parse("kernel\n", &c, err, sizeof(err)) < 0);
}

static void probe_timeouts_must_be_positive(void)
{
	struct kmorph_config c;
	char err[128];

	CHECK(config_parse("probe_timeouts = 0\n", &c, err, sizeof(err)) < 0);
}

static void load_reads_a_file(void)
{
	char path[] = "/tmp/kmorph-test-config-XXXXXX";
	struct kmorph_config c;
	char err[128];
	int fd = mkstemp(path);

	CHECK(fd >= 0);
	CHECK(write(fd, "kernel = /boot/fromfile\n", 24) == 24);
	close(fd);
	CHECK_EQ(config_load(path, &c, err, sizeof(err)), 0);
	CHECK_STREQ(c.kernel, "/boot/fromfile");
	config_free(&c);
	unlink(path);
	CHECK(config_load("/nonexistent/kmorph.conf", &c, err, sizeof(err)) < 0);
	CHECK(strstr(err, "/nonexistent/kmorph.conf") != NULL);
}

static void parsed_text_is_kept_verbatim(void)
{
	struct kmorph_config c;
	const char *text = "# a comment\ncpus = 1\n\nmemory = 128MB\n";
	char err[128];

	CHECK_EQ(config_parse(text, &c, err, sizeof(err)), 0);
	CHECK_STREQ(c.text, text);
	config_free(&c);
	CHECK(c.text == NULL);
}

static void cmdline_drop_is_a_list_of_names(void)
{
	struct kmorph_config c;
	char err[128];

	CHECK_EQ(config_parse("cmdline_drop = splash, quiet\n", &c, err, sizeof(err)), 0);
	CHECK_EQ(c.cmdline_drop.count, 2);
	CHECK_STREQ(c.cmdline_drop.items[1], "quiet");
	config_free(&c);
}

static void console_login_needs_a_console(void)
{
	struct kmorph_config c;
	char err[128];

	CHECK_EQ(config_parse("console = ttyS0\n", &c, err, sizeof(err)), 0);
	config_free(&c);
	CHECK_EQ(config_parse("console_login = /bin/sh\n", &c, err, sizeof(err)), -EINVAL);
	CHECK_STREQ(err, "console_login needs console");
	CHECK_EQ(config_parse("console = ttyS0\nconsole_login = /bin/sh\n", &c, err, sizeof(err)), 0);
	config_free(&c);
}

static void modules_is_a_list_for_the_image_builders(void)
{
	struct kmorph_config c;
	char err[128];

	CHECK_EQ(config_parse("modules = mk_transport, usbhid, hid_generic\n", &c, err, sizeof(err)), 0);
	CHECK_EQ(c.modules.count, 3);
	CHECK_STREQ(c.modules.items[0], "mk_transport");
	CHECK_STREQ(c.modules.items[2], "hid_generic");
	config_free(&c);
}

static void standby_lists_units_and_files(void)
{
	struct kmorph_config c;
	char err[128];

	CHECK_EQ(config_parse("", &c, err, sizeof(err)), 0);
	CHECK_EQ(c.standby.count, 0);
	config_free(&c);
	CHECK_EQ(config_parse("standby = nginx.service, haproxy.service\n"
			      "standby_files = /usr/lib64/nginx/modules\n", &c, err, sizeof(err)), 0);
	CHECK_EQ(c.standby.count, 2);
	CHECK_STREQ(c.standby.items[1], "haproxy.service");
	CHECK_EQ(c.standby_files.count, 1);
	CHECK_STREQ(c.standby_files.items[0], "/usr/lib64/nginx/modules");
	CHECK_EQ(c.standby_interfaces.count, 0);
	config_free(&c);
	CHECK_EQ(config_parse("standby_interfaces = enp1s0, bond0.10\n", &c, err, sizeof(err)), 0);
	CHECK_EQ(c.standby_interfaces.count, 2);
	CHECK_STREQ(c.standby_interfaces.items[1], "bond0.10");
	config_free(&c);
}

static void network_root_defaults_to_no(void)
{
	struct kmorph_config c;
	char err[128];

	CHECK_EQ(config_parse("", &c, err, sizeof(err)), 0);
	CHECK(!c.network_root);
	config_free(&c);
	CHECK_EQ(config_parse("network_root = yes\n", &c, err, sizeof(err)), 0);
	CHECK(c.network_root);
	config_free(&c);
}

static void reset_devices_defaults_to_yes(void)
{
	struct kmorph_config c;
	char err[128];

	CHECK_EQ(config_parse("", &c, err, sizeof(err)), 0);
	CHECK(c.reset_devices);
	config_free(&c);
	CHECK_EQ(config_parse("reset_devices = no\n", &c, err, sizeof(err)), 0);
	CHECK(!c.reset_devices);
	config_free(&c);
	CHECK(config_parse("reset_devices = maybe\n", &c, err, sizeof(err)) < 0);
}

static void daxfs_is_all_none_or_mount_points(void)
{
	struct kmorph_config c;
	char err[128];

	CHECK_EQ(config_parse("daxfs = /var/lib/store, /mnt/vm\n", &c, err, sizeof(err)), 0);
	CHECK_EQ(c.daxfs.count, 2);
	CHECK_STREQ(c.daxfs.items[1], "/mnt/vm");
	config_free(&c);
	CHECK_EQ(config_parse("daxfs = none\n", &c, err, sizeof(err)), 0);
	config_free(&c);
	CHECK_EQ(config_parse("daxfs = all\n", &c, err, sizeof(err)), 0);
	config_free(&c);
	CHECK(config_parse("daxfs = none, /mnt/vm\n", &c, err, sizeof(err)) < 0);
	CHECK(config_parse("daxfs = store\n", &c, err, sizeof(err)) < 0);
}

static void print(const struct kmorph_config *c, const char *key, char *out, size_t len, int want)
{
	FILE *f;

	out[0] = '\0';
	f = fmemopen(out, len, "w");
	CHECK_EQ(config_print(c, key, f), want);
	fclose(f);
}

static void print_gives_the_last_setting_and_lists_with_spaces(void)
{
	const char *text =
		"  standby = nginx.service ,haproxy.service\n"
		"kernel = /boot/vmlinuz-old\n"
		"# kernel = /boot/vmlinuz-commented\n"
		"kernel = /boot/vmlinuz-new\n"
		"cmdline = console=ttyS0,115200\n"
		"network_root = yes\n";
	struct kmorph_config c;
	char err[128], out[128];

	CHECK_EQ(config_parse(text, &c, err, sizeof(err)), 0);
	print(&c, "standby", out, sizeof(out), 0);
	CHECK_STREQ(out, "nginx.service haproxy.service\n");
	print(&c, "kernel", out, sizeof(out), 0);
	CHECK_STREQ(out, "/boot/vmlinuz-new\n");
	print(&c, "cmdline", out, sizeof(out), 0);
	CHECK_STREQ(out, "console=ttyS0,115200\n");
	print(&c, "network_root", out, sizeof(out), 0);
	CHECK_STREQ(out, "yes\n");
	print(&c, "modules", out, sizeof(out), 0);
	CHECK_STREQ(out, "");
	print(&c, "dump", out, sizeof(out), 0);
	CHECK_STREQ(out, "");
	print(&c, "bogus", out, sizeof(out), -ENOENT);
	config_free(&c);
}

TEST_MAIN({
	RUN(daxfs_is_all_none_or_mount_points);
	RUN(defaults_apply_when_keys_are_absent);
	RUN(parses_every_key_with_comments_and_spacing);
	RUN(empty_value_means_unset);
	RUN(unknown_key_is_reported_with_line);
	RUN(bad_value_is_reported_with_line);
	RUN(line_without_equals_is_an_error);
	RUN(probe_timeouts_must_be_positive);
	RUN(load_reads_a_file);
	RUN(parsed_text_is_kept_verbatim);
	RUN(console_login_needs_a_console);
	RUN(cmdline_drop_is_a_list_of_names);
	RUN(modules_is_a_list_for_the_image_builders);
	RUN(standby_lists_units_and_files);
	RUN(network_root_defaults_to_no);
	RUN(reset_devices_defaults_to_yes);
	RUN(print_gives_the_last_setting_and_lists_with_spaces);
})
