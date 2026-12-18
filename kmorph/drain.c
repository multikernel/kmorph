#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "kmorph/file.h"
#include "kmorph/log.h"
#include "drain.h"

#define SETTLE_STEP_MS	20
#define WAIT_STEP_MS	200
#define OWN_MAX		256

enum {
	TCP_ESTABLISHED = 0x01,
	TCP_SYN_RECV = 0x03,
	TCP_FIN_WAIT1 = 0x04,
	TCP_CLOSE_WAIT = 0x08,
	TCP_LAST_ACK = 0x09,
	TCP_LISTEN = 0x0a,
	TCP_CLOSING = 0x0b,
};

struct ports {
	unsigned char bits[65536 / 8];
};

static int run_wait(char *const argv[])
{
	int status;
	pid_t pid = fork();

	if (pid < 0)
		return -errno;
	if (!pid) {
		execvp(argv[0], argv);
		_exit(127);
	}
	if (waitpid(pid, &status, 0) < 0)
		return -errno;
	return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
}

static void add_sockets(pid_t pid, unsigned long *inodes, size_t max, size_t *n)
{
	char path[64], target[64];
	struct dirent *e;
	DIR *d;

	snprintf(path, sizeof(path), "/proc/%d/fd", pid);
	d = opendir(path);
	if (!d)
		return;
	while ((e = readdir(d)) && *n < max) {
		ssize_t len = readlinkat(dirfd(d), e->d_name, target, sizeof(target) - 1);

		if (len <= 0)
			continue;
		target[len] = '\0';
		if (sscanf(target, "socket:[%lu]", &inodes[*n]) == 1)
			(*n)++;
	}
	closedir(d);
}

static pid_t parent_of(pid_t pid)
{
	char path[64], *text, *p;
	int ppid = 0;

	snprintf(path, sizeof(path), "/proc/%d/stat", pid);
	if (file_read_string(path, &text))
		return 0;
	p = strrchr(text, ')');
	if (p)
		sscanf(p + 1, " %*c %d", &ppid);
	free(text);
	return ppid;
}

/* Init holds no one's connection; the processes between it and here may be the operator's */
static size_t ancestor_sockets(unsigned long *inodes, size_t max)
{
	pid_t pid;
	size_t n = 0;

	for (pid = getppid(); pid > 1; pid = parent_of(pid))
		add_sockets(pid, inodes, max, &n);
	return n;
}

const struct drain_env drain_default_env = {
	run_wait, &link_default_env, "/proc/net", 2000, DRAIN_STATE_PATH, ancestor_sockets,
};

static void ports_add(struct ports *p, unsigned int port)
{
	p->bits[port / 8] |= 1u << (port % 8);
}

static bool ports_has(const struct ports *p, unsigned int port)
{
	return p->bits[port / 8] & (1u << (port % 8));
}

struct tcp_scan {
	const struct ports *on;
	const unsigned long *skip;
	size_t nskip;
	unsigned long n;
	struct ports listening;
};

static void each_tcp(const char *proc_net,
		     void (*fn)(struct tcp_scan *s, unsigned int port, unsigned int st,
				unsigned long rx, unsigned long inode),
		     struct tcp_scan *s)
{
	static const char *const files[] = { "tcp", "tcp6" };
	size_t i;

	for (i = 0; i < sizeof(files) / sizeof(files[0]); i++) {
		char path[PATH_MAX], line[256];
		unsigned long rx, inode;
		unsigned int port, st;
		FILE *f;

		snprintf(path, sizeof(path), "%s/%s", proc_net, files[i]);
		f = fopen(path, "r");
		if (!f)
			continue;
		while (fgets(line, sizeof(line), f))
			if (sscanf(line, "%*s %*[0-9A-Fa-f]:%x %*s %x %*x:%lx %*s %*s %*s %*s %lu",
				   &port, &st, &rx, &inode) == 4 && port < 65536)
				fn(s, port, st, rx, inode);
		fclose(f);
	}
}

/* Handshakes not done and connections not yet accepted, which a closing listener resets */
static void count_forming(struct tcp_scan *s, unsigned int port, unsigned int st,
			  unsigned long rx, unsigned long inode)
{
	(void)port;
	(void)inode;
	if (st == TCP_SYN_RECV)
		s->n++;
	else if (st == TCP_LISTEN)
		s->n += rx;
}

static void note_listening(struct tcp_scan *s, unsigned int port, unsigned int st,
			   unsigned long rx, unsigned long inode)
{
	(void)rx;
	(void)inode;
	if (st == TCP_LISTEN)
		ports_add(&s->listening, port);
}

/* Connections that may still carry data, which the fence would cut */
static void count_open(struct tcp_scan *s, unsigned int port, unsigned int st,
		       unsigned long rx, unsigned long inode)
{
	size_t i;

	(void)rx;
	if (!ports_has(s->on, port))
		return;
	for (i = 0; i < s->nskip; i++)
		if (s->skip[i] == inode)
			return;
	switch (st) {
	case TCP_ESTABLISHED:
	case TCP_FIN_WAIT1:
	case TCP_CLOSE_WAIT:
	case TCP_LAST_ACK:
	case TCP_CLOSING:
		s->n++;
	}
}

static void settle(const struct drain_env *env)
{
	unsigned int waited = 0;
	struct tcp_scan s;

	for (;;) {
		s.n = 0;
		each_tcp(env->proc_net, count_forming, &s);
		if (!s.n || waited >= env->settle_ms)
			break;
		usleep(SETTLE_STEP_MS * 1000);
		waited += SETTLE_STEP_MS;
	}
	if (s.n)
		log_warn("standby: %lu connections still forming here after %u ms", s.n, waited);
}

