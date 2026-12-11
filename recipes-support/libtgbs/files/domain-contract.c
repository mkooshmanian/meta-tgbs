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

static int read_contract(const char *name, const char *filename, struct domain_contract *contract)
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
	if (domain_path(DOMAIN_ROOT, name, filename, path) != 0)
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

static int write_contract(const char *name, const char *filename, const char *tempname,
			  int replace, const struct domain_contract *contract)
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
	if (domain_path(DOMAIN_ROOT, name, tempname, temporary) != 0 ||
	    domain_path(DOMAIN_ROOT, name, filename, final) != 0)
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
	if (replace)
		return rename(temporary, final);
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

int domain_contract_read(const char *name, struct domain_contract *contract)
{
	return read_contract(name, "contract", contract);
}

int domain_contract_read_saved(const char *name, struct domain_contract *contract)
{
	return read_contract(name, "contract.saved", contract);
}

int domain_contract_write(const char *name, const struct domain_contract *contract)
{
	return write_contract(name, "contract", "contract.tmp", 0, contract);
}

int domain_contract_save(const char *name, const struct domain_contract *contract)
{
	int result = write_contract(name, "contract.saved", "contract.saved.tmp", 1, contract);
	int saved = errno;
	char temporary[PATH_MAX];

	if (result != 0 && domain_path(DOMAIN_ROOT, name, "contract.saved.tmp", temporary) == 0)
		unlink(temporary);
	errno = saved;
	return result;
}

static int apply_limit(const char *name, const char *filename, tgbs_limit_t limit)
{
	char path[PATH_MAX], value[32], actual[32];

	format_limit(limit, value);
	if (domain_path(CG_ROOT, name, filename, path) != 0 ||
	    write_text(path, value) != 0 || read_text(path, actual, sizeof(actual)) != 0)
		return -1;
	if (strcmp(value, actual) != 0) {
		errno = EIO;
		return -1;
	}
	return 0;
}

int domain_contract_apply(const char *name, const struct domain_contract *contract)
{
	char path[PATH_MAX], runtime_path[PATH_MAX], text[64], effective[TGBS_CPU_LIST_SIZE];
	struct domain_contract actual = { 0 };
	struct cpu_list cpus = { 0 };
	tgbs_domain_spec_t spec = { .name = name, .cpus = contract->cpus };
	int equal;

	if (validate_contract(contract) != 0)
		return -1;
	/* On a fresh cgroup, install overrides with a zero default first. This
	 * avoids temporarily reserving the default on CPUs with smaller overrides.
	 * Recreating the cgroup also removes overrides introduced by earlier sets. */
	if (domain_path(CG_ROOT, name, "cpu.runtime_us", runtime_path) != 0 ||
	    write_u64(runtime_path, 0) != 0 ||
	    domain_path(CG_ROOT, name, "cpu.period_us", path) != 0 ||
	    write_u64(path, contract->period_us) != 0 ||
	    configure_domain_cpus(name, contract->cpus) != 0 ||
	    configure_domain_reclaim(name, contract->reclaim) != 0 ||
	    apply_limit(name, "memory.max", contract->memory_max) != 0 ||
	    apply_limit(name, "pids.max", contract->pids_max) != 0)
		return -1;
	for (size_t i = 0; i < contract->runtime.count; i++) {
		snprintf(text, sizeof(text), "%u %llu", contract->runtime.overrides[i].cpu,
			 contract->runtime.overrides[i].runtime);
		if (write_text(runtime_path, text) != 0)
			return -1;
	}
	if (write_u64(runtime_path, contract->runtime.default_runtime) != 0 ||
	    domain_contract_capture(&spec, &actual) != 0)
		return -1;
	equal = actual.period_us == contract->period_us &&
		actual.runtime.default_runtime == contract->runtime.default_runtime &&
		actual.runtime.count == contract->runtime.count &&
		strcmp(actual.cpus, contract->cpus) == 0 && actual.reclaim == contract->reclaim &&
		actual.memory_max.unlimited == contract->memory_max.unlimited &&
		(actual.memory_max.unlimited || actual.memory_max.value == contract->memory_max.value) &&
		actual.pids_max.unlimited == contract->pids_max.unlimited &&
		(actual.pids_max.unlimited || actual.pids_max.value == contract->pids_max.value);
	for (size_t i = 0; equal && i < actual.runtime.count; i++)
		equal = actual.runtime.overrides[i].cpu == contract->runtime.overrides[i].cpu &&
			actual.runtime.overrides[i].runtime == contract->runtime.overrides[i].runtime;
	domain_contract_free(&actual);
	if (!equal) {
		errno = EIO;
		return -1;
	}
	/* A zero budget is a valid current setting, but cannot provide the CPU
	 * time needed to execute the replacement entrypoint. Fail instead of
	 * blocking the supervisor forever waiting for its exec handshake. */
	if (domain_path(CG_ROOT, name, "cpuset.cpus.effective", path) != 0 ||
	    read_text(path, effective, sizeof(effective)) != 0 ||
	    parse_cpu_list(effective, &cpus) != 0)
		return -1;
	int runnable = total_runtime(&contract->runtime, &cpus) > 0;
	free_cpu_list(&cpus);
	if (!runnable) {
		errno = EAGAIN;
		return -1;
	}
	return 0;
}
