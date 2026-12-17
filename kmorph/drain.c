#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "kmorph/log.h"
#include "drain.h"

#define SETTLE_STEP_MS	20
#define TCP_SYN_RECV	0x03
#define TCP_LISTEN	0x0a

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

const struct drain_env drain_default_env = {
	run_wait, &link_default_env, "/proc/net", 2000,
};

/* Handshakes not done and connections not yet accepted, which a closing listener resets */
static unsigned long forming(const char *proc_net)
{
	static const char *const files[] = { "tcp", "tcp6" };
	unsigned long n = 0;
	size_t i;

	for (i = 0; i < sizeof(files) / sizeof(files[0]); i++) {
		char path[PATH_MAX], line[256];
		unsigned int st;
		unsigned long rx;
		FILE *f;

		snprintf(path, sizeof(path), "%s/%s", proc_net, files[i]);
		f = fopen(path, "r");
		if (!f)
			continue;
		while (fgets(line, sizeof(line), f)) {
			if (sscanf(line, "%*s %*s %*s %x %*x:%lx", &st, &rx) != 2)
				continue;
			if (st == TCP_SYN_RECV)
				n++;
			else if (st == TCP_LISTEN)
				n += rx;
		}
		fclose(f);
	}
	return n;
}

static void settle(const struct drain_env *env)
{
	unsigned int waited = 0;
	unsigned long n;

	while ((n = forming(env->proc_net)) && waited < env->settle_ms) {
		usleep(SETTLE_STEP_MS * 1000);
		waited += SETTLE_STEP_MS;
	}
	if (n)
		log_warn("standby: %lu connections still forming here after %u ms", n, waited);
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

int drain_run(const struct kmorph_config *cfg, const char *instance, bool resume,
	      const struct drain_env *env)
{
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
	ret = systemctl(cfg, "stop", env);
	if (!ret)
		log_info("standby: the units here stopped; the successor takes new connections");
	return ret;
}
