/*
 * SPDX-License-Identifier: MIT
 *
 * TGBS domain runner, from container setup through cleanup.
 */

#define _GNU_SOURCE
#include "internal.h"

#include <errno.h>
#include <linux/close_range.h>
#include <poll.h>
#include <fcntl.h>
#include <stdlib.h>
#include <linux/capability.h>
#include <linux/mount.h>
#include <linux/sched.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

/* Called only in the newly created child. The error pipe is CLOEXEC: success
 * closes it atomically at exec; failures transmit errno before _exit. */
void child_fail(int fd, int error)
{
	ssize_t n;

	if (!error) {
		error = EIO;
	}

	do {
		n = write(fd, &error, sizeof(error));
	} while (n < 0 && errno == EINTR);
	_exit(127);
}

void child_prepare(void)
{
	struct sigaction action = { .sa_handler = SIG_DFL };
	sigset_t empty;

	sigemptyset(&action.sa_mask);
	for (int sig = 1; sig < NSIG; sig++) {
		if (sig != SIGKILL && sig != SIGSTOP) {
			sigaction(sig, &action, NULL);
		}
	}

	sigemptyset(&empty);
	sigprocmask(SIG_SETMASK, &empty, NULL);

	/* Prevent application-owned descriptors leaking into the container while
	 * retaining the runtime's descriptors until setup has consumed them. */
	syscall(SYS_close_range, 3U, ~0U, CLOSE_RANGE_CLOEXEC);
}

int wait_child(pid_t pid, int cancel_fd, const char *domain, int error_fd, int cancel_signal,
	tgbs_exit_status_t *status)
{
	int pid_fd = (int)syscall(SYS_pidfd_open, pid, 0);
	int failure = 0, child_status = 0, setup_error = 0, setup_done = 0;
	struct pollfd fds[3] = {
		{ .fd = pid_fd, .events = POLLIN },
		{ .fd = cancel_fd, .events = POLLIN },
		{ .fd = error_fd, .events = POLLIN },
	};

	if (pid_fd < 0) {
		failure = errno;
	}
	while (!failure) {
		int n;

		do {
			n = poll(fds, 3, -1);
		} while (n < 0 && errno == EINTR);
		if (n < 0) {
			failure = errno;
			break;
		}

		if (fds[1].revents) {
			if (fds[1].revents & POLLNVAL) {
				failure = EBADF;
				break;
			}

			status->cancelled = 1;
			if (domain && cgroup_kill(domain) != 0) {
				failure = errno;
				break;
			}

			if (kill(pid, cancel_signal) != 0 && errno != ESRCH) {
				failure = errno;
				break;
			}

			fds[1].fd = -1;
		}

		if (fds[2].revents) {
			ssize_t length;

			do {
				length = read(error_fd, &setup_error, sizeof(setup_error));
			} while (length < 0 && errno == EINTR);
			if (length < 0) {
				failure = errno;
				break;
			}

			if (length != 0 && length != sizeof(setup_error)) {
				failure = EPROTO;
				break;
			}

			setup_done = 1;
			fds[2].fd = -1;
		}

		if (fds[0].revents) {
			break;
		}
	}

	if (failure) {
		if (domain) {
			cgroup_kill(domain);
		}

		kill(pid, SIGKILL);
	}

	/* The child may exit before poll has consumed its setup status. */
	if (!setup_done) {
		ssize_t n;

		do {
			n = read(error_fd, &setup_error, sizeof(setup_error));
		} while (n < 0 && errno == EINTR);
		if (n < 0 && !failure) {
			failure = errno;
		}

		if (n > 0 && n != sizeof(setup_error) && !failure) {
			failure = EPROTO;
		}
	}

	close(error_fd);
	if (pid_fd >= 0) {
		close(pid_fd);
	}

	pid_t reaped;

	do {
		reaped = waitpid(pid, &child_status, 0);
	} while (reaped < 0 && errno == EINTR);
	if (reaped < 0) {
		if (!failure) {
			failure = errno;
		}
	} else if (WIFEXITED(child_status)) {
		status->exited = 1;
		status->exit_code = WEXITSTATUS(child_status);
	} else if (WIFSIGNALED(child_status)) {
		status->term_signal = WTERMSIG(child_status);
	}

	if (setup_error && !failure) {
		failure = setup_error;
	}

	if (failure) {
		errno = failure;
		return -1;
	}

	return 0;
}

