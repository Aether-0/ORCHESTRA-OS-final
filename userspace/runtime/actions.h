/* SPDX-License-Identifier: MIT */
#ifndef ORCHESTRA_RUNTIME_ACTIONS_H
#define ORCHESTRA_RUNTIME_ACTIONS_H

#include "model.h"

void busy_work_ms(int ms, uint64_t *rng);
action_observation_t perform_action(action_t action, int worker_index,
                                     uint64_t *rng,
                                     fallback_reason_t fallback_reason);

#endif
