#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "kmorph/config.h"
#include "kmorph/file.h"

static void config_defaults(struct kmorph_config *c)
{
	memset(c, 0, sizeof(*c));
	c->probe_interval_ms = 100;
	c->probe_timeouts = 5;
	c->fence_retries = 3;
	c->console_baud = 115200;
	c->reset_devices = true;
}

static int set_string(char **dst, const char *value)
{
	free(*dst);
	*dst = NULL;
	if (!*value)
		return 0;
	*dst = strdup(value);
	return *dst ? 0 : -ENOMEM;
}

static int set_uint(unsigned int *dst, const char *value, unsigned int min)
{
	char *end;
	unsigned long v;

	if (!isdigit((unsigned char)*value))
		return -EINVAL;
	v = strtoul(value, &end, 10);
	if (*end || v < min || v > UINT32_MAX)
		return -EINVAL;
	*dst = v;
	return 0;
}

static int set_bool(bool *dst, const char *value)
{
	if (!strcmp(value, "yes"))
		*dst = true;
	else if (!strcmp(value, "no"))
		*dst = false;
	else
		return -EINVAL;
	return 0;
}

/* all or none, or mount points; a word among paths would be a path left unkept */
static int parse_daxfs(const char *value, struct strlist *out)
{
	size_t i;
	int ret = parse_strlist(value, out);

	if (ret)
		return ret;
	if (out->count == 1 && (!strcmp(out->items[0], "all") || !strcmp(out->items[0], "none")))
		return 0;
	for (i = 0; i < out->count; i++)
		if (out->items[i][0] != '/')
			return -EINVAL;
	return 0;
}

static struct strlist *config_list(struct kmorph_config *c, const char *key)
{
	if (!strcmp(key, "cmdline_drop"))
		return &c->cmdline_drop;
	if (!strcmp(key, "devices"))
		return &c->devices;
	if (!strcmp(key, "modules"))
		return &c->modules;
	if (!strcmp(key, "standby"))
		return &c->standby;
	if (!strcmp(key, "standby_files"))
		return &c->standby_files;
	if (!strcmp(key, "standby_interfaces"))
		return &c->standby_interfaces;
	if (!strcmp(key, "daxfs"))
		return &c->daxfs;
	return NULL;
}

static int config_set(struct kmorph_config *c, const char *key, const char *value)
{
	struct strlist *list;

	if (!strcmp(key, "cpus")) {
		cpulist_free(&c->cpus);
		return *value ? parse_cpulist(value, &c->cpus) : 0;
	}
	if (!strcmp(key, "memory"))
		return parse_size(value, &c->memory);
	if (!strcmp(key, "kernel"))
		return set_string(&c->kernel, value);
	if (!strcmp(key, "initrd"))
		return set_string(&c->initrd, value);
	if (!strcmp(key, "cmdline"))
		return set_string(&c->cmdline, value);
	list = config_list(c, key);
	if (list) {
		strlist_free(list);
		if (!*value)
			return 0;
		return list == &c->daxfs ? parse_daxfs(value, list) : parse_strlist(value, list);
	}
	if (!strcmp(key, "network_root"))
		return set_bool(&c->network_root, value);
	if (!strcmp(key, "probe_interval"))
		return parse_duration_ms(value, &c->probe_interval_ms);
	if (!strcmp(key, "probe_timeouts"))
		return set_uint(&c->probe_timeouts, value, 1);
	if (!strcmp(key, "fence_retries"))
		return set_uint(&c->fence_retries, value, 0);
	if (!strcmp(key, "dump"))
		return set_string(&c->dump, value);
	if (!strcmp(key, "reset_devices"))
		return set_bool(&c->reset_devices, value);
	if (!strcmp(key, "console"))
		return set_string(&c->console, value);
	if (!strcmp(key, "console_baud"))
		return set_uint(&c->console_baud, value, 1);
	if (!strcmp(key, "console_login"))
		return set_string(&c->console_login, value);
	return -ENOENT;
}

static char *trim(char *s)
{
	char *end;

	while (isspace((unsigned char)*s))
		s++;
	end = s + strlen(s);
	while (end > s && isspace((unsigned char)end[-1]))
		*--end = '\0';
	return s;
}

