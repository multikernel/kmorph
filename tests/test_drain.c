#include <limits.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

#include "test.h"
#include "kmorph/file.h"
#include "drain.h"

static char root[] = "/tmp/kmorph-test-drain-XXXXXX";
static char state[PATH_MAX], tcp[PATH_MAX];
static char trace[512];
static int exit_status;

static void note(const char *s)
{
	strncat(trace, s, sizeof(trace) - strlen(trace) - 1);
}

static int fake_run(char *const argv[])
{
	size_t i;

	for (i = 0; argv[i]; i++) {
		note(argv[i]);
		note(argv[i + 1] ? " " : ";");
	}
	return exit_status;
}

static int fake_talk(void *ctx, struct rtnl_req *r)
{
	const struct rtattr *info = rtnl_attr(&r->hdr, sizeof(struct ifinfomsg),
					      IFLA_LINKINFO | NLA_F_NESTED);
	const struct rtattr *data = (const void *)((const char *)rtnl_attr_data(info) + 12);
	const struct rtattr *drain = rtnl_attr_data(data);

	(void)ctx;
	note(*(const uint8_t *)rtnl_attr_data(drain) ? "drain on;" : "drain off;");
	return 0;
}

static int fake_ifindex(const char *name)
{
	return !strcmp(name, "mk-generatio-0") ? 9 : 0;
}

static const struct link_env link_env = { fake_talk, fake_ifindex, root, root, state, NULL };
static const struct drain_env env = { fake_run, &link_env, root, 40 };

static const char listen_idle[] =
	"  sl  local_address rem_address   st tx_queue rx_queue tr tm->when retrnsmt\n"
	"   0: 00000000:0050 00000000:0000 0A 00000000:00000000 00:00000000 00000000\n";

static void parse(const char *text, struct kmorph_config *c)
{
	char err[64];

	CHECK_EQ(config_parse(text, c, err, sizeof(err)), 0);
}

static void setup(const char *tcp_text)
{
	trace[0] = '\0';
	exit_status = 0;
	CHECK_EQ(file_write(state, "link enp1s0\n", 12), 0);
	CHECK_EQ(file_write(tcp, tcp_text, strlen(tcp_text)), 0);
}

static void new_connections_move_before_the_units_stop(void)
{
	struct kmorph_config c;

	setup(listen_idle);
	parse("standby = nginx.service, haproxy.service\n", &c);
	CHECK_EQ(drain_run(&c, "generation-1", false, &env), 0);
	CHECK_STREQ(trace, "drain on;systemctl stop -- nginx.service haproxy.service;");
	trace[0] = '\0';
	CHECK_EQ(drain_run(&c, "generation-1", true, &env), 0);
	CHECK_STREQ(trace, "systemctl start -- nginx.service haproxy.service;drain off;");
	exit_status = 5;
	CHECK_EQ(drain_run(&c, "generation-1", false, &env), -EIO);
	config_free(&c);
	unlink(state);
}

static void connections_still_forming_are_waited_for_a_while(void)
{
	static const char forming[] =
		"  sl  local_address rem_address   st tx_queue rx_queue tr tm->when retrnsmt\n"
		"   0: 00000000:0050 00000000:0000 0A 00000000:00000002 00:00000000 00000000\n"
		"   1: 3B7AA8C0:0050 017AA8C0:D431 03 00000000:00000000 00:00000000 00000000\n";
	struct kmorph_config c;

	setup(forming);
	parse("standby = nginx.service\n", &c);
	CHECK_EQ(drain_run(&c, "generation-1", false, &env), 0);
	CHECK_STREQ(trace, "drain on;systemctl stop -- nginx.service;");
	config_free(&c);
	unlink(state);
}

static void without_a_live_link_the_units_keep_serving(void)
{
	struct kmorph_config c;

	trace[0] = '\0';
	parse("standby = nginx.service\n", &c);
	CHECK_EQ(drain_run(&c, "generation-1", false, &env), 0);
	CHECK_STREQ(trace, "");
	config_free(&c);
}

TEST_MAIN({
	if (!mkdtemp(root)) {
		perror("mkdtemp");
		return 1;
	}
	snprintf(state, sizeof(state), "%s/standby-link", root);
	snprintf(tcp, sizeof(tcp), "%s/tcp", root);
	RUN(new_connections_move_before_the_units_stop);
	RUN(connections_still_forming_are_waited_for_a_while);
	RUN(without_a_live_link_the_units_keep_serving);
})
