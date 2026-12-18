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
#include "kmorph/sockdiag.h"
#include "drain.h"

#define SETTLE_STEP_MS	20
#define WAIT_STEP_MS	200
#define OWN_MAX		256
#define STATE_KEY	"listening"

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
	&link_default_env, sockdiag_tcp, 2000, DRAIN_STATE_PATH, ancestor_sockets,
};

struct tcp_scan {
	const struct tcp_ports *on;
	const unsigned long *skip;
	size_t nskip;
	unsigned long n;
	struct tcp_ports listening;
};

static int scan(const struct drain_env *env, unsigned int states, const struct tcp_ports *only,
		tcp_sock_fn *fn, struct tcp_scan *s)
{
	int ret = env->each_tcp(states, only, fn, s);

	if (ret)
		log_err("standby: cannot list the TCP sockets here: %s", strerror(-ret));
	return ret;
}

/* Handshakes not done and connections not yet accepted, which a closing listener resets */
static void count_forming(const struct tcp_sock *sk, void *arg)
{
	struct tcp_scan *s = arg;

	s->n += sk->state == TCPS_LISTEN ? sk->backlog : 1;
}

static int scan_forming(const struct drain_env *env, struct tcp_scan *s)
{
	s->n = 0;
	return scan(env, 1 << TCPS_SYN_RECV | 1 << TCPS_LISTEN, NULL, count_forming, s);
}

static void note_listening(const struct tcp_sock *sk, void *arg)
{
	struct tcp_scan *s = arg;

	tcp_ports_add(&s->listening, sk->port);
}

static int scan_listening(const struct drain_env *env, struct tcp_scan *s)
{
	return scan(env, 1 << TCPS_LISTEN, NULL, note_listening, s);
}

static void count_open(const struct tcp_sock *sk, void *arg)
{
	struct tcp_scan *s = arg;
	size_t i;

	if (!tcp_ports_has(s->on, sk->port))
		return;
	for (i = 0; i < s->nskip; i++)
		if (s->skip[i] == sk->inode)
			return;
	s->n++;
}

/* Connections that may still carry data, which the fence would cut */
static int scan_open(const struct drain_env *env, struct tcp_scan *s)
{
	s->n = 0;
	return scan(env, 1 << TCPS_ESTABLISHED | 1 << TCPS_FIN_WAIT1 | 1 << TCPS_CLOSE_WAIT |
		    1 << TCPS_LAST_ACK | 1 << TCPS_CLOSING, s->on, count_open, s);
}

static int settle(const struct drain_env *env)
{
	unsigned int waited = 0;
	struct tcp_scan s;
	int ret;

	for (;;) {
		ret = scan_forming(env, &s);
		if (ret)
			return ret;
		if (!s.n || waited >= env->settle_ms)
			break;
		usleep(SETTLE_STEP_MS * 1000);
		waited += SETTLE_STEP_MS;
	}
	if (s.n)
		log_warn("standby: %lu connections still forming here after %u ms", s.n, waited);
	return 0;
}

static int write_listening(const struct drain_env *env, const struct tcp_ports *p)
{
	size_t len = sizeof(STATE_KEY), n = 0;
	unsigned int port;
	char *text;
	int ret;

	for (port = 0; port < 65536; port++)
		n += tcp_ports_has(p, port);
	text = malloc(len + n * 6 + 1);
	if (!text)
		return -ENOMEM;
	len = sprintf(text, STATE_KEY);
	for (port = 0; port < 65536; port++)
		if (tcp_ports_has(p, port))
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
static int stopped_ports(const struct drain_env *env, struct tcp_ports *gone)
{
	struct tcp_scan now = { 0 };
	char *text, *tok, *save;
	unsigned int port;
	int ret;

	memset(gone, 0, sizeof(*gone));
	if (file_read_string(env->state_path, &text))
		return -ENOENT;
	ret = scan_listening(env, &now);
	tok = strtok_r(text, " \n", &save);
	while (!ret && tok && (tok = strtok_r(NULL, " \n", &save))) {
		port = strtoul(tok, NULL, 10) & 0xffff;
		if (!tcp_ports_has(&now.listening, port))
			tcp_ports_add(gone, port);
	}
	free(text);
	return ret;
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
static int wait_open(const struct drain_env *env, const struct tcp_ports *gone)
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
		ret = scan_open(env, &s);
		if (ret || !s.n)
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
	else if (settle(env))
		return -EIO;
	ret = scan_listening(env, &before);
	if (ret)
		return ret;
	ret = write_listening(env, &before.listening);
	if (ret)
		log_err("standby: cannot record the drain in %s: %s", env->state_path,
			strerror(-ret));
	return ret;
}

int drain_wait(const struct drain_env *env)
{
	struct tcp_ports gone;
	int ret = stopped_ports(env, &gone);

	if (ret)
		return ret == -ENOENT ? 0 : ret;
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
	struct tcp_ports gone;
	unsigned int port;

	if (stopped_ports(env, &gone))
		return;
	s.on = &gone;
	if (scan_open(env, &s))
		return;
	fprintf(out, "draining: %lu connections left here on the ports no longer served:", s.n);
	for (port = 0; port < 65536; port++)
		if (tcp_ports_has(&gone, port))
			fprintf(out, " %u", port);
	fputc('\n', out);
}
