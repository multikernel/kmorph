#include <limits.h>
#include <signal.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "test.h"
#include "kmorph/file.h"
#include "drain.h"

static char root[] = "/tmp/kmorph-test-drain-XXXXXX";
static char state[PATH_MAX], drained[PATH_MAX], tcp[PATH_MAX];
static char trace[512];
static int exit_status;
static const char *after_stop;	/* what /proc/net/tcp holds once the units stopped */
static unsigned long own_inode;	/* the socket of the session running the upgrade */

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
	if (after_stop && !strcmp(argv[1], "stop"))
		CHECK_EQ(file_write(tcp, after_stop, strlen(after_stop)), 0);
	return exit_status;
}

static size_t fake_own_sockets(unsigned long *inodes, size_t max)
{
	if (!own_inode || !max)
		return 0;
	inodes[0] = own_inode;
	return 1;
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
static const struct drain_env env = {
	fake_run, &link_env, root, 40, drained, fake_own_sockets,
};

#define TCP_HEADER "  sl  local_address rem_address   st tx_queue rx_queue tr tm->when " \
		   "retrnsmt   uid  timeout inode\n"
#define NGINX_LISTEN "   0: 00000000:0050 00000000:0000 0A 00000000:00000000 00:00000000 " \
		     "00000000     0        0 100\n"
#define SSHD_LISTEN "   1: 00000000:0016 00000000:0000 0A 00000000:00000000 00:00000000 " \
		    "00000000     0        0 101\n"
#define NGINX_CLIENT "   2: 3B7AA8C0:0050 017AA8C0:D431 01 00000000:00000000 00:00000000 " \
		     "00000000     0        0 102\n"
#define SSHD_CLIENT "   3: 3B7AA8C0:0016 017AA8C0:D432 01 00000000:00000000 00:00000000 " \
		    "00000000     0        0 103\n"
#define NGINX_TIME_WAIT "   4: 3B7AA8C0:0050 017AA8C0:D433 06 00000000:00000000 00:00000000 " \
			"00000000     0        0 0\n"

static const char listen_idle[] = TCP_HEADER NGINX_LISTEN;
/* nginx's listener gone, its client still connected; sshd not drained */
static const char nginx_stopped[] = TCP_HEADER SSHD_LISTEN NGINX_CLIENT SSHD_CLIENT NGINX_TIME_WAIT;
static const char nginx_done[] = TCP_HEADER SSHD_LISTEN SSHD_CLIENT NGINX_TIME_WAIT;

static void parse(const char *text, struct kmorph_config *c)
{
	char err[64];

	CHECK_EQ(config_parse(text, c, err, sizeof(err)), 0);
}

static void setup(const char *tcp_text)
{
	trace[0] = '\0';
	exit_status = 0;
	after_stop = NULL;
	own_inode = 0;
	unlink(drained);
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
	static const char forming[] = TCP_HEADER
		"   0: 00000000:0050 00000000:0000 0A 00000000:00000002 00:00000000 00000000"
		"     0        0 100\n"
		"   1: 3B7AA8C0:0050 017AA8C0:D431 03 00000000:00000000 00:00000000 00000000"
		"     0        0 104\n";
	struct kmorph_config c;

	setup(forming);
	parse("standby = nginx.service\n", &c);
	CHECK_EQ(drain_run(&c, "generation-1", false, &env), 0);
	CHECK_STREQ(trace, "drain on;systemctl stop -- nginx.service;");
	config_free(&c);
	unlink(state);
}

/* What happens to this process 300 ms into the wait, from a child */
static pid_t later(const char *tcp_text, int sig)
{
	pid_t parent = getpid(), pid = fork();

	if (!pid) {
		usleep(300 * 1000);
		if (tcp_text)
			file_write(tcp, tcp_text, strlen(tcp_text));
		if (sig)
			kill(parent, sig);
		_exit(0);
	}
	return pid;
}

static int upgrade_drain(const char *tcp_text, int sig)
{
	struct kmorph_config c;
	pid_t pid;
	int ret;

	after_stop = nginx_stopped;
	parse("standby = nginx.service\n", &c);
	pid = later(tcp_text, sig);
	ret = drain_run(&c, "generation-1", false, &env);
	waitpid(pid, NULL, 0);
	config_free(&c);
	return ret;
}

static void the_upgrade_waits_for_the_stopped_units_connections(void)
{
	setup(TCP_HEADER NGINX_LISTEN SSHD_LISTEN NGINX_CLIENT SSHD_CLIENT);
	CHECK_EQ(upgrade_drain(nginx_done, 0), 0);
	CHECK_STREQ(trace, "drain on;systemctl stop -- nginx.service;");
	unlink(state);
}

static void a_signal_aborts_the_wait(void)
{
	setup(TCP_HEADER NGINX_LISTEN SSHD_LISTEN NGINX_CLIENT SSHD_CLIENT);
	CHECK_EQ(upgrade_drain(NULL, SIGTERM), -EINTR);
	unlink(state);
}

static void the_callers_own_connection_is_not_waited_for(void)
{
	setup(TCP_HEADER NGINX_LISTEN SSHD_LISTEN NGINX_CLIENT SSHD_CLIENT);
	own_inode = 102;
	CHECK_EQ(upgrade_drain(NULL, 0), 0);
	unlink(state);
}

static void status_counts_what_the_upgrade_waits_for(void)
{
	char out[256] = "";
	FILE *f;

	setup(nginx_stopped);
	CHECK_EQ(file_write(drained, "ports 80\n", 9), 0);
	f = fmemopen(out, sizeof(out), "w");
	drain_describe(&env, f);
	fclose(f);
	CHECK_STREQ(out, "draining: 1 connections left here on the stopped units' ports 80\n");
	unlink(drained);
	out[0] = '\0';
	f = fmemopen(out, sizeof(out), "w");
	drain_describe(&env, f);
	fclose(f);
	CHECK_STREQ(out, "");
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
	snprintf(drained, sizeof(drained), "%s/standby-drain", root);
	RUN(new_connections_move_before_the_units_stop);
	RUN(connections_still_forming_are_waited_for_a_while);
	RUN(the_upgrade_waits_for_the_stopped_units_connections);
	RUN(a_signal_aborts_the_wait);
	RUN(the_callers_own_connection_is_not_waited_for);
	RUN(status_counts_what_the_upgrade_waits_for);
	RUN(without_a_live_link_the_units_keep_serving);
})
