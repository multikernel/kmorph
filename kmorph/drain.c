#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "kmorph/file.h"
#include "kmorph/log.h"
#include "drain.h"

#define SETTLE_STEP_MS	20
#define WAIT_STEP_MS	200
#define OWN_MAX		256
#define STATE_KEY	"listening"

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
	&link_default_env, "/proc/net", 2000, DRAIN_STATE_PATH, ancestor_sockets,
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

static int write_listening(const struct drain_env *env, const struct ports *p)
{
	size_t len = sizeof(STATE_KEY), n = 0;
	unsigned int port;
	char *text;
	int ret;

	for (port = 0; port < 65536; port++)
		n += ports_has(p, port);
	text = malloc(len + n * 6 + 1);
	if (!text)
		return -ENOMEM;
	len = sprintf(text, STATE_KEY);
	for (port = 0; port < 65536; port++)
		if (ports_has(p, port))
			len += sprintf(text + len, " %u", port);
	text[len++] = '\n';
	ret = file_write(env->state_path, text, len);
	free(text);
	return ret;
}

/*
 * The ports being drained are the ones that listened when the drain
 * started and that nothing listens on any more, so that no service here
 * needs naming.
 */
static int stopped_ports(const struct drain_env *env, struct ports *gone)
{
	struct tcp_scan now = { 0 };
	char *text, *tok, *save;
	unsigned int port;

	memset(gone, 0, sizeof(*gone));
	if (file_read_string(env->state_path, &text))
		return -ENOENT;
	each_tcp(env->proc_net, note_listening, &now);
	tok = strtok_r(text, " \n", &save);
	while (tok && (tok = strtok_r(NULL, " \n", &save))) {
		port = strtoul(tok, NULL, 10) & 0xffff;
		if (!ports_has(&now.listening, port))
			ports_add(gone, port);
	}
	free(text);
	return 0;
}

static volatile sig_atomic_t interrupted;

static void on_signal(int sig)
{
	(void)sig;
	interrupted = 1;
}

/*
 * Until the connections left open on the stopped ports end. Nothing
 * here bounds the wait: the caller's SIGTERM or SIGINT does, and aborts
 * the upgrade.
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

int drain_start(const struct kmorph_config *cfg, const char *instance,
		const struct drain_env *env)
{
	struct tcp_scan before = { 0 };
	struct stlink l;
	int ret;

	if (!cfg->standby.count)
		return 0;
	if (link_state(env->link, &l)) {
		log_info("standby: the successor's services are offline until the takeover; "
			 "the ones here keep serving");
		return 0;
	}
	ret = link_drain(instance, env->link, true);
	if (ret)
		log_warn("standby: cannot hand new connections to the successor: %s; "
			 "a service that stops here resets those not yet accepted",
			 strerror(-ret));
	else
		settle(env);
	each_tcp(env->proc_net, note_listening, &before);
	ret = write_listening(env, &before.listening);
	if (ret)
		log_err("standby: cannot record the drain in %s: %s", env->state_path,
			strerror(-ret));
	return ret;
}

int drain_wait(const struct drain_env *env)
{
	struct ports gone;

	if (stopped_ports(env, &gone))
		return 0;
	return wait_open(env, &gone);
}

void drain_stop(const struct kmorph_config *cfg, const char *instance,
		const struct drain_env *env)
{
	struct stlink l;

	if (!cfg->standby.count)
		return;
	unlink(env->state_path);
	if (!link_state(env->link, &l) && link_drain(instance, env->link, false))
		log_warn("standby: new connections still go to the successor");
}

void drain_describe(const struct drain_env *env, FILE *out)
{
	struct tcp_scan s = { 0 };
	struct ports gone;
	unsigned int port;

	if (stopped_ports(env, &gone))
		return;
	s.on = &gone;
	each_tcp(env->proc_net, count_open, &s);
	fprintf(out, "draining: %lu connections left here on the ports no longer served:", s.n);
	for (port = 0; port < 65536; port++)
		if (ports_has(&gone, port))
			fprintf(out, " %u", port);
	fputc('\n', out);
}
