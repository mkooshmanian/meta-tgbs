/*
 * SPDX-License-Identifier: MIT
 *
 * Resource control for active TGBS domains, extracted from tgbsctl.
 *
 * Resource operations hold the per-domain operation lock, then act directly
 * on cgroupfs after checking ownership and readiness. Reset and named kill
 * are requests to the domain runner, which owns lifecycle cleanup.
 */

#define _GNU_SOURCE
#include "internal.h"

#include <errno.h>
#include <fcntl.h>
#include <linux/magic.h>
#include <linux/nsfs.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/ioctl.h>
#include <sys/reboot.h>
#include <sys/vfs.h>
#include <unistd.h>

#define FREEZE_RETRIES 500
#define FREEZE_RETRY_US 10000

/* PID_NS_INIT_INO in Linux's nsfs UAPI, also for older libc headers. */
#define INITIAL_PIDNS_INO ((ino_t)0xEFFFFFFCU)

static int require_domain(const char *name)
{
	char path[PATH_MAX];
	struct stat st;

	if (!valid_domain_name(name)) {
		errno = EINVAL;
		return -1;
	}

	/* Avoid mutating an unrelated cgroup that happens to have the same name. */
	snprintf(path, sizeof(path), "%s/%s", DOMAIN_ROOT, name);
	if (stat(path, &st) != 0) {
		return -1;
	}

	if (!S_ISDIR(st.st_mode)) {
		errno = ENOTDIR;
		return -1;
	}

	/* Do not race run while it is configuring the cgroup and publishing
	 * its main-process marker. */
	snprintf(path, sizeof(path), "%s/%s/main.pid", DOMAIN_ROOT, name);
	if (stat(path, &st) != 0) {
		if (errno == ENOENT) {
			errno = EAGAIN;
		}

		return -1;
	}

	if (!S_ISREG(st.st_mode)) {
		errno = EINVAL;
		return -1;
	}

	/* Runtime ownership alone does not prove the cgroup still exists. */
	snprintf(path, sizeof(path), "%s/%s", CG_ROOT, name);
	if (stat(path, &st) != 0) {
		return -1;
	}

	if (!S_ISDIR(st.st_mode)) {
		errno = ENOTDIR;
		return -1;
	}

	return 0;
}

static int kill_domain(const char *name)
{
	if (require_domain(name) != 0) {
		return -1;
	}

	return cgroup_kill(name);
}

int tgbs_domain_kill_self(void)
{
	struct statfs fs;
	struct stat st;
	int fd = open("/proc/self/ns/pid", O_RDONLY | O_CLOEXEC);
	if (fd < 0) {
		return -1;
	}

	/* Fail closed if procfs does not give us a real PID namespace handle.
	 * PID namespace membership cannot change during a process's lifetime. */
	int error = 0;
	if (fstatfs(fd, &fs) != 0 || fstat(fd, &st) != 0) {
		error = errno;
	} else if (fs.f_type != NSFS_MAGIC || ioctl(fd, NS_GET_NSTYPE) != CLONE_NEWPID) {
		error = EINVAL;
	} else if (st.st_ino == INITIAL_PIDNS_INO) {
		error = EPERM;
	}
	close(fd);
	if (error) {
		errno = error;
		return -1;
	}

	/* In a child PID namespace this forcibly terminates its init and all
	 * remaining processes. It never powers off or restarts the machine. */
	return reboot(RB_POWER_OFF);
}

static int freeze_domain(const char *name, int freeze)
{
	char path[PATH_MAX], line[128];

	if (require_domain(name) != 0) {
		return -1;
	}

	snprintf(path, sizeof(path), "%s/%s/cgroup.freeze", CG_ROOT, name);
	if (write_u64(path, freeze) != 0) {
		return -1;
	}

	/* Wait for the kernel to confirm the requested freezer state. */
	snprintf(path, sizeof(path), "%s/%s/cgroup.events", CG_ROOT, name);
	for (int retry = 0; retry < FREEZE_RETRIES; retry++) {
		FILE *f = fopen(path, "re");

		if (f == NULL) {
			return -1;
		}

		int actual = -1;

		while (fgets(line, sizeof(line), f)) {
			if (sscanf(line, "frozen %d", &actual) == 1) {
				break;
			}
		}

		int failed = ferror(f);

		fclose(f);
		if (failed) {
			errno = EIO;
			return -1;
		}

		if (actual == freeze) {
			return 0;
		}

		usleep(FREEZE_RETRY_US);
	}

	errno = ETIMEDOUT;
	return -1;
}

