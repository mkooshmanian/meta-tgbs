/* SPDX-License-Identifier: MIT */
#ifndef TGBS_DOMAIN_CONTROL_H
#define TGBS_DOMAIN_CONTROL_H

#include "domain.h"

#include <sys/stat.h>

enum domain_operation {
	DOMAIN_RESET = 1,
	DOMAIN_KILL,
	DOMAIN_INSPECT,
	DOMAIN_PAUSE,
	DOMAIN_RESUME,
	DOMAIN_SET_RUNTIME,
	DOMAIN_SET_CPU_RUNTIMES,
	DOMAIN_SET_PERIOD,
	DOMAIN_SET_CPUS,
	DOMAIN_SET_RECLAIM,
	DOMAIN_SET_MEMORY_MAX,
	DOMAIN_SET_PIDS_MAX
};

struct domain_request {
	uint32_t version;
	uint32_t operation;
	uint32_t flags;
	uint32_t reserved;
	uint64_t generation;
};

/* Local socket protocol. One request and one reply per connection. */
#define DOMAIN_CONTROL_DATA_MAX 65536U
struct domain_message {
	struct domain_request request;
	_Alignas(uint64_t) unsigned char data[DOMAIN_CONTROL_DATA_MAX];
};

enum domain_peer_role {
	DOMAIN_PEER_STANDARD,
	DOMAIN_PEER_PRIVILEGED,
	DOMAIN_PEER_HOST
};

struct domain_peer {
	enum domain_peer_role role;
	int own_domain; /* Caller belongs to the domain served by this runner. */
	int same_uid;   /* Caller and runner have the same effective UID. */
};

/* The runner and resource setters share this advisory operation lock.
 * It is separate from the storage lock retained throughout domain lifetime. */
int domain_operation_lock(const char *name);
int domain_control_listen(const char *name);
int domain_control_accept(int listener, const char *target);
int domain_has_privileged_marker(const char *root, const char *name, struct stat *marker);
int domain_control_request(const char *name, unsigned int operation, unsigned int flags);
int domain_control_call(const char *name, unsigned int operation, unsigned int flags,
			const void *data, size_t size, void *reply, size_t capacity,
			size_t *reply_size);
int domain_control_receive(int client, const char *target, struct domain_message *message,
			   size_t *size, struct domain_peer *peer);
void domain_control_reply_data(int client, int error, const void *data, size_t size);
void domain_control_reply(int client, int error);
int domain_resource_apply(const char *name, unsigned int operation,
			  const void *data, size_t size);
int domain_inspect_pack(const void *request, size_t size, void *reply, size_t *reply_size);
int domain_inspect_remote(const char *name, tgbs_domain_info_t **info);
int domain_run_state_write(const char *name, tgbs_domain_state_t state, int error,
			    uint64_t generation);
int domain_run_state_read_at(const char *root, const char *name,
			     tgbs_domain_state_t *state, int *error, uint64_t *generation);

#endif
