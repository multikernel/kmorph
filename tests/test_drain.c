#include <errno.h>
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
static unsigned long own_inode;	/* the socket of the session running the upgrade */

static void note(const char *s)
{
	strncat(trace, s, sizeof(trace) - strlen(trace) - 1);
}

static size_t fake_own_sockets(unsigned long *inodes, size_t max)
{
	if (!own_inode || !max)
		return 0;
	inodes[0] = own_inode;
	return 1;
}

/* The sockets as /proc/net/tcp would list them, which is easier to read than a table */
static int fake_each_tcp(unsigned int states, const struct tcp_ports *only, tcp_sock_fn *fn,
			 void *arg)
{
	char line[256];
	FILE *f = fopen(tcp, "r");

	if (!f)
		return -errno;
	while (fgets(line, sizeof(line), f)) {
		struct tcp_sock sk;

		if (sscanf(line, "%*s %*[0-9A-Fa-f]:%x %*s %x %*x:%lx %*s %*s %*s %*s %lu",
			   &sk.port, &sk.state, &sk.backlog, &sk.inode) == 4 &&
		    (states & 1u << sk.state) && (!only || tcp_ports_has(only, sk.port)))
			fn(&sk, arg);
	}
	fclose(f);
	return 0;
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
	&link_env, fake_each_tcp, 40, drained, fake_own_sockets,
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
	own_inode = 0;
	unlink(drained);
	CHECK_EQ(file_write(state, "link enp1s0\n", 12), 0);
	CHECK_EQ(file_write(tcp, tcp_text, strlen(tcp_text)), 0);
}

static void set_tcp(const char *text)
{
	CHECK_EQ(file_write(tcp, text, strlen(text)), 0);
}

static void new_connections_move_to_the_successor_and_back(void)
{
	struct kmorph_config c;
	char *text;

	setup(TCP_HEADER NGINX_LISTEN SSHD_LISTEN);
	parse("standby = nginx.service\n", &c);
	CHECK_EQ(drain_start(&c, "generation-1", &env), 0);
	CHECK_STREQ(trace, "drain on;");
	CHECK_EQ(file_read_string(drained, &text), 0);
	CHECK_STREQ(text, "listening 22 80");
	free(text);
	trace[0] = '\0';
	drain_stop(&c, "generation-1", &env);
	CHECK_STREQ(trace, "drain off;");
	CHECK(access(drained, F_OK));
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
	CHECK_EQ(drain_start(&c, "generation-1", &env), 0);
	CHECK_STREQ(trace, "drain on;");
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

/* A drain, the caller stopping nginx, and the upgrade's wait */
static int upgrade_drain(const char *tcp_text, int sig)
{
	struct kmorph_config c;
	pid_t pid;
	int ret;

	parse("standby = nginx.service\n", &c);
	CHECK_EQ(drain_start(&c, "generation-1", &env), 0);
	set_tcp(nginx_stopped);
	pid = later(tcp_text, sig);
	ret = drain_wait(&env);
	waitpid(pid, NULL, 0);
	config_free(&c);
	return ret;
}

static void the_upgrade_waits_for_the_stopped_units_connections(void)
{
	setup(TCP_HEADER NGINX_LISTEN SSHD_LISTEN NGINX_CLIENT SSHD_CLIENT);
	CHECK_EQ(upgrade_drain(nginx_done, 0), 0);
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
	CHECK_EQ(file_write(drained, "listening 22 80\n", 16), 0);
	f = fmemopen(out, sizeof(out), "w");
	drain_describe(&env, f);
	fclose(f);
	CHECK_STREQ(out, "draining: 1 connections left here on the ports no longer served: 80\n");
	unlink(drained);
	out[0] = '\0';
	f = fmemopen(out, sizeof(out), "w");
	drain_describe(&env, f);
	fclose(f);
	CHECK_STREQ(out, "");
	unlink(state);
}

static void without_a_live_link_nothing_is_drained(void)
{
	struct kmorph_config c;

	trace[0] = '\0';
	unlink(drained);
	set_tcp(nginx_stopped);
	parse("standby = nginx.service\n", &c);
	CHECK_EQ(drain_start(&c, "generation-1", &env), 0);
	CHECK_STREQ(trace, "");
	CHECK(access(drained, F_OK));
	CHECK_EQ(drain_wait(&env), 0);
	drain_stop(&c, "generation-1", &env);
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
	RUN(new_connections_move_to_the_successor_and_back);
	RUN(connections_still_forming_are_waited_for_a_while);
	RUN(the_upgrade_waits_for_the_stopped_units_connections);
	RUN(a_signal_aborts_the_wait);
	RUN(the_callers_own_connection_is_not_waited_for);
	RUN(status_counts_what_the_upgrade_waits_for);
	RUN(without_a_live_link_nothing_is_drained);
})
