/* SPDX-License-Identifier: MIT */
#ifndef TGBS_DOMAIN_CONTROL_H
#define TGBS_DOMAIN_CONTROL_H

#include "domain.h"

enum domain_operation {
	DOMAIN_RESET = 1,
	DOMAIN_KILL
};

struct domain_request {
	uint32_t version;
	uint32_t operation;
	uint32_t flags;
	uint32_t reserved;
	uint64_t generation;
};

/* The supervisor and resource setters share this advisory operation lock.
 * It is separate from the storage lock retained throughout domain lifetime. */
int domain_operation_lock(const char *name);
int domain_control_listen(const char *name);
int domain_control_accept(int listener);
int domain_control_request(const char *name, unsigned int operation, unsigned int flags);
void domain_control_reply(int client, int error);
int domain_run_state_write(const char *name, tgbs_domain_state_t state, int error,
			    uint64_t generation);
int domain_run_state_read_at(const char *root, const char *name,
			     tgbs_domain_state_t *state, int *error, uint64_t *generation);

#endif
