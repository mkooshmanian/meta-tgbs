/* SPDX-License-Identifier: MIT */
#define _GNU_SOURCE
#include "internal.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

void domain_contract_free(struct domain_contract *contract)
{
	free_runtime(&contract->runtime);
	memset(contract, 0, sizeof(*contract));
}

static int parse_limit(const char *text, tgbs_limit_t *limit)
{
	unsigned long long value;

	memset(limit, 0, sizeof(*limit));
	if (strcmp(text, "max") == 0) {
		limit->unlimited = 1;
		return 0;
	}
	if (parse_runtime_value(text, &value) != 0)
		return -1;
	limit->value = value;
	return 0;
}

static void format_limit(tgbs_limit_t limit, char text[32])
{
	if (limit.unlimited)
		strcpy(text, "max");
	else
		snprintf(text, 32, "%llu", (unsigned long long)limit.value);
}

static int validate_contract(const struct domain_contract *contract)
{
	struct cpu_list cpus = { 0 };

	if (contract->period_us == 0 ||
	    max_runtime(&contract->runtime) > contract->period_us ||
	    strpbrk(contract->cpus, "\r\n") != NULL ||
	    (contract->reclaim != 0 && contract->reclaim != 1) ||
	    (contract->memory_max.unlimited != 0 && contract->memory_max.unlimited != 1) ||
	    (contract->pids_max.unlimited != 0 && contract->pids_max.unlimited != 1))
		goto invalid;
	if (strcmp(contract->cpus, "inherit") != 0) {
		if (parse_cpu_list(contract->cpus, &cpus) != 0)
			return -1;
		int empty = cpus.count == 0;
		free_cpu_list(&cpus);
		if (empty)
			goto invalid;
	}
	for (size_t i = 1; i < contract->runtime.count; i++) {
		if (contract->runtime.overrides[i - 1].cpu >= contract->runtime.overrides[i].cpu)
			goto invalid;
	}
	return 0;

invalid:
	errno = EINVAL;
	return -1;
}

int domain_contract_capture(const tgbs_domain_spec_t *spec, struct domain_contract *contract)
{
	char path[PATH_MAX], text[32];
	unsigned long long reclaim;
	int saved;

	memset(contract, 0, sizeof(*contract));
	if (spec == NULL || !valid_domain_name(spec->name)) {
		errno = EINVAL;
		return -1;
	}
	if (domain_path(CG_ROOT, spec->name, "cpu.runtime_us", path) != 0 ||
	    read_runtime(path, &contract->runtime) != 0)
		goto fail;
	if (domain_path(CG_ROOT, spec->name, "cpu.period_us", path) != 0 ||
	    read_u64(path, &contract->period_us) != 0)
		goto fail;
	if (spec->cpus == NULL || strcmp(spec->cpus, "inherit") == 0) {
		strcpy(contract->cpus, "inherit");
	} else {
		if (domain_path(CG_ROOT, spec->name, "cpuset.cpus", path) != 0 ||
		    read_text(path, contract->cpus, sizeof(contract->cpus)) != 0)
			goto fail;
		/* read_text uses a fixed buffer. Never save a potentially truncated
		 * CPU list as the reference contract. */
		if (strlen(contract->cpus) == sizeof(contract->cpus) - 1) {
			errno = EOVERFLOW;
			goto fail;
		}
	}
	if (domain_path(CG_ROOT, spec->name, "cpu.reclaim", path) != 0 ||
	    read_u64(path, &reclaim) != 0)
		goto fail;
	if (reclaim > 1) {
		errno = EINVAL;
		goto fail;
	}
	contract->reclaim = (int)reclaim;
	if (domain_path(CG_ROOT, spec->name, "memory.max", path) != 0 ||
	    read_text(path, text, sizeof(text)) != 0)
		goto fail;
	if (parse_limit(text, &contract->memory_max) != 0) {
		errno = EINVAL;
		goto fail;
	}
	if (domain_path(CG_ROOT, spec->name, "pids.max", path) != 0 ||
	    read_text(path, text, sizeof(text)) != 0)
		goto fail;
	if (parse_limit(text, &contract->pids_max) != 0) {
		errno = EINVAL;
		goto fail;
	}
	if (validate_contract(contract) == 0)
		return 0;

fail:
	saved = errno;
	domain_contract_free(contract);
	errno = saved;
	return -1;
}

static int parse_override(char *text, struct runtime_config *runtime)
{
	char *space = strchr(text, ' ');
	unsigned long long cpu, value;
	struct cpu_runtime *larger;

	if (space == NULL)
		goto invalid;
	*space++ = '\0';
	if (parse_runtime_value(text, &cpu) != 0 || cpu > UINT_MAX ||
	    parse_runtime_value(space, &value) != 0 ||
	    (runtime->count && cpu <= runtime->overrides[runtime->count - 1].cpu))
		goto invalid;
	larger = reallocarray(runtime->overrides, runtime->count + 1, sizeof(*larger));
	if (larger == NULL)
		return -1;
	runtime->overrides = larger;
	runtime->overrides[runtime->count++] = (struct cpu_runtime) {
		.cpu = (unsigned int)cpu, .runtime = value
	};
	return 0;

invalid:
	errno = EINVAL;
	return -1;
}