static int set_runtime(const char *name, uint64_t value)
{
	char path[PATH_MAX];
	unsigned long long period;
	struct runtime_config actual = { 0 };

	if (require_domain(name) != 0) {
		return -1;
	}

	/* A scalar update changes the default budget, retaining CPU overrides. */
	domain_path(CG_ROOT, name, "cpu.period_us", path);
	if (read_u64(path, &period) != 0) {
		return -1;
	}

	if (value > period) {
		errno = EINVAL;
		return -1;
	}

	domain_path(CG_ROOT, name, "cpu.runtime_us", path);
	if (write_u64(path, value) != 0 || read_runtime(path, &actual) != 0) {
		return -1;
	}

	int ok = actual.default_runtime == value;

	free_runtime(&actual);
	if (!ok) {
		errno = EIO;
		return -1;
	}

	return 0;
}

static int write_cpu_runtime(const char *path, unsigned int cpu, uint64_t value)
{
	char text[64];

	snprintf(text, sizeof(text), "%u %llu", cpu, (unsigned long long)value);
	return write_text(path, text);
}

static int restore_cpu_runtime(
	const char *path, unsigned int cpu, const struct runtime_config *previous)
{
	char text[64];

	for (size_t i = 0; i < previous->count; i++) {
		if (previous->overrides[i].cpu == cpu) {
			return write_cpu_runtime(path, cpu, previous->overrides[i].runtime);
		}
	}

	snprintf(text, sizeof(text), "%u default", cpu);
	return write_text(path, text);
}

static int set_cpu_runtimes(const char *name, const uint64_t *values, size_t count)
{
	char path[PATH_MAX];
	struct cpu_list possible = { 0 };
	struct runtime_config previous = { 0 }, actual = { 0 };
	size_t *applied = NULL, applied_count = 0;
	unsigned long long period;
	int failure = 0;

	if (values == NULL || !count) {
		errno = EINVAL;
		return -1;
	}

	if (require_domain(name) != 0 || read_possible_cpus(&possible) != 0) {
		return -1;
	}

	if (count != possible.count) {
		errno = EINVAL;
		goto fail;
	}

	domain_path(CG_ROOT, name, "cpu.period_us", path);
	if (read_u64(path, &period) != 0) {
		goto fail;
	}

	for (size_t i = 0; i < count; i++) {
		if (values[i] > period) {
			errno = EINVAL;
			goto fail;
		}
	}

	applied = calloc(count, sizeof(*applied));
	if (!applied) {
		goto fail;
	}

	domain_path(CG_ROOT, name, "cpu.runtime_us", path);
	if (read_runtime(path, &previous) != 0) {
		goto fail;
	}

	/* Release bandwidth before increasing reservations on other CPUs. Each
	 * kernel write updates one CPU; keep an undo order for partial failures. */
	for (int increasing = 0; increasing < 2; increasing++) {
		for (size_t i = 0; i < count; i++) {
			unsigned int cpu = possible.cpus[i];

			if ((values[i] > runtime_for_cpu(&previous, cpu)) != increasing) {
				continue;
			}

			applied[applied_count++] = i;
			if (write_cpu_runtime(path, cpu, values[i]) != 0) {
				goto rollback;
			}
		}
	}

	if (read_runtime(path, &actual) != 0) {
		goto rollback;
	}

	for (size_t i = 0; i < count; i++) {
		if (runtime_for_cpu(&actual, possible.cpus[i]) != values[i]) {
			errno = EIO;
			goto rollback;
		}
	}

	goto out;

rollback:

	/* Retain the original error while restoring already-applied CPU budgets. */
	failure = errno;
	while (applied_count) {
		restore_cpu_runtime(path, possible.cpus[applied[--applied_count]], &previous);
	}

	goto out;

fail:
	failure = errno;

out:
	free(applied);
	free_cpu_list(&possible);
	free_runtime(&previous);
	free_runtime(&actual);
	if (failure) {
		errno = failure;
		return -1;
	}

	return 0;
}