/* 1 with key and value split out, 0 for a blank or comment line */
static int config_split(char *line, char **key, char **value)
{
	char *eq;

	line = trim(line);
	if (!*line || *line == '#')
		return 0;
	eq = strchr(line, '=');
	if (!eq)
		return -EINVAL;
	*eq = '\0';
	*key = trim(line);
	*value = trim(eq + 1);
	return 1;
}

static int config_parse_line(struct kmorph_config *c, char *line, int lineno,
			     char *err, size_t errlen)
{
	char *key, *value;
	int ret;

	ret = config_split(line, &key, &value);
	if (ret == -EINVAL)
		snprintf(err, errlen, "line %d: expected key = value", lineno);
	if (ret <= 0)
		return ret;

	ret = config_set(c, key, value);
	if (ret == -ENOENT)
		snprintf(err, errlen, "line %d: unknown key '%s'", lineno, key);
	else if (ret)
		snprintf(err, errlen, "line %d: bad value for '%s': %s",
			 lineno, key, strerror(-ret));
	return ret;
}

int config_parse(const char *text, struct kmorph_config *c, char *err, size_t errlen)
{
	char *copy, *line, *next;
	int lineno = 0, ret = 0;

	config_defaults(c);
	if (errlen)
		err[0] = '\0';

	copy = strdup(text);
	if (!copy)
		return -ENOMEM;

	for (line = copy; line && !ret; line = next) {
		next = strchr(line, '\n');
		if (next)
			*next++ = '\0';
		ret = config_parse_line(c, line, ++lineno, err, errlen);
	}

	free(copy);
	if (!ret && c->console_login && !c->console) {
		snprintf(err, errlen, "console_login needs console");
		ret = -EINVAL;
	}
	if (!ret) {
		c->text = strdup(text);
		if (!c->text)
			ret = -ENOMEM;
	}
	if (ret)
		config_free(c);
	return ret;
}

int config_load(const char *path, struct kmorph_config *c, char *err, size_t errlen)
{
	char *text;
	int ret;

	ret = file_read_string(path, &text);
	if (ret) {
		snprintf(err, errlen, "%s: %s", path, strerror(-ret));
		return ret;
	}
	ret = config_parse(text, c, err, errlen);
	free(text);
	return ret;
}

static bool config_known(const char *key)
{
	struct kmorph_config scratch;
	int ret;

	memset(&scratch, 0, sizeof(scratch));
	ret = config_set(&scratch, key, "");
	config_free(&scratch);
	return ret != -ENOENT;
}

int config_print(const struct kmorph_config *c, const char *key, FILE *out)
{
	const struct strlist *list = config_list((struct kmorph_config *)c, key);
	char *copy, *line, *next, *k, *v;
	const char *found = NULL;
	size_t i;

	if (list) {
		for (i = 0; i < list->count; i++)
			fprintf(out, "%s%s", i ? " " : "", list->items[i]);
		if (list->count)
			fputc('\n', out);
		return 0;
	}
	if (!config_known(key))
		return -ENOENT;

	copy = strdup(c->text);
	if (!copy)
		return -ENOMEM;
	for (line = copy; line; line = next) {
		next = strchr(line, '\n');
		if (next)
			*next++ = '\0';
		if (config_split(line, &k, &v) == 1 && !strcmp(k, key))
			found = v;
	}
	if (found && *found)
		fprintf(out, "%s\n", found);
	free(copy);
	return 0;
}

void config_free(struct kmorph_config *c)
{
	cpulist_free(&c->cpus);
	free(c->kernel);
	free(c->initrd);
	free(c->cmdline);
	strlist_free(&c->cmdline_drop);
	strlist_free(&c->devices);
	strlist_free(&c->modules);
	strlist_free(&c->standby);
	strlist_free(&c->standby_files);
	strlist_free(&c->standby_interfaces);
	strlist_free(&c->daxfs);
	free(c->dump);
	free(c->console);
	free(c->console_login);
	free(c->text);
	memset(c, 0, sizeof(*c));
}