int drop_cap_sys_admin(void)
{
	struct __user_cap_header_struct header = {
		.version = _LINUX_CAPABILITY_VERSION_3,
		.pid = 0,
	};

	struct __user_cap_data_struct data[_LINUX_CAPABILITY_U32S_3];
	const unsigned int index = CAP_SYS_ADMIN / 32U;
	const unsigned int mask = 1U << (CAP_SYS_ADMIN % 32U);
	int bounded;

	/* Dropping from the bounding set is irreversible for this process tree and
	 * prevents UID 0 exec semantics from granting CAP_SYS_ADMIN again. */
	if (prctl(PR_CAPBSET_DROP, CAP_SYS_ADMIN, 0, 0, 0) != 0) {
		return -1;
	}

	if (prctl(PR_CAP_AMBIENT, PR_CAP_AMBIENT_LOWER, CAP_SYS_ADMIN, 0, 0) != 0) {
		return -1;
	}

	memset(data, 0, sizeof(data));
	if (syscall(SYS_capget, &header, data) != 0) {
		return -1;
	}

	data[index].effective &= ~mask;
	data[index].permitted &= ~mask;
	data[index].inheritable &= ~mask;
	if (syscall(SYS_capset, &header, data) != 0) {
		return -1;
	}

	if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0) {
		return -1;
	}

	bounded = prctl(PR_CAPBSET_READ, CAP_SYS_ADMIN, 0, 0, 0);
	if (bounded < 0) {
		return -1;
	}

	if (bounded != 0) {
		errno = EIO;
		return -1;
	}

	memset(data, 0, sizeof(data));
	if (syscall(SYS_capget, &header, data) != 0) {
		return -1;
	}

	if ((data[index].effective & mask) != 0 || (data[index].permitted & mask) != 0 ||
		(data[index].inheritable & mask) != 0) {
		errno = EIO;
		return -1;
	}

	return 0;
}

static int mkdir_if_missing(const char *path, mode_t mode)
{
	if (mkdir(path, mode) == 0 || errno == EEXIST) {
		return 0;
	}

	return -1;
}

static int move_mount_to_path(int fd, const char *target)
{
	return (int)syscall(SYS_move_mount, fd, "", AT_FDCWD, target, MOVE_MOUNT_F_EMPTY_PATH);
}

static int remount_bind(const char *path, int read_only)
{
	unsigned long flags = MS_REMOUNT | MS_BIND | MS_NOSUID | MS_NODEV | MS_NOEXEC;

	if (read_only) {
		flags |= MS_RDONLY;
	}

	return mount(NULL, path, NULL, flags, NULL);
}

static int report_mount_error(const char *operation, const char *path)
{
	int saved_errno = errno;

	(void)operation;
	(void)path;
	errno = saved_errno;
	return -1;
}

static int setup_channel_mounts(const struct channel_mount_plan *plan)
{
	size_t i;

	if (mkdir_if_missing(RUN_ROOT, 0755) != 0 || mkdir_if_missing(CHANNEL_ROOT, 0755) != 0) {
		return -1;
	}

	/* Create every mountpoint before making the channel index immutable. */
	for (i = 0; i < plan->count; i++) {
		char target[PATH_MAX];

		if (snprintf(target, sizeof(target), "%s/%s", CHANNEL_ROOT,
			    plan->entries[i].name) >= (int)sizeof(target)) {
			errno = ENAMETOOLONG;
			return -1;
		}

		if (mkdir(target, 0755) != 0) {
			return -1;
		}
	}

	/* Prevent applications from adding channel names to the private index. */
	if (mount(CHANNEL_ROOT, CHANNEL_ROOT, NULL, MS_BIND, NULL) != 0) {
		return report_mount_error("unable to bind channel index at", CHANNEL_ROOT);
	}

	if (remount_bind(CHANNEL_ROOT, 1) != 0) {
		return report_mount_error(
			"unable to make channel index read-only at", CHANNEL_ROOT);
	}

	for (i = 0; i < plan->count; i++) {
		const struct channel_mount_entry *entry = &plan->entries[i];
		char target[PATH_MAX];
		char endpoint[PATH_MAX];
		char source_lock[PATH_MAX];

		if (snprintf(target, sizeof(target), "%s/%s", CHANNEL_ROOT, entry->name) >=
				(int)sizeof(target) ||
			snprintf(endpoint, sizeof(endpoint), "%s/endpoint", target) >=
				(int)sizeof(endpoint) ||
			snprintf(source_lock, sizeof(source_lock), "%s/source.lock", endpoint) >=
				(int)sizeof(source_lock)) {
			errno = ENAMETOOLONG;
			return -1;
		}

		/* Contracts and lifetime locks are always exposed read-only. */
		if (move_mount_to_path(entry->channel_fd, target) != 0) {
			return report_mount_error("unable to expose channel at", target);
		}

		if (remount_bind(target, 1) != 0) {
			return report_mount_error("unable to make channel read-only at", target);
		}

		if ((entry->type == TGBS_CONTRACT_QUEUING &&
			    (entry->roles & CHANNEL_MOUNT_DESTINATION)) ||
			(entry->type == TGBS_CONTRACT_SAMPLING &&
				(entry->roles & CHANNEL_MOUNT_SOURCE))) {

			/* Queuing destinations create the socket; sampling sources will
			 * publish the latest value in the writable endpoint directory. */
			if (move_mount_to_path(entry->endpoint_fd, endpoint) != 0) {
				return report_mount_error(
					"unable to expose writable endpoint at", endpoint);
			}

			if (remount_bind(endpoint, 0) != 0) {
				return report_mount_error(
					"unable to make endpoint writable at", endpoint);
			}
		}

		/* Every participant sees source.lock through an explicit file mount.
		 * It is writable only when the domain also owns the source role. */
		if (move_mount_to_path(entry->source_lock_fd, source_lock) != 0) {
			return report_mount_error("unable to expose source lock at", source_lock);
		}

		if (remount_bind(source_lock, !(entry->roles & CHANNEL_MOUNT_SOURCE)) != 0) {
			return report_mount_error((entry->roles & CHANNEL_MOUNT_SOURCE)
					? "unable to make source lock writable at"
					: "unable to make source lock read-only at",
				source_lock);
		}
	}

	return 0;
}