static int systemctl(const struct kmorph_config *cfg, const char *what,
		     const struct drain_env *env)
{
	char **argv = calloc(cfg->standby.count + 4, sizeof(*argv));
	size_t i;
	int ret;

	if (!argv)
		return -ENOMEM;
	argv[0] = "systemctl";
	argv[1] = (char *)what;
	argv[2] = "--";
	for (i = 0; i < cfg->standby.count; i++)
		argv[3 + i] = cfg->standby.items[i];
	ret = env->run(argv);
	free(argv);
	if (ret < 0)
		log_err("standby: cannot run systemctl: %s", strerror(-ret));
	else if (ret)
		log_err("standby: systemctl %s failed with %d", what, ret);
	return ret ? -EIO : 0;
}

/*
 * The ports the units served are the ones nothing listens on any more
 * once they stopped, so that no service here needs naming. Kept in a
 * file for kmorph status to count from while the upgrade waits.
 */
static void record_ports(const struct drain_env *env, const struct ports *before,
			 struct ports *gone)
{
	struct tcp_scan after = { 0 };
	char text[256];
	unsigned int port;
	size_t len;

	memset(gone, 0, sizeof(*gone));
	each_tcp(env->proc_net, note_listening, &after);
	len = snprintf(text, sizeof(text), "ports");
	for (port = 0; port < 65536; port++) {
		if (!ports_has(before, port) || ports_has(&after.listening, port))
			continue;
		ports_add(gone, port);
		if (len < sizeof(text) - 8)
			len += snprintf(text + len, sizeof(text) - len, " %u", port);
	}
	text[len++] = '\n';
	if (file_write(env->state_path, text, len))
		log_warn("standby: cannot record the drain in %s", env->state_path);
}

static volatile sig_atomic_t interrupted;

static void on_signal(int sig)
{
	(void)sig;
	interrupted = 1;
}

/*
 * Until the connections the units left open end. Nothing here bounds
 * the wait: kmorph-upgrade.service's start timeout does, or the operator
 * with ^C, and either aborts the upgrade.
 */
static int wait_open(const struct drain_env *env, const struct ports *gone)
{
	struct sigaction sa = { .sa_handler = on_signal }, old_term, old_int;
	unsigned long own[OWN_MAX], last = 0;
	struct tcp_scan s = { .on = gone, .skip = own };
	unsigned int waited = 0;
	int ret = 0;

	s.nskip = env->own_sockets(own, OWN_MAX);
	interrupted = 0;
	sigaction(SIGTERM, &sa, &old_term);
	sigaction(SIGINT, &sa, &old_int);
	for (;;) {
		s.n = 0;
		each_tcp(env->proc_net, count_open, &s);
		if (!s.n)
			break;
		if (interrupted) {
			log_err("standby: %lu connections here still open after %.1f s; "
				"upgrade aborted", s.n, waited / 1000.0);
			ret = -EINTR;
			break;
		}
		if (s.n != last)
			log_info("standby: waiting for %lu connections here to end", s.n);
		last = s.n;
		usleep(WAIT_STEP_MS * 1000);
		waited += WAIT_STEP_MS;
	}
	sigaction(SIGTERM, &old_term, NULL);
	sigaction(SIGINT, &old_int, NULL);
	if (!ret && waited)
		log_info("standby: the connections here ended after %.1f s", waited / 1000.0);
	return ret;
}

int drain_run(const struct kmorph_config *cfg, const char *instance, bool resume,
	      const struct drain_env *env)
{
	struct tcp_scan before = { 0 };
	struct ports gone;
	struct stlink l;
	int ret;

	if (!cfg->standby.count)
		return 0;
	if (link_state(env->link, &l)) {
		log_info("standby: the successor's services are offline until the takeover; "
			 "the ones here keep serving");
		return 0;
	}
	/* A listener is back before new connections are */
	if (resume) {
		unlink(env->state_path);
		ret = systemctl(cfg, "start", env);
		if (link_drain(instance, env->link, false))
			log_warn("standby: new connections still go to the successor");
		return ret;
	}
	ret = link_drain(instance, env->link, true);
	if (ret)
		log_warn("standby: cannot hand new connections to the successor: %s; "
			 "stopping the units here resets those not yet accepted", strerror(-ret));
	else
		settle(env);
	each_tcp(env->proc_net, note_listening, &before);
	ret = systemctl(cfg, "stop", env);
	if (ret)
		return ret;
	log_info("standby: the units here stopped; the successor takes new connections");
	record_ports(env, &before.listening, &gone);
	return wait_open(env, &gone);
}

void drain_describe(const struct drain_env *env, FILE *out)
{
	struct tcp_scan s = { 0 };
	struct ports on = { 0 };
	char *text, *tok, *save, *ports;

	if (file_read_string(env->state_path, &text))
		return;
	ports = strchr(text, ' ');
	ports = strdup(ports ? ports + 1 : "(none)");
	for (tok = strtok_r(text, " \n", &save); tok; tok = strtok_r(NULL, " \n", &save))
		if (strcmp(tok, "ports"))
			ports_add(&on, strtoul(tok, NULL, 10) & 0xffff);
	s.on = &on;
	each_tcp(env->proc_net, count_open, &s);
	fprintf(out, "draining: %lu connections left here on the stopped units' ports %s\n",
		s.n, ports ? ports : "");
	free(ports);
	free(text);
}
