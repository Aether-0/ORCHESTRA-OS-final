/* SPDX-License-Identifier: MIT */
#ifndef ORCHESTRA_RUNTIME_POLICY_H
#define ORCHESTRA_RUNTIME_POLICY_H

#include "types.h"

const char *policy_mode_name(policy_mode_t m);
const char *policy_load_status_name(policy_load_status_t s);
const char *policy_save_status_name(policy_save_status_t s);
const char *policy_suppress_reason_name(policy_suppress_reason_t r);
policy_load_status_t restore_policy(const char *path,
                                     worker_block_t *workers,
                                     policy_session_t *session);
policy_save_status_t save_policy(const char *path,
                                  const worker_block_t *workers,
                                  const policy_session_t *session);
void update_policy_gates(signal_bus_t *bus, policy_session_t *session,
                         controller_state_t state, bool frame_valid,
                         bool updated);

#endif