static int setup_domain_identity(const char *name)
{
	char identity[TGBS_DOMAIN_NAME_SIZE + 1];
	int fd, saved, length;
	ssize_t written;

	fd = open(DOMAIN_SELF_PATH, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0444);
	if (fd < 0)
		return -1;
	length = snprintf(identity, sizeof(identity), "%s\n", name);
	do {
		written = write(fd, identity, (size_t)length);
	} while (written < 0 && errno == EINTR);
	saved = written == length ? 0 : (written < 0 ? errno : EIO);
	if (close(fd) != 0 && !saved)
		saved = errno;
	if (saved) {
		errno = saved;
		return -1;
	}
	return 0;
}

static int clone_readonly_mount(const char *path)
{
	struct mount_attr attributes = {
		.attr_set = MOUNT_ATTR_RDONLY | MOUNT_ATTR_NOSUID | MOUNT_ATTR_NODEV | MOUNT_ATTR_NOEXEC,
		.propagation = MS_PRIVATE,
	};
	int fd = (int)syscall(SYS_open_tree, AT_FDCWD, path, OPEN_TREE_CLONE | OPEN_TREE_CLOEXEC);

	if (fd < 0)
		return -1;
	if (syscall(SYS_mount_setattr, fd, "", AT_EMPTY_PATH, &attributes, sizeof(attributes)) != 0) {
		int saved = errno;
		close(fd);
		errno = saved;
		return -1;
	}
	return fd;
}

static int setup_self_socket(int mount_fd)
{
	int placeholder = open(DOMAIN_SELF_SOCKET, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);

	if (placeholder < 0)
		return -1;
	if (close(placeholder) != 0)
		return -1;
	return move_mount_to_path(mount_fd, DOMAIN_SELF_SOCKET);
}

static int setup_container_mounts(const struct channel_mount_plan *plan, struct rootfs_plan *rootfs,
	const struct bind_mount_plan *binds)
{

	/* Keep mounts created by the container from propagating to the host. */
	if (mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) != 0) {
		return -1;
	}

	if (rootfs_mount(rootfs) != 0) {
		return -1;
	}

	/* Match the host's volatile layout, including /var/log. /run was already
	 * prepared by rootfs_mount and must not be replaced here. */
	if (mount("tmpfs", "/var/volatile", "tmpfs", MS_NOSUID | MS_NODEV, "mode=0755") != 0) {
		return report_mount_error(
			"unable to mount private volatile filesystem at", "/var/volatile");
	}

	if (mkdir_if_missing("/var/volatile", 0755) != 0 ||
		mkdir_if_missing("/var/volatile/tmp", 01777) != 0 ||
		mkdir_if_missing("/var/volatile/log", 0755) != 0) {
		return report_mount_error(
			"unable to prepare private volatile path at", "/var/volatile");
	}

	if (mount("tmpfs", "/tmp", "tmpfs", MS_NOSUID | MS_NODEV, "mode=1777") != 0) {
		return report_mount_error("unable to mount private tmpfs at", "/tmp");
	}

	if (mkdir_if_missing("/run/lock", 0755) != 0) {
		return report_mount_error("unable to create private runtime path at", "/run/lock");
	}

	if (setup_channel_mounts(plan) != 0) {
		return -1;
	}

	/* Expose host device information without allowing sysfs configuration. */
	if (mount("sysfs", "/sys", "sysfs", MS_RDONLY | MS_NOSUID | MS_NOEXEC | MS_NODEV, NULL) !=
		0) {
		return report_mount_error("unable to mount read-only sysfs at", "/sys");
	}

	/* In the new cgroup namespace this fresh mount is rooted at the domain. */
	if (mount("cgroup2", CG_ROOT, "cgroup2", MS_RDONLY | MS_NOSUID | MS_NOEXEC | MS_NODEV,
		    NULL) != 0) {
		return report_mount_error("unable to mount private cgroup view at", CG_ROOT);
	}

	/* Hide the inherited host procfs with one tied to this PID namespace. */
	if (mount("proc", "/proc", "proc", MS_NOSUID | MS_NOEXEC | MS_NODEV, NULL) != 0) {
		return report_mount_error("unable to mount private procfs at", "/proc");
	}

	return bind_mount_plan_mount(binds);
}

static pid_t clone_container_into_cgroup(int cgroup_fd)
{
	struct clone_args args = {
		.flags = CLONE_INTO_CGROUP | CLONE_NEWPID | CLONE_NEWNS | CLONE_NEWUTS |
			CLONE_NEWIPC | CLONE_NEWCGROUP,
		.exit_signal = SIGCHLD,
		.cgroup = (unsigned long long)cgroup_fd,
	};

	return (pid_t)syscall(SYS_clone3, &args, sizeof(args));
}

