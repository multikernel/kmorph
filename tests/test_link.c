#include <limits.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

#include "test.h"
#include "kmorph/file.h"
#include "link.h"

static char root[] = "/tmp/kmorph-test-link-XXXXXX";
static char state[PATH_MAX], reserved[PATH_MAX];
static char trace[1024];
static int lower_result;

static const char identity[] =
	"link 0000:01:00.0 enp1s0 52:54:00:00:00:01 9000\n"
	"addr 0000:01:00.0 192.168.122.59/24 192.168.122.255 forever forever\n"
	"route 0000:01:00.0 0.0.0.0/0 192.168.122.1 100 4 0\n"
	"link 0000:09:00.0 enp9s0 52:54:00:00:00:09 1500\n"
	"addr 0000:09:00.0 10.0.0.2/24 - forever forever\n";

static int fake_ifindex(const char *name)
{
	if (!strcmp(name, "enp1s0"))
		return 2;
	if (!strcmp(name, "enp9s0"))
		return 3;
	if (!strncmp(name, "mk-generatio-", 13))
		return 10 + atoi(name + 13);
	return 0;
}

static int fake_talk(void *ctx, struct rtnl_req *r)
{
	const struct ifinfomsg *ifi = rtnl_body(&r->hdr);
	const struct rtattr *info, *mtu;
	char line[64];

	(void)ctx;
	info = rtnl_attr(&r->hdr, sizeof(*ifi), IFLA_LINKINFO | NLA_F_NESTED);
	mtu = rtnl_attr(&r->hdr, sizeof(*ifi), IFLA_MTU);
	if (info) {
		const struct rtattr *kind = rtnl_attr_data(info);
		const struct rtattr *data = (const void *)((const char *)kind + 12);
		const struct rtattr *lower = rtnl_attr_data(data);

		snprintf(line, sizeof(line), "lower %d %u;", ifi->ifi_index,
			 *(const uint32_t *)rtnl_attr_data(lower));
		strcat(trace, line);
		return *(const uint32_t *)rtnl_attr_data(lower) ? lower_result : 0;
	}
	snprintf(line, sizeof(line), "up %d %u;", ifi->ifi_index,
		 mtu ? *(const uint32_t *)rtnl_attr_data(mtu) : 0);
	strcat(trace, line);
	return 0;
}

static struct link_env env = { fake_talk, fake_ifindex, root, root, state, NULL };

static void put(const char *rel, const char *text)
{
	char path[PATH_MAX];

	snprintf(path, sizeof(path), "%s/%s", root, rel);
	CHECK_EQ(file_write(path, text, strlen(text)), 0);
}

static char *get(const char *path)
{
	char *s = NULL;

	file_read_string(path, &s);
	return s;
}

static void setup(void)
{
	char path[PATH_MAX];

	trace[0] = '\0';
	lower_result = 0;
	unlink(state);
	snprintf(path, sizeof(path), "%s/ipv4", root);
	mkdir(path, 0755);
	put("ipv4/ip_local_port_range", "32768\t60999\n");
	put("ipv4/ip_local_reserved_ports", "8080\n");
}

static void parse(const char *text, struct kmorph_config *c)
{
	char err[64];

	CHECK_EQ(config_parse(text, c, err, sizeof(err)), 0);
}

static void nothing_is_shared_without_standby_services(void)
{
	struct kmorph_config c;
	struct link_plan p;

	setup();
	parse("standby_interfaces = enp1s0\n", &c);
	CHECK_EQ(link_plan(&c, identity, &env, &p), 0);
	CHECK_EQ(p.link.count, 0);
	config_free(&c);
}

static void the_default_route_names_the_interface(void)
{
	struct kmorph_config c;
	struct link_plan p;

	setup();
	parse("standby = nginx.service\n", &c);
	CHECK_EQ(link_plan(&c, identity, &env, &p), 0);
	CHECK_EQ(p.link.count, 1);
	CHECK_STREQ(p.link.lower[0], "enp1s0");
	CHECK_EQ(p.mtu[0], 9000);
	CHECK_EQ(p.link.ports[0], 53942);
	CHECK_EQ(p.link.all_ports[0], 32768);
	config_free(&c);
}

