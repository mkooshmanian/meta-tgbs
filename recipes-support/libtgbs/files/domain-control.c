/* SPDX-License-Identifier: MIT */
#define _GNU_SOURCE
#include "internal.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

int domain_operation_lock(const char *name)
{
	char path[PATH_MAX];
	int fd, saved;

	if (!valid_domain_name(name)) {
		errno = EINVAL;
		return -1;
	}
	if (domain_path(DOMAIN_ROOT, name, "control.lock", path) != 0)
		return -1;
	fd = open(path, O_RDWR | O_CLOEXEC | O_NOFOLLOW);
	if (fd < 0)
		return -1;
	if (flock(fd, LOCK_EX | LOCK_NB) == 0)
		return fd;
	saved = errno == EWOULDBLOCK ? EBUSY : errno;
	close(fd);
	errno = saved;
	return -1;
}

/* Resolve a long domain name through its directory descriptor, keeping the
 * sockaddr below Linux's UNIX socket path limit without changing cwd. */
static int socket_address(const char *name, struct sockaddr_un *address)
{
	char path[PATH_MAX];
	int directory;

	if (!valid_domain_name(name)) {
		errno = EINVAL;
		return -1;
	}
	if (domain_path(DOMAIN_ROOT, name, "", path) != 0)
		return -1;
	directory = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
	if (directory < 0)
		return -1;
	memset(address, 0, sizeof(*address));
	address->sun_family = AF_UNIX;
	snprintf(address->sun_path, sizeof(address->sun_path),
		 "/proc/self/fd/%d/control.sock", directory);
	return directory;
}

int domain_control_listen(const char *name)
{
	struct sockaddr_un address;
	int directory = socket_address(name, &address);
	int fd = -1, saved;

	if (directory < 0)
		return -1;
	fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
	if (fd < 0 || bind(fd, (struct sockaddr *)&address, sizeof(address)) != 0 ||
	    fchmodat(directory, "control.sock", 0600, 0) != 0 || listen(fd, 8) != 0) {
		saved = errno;
		if (fd >= 0)
			close(fd);
		close(directory);
		errno = saved;
		return -1;
	}
	close(directory);
	return fd;
}

static int check_peer(int fd)
{
	struct ucred peer;
	socklen_t length = sizeof(peer);

	if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &length) != 0)
		return -1;
	if (length != sizeof(peer) || peer.uid != geteuid()) {
		errno = EPERM;
		return -1;
	}
	return 0;
}

int domain_control_accept(int listener)
{
	int fd = accept4(listener, NULL, NULL, SOCK_CLOEXEC | SOCK_NONBLOCK);
	int saved;

	if (fd < 0)
		return -1;
	if (check_peer(fd) == 0)
		return fd;
	saved = errno;
	close(fd);
	errno = saved;
	return -1;
}

void domain_control_reply(int client, int error)
{
	int saved = errno;
	int32_t reply = error;
	ssize_t length;

	if (client < 0)
		return;
	do {
		length = send(client, &reply, sizeof(reply), MSG_NOSIGNAL);
	} while (length < 0 && errno == EINTR);
	close(client);
	errno = saved;
}

int domain_control_request(const char *name, unsigned int operation, unsigned int flags)
{
	struct sockaddr_un address;
	struct domain_request request = { .version = 1, .operation = operation, .flags = flags };
	tgbs_domain_state_t state;
	char descriptor[32];
	int directory = socket_address(name, &address);
	int fd = -1, saved, error = 0, reset_error, probe;
	int32_t reply;
	ssize_t length;

	if (directory < 0)
		return -1;
	probe = domain_operation_lock(name);
	if (probe < 0) {
		error = errno;
		goto out;
	}
	/* Read state and connect through the same retained directory. Reusing a
	 * name after teardown must never redirect an old request to a new domain. */
	snprintf(descriptor, sizeof(descriptor), "%d", directory);
	if (domain_run_state_read_at("/proc/self/fd", descriptor, &state, &reset_error,
				     &request.generation) != 0) {
		error = errno;
	}
	close(probe);
	if (error)
		goto out;
	fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
	if (fd < 0 || connect(fd, (struct sockaddr *)&address, sizeof(address)) != 0 ||
	    check_peer(fd) != 0) {
		error = errno;
		goto out;
	}
	do {
		length = send(fd, &request, sizeof(request), MSG_NOSIGNAL);
	} while (length < 0 && errno == EINTR);
	if (length != sizeof(request)) {
		error = length < 0 ? errno : EPROTO;
		goto out;
	}
	do {
		length = recv(fd, &reply, sizeof(reply), MSG_TRUNC);
	} while (length < 0 && errno == EINTR);
	if (length != sizeof(reply))
		error = length < 0 ? errno : EPROTO;
	else
		error = reply >= 0 ? reply : EPROTO;

out:
	saved = error;
	if (fd >= 0)
		close(fd);
	close(directory);
	if (saved) {
		errno = saved;
		return -1;
	}
	return 0;
}

int domain_run_state_write(const char *name, tgbs_domain_state_t state, int error,
			    uint64_t generation)
{
	char path[PATH_MAX], temporary[PATH_MAX], text[128];
	unsigned long long starttime;
	int fd, saved, length;
	ssize_t written;

	if (domain_path(DOMAIN_ROOT, name, "state", path) != 0 ||
	    domain_path(DOMAIN_ROOT, name, "state.tmp", temporary) != 0 ||
	    read_starttime(getpid(), &starttime) != 0)
		return -1;
	length = snprintf(text, sizeof(text), "1 %ld %llu %u %d %llu\n",
			  (long)getpid(), starttime, (unsigned int)state, error,
			  (unsigned long long)generation);
	fd = open(temporary, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
	if (fd < 0)
		return -1;
	do {
		written = write(fd, text, (size_t)length);
	} while (written < 0 && errno == EINTR);
	saved = written == length ? 0 : (written < 0 ? errno : EIO);
	if (close(fd) != 0 && saved == 0)
		saved = errno;
	if (saved == 0 && rename(temporary, path) != 0)
		saved = errno;
	if (saved) {
		unlink(temporary);
		errno = saved;
		return -1;
	}
	return 0;
}

int domain_run_state_read_at(const char *root, const char *name,
			     tgbs_domain_state_t *state, int *error, uint64_t *generation)
{
	char path[PATH_MAX], extra;
	unsigned int format, value;
	int pid, failure, parsed;
	unsigned long long starttime, actual, serial;
	FILE *file;

	if (domain_path(root, name, "state", path) != 0)
		return -1;
	file = fopen(path, "re");
	if (file == NULL)
		return -1;
	parsed = fscanf(file, "%u %d %llu %u %d %llu %c", &format, &pid, &starttime, &value,
			&failure, &serial, &extra);
	fclose(file);
	if (parsed != 6 || format != 1 || pid <= 0 || failure < 0 || serial == 0 ||
	    value > TGBS_DOMAIN_RESET_FAILED) {
		errno = EINVAL;
		return -1;
	}
	if (read_starttime(pid, &actual) != 0 || actual != starttime) {
		errno = ESTALE;
		return -1;
	}
	*state = (tgbs_domain_state_t)value;
	*error = failure;
	*generation = serial;
	return 0;
}
