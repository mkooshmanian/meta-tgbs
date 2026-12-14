/* SPDX-License-Identifier: MIT */
#define _GNU_SOURCE
#include "internal.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

/* The target kernel has this option even with older userspace headers. */
#ifndef SO_PEERPIDFD
#define SO_PEERPIDFD 77
#endif

static int read_run_state(const char *root, const char *name, int verify_runner,
			  tgbs_domain_state_t *state, int *error, uint64_t *generation);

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

	if (name && !valid_domain_name(name)) {
		errno = EINVAL;
		return -1;
	}
	if (name && domain_path(DOMAIN_ROOT, name, "", path) != 0)
		return -1;
	directory = open(name ? path : RUN_ROOT, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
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
	int fd = -1, saved, enabled = 1;

	if (directory < 0)
		return -1;
	fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
	if (fd < 0 || setsockopt(fd, SOL_SOCKET, SO_PASSCRED, &enabled, sizeof(enabled)) != 0 ||
	    bind(fd, (struct sockaddr *)&address, sizeof(address)) != 0 ||
	    fchmodat(directory, "control.sock", 0666, 0) != 0 || listen(fd, 8) != 0) {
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

static int peer_credentials(int fd, struct ucred *peer)
{
	socklen_t length = sizeof(*peer);

	if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, peer, &length) != 0)
		return -1;
	if (length != sizeof(*peer)) {
		errno = EPERM;
		return -1;
	}
	return 0;
}

static int pid_namespace(pid_t pid)
{
	char path[64];

	snprintf(path, sizeof(path), "/proc/%ld/ns/pid", (long)pid);
	return open(path, O_RDONLY | O_CLOEXEC);
}

static int same_namespace(const struct stat *a, const struct stat *b)
{
	return a->st_dev == b->st_dev && a->st_ino == b->st_ino;
}

int domain_has_privileged_marker(const char *root, const char *name, struct stat *marker)
{
	char path[PATH_MAX];

	return domain_path(root, name, DOMAIN_PRIVILEGED_MARKER, path) == 0 &&
		lstat(path, marker) == 0 && S_ISREG(marker->st_mode) && !(marker->st_mode & 022);
}

static int domain_peer(pid_t pid, const struct stat *peer_ns, const char *target,
		       struct domain_peer *identity)
{
	char path[PATH_MAX], cgroup[sizeof("0::/") + TGBS_DOMAIN_NAME_SIZE];
	const char *name = cgroup + sizeof("0::/") - 1;
	unsigned long long recorded, actual;
	struct stat marker, leader_ns;
	pid_t leader;
	int ns, match;

	snprintf(path, sizeof(path), "/proc/%ld/cgroup", (long)pid);
	if (read_text(path, cgroup, sizeof(cgroup)) != 0 ||
	    strncmp(cgroup, "0::/", sizeof("0::/") - 1) != 0 ||
	    !valid_domain_name(name) ||
	    read_main_meta(DOMAIN_ROOT, name, &leader, &recorded) != 0)
		return 0;

	ns = pid_namespace(leader);
	if (ns < 0)
		return 0;
	match = fstat(ns, &leader_ns) == 0 && same_namespace(peer_ns, &leader_ns) &&
		read_starttime(leader, &actual) == 0 && actual == recorded;
	close(ns);
	if (match) {
		identity->role = domain_has_privileged_marker(DOMAIN_ROOT, name, &marker) &&
			marker.st_uid == geteuid() ? DOMAIN_PEER_PRIVILEGED : DOMAIN_PEER_STANDARD;
		identity->own_domain = strcmp(target, name) == 0;
	}
	return match;
}

static int authorize_peer(int client, pid_t sender, const char *target,
			  struct domain_peer *identity)
{
	struct ucred peer;
	struct stat host_ns, peer_ns;
	struct pollfd live = { .fd = -1, .events = POLLIN };
	socklen_t length = sizeof(live.fd);
	int ns = -1, allowed = 0;

	/* The message must come from the connection's creator. The socket's
	 * pidfd prevents a recycled PID from inheriting that identity. */
	if (peer_credentials(client, &peer) != 0 || sender <= 0 || peer.pid != sender ||
	    getsockopt(client, SOL_SOCKET, SO_PEERPIDFD, &live.fd, &length) != 0)
		goto out;
	if (length != sizeof(live.fd) || live.fd < 0)
		goto out;
	ns = pid_namespace(peer.pid);
	if (ns < 0 || fstat(ns, &peer_ns) != 0 || stat("/proc/self/ns/pid", &host_ns) != 0)
		goto out;
	*identity = (struct domain_peer){ .same_uid = peer.uid == geteuid() };
	if (same_namespace(&peer_ns, &host_ns)) {
		identity->role = DOMAIN_PEER_HOST;
		allowed = identity->same_uid;
	} else {
		allowed = domain_peer(peer.pid, &peer_ns, target, identity) &&
			(identity->same_uid || identity->own_domain);
	}
	if (poll(&live, 1, 0) != 0)
		allowed = 0;

out:
	if (ns >= 0)
		close(ns);
	if (live.fd >= 0)
		close(live.fd);
	if (!allowed) {
		errno = EPERM;
		return -1;
	}
	return 0;
}

