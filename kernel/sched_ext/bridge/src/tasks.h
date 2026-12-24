/* SPDX-License-Identifier: GPL-2.0 */
#ifndef ORCHESTRA_BRIDGE_TASKS_H
#define ORCHESTRA_BRIDGE_TASKS_H

#include "types.h"

bool resolve_identity(const struct map_set *maps, uint32_t tid,
                      uint64_t scheduler_epoch,
                      struct orchestra_task_identity *identity);
bool publication_identity(const struct options *opts, const struct map_set *maps,
                          uint64_t epoch, struct orchestra_task_identity *id);
bool cpu_allowed_for_task(uint32_t tid, uint32_t cpu);
bool scheduling_policy_is_rt(int policy);
int opt_in_command(uint32_t tid);

#endif