static void the_operator_names_the_interfaces(void)
{
	struct kmorph_config c;
	struct link_plan p;

	setup();
	parse("standby = nginx.service\nstandby_interfaces = enp9s0, enp1s0, enp9s0\n", &c);
	CHECK_EQ(link_plan(&c, identity, &env, &p), 0);
	CHECK_EQ(p.link.count, 2);
	CHECK_STREQ(p.link.lower[0], "enp9s0");
	CHECK_STREQ(p.link.lower[1], "enp1s0");
	config_free(&c);
	parse("standby = nginx.service\nstandby_interfaces = bond0\n", &c);
	CHECK_EQ(link_plan(&c, identity, &env, &p), -ENODEV);
	config_free(&c);
}

static void two_default_routes_need_the_operator(void)
{
	static const char two[] =
		"link 0000:01:00.0 enp1s0 52:54:00:00:00:01 1500\n"
		"route 0000:01:00.0 0.0.0.0/0 192.168.122.1 100 4 0\n"
		"link 0000:09:00.0 enp9s0 52:54:00:00:00:09 1500\n"
		"route 0000:09:00.0 ::/0 fe80::1 100 4 0\n";
	struct kmorph_config c;
	struct link_plan p;

	setup();
	parse("standby = nginx.service\n", &c);
	CHECK_EQ(link_plan(&c, two, &env, &p), -EINVAL);
	CHECK_EQ(link_plan(&c, NULL, &env, &p), -ENOENT);
	config_free(&c);
}

static void attach_steers_and_keeps_the_ports_then_detach_undoes_it(void)
{
	struct kmorph_config c;
	struct link_plan p;
	struct stlink l;
	char *s;

	setup();
	parse("standby = nginx.service\nstandby_interfaces = enp1s0, enp9s0\n", &c);
	CHECK_EQ(link_plan(&c, identity, &env, &p), 0);
	CHECK_EQ(link_attach("generation-2", &p, &env), 0);
	CHECK_STREQ(trace, "up 10 9000;lower 10 2;up 11 1500;lower 11 3;");
	s = get(reserved);
	CHECK_STREQ(s, "8080,53942-60999");
	free(s);
	CHECK_EQ(link_state(&env, &l), 0);
	CHECK_EQ(l.count, 2);

	trace[0] = '\0';
	link_detach("generation-2", &env);
	CHECK_STREQ(trace, "lower 10 0;lower 11 0;");
	s = get(reserved);
	CHECK_STREQ(s, "8080");
	free(s);
	CHECK_EQ(link_state(&env, &l), -ENOENT);
	config_free(&c);
}

static void a_kernel_that_cannot_steer_leaves_the_services_offline(void)
{
	struct kmorph_config c;
	struct link_plan p;
	struct stlink l;
	char *s;

	setup();
	lower_result = -EOPNOTSUPP;
	parse("standby = nginx.service\n", &c);
	CHECK_EQ(link_plan(&c, identity, &env, &p), 0);
	CHECK_EQ(link_attach("generation-2", &p, &env), -EOPNOTSUPP);
	CHECK_STREQ(trace, "up 10 9000;lower 10 2;lower 10 0;");
	s = get(reserved);
	CHECK_STREQ(s, "8080");
	free(s);
	CHECK_EQ(link_state(&env, &l), -ENOENT);
	config_free(&c);
}

TEST_MAIN({
	if (!mkdtemp(root)) {
		perror("mkdtemp");
		return 1;
	}
	snprintf(state, sizeof(state), "%s/kmorph/standby-link", root);
	snprintf(reserved, sizeof(reserved), "%s/ipv4/ip_local_reserved_ports", root);
	RUN(nothing_is_shared_without_standby_services);
	RUN(the_default_route_names_the_interface);
	RUN(the_operator_names_the_interfaces);
	RUN(two_default_routes_need_the_operator);
	RUN(attach_steers_and_keeps_the_ports_then_detach_undoes_it);
	RUN(a_kernel_that_cannot_steer_leaves_the_services_offline);
})