int domain_control_accept(int listener, const char *target)
{
	int client = accept4(listener, NULL, NULL, SOCK_CLOEXEC | SOCK_NONBLOCK);
	struct domain_peer identity;
	struct ucred peer;

	if (client < 0)
		return -1;
	/* Only members of the target domain may use the socket with a
	 * different UID. Drop other such callers before waiting for a request. */
	if (peer_credentials(client, &peer) != 0 ||
	    (peer.uid != geteuid() && authorize_peer(client, peer.pid, target, &identity) != 0)) {
		close(client);
		errno = EPERM;
		return -1;
	}
	return client;
}

int domain_control_receive(int client, const char *target, struct domain_message *message,
			   size_t *size, struct domain_peer *peer)
{
	union {
		struct cmsghdr align;
		unsigned char data[CMSG_SPACE(sizeof(struct ucred))];
	} control;
	struct iovec iov = { .iov_base = message, .iov_len = sizeof(*message) };
	struct msghdr msg = { .msg_iov = &iov, .msg_iovlen = 1,
		.msg_control = control.data, .msg_controllen = sizeof(control.data) };
	pid_t sender = 0;
	int unexpected = 0;
	ssize_t length;

	do {
		length = recvmsg(client, &msg, MSG_CMSG_CLOEXEC);
	} while (length < 0 && errno == EINTR);
	if (length < 0)
		return -1;
	for (struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msg); cmsg; cmsg = CMSG_NXTHDR(&msg, cmsg)) {
		if (cmsg->cmsg_level == SOL_SOCKET && cmsg->cmsg_type == SCM_CREDENTIALS &&
		    cmsg->cmsg_len == CMSG_LEN(sizeof(struct ucred))) {
			struct ucred credentials;
			memcpy(&credentials, CMSG_DATA(cmsg), sizeof(credentials));
			sender = credentials.pid;
		} else {
			unexpected = 1;
			if (cmsg->cmsg_level == SOL_SOCKET && cmsg->cmsg_type == SCM_RIGHTS) {
				size_t count = (cmsg->cmsg_len - CMSG_LEN(0)) / sizeof(int);
				for (size_t i = 0; i < count; i++) {
					int fd;
					memcpy(&fd, CMSG_DATA(cmsg) + i * sizeof(fd), sizeof(fd));
					close(fd);
				}
			}
		}
	}
	if (length < (ssize_t)sizeof(message->request) || unexpected ||
	    (msg.msg_flags & (MSG_TRUNC | MSG_CTRUNC))) {
		errno = EINVAL;
		return -1;
	}
	if (authorize_peer(client, sender, target, peer) != 0)
		return -1;
	*size = (size_t)length - sizeof(message->request);
	return 0;
}

void domain_control_reply_data(int client, int error, const void *data, size_t size)
{
	int saved = errno;
	int32_t reply = error;
	struct iovec iov[] = {{ &reply, sizeof(reply) }, { (void *)data, size }};
	struct msghdr msg = { .msg_iov = iov, .msg_iovlen = !error && size ? 2 : 1 };
	ssize_t result;

	if (client < 0)
		return;
	do {
		result = sendmsg(client, &msg, MSG_NOSIGNAL);
	} while (result < 0 && errno == EINTR);
	close(client);
	errno = saved;
}

void domain_control_reply(int client, int error)
{
	domain_control_reply_data(client, error, NULL, 0);
}

static int read_domain_identity(char name[TGBS_DOMAIN_NAME_SIZE])
{
	if (read_text(DOMAIN_SELF_PATH, name, TGBS_DOMAIN_NAME_SIZE) != 0)
		return -1;
	if (!valid_domain_name(name)) {
		errno = EINVAL;
		return -1;
	}
	return 0;
}

int tgbs_is_domain(void)
{
	char name[TGBS_DOMAIN_NAME_SIZE];

	return read_domain_identity(name) == 0;
}

int tgbs_is_privileged_domain(void)
{
	char name[TGBS_DOMAIN_NAME_SIZE];
	struct stat marker;

	return read_domain_identity(name) == 0 &&
		domain_has_privileged_marker(DOMAIN_ROOT, name, &marker);
}