static int set_period(const char *name, uint64_t value)
{
	char path[PATH_MAX];
	struct runtime_config config = { 0 };
	unsigned long long actual;
	if (!value) {
		errno = EINVAL;
		return -1;
	}

	if (require_domain(name) != 0) {
		return -1;
	}

	/* The new period must cover both the default and all CPU overrides. */
	domain_path(CG_ROOT, name, "cpu.runtime_us", path);
	if (read_runtime(path, &config) != 0) {
		return -1;
	}

	unsigned long long maximum = max_runtime(&config);
	free_runtime(&config);
	if (value < maximum) {
		errno = EINVAL;
		return -1;
	}

	domain_path(CG_ROOT, name, "cpu.period_us", path);
	if (write_u64(path, value) != 0 || read_u64(path, &actual) != 0) {
		return -1;
	}

	if (actual != value) {
		errno = EIO;
		return -1;
	}

	return 0;
}

static int set_cpus(const char *name, const char *cpus)
{
	struct cpu_list list = { 0 };

	if (cpus == NULL) {
		errno = EINVAL;
		return -1;
	}

	if (strcmp(cpus, "inherit") != 0) {
		if (parse_cpu_list(cpus, &list) != 0) {
			return -1;
		}

		free_cpu_list(&list);
	}

	if (require_domain(name) != 0) {
		return -1;
	}

	return configure_domain_cpus(name, cpus);
}

static int set_reclaim(const char *name, int reclaim)
{
	if (reclaim != 0 && reclaim != 1) {
		errno = EINVAL;
		return -1;
	}

	if (require_domain(name) != 0) {
		return -1;
	}

	return configure_domain_reclaim(name, reclaim);
}

static int set_limit(const char *name, const char *file, tgbs_limit_t limit)
{
	char text[32];

	if (limit_text(limit, text) != 0 || require_domain(name) != 0) {
		return -1;
	}

	return configure_domain_limit(name, file, text);
}

/* Preserve errno across unlocking; setters hold the operation lock through
 * both kernel writes and their readback/rollback. */
static int control_finish(int lock, int result)
{
	int saved = errno;
	close(lock);
	errno = saved;
	return result;
}

int tgbs_domain_reset(const char *name, unsigned int flags)
{
	if (flags & ~TGBS_RESET_KEEP) {
		errno = EINVAL;
		return -1;
	}
	return domain_control_request(name, DOMAIN_RESET, flags);
}

int tgbs_domain_kill(const char *name)
{
	if (tgbs_is_domain()) {
		errno = EPERM;
		return -1;
	}
	if (domain_control_request(name, DOMAIN_KILL, 0) == 0)
		return 0;
	if (errno != ENOENT && errno != ECONNREFUSED && errno != ESTALE)
		return -1;
	/* An orphan may have lost its runner. Retain the ability to kill its
	 * processes; only a live runner can perform full lifecycle cleanup. */
	int lock = domain_operation_lock(name);
	if (lock < 0 && errno != ENOENT)
		return -1;
	int result = kill_domain(name);
	return lock >= 0 ? control_finish(lock, result) : result;
}

/* Called with the target's operation lock held, either locally or by its
 * runner. Decode only the payload defined for the selected operation. */
