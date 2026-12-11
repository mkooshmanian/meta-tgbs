/* SPDX-License-Identifier: MIT */
#ifndef TGBS_DOMAIN_CONTRACT_H
#define TGBS_DOMAIN_CONTRACT_H

#include "domain.h"
#include "cpu-runtime.h"

/* Resource configuration only; launch arguments and storage are not a contract.
 * CPU inheritance is kept as an intention, reclaim as a resolved boolean. */
struct domain_contract {
	struct runtime_config runtime;
	unsigned long long period_us;
	char cpus[TGBS_CPU_LIST_SIZE];
	int reclaim;
	tgbs_limit_t memory_max;
	tgbs_limit_t pids_max;
};

/* Output contracts own their runtime overrides and must be freed on success.
 * On failure they are cleared. Capture requires exclusive control of the
 * configured domain, before main.pid makes it available to named controls. */
int domain_contract_capture(const tgbs_domain_spec_t *spec, struct domain_contract *contract);
int domain_contract_read(const char *name, struct domain_contract *contract);
int domain_contract_read_saved(const char *name, struct domain_contract *contract);
void domain_contract_free(struct domain_contract *contract);

/* Publish contract atomically with mode 0444; never replace an existing file.
 * The caller owns the domain directory and cleans up contract.tmp on failure. */
int domain_contract_write(const char *name, const struct domain_contract *contract);
int domain_contract_save(const char *name, const struct domain_contract *contract);
/* Apply and verify a complete contract to a newly created, empty cgroup. */
int domain_contract_apply(const char *name, const struct domain_contract *contract);

#endif