/* rmdir removes the cgroup's name before the CPU controller's asynchronous
 * css_released callback unlinks its task group. Return reservations while the
 * controls are still accessible, so an immediate replacement cannot be charged
 * alongside its dying predecessor. The caller has already stopped PID 1. */
static int release_cgroup_runtime(const char *name)
{
	char path[PATH_MAX], text[64];
	struct runtime_config runtime = { 0 };
	int failure = 0;

	if (domain_path(CG_ROOT, name, "cpu.runtime_us", path) != 0 ||
	    read_runtime(path, &runtime) != 0)
		return -1;
	for (size_t i = 0; i < runtime.count; i++) {
		if (runtime.overrides[i].runtime == 0)
			continue;
		snprintf(text, sizeof(text), "%u 0", runtime.overrides[i].cpu);
		if (write_text(path, text) != 0) {
			failure = errno;
			break;
		}
	}
	if (!failure && runtime.default_runtime && write_u64(path, 0) != 0)
		failure = errno;
	free_runtime(&runtime);
	if (!failure && read_runtime(path, &runtime) != 0)
		failure = errno;
	if (!failure && max_runtime(&runtime) != 0)
		failure = EIO;
	free_runtime(&runtime);
	if (failure) {
		errno = failure;
		return -1;
	}
	return 0;
}

/* Remove only resources owned by this invocation. Preserve ownership metadata
 * if the cgroup cannot be removed, so observation can still report the orphan. */
static int cleanup_cgroup(const char *name)
{
	char path[PATH_MAX];

	snprintf(path, sizeof(path), "%s/%s", CG_ROOT, name);
	for (int retry = 0; retry < 100; retry++) {
		if (release_cgroup_runtime(name) == 0 || errno == ENOENT) {
			if (rmdir(path) == 0 || errno == ENOENT)
				return 0;
			if (errno != EBUSY)
				return -1;
		} else if (errno != EBUSY) {
			return -1;
		}

		if (cgroup_kill(name) != 0) {
			return -1;
		}

		usleep(10000);
	}

	errno = EBUSY;
	return -1;
}

static int cleanup_metadata(const char *name)
{
	char path[PATH_MAX];
	const char *files[] = {
		"main.pid", "main.pid.tmp", "contract", "contract.tmp",
		"contract.saved", "contract.saved.tmp", "state", "state.tmp",
		"control.sock", "control.lock", DOMAIN_PRIVILEGED_MARKER
	};

	for (size_t i = 0; i < sizeof(files) / sizeof(files[0]); i++) {
		snprintf(path, sizeof(path), "%s/%s/%s", DOMAIN_ROOT, name, files[i]);
		if (unlink(path) != 0 && errno != ENOENT) {
			return -1;
		}
	}

	snprintf(path, sizeof(path), "%s/%s", DOMAIN_ROOT, name);
	return rmdir(path);
}