int domain_control_call(const char *name, unsigned int operation, unsigned int flags,
			const void *data, size_t size, void *payload, size_t capacity,
			size_t *reply_size)
{
	struct sockaddr_un address;
	struct domain_request request = { .version = 1, .operation = operation, .flags = flags };
	struct iovec out[] = {{ &request, sizeof(request) }, { (void *)data, size }};
	struct msghdr send_message = { .msg_iov = out, .msg_iovlen = size ? 2 : 1 };
	int32_t reply;
	struct iovec in[] = {{ &reply, sizeof(reply) }, { payload, capacity }};
	struct msghdr received = { .msg_iov = in, .msg_iovlen = capacity ? 2 : 1 };
	tgbs_domain_state_t state;
	char descriptor[32], caller[TGBS_DOMAIN_NAME_SIZE];
	int fd = -1, error = 0, reset_error, probe = -1, directory;
	struct ucred peer;
	ssize_t length;
	int own_socket = (flags & TGBS_DOMAIN_SELF) ||
		(operation == DOMAIN_RESET && (flags & TGBS_RESET_HOST));

	if (size > DOMAIN_CONTROL_DATA_MAX || capacity > DOMAIN_CONTROL_DATA_MAX) {
		errno = EINVAL;
		return -1;
	}
	if (operation == DOMAIN_INSPECT) {
		if (read_domain_identity(caller) != 0)
			return -1;
		name = caller;
	}
	directory = socket_address(own_socket ? NULL : name, &address);
	if (directory < 0)
		return -1;
	if (operation != DOMAIN_INSPECT && !own_socket) {
		int delegated = tgbs_is_privileged_domain();

		if (!delegated) {
			probe = domain_operation_lock(name);
			if (probe < 0) {
				error = errno;
				goto out;
			}
		}
		/* Read state through the same directory used to connect. The
		 * server validates the generation again under its operation lock. */
		snprintf(descriptor, sizeof(descriptor), "%d", directory);
		if (read_run_state("/proc/self/fd", descriptor, !delegated, &state,
				   &reset_error, &request.generation) != 0)
			error = errno;
		if (probe >= 0)
			close(probe);
		if (error)
			goto out;
	}
	fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
	if (fd < 0 || connect(fd, (struct sockaddr *)&address, sizeof(address)) != 0 ||
	    peer_credentials(fd, &peer) != 0) {
		error = errno;
		goto out;
	}
	if (peer.uid != (own_socket ? 0 : geteuid())) {
		error = EPERM;
		goto out;
	}
	do {
		length = sendmsg(fd, &send_message, MSG_NOSIGNAL);
	} while (length < 0 && errno == EINTR);
	if (length != (ssize_t)(sizeof(request) + size)) {
		error = length < 0 ? errno : EPROTO;
		goto out;
	}
	do {
		length = recvmsg(fd, &received, 0);
	} while (length < 0 && errno == EINTR);
	if (length < (ssize_t)sizeof(reply) || (received.msg_flags & MSG_TRUNC))
		error = length < 0 ? errno : EPROTO;
	else if (reply > 0 && length == sizeof(reply))
		error = reply;
	else if (reply)
		error = EPROTO;
	else if (reply_size)
		*reply_size = (size_t)length - sizeof(reply);

out:
	if (fd >= 0)
		close(fd);
	close(directory);
	if (error) {
		errno = error;
		return -1;
	}
	return 0;
}

int domain_control_request(const char *name, unsigned int operation, unsigned int flags)
{
	return domain_control_call(name, operation, flags, NULL, 0, NULL, 0, NULL);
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

static int read_run_state(const char *root, const char *name, int verify_runner,
			  tgbs_domain_state_t *state, int *error, uint64_t *generation)
{
	char path[PATH_MAX], extra;
	unsigned int format, value;
	int runner_pid, failure, parsed;
	unsigned long long starttime, actual, serial;
	FILE *file;

	if (domain_path(root, name, "state", path) != 0)
		return -1;
	file = fopen(path, "re");
	if (file == NULL)
		return -1;
	parsed = fscanf(file, "%u %d %llu %u %d %llu %c", &format, &runner_pid, &starttime, &value,
			&failure, &serial, &extra);
	fclose(file);
	if (parsed != 6 || format != 1 || runner_pid <= 0 || failure < 0 || serial == 0 ||
	    value > TGBS_DOMAIN_RESET_FAILED) {
		errno = EINVAL;
		return -1;
	}
	if (verify_runner && (read_starttime(runner_pid, &actual) != 0 || actual != starttime)) {
		errno = ESTALE;
		return -1;
	}
	*state = (tgbs_domain_state_t)value;
	*error = failure;
	*generation = serial;
	return 0;
}

int domain_run_state_read_at(const char *root, const char *name,
			     tgbs_domain_state_t *state, int *error, uint64_t *generation)
{
	return read_run_state(root, name, 1, state, error, generation);
}