int domain_contract_read(const char *name, struct domain_contract *contract)
{
	static const char *const keys[] = {
		"format", "runtime_us", "period_us", "cpus", "reclaim", "memory_max", "pids_max"
	};
	char path[PATH_MAX], *line = NULL;
	size_t capacity = 0;
	ssize_t length;
	unsigned int seen = 0;
	unsigned long long value;
	int fd, saved;
	FILE *file;

	memset(contract, 0, sizeof(*contract));
	if (!valid_domain_name(name)) {
		errno = EINVAL;
		return -1;
	}
	if (domain_path(RUN_ROOT, name, "contract", path) != 0)
		return -1;
	fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
	if (fd < 0)
		return -1;
	struct stat st;
	if (fstat(fd, &st) != 0) {
		saved = errno;
		close(fd);
		errno = saved;
		return -1;
	}
	if (!S_ISREG(st.st_mode)) {
		close(fd);
		errno = EINVAL;
		return -1;
	}
	file = fdopen(fd, "r");
	if (file == NULL) {
		saved = errno;
		close(fd);
		errno = saved;
		return -1;
	}
	while ((length = getline(&line, &capacity, file)) >= 0) {
		char *equals;
		size_t key;

		if (memchr(line, '\0', (size_t)length) != NULL)
			goto invalid;
		if (length > 0 && line[length - 1] == '\n')
			line[--length] = '\0';
		equals = strchr(line, '=');
		if (equals == NULL || equals[1] == '\0')
			goto invalid;
		*equals++ = '\0';
		if (strcmp(line, "cpu_runtime_us") == 0) {
			if (parse_override(equals, &contract->runtime) != 0)
				goto fail;
			continue;
		}
		for (key = 0; key < sizeof(keys) / sizeof(keys[0]); key++)
			if (strcmp(line, keys[key]) == 0)
				break;
		if (key == sizeof(keys) / sizeof(keys[0]) || (seen & (1U << key)))
			goto invalid;
		seen |= 1U << key;
		switch (key) {
		case 0:
			if (strcmp(equals, "1") != 0)
				goto invalid;
			break;
		case 1:
			if (parse_runtime_value(equals, &contract->runtime.default_runtime) != 0)
				goto invalid;
			break;
		case 2:
			if (parse_runtime_value(equals, &contract->period_us) != 0)
				goto invalid;
			break;
		case 3:
			if (strlen(equals) >= sizeof(contract->cpus))
				goto invalid;
			strcpy(contract->cpus, equals);
			break;
		case 4:
			if (parse_runtime_value(equals, &value) != 0 || value > 1)
				goto invalid;
			contract->reclaim = (int)value;
			break;
		case 5:
			if (parse_limit(equals, &contract->memory_max) != 0)
				goto invalid;
			break;
		case 6:
			if (parse_limit(equals, &contract->pids_max) != 0)
				goto invalid;
			break;
		}
	}
	if (!feof(file)) {
		if (errno == 0)
			errno = EIO;
		goto fail;
	}
	if (seen != 127U)
		goto invalid;
	if (validate_contract(contract) != 0)
		goto fail;
	free(line);
	if (fclose(file) == 0)
		return 0;
	saved = errno;
	domain_contract_free(contract);
	errno = saved;
	return -1;

invalid:
	errno = EINVAL;
fail:
	saved = errno;
	free(line);
	fclose(file);
	domain_contract_free(contract);
	errno = saved;
	return -1;
}

int domain_contract_write(const char *name, const struct domain_contract *contract)
{
	char temporary[PATH_MAX], final[PATH_MAX], memory_max[32], pids_max[32];
	int fd, saved;
	FILE *file;

	if (!valid_domain_name(name)) {
		errno = EINVAL;
		return -1;
	}
	if (validate_contract(contract) != 0)
		return -1;
	format_limit(contract->memory_max, memory_max);
	format_limit(contract->pids_max, pids_max);
	if (domain_path(RUN_ROOT, name, "contract.tmp", temporary) != 0 ||
	    domain_path(RUN_ROOT, name, "contract", final) != 0)
		return -1;
	fd = open(temporary, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
	if (fd < 0)
		return -1;
	file = fdopen(fd, "w");
	if (file == NULL) {
		saved = errno;
		close(fd);
		errno = saved;
		return -1;
	}
	if (fprintf(file, "format=1\nruntime_us=%llu\nperiod_us=%llu\ncpus=%s\n"
		    "reclaim=%d\nmemory_max=%s\npids_max=%s\n",
		    contract->runtime.default_runtime, contract->period_us, contract->cpus,
		    contract->reclaim, memory_max, pids_max) < 0)
		goto fail;
	for (size_t i = 0; i < contract->runtime.count; i++) {
		if (fprintf(file, "cpu_runtime_us=%u %llu\n", contract->runtime.overrides[i].cpu,
			    contract->runtime.overrides[i].runtime) < 0)
			goto fail;
	}
	if (fflush(file) != 0 || fchmod(fd, 0444) != 0)
		goto fail;
	if (fclose(file) != 0)
		return -1;
	/* A hard link publishes the complete, read-only inode without replacing
	 * an existing initial contract. /run metadata lives on one filesystem. */
	if (link(temporary, final) != 0)
		return -1;
	return unlink(temporary);

fail:
	saved = errno;
	fclose(file);
	errno = saved;
	return -1;
}