static int write_meta(const char *name, pid_t pid, unsigned long long starttime)
{
	char temporary[PATH_MAX], final[PATH_MAX], text[128];
	int fd, result, saved;

	snprintf(temporary, sizeof(temporary), "%s/%s/main.pid.tmp", DOMAIN_ROOT, name);
	snprintf(final, sizeof(final), "%s/%s/main.pid", DOMAIN_ROOT, name);
	snprintf(text, sizeof(text), "%d %llu", (int)pid, starttime);
	fd = open(temporary, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
	if (fd < 0) {
		return -1;
	}

	ssize_t n;
	size_t length = strlen(text);

	do {
		n = write(fd, text, length);
	} while (n < 0 && errno == EINTR);
	result = n == (ssize_t)length ? 0 : -1;
	saved = n < 0 ? errno : EIO;
	if (close(fd) != 0 && result == 0) {
		result = -1;
		saved = errno;
	}

	if (result == 0) {
		result = rename(temporary, final);
	} else {
		errno = saved;
	}

	return result;
}

struct domain_instance {
	pid_t pid;
	int pid_fd;
	int own_cgroup;
};

static int remove_main_meta(const char *name)
{
	char path[PATH_MAX];
	const char *files[] = { "main.pid", "main.pid.tmp" };

	for (size_t i = 0; i < sizeof(files) / sizeof(files[0]); i++) {
		if (domain_path(DOMAIN_ROOT, name, files[i], path) != 0 ||
		    (unlink(path) != 0 && errno != ENOENT))
			return -1;
	}
	return 0;
}

/* Keep domain metadata and storage ownership independent of an instance.
 * On cleanup failure own_cgroup remains set so another reset/kill can retry. */
static int stop_instance(const char *name, struct domain_instance *instance,
			 tgbs_exit_status_t *status)
{
	int failure = 0, child_status;
	pid_t waited;

	if (instance->pid > 0) {
		if (cgroup_kill(name) != 0)
			failure = errno;
		if (kill(instance->pid, SIGKILL) != 0 && errno != ESRCH && !failure)
			failure = errno;
		do {
			waited = waitpid(instance->pid, &child_status, 0);
		} while (waited < 0 && errno == EINTR);
		if (waited < 0 && !failure)
			failure = errno;
		if (waited > 0 && status != NULL) {
			if (WIFEXITED(child_status)) {
				status->exited = 1;
				status->exit_code = WEXITSTATUS(child_status);
			} else if (WIFSIGNALED(child_status)) {
				status->term_signal = WTERMSIG(child_status);
			}
		}
		instance->pid = -1;
	}
	if (instance->pid_fd >= 0)
		close(instance->pid_fd);
	instance->pid_fd = -1;
	if (instance->own_cgroup) {
		if (cleanup_cgroup(name) == 0)
			instance->own_cgroup = 0;
		else if (!failure)
			failure = errno;
	}
	if (remove_main_meta(name) != 0 && !failure)
		failure = errno;
	if (failure) {
		errno = failure;
		return -1;
	}
	return 0;
}

static int wait_startup(int error_fd, int cancel_fd)
{
	struct pollfd fds[] = {
		{ .fd = error_fd, .events = POLLIN },
		{ .fd = cancel_fd, .events = POLLIN }
	};
	int error, result;
	ssize_t length;

	for (;;) {
		do {
			result = poll(fds, 2, -1);
		} while (result < 0 && errno == EINTR);
		if (result < 0)
			return -1;
		if (fds[1].revents) {
			errno = fds[1].revents & POLLNVAL ? EBADF : ECANCELED;
			return -1;
		}
		if (!fds[0].revents)
			continue;
		do {
			length = read(error_fd, &error, sizeof(error));
		} while (length < 0 && errno == EINTR);
		if (length == 0)
			return 0;
		if (length < 0)
			return -1;
		errno = length == sizeof(error) && error > 0 ? error : EPROTO;
		return -1;
	}
}

static int configure_initial(const tgbs_domain_spec_t *spec)
{
	char path[PATH_MAX], memory_max[32], pids_max[32];
	unsigned long long actual;
	struct runtime_config runtime = { 0 };

	if (limit_text(spec->memory_max, memory_max) != 0 ||
	    limit_text(spec->pids_max, pids_max) != 0 ||
	    configure_domain_cpus(spec->name, spec->cpus ? spec->cpus : "inherit") != 0 ||
	    configure_domain_limit(spec->name, "memory.max", memory_max) != 0 ||
	    configure_domain_limit(spec->name, "pids.max", pids_max) != 0 ||
	    domain_path(CG_ROOT, spec->name, "cpu.period_us", path) != 0 ||
	    write_u64(path, spec->period_us) != 0 || read_u64(path, &actual) != 0)
		return -1;
	if (actual != spec->period_us) {
		errno = EIO;
		return -1;
	}
	if (domain_path(CG_ROOT, spec->name, "cpu.runtime_us", path) != 0 ||
	    write_u64(path, spec->runtime_us) != 0 || read_runtime(path, &runtime) != 0)
		return -1;
	actual = runtime.default_runtime;
	free_runtime(&runtime);
	if (actual != spec->runtime_us) {
		errno = EIO;
		return -1;
	}
	if (spec->reclaim >= 0 && configure_domain_reclaim(spec->name, spec->reclaim) != 0)
		return -1;
	return 0;
}

/* One real launch attempt; no admission dry run. The caller retains the
 * original launch spec, rootfs layers, storage lock, and runtime directory. */
static int start_instance(const tgbs_domain_spec_t *spec, struct rootfs_plan *rootfs,
			  const struct domain_contract *resources,
			  struct domain_instance *instance, int operation_fd,
			  int listener, int client)
{
	struct channel_mount_plan channels = { 0 };
	struct bind_mount_plan binds = { 0 };
	struct domain_contract initial = { 0 };
	char path[PATH_MAX];
	int topology_fd = -1, cgroup_fd = -1, startup_fd = -1, management_fd = -1;
	int self_socket_fd = -1;
	int error_pipe[2] = { -1, -1 }, failure = 0;
	unsigned long long starttime;
	uint64_t token = 1;

	for (size_t i = 0; i < spec->bind_count; i++)
		if (bind_mount_plan_add(&binds, &spec->binds[i]) != 0)
			goto fail;
	if (bind_mount_plan_prepare(&binds) != 0)
		goto fail;
	if (domain_path(DOMAIN_ROOT, spec->name, "control.sock", path) != 0)
		goto fail;
	self_socket_fd = clone_readonly_mount(path);
	if (self_socket_fd < 0)
		goto fail;
	if (spec->privileged) {
		management_fd = clone_readonly_mount(DOMAIN_ROOT);
		if (management_fd < 0)
			goto fail;
	}
	topology_fd = channel_topology_lock(1);
	if (topology_fd < 0 || channel_mount_plan_prepare(spec->name, &channels) != 0)
		goto fail;
	if (domain_path(CG_ROOT, spec->name, "", path) != 0 || mkdir(path, 0755) != 0)
		goto fail;
	instance->own_cgroup = 1;
	if (resources != NULL) {
		if (domain_contract_apply(spec->name, resources) != 0)
			goto fail;
	} else {
		if (configure_initial(spec) != 0 || domain_contract_capture(spec, &initial) != 0 ||
		    domain_contract_write(spec->name, &initial) != 0)
			goto fail;
	}
	cgroup_fd = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (cgroup_fd < 0 || pipe2(error_pipe, O_CLOEXEC) != 0)
		goto fail;
	startup_fd = eventfd(0, EFD_CLOEXEC);
	if (startup_fd < 0)
		goto fail;
	instance->pid = clone_container_into_cgroup(cgroup_fd);
	if (instance->pid < 0)
		goto fail;
	if (instance->pid == 0) {
		child_prepare();
		close(error_pipe[0]);
		close(cgroup_fd);
		close(operation_fd);
		close(listener);
		if (client >= 0)
			close(client);
		ssize_t length;
		do {
			length = read(startup_fd, &token, sizeof(token));
		} while (length < 0 && errno == EINTR);
		if (length != sizeof(token))
			child_fail(error_pipe[1], length < 0 ? errno : EIO);
		close(startup_fd);
		if (setup_container_mounts(&channels, rootfs, &binds) != 0 ||
		    setup_domain_identity(spec->name) != 0 || setup_self_socket(self_socket_fd) != 0)
			child_fail(error_pipe[1], errno);
		close(self_socket_fd);
		if (management_fd >= 0) {
			if (mkdir(DOMAIN_ROOT, 0755) != 0 ||
			    move_mount_to_path(management_fd, DOMAIN_ROOT) != 0)
				child_fail(error_pipe[1], errno);
			close(management_fd);
		}
		channel_mount_plan_close(&channels);
		bind_mount_plan_close(&binds);
		rootfs_plan_close(rootfs);
		channel_topology_unlock(topology_fd);
		if (spec->hostname && sethostname(spec->hostname, strlen(spec->hostname)) != 0)
			child_fail(error_pipe[1], errno);
		if (drop_cap_sys_admin() != 0)
			child_fail(error_pipe[1], errno);
		execvp(spec->argv[0], spec->argv);
		child_fail(error_pipe[1], errno);
	}
	close(error_pipe[1]);
	error_pipe[1] = -1;
	instance->pid_fd = (int)syscall(SYS_pidfd_open, instance->pid, 0);
	if (instance->pid_fd < 0 || read_starttime(instance->pid, &starttime) != 0 ||
	    write_meta(spec->name, instance->pid, starttime) != 0)
		goto fail;
	if (write(startup_fd, &token, sizeof(token)) != sizeof(token))
		goto fail;
	if (wait_startup(error_pipe[0], spec->cancel_fd) != 0)
		goto fail;
	goto out;

fail:
	failure = errno ? errno : EIO;
out:
	if (error_pipe[0] >= 0)
		close(error_pipe[0]);
	if (error_pipe[1] >= 0)
		close(error_pipe[1]);
	if (startup_fd >= 0)
		close(startup_fd);
	if (cgroup_fd >= 0)
		close(cgroup_fd);
	if (management_fd >= 0)
		close(management_fd);
	if (self_socket_fd >= 0)
		close(self_socket_fd);
	channel_mount_plan_close(&channels);
	bind_mount_plan_close(&binds);
	channel_topology_unlock(topology_fd);
	domain_contract_free(&initial);
	if (failure) {
		errno = failure;
		return -1;
	}
	return 0;
}

static int request_error(const struct domain_request *request, size_t size,
			 const struct domain_peer *peer)
{
	unsigned int flags = request->flags;

	if (request->version != 1 || request->reserved)
		return EINVAL;
	if (request->operation == DOMAIN_RESET) {
		if (size || (flags & ~(TGBS_RESET_KEEP | TGBS_DOMAIN_SELF | TGBS_RESET_HOST)))
			return EINVAL;
		if (flags & TGBS_RESET_HOST) {
			if (flags != TGBS_RESET_HOST || request->generation)
				return EINVAL;
			return peer->own_domain && peer->role == DOMAIN_PEER_PRIVILEGED ? 0 : EPERM;
		}
	} else if ((request->operation == DOMAIN_KILL && size) ||
		   (flags && (flags != TGBS_DOMAIN_SELF ||
			      (request->operation != DOMAIN_KILL && request->operation != DOMAIN_PAUSE)))) {
		return EINVAL;
	}
	if (flags & TGBS_DOMAIN_SELF) {
		if (size || request->generation)
			return EINVAL;
		return peer->own_domain ? 0 : EPERM;
	}
	if (!peer->same_uid || peer->role == DOMAIN_PEER_STANDARD ||
	    (request->operation == DOMAIN_KILL && peer->role != DOMAIN_PEER_HOST))
		return EPERM;
	return 0;
}

static int reboot_host(void)
{
	char *const argv[] = { "reboot", NULL };
	char *const env[] = { "PATH=/usr/sbin:/usr/bin:/sbin:/bin", NULL };
	pid_t child, result;
	int status;
	int error = posix_spawn(&child, "/sbin/reboot", NULL, NULL, argv, env);

	if (error)
		return error;
	do {
		result = waitpid(child, &status, 0);
	} while (result < 0 && errno == EINTR);
	if (result < 0)
		return errno;
	return WIFEXITED(status) && WEXITSTATUS(status) == 0 ? 0 : EIO;
}

int tgbs_domain_run(const tgbs_domain_spec_t *spec, tgbs_exit_status_t *status)
{
	struct rootfs_plan rootfs = { -1, -1, -1, -1, -1 };
	struct domain_instance instance = { .pid = -1, .pid_fd = -1 };
	char path[PATH_MAX], limit[32];
	int own_metadata = 0, operation_fd = -1, listener = -1;
	int client = -1, kill_client = -1, locked = 0, failure = 0, reset_failed = 0;
	uint64_t generation = 1;
	struct domain_message *message = NULL;

	if (status == NULL) {
		errno = EINVAL;
		return -1;
	}
	memset(status, 0, sizeof(*status));
	if (spec == NULL || !valid_domain_name(spec->name) || spec->argv == NULL ||
	    spec->argv[0] == NULL || !spec->argv[0][0] || spec->runtime_us == 0 ||
	    spec->period_us == 0 || spec->runtime_us > spec->period_us || spec->reclaim < -1 ||
	    spec->reclaim > 1 || (spec->ephemeral != 0 && spec->ephemeral != 1) ||
	    (spec->privileged != 0 && spec->privileged != 1) ||
	    (spec->bind_count && spec->binds == NULL) || spec->cancel_fd < -1 ||
	    (spec->hostname && (!spec->hostname[0] || strlen(spec->hostname) > 64))) {
		errno = EINVAL;
		return -1;
	}
	if (limit_text(spec->memory_max, limit) != 0 || limit_text(spec->pids_max, limit) != 0)
		return -1;
	if (spec->cancel_fd >= 0 && fcntl(spec->cancel_fd, F_GETFD) < 0)
		return -1;
	if (spec->cpus && strcmp(spec->cpus, "inherit") != 0) {
		struct cpu_list cpus = { 0 };
		if (parse_cpu_list(spec->cpus, &cpus) != 0)
			return -1;
		free_cpu_list(&cpus);
	}
	if (tgbs_is_domain()) {
		errno = EPERM;
		return -1;
	}
	message = malloc(sizeof(*message));
	if (!message)
		return -1;
	if (verify_cgroup_env() != 0 || rootfs_plan_prepare(spec->name, spec->ephemeral, &rootfs) != 0)
		goto fail;
	if (mkdir_if_missing(DOMAIN_ROOT, 0755) != 0 ||
	    domain_path(DOMAIN_ROOT, spec->name, "", path) != 0 || mkdir(path, 0755) != 0)
		goto fail;
	own_metadata = 1;
	if (spec->privileged) {
		if (domain_path(DOMAIN_ROOT, spec->name, DOMAIN_PRIVILEGED_MARKER, path) != 0)
			goto fail;
		int marker = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
		if (marker < 0)
			goto fail;
		close(marker);
	}
	if (domain_path(DOMAIN_ROOT, spec->name, "control.lock", path) != 0)
		goto fail;
	operation_fd = open(path, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
	if (operation_fd < 0 || flock(operation_fd, LOCK_EX) != 0)
		goto fail;
	locked = 1;
	listener = domain_control_listen(spec->name);
	if (listener < 0 || domain_run_state_write(spec->name, TGBS_DOMAIN_INITIALIZING, 0,
						 generation) != 0)
		goto fail;
	if (start_instance(spec, &rootfs, NULL, &instance, operation_fd, listener, -1) != 0) {
		if (errno == ECANCELED) {
			status->cancelled = 1;
			goto out;
		}
		goto fail;
	}
	if (domain_run_state_write(spec->name, TGBS_DOMAIN_RUNNING, 0, generation) != 0)
		goto fail;
	flock(operation_fd, LOCK_UN);
	locked = 0;

	for (;;) {
		struct pollfd fds[] = {
			{ .fd = instance.pid_fd, .events = POLLIN },
			{ .fd = spec->cancel_fd, .events = POLLIN },
			{ .fd = client < 0 ? listener : -1, .events = POLLIN },
			{ .fd = client, .events = POLLIN }
		};
		int result;
		do {
			/* A silent connection must not reserve control indefinitely. */
			result = poll(fds, 4, client < 0 ? -1 : 1000);
		} while (result < 0 && errno == EINTR);
		if (result < 0)
			goto fail;
		if (result == 0) {
			domain_control_reply(client, ETIMEDOUT);
			client = -1;
			continue;
		}
		if (fds[1].revents) {
			if (fds[1].revents & POLLNVAL) {
				errno = EBADF;
				goto fail;
			}
			status->cancelled = 1;
			break;
		}
		if (fds[2].revents & POLLIN) {
			client = domain_control_accept(listener, spec->name);
			if (client < 0 && errno != EAGAIN && errno != EWOULDBLOCK &&
			    errno != EINTR && errno != ECONNABORTED && errno != EPERM)
				goto fail;
			continue;
		}
		if (fds[3].revents) {
			struct domain_request *request = &message->request;
			struct domain_peer peer;
			size_t size;
			int error = 0;

			if (domain_control_receive(client, spec->name, message, &size, &peer) != 0) {
				if (errno == EAGAIN || errno == EWOULDBLOCK)
					continue;
				error = errno;
			} else {
				error = request_error(request, size, &peer);
			}
			if (error) {
				domain_control_reply(client, error);
				client = -1;
				continue;
			}
			if (request->operation == DOMAIN_INSPECT) {
				size_t reply_size = 0;
				if (domain_inspect_pack(message->data, size, message->data, &reply_size) != 0)
					error = errno;
				domain_control_reply_data(client, error, message->data, reply_size);
				client = -1;
				continue;
			}
			if (request->operation == DOMAIN_RESET && (request->flags & TGBS_RESET_HOST)) {
				domain_control_reply(client, reboot_host());
				client = -1;
				continue;
			}
			/* A self request has already been tied to the live instance by
			 * the sender's cgroup and PID namespace. */
			if (!(request->flags & TGBS_DOMAIN_SELF) && request->generation != generation)
				error = EBUSY;
			else if (flock(operation_fd, LOCK_EX | LOCK_NB) != 0)
				error = errno == EWOULDBLOCK ? EBUSY : errno;
			if (error) {
				domain_control_reply(client, error);
				client = -1;
				continue;
			}
			locked = 1;
			if (request->operation == DOMAIN_KILL) {
				kill_client = client;
				client = -1;
				break;
			}
			if (request->operation != DOMAIN_RESET) {
				if (domain_resource_apply(spec->name, request->operation, message->data, size) != 0)
					error = errno;
				flock(operation_fd, LOCK_UN);
				locked = 0;
				domain_control_reply(client, error);
				client = -1;
				continue;
			}
			struct domain_contract current = { 0 }, target = { 0 };
			if (!reset_failed) {
				/* Capture configured CPUs, not cpuset.cpus.effective: --keep
				 * preserves the currently installed CPU selection. */
				tgbs_domain_spec_t capture = { .name = spec->name, .cpus = "" };
				if (domain_contract_capture(&capture, &current) != 0 ||
				    domain_contract_save(spec->name, &current) != 0)
					error = errno;
			}
			if (!error) {
				result = request->flags & TGBS_RESET_KEEP ?
					domain_contract_read_saved(spec->name, &target) :
					domain_contract_read(spec->name, &target);
				if (result != 0)
					error = errno;
			}
			if (!error && generation == UINT64_MAX)
				error = EOVERFLOW;
			if (!error && domain_run_state_write(spec->name, TGBS_DOMAIN_RESETTING,
							    0, generation + 1) != 0)
				error = errno;
			if (!error) {
				generation++;
				if (stop_instance(spec->name, &instance, NULL) != 0 ||
				    start_instance(spec, &rootfs, &target, &instance,
							   operation_fd, listener, client) != 0 ||
				    domain_run_state_write(spec->name, TGBS_DOMAIN_RUNNING,
							   0, generation) != 0) {
					error = errno;
					stop_instance(spec->name, &instance, NULL);
					reset_failed = 1;
				} else {
					reset_failed = 0;
				}
			}
			if (error && reset_failed &&
			    domain_run_state_write(spec->name, TGBS_DOMAIN_RESET_FAILED,
						   error, generation) != 0)
				error = errno;
			domain_contract_free(&current);
			domain_contract_free(&target);
			/* Release before acknowledging: an immediate retry with KEEP
			 * must not race the previous attempt's operation lock. */
			flock(operation_fd, LOCK_UN);
			locked = 0;
			domain_control_reply(client, error);
			client = -1;
			continue;
		}
		if (fds[0].revents) {
			/* A normal entrypoint exit still ends the domain; only a reset
			 * startup failure leaves an idle runner for recovery. */
			break;
		}
	}
	goto out;

fail:
	failure = errno ? errno : EIO;
out:
	free(message);
	if (listener >= 0)
		close(listener);
	if (operation_fd >= 0 && !locked) {
		int result;
		do {
			result = flock(operation_fd, LOCK_EX);
		} while (result < 0 && errno == EINTR);
		if (result < 0 && !failure)
			failure = errno;
	}
	if (own_metadata) {
		if (stop_instance(spec->name, &instance, status) != 0)
			status->cleanup_errno = errno;
		if (!status->cleanup_errno && cleanup_metadata(spec->name) != 0)
			status->cleanup_errno = errno;
	}
	if (operation_fd >= 0)
		close(operation_fd);
	rootfs_plan_close(&rootfs);
	if (!status->exited && !status->term_signal)
		status->exited = 1;
	if (!failure)
		failure = status->cleanup_errno;
	domain_control_reply(kill_client, failure);
	domain_control_reply(client, failure ? failure : ESHUTDOWN);
	if (failure) {
		errno = failure;
		return -1;
	}
	return 0;
}