int domain_resource_apply(const char *name, unsigned int operation,
			  const void *data, size_t size)
{
	uint64_t value[2];

	switch (operation) {
	case DOMAIN_PAUSE:
	case DOMAIN_RESUME:
		if (!size)
			return freeze_domain(name, operation == DOMAIN_PAUSE);
		break;
	case DOMAIN_SET_CPUS:
		if (size && memchr(data, 0, size) == (const char *)data + size - 1)
			return set_cpus(name, data);
		break;
	case DOMAIN_SET_CPU_RUNTIMES:
		if (size && size % sizeof(uint64_t) == 0) {
			uint64_t *values = malloc(size);
			if (!values)
				return -1;
			memcpy(values, data, size);
			int result = set_cpu_runtimes(name, values, size / sizeof(*values));
			int saved = errno;
			free(values);
			errno = saved;
			return result;
		}
		break;
	case DOMAIN_SET_RUNTIME:
	case DOMAIN_SET_PERIOD:
	case DOMAIN_SET_RECLAIM:
		if (size != sizeof(value[0]))
			break;
		memcpy(value, data, size);
		if (operation == DOMAIN_SET_RUNTIME)
			return set_runtime(name, value[0]);
		if (operation == DOMAIN_SET_PERIOD)
			return set_period(name, value[0]);
		if (value[0] <= 1)
			return set_reclaim(name, (int)value[0]);
		break;
	case DOMAIN_SET_MEMORY_MAX:
	case DOMAIN_SET_PIDS_MAX:
		if (size != sizeof(value))
			break;
		memcpy(value, data, size);
		if (value[1] <= 1)
			return set_limit(name, operation == DOMAIN_SET_MEMORY_MAX ? "memory.max" : "pids.max",
				(tgbs_limit_t){ .value = value[0], .unlimited = (int)value[1] });
		break;
	default:
		break;
	}
	errno = EINVAL;
	return -1;
}

static int resource_command(const char *name, unsigned int operation,
			    const void *data, size_t size)
{
	if (tgbs_is_privileged_domain())
		return domain_control_call(name, operation, 0, data, size, NULL, 0, NULL);

	int lock = domain_operation_lock(name);
	if (lock < 0)
		return -1;
	return control_finish(lock, domain_resource_apply(name, operation, data, size));
}

int tgbs_domain_pause(const char *name)
{
	return resource_command(name, DOMAIN_PAUSE, NULL, 0);
}

int tgbs_domain_resume(const char *name)
{
	return resource_command(name, DOMAIN_RESUME, NULL, 0);
}

int tgbs_domain_set_runtime(const char *name, uint64_t value)
{
	return resource_command(name, DOMAIN_SET_RUNTIME, &value, sizeof(value));
}

int tgbs_domain_set_cpu_runtimes(const char *name, const uint64_t *values, size_t count)
{
	if (!values || count > SIZE_MAX / sizeof(*values)) {
		errno = EINVAL;
		return -1;
	}
	/* Preserve the local API without copying the caller's array. */
	if (!tgbs_is_privileged_domain()) {
		int lock = domain_operation_lock(name);
		if (lock < 0)
			return -1;
		return control_finish(lock, set_cpu_runtimes(name, values, count));
	}
	return domain_control_call(name, DOMAIN_SET_CPU_RUNTIMES, 0, values,
				   count * sizeof(*values), NULL, 0, NULL);
}

int tgbs_domain_set_period(const char *name, uint64_t value)
{
	return resource_command(name, DOMAIN_SET_PERIOD, &value, sizeof(value));
}

int tgbs_domain_set_cpus(const char *name, const char *cpus)
{
	return resource_command(name, DOMAIN_SET_CPUS, cpus, cpus ? strlen(cpus) + 1 : 0);
}

int tgbs_domain_set_reclaim(const char *name, int reclaim)
{
	uint64_t value = reclaim;
	return resource_command(name, DOMAIN_SET_RECLAIM, &value, sizeof(value));
}

int tgbs_domain_set_memory_max(const char *name, tgbs_limit_t limit)
{
	uint64_t value[] = { limit.value, limit.unlimited };
	return resource_command(name, DOMAIN_SET_MEMORY_MAX, value, sizeof(value));
}

int tgbs_domain_set_pids_max(const char *name, tgbs_limit_t limit)
{
	uint64_t value[] = { limit.value, limit.unlimited };
	return resource_command(name, DOMAIN_SET_PIDS_MAX, value, sizeof(value));
}
