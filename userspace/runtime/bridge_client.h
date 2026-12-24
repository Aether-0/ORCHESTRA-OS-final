/* SPDX-License-Identifier: MIT */
#ifndef ORCHESTRA_RUNTIME_BRIDGE_CLIENT_H
#define ORCHESTRA_RUNTIME_BRIDGE_CLIENT_H

#include "types.h"

bool canonical_action_to_wire(action_t action, uint32_t *wire_action);
bool kernel_bridge_start(kernel_bridge_session_t *session,
                         const char *bridge_path);
bool kernel_bridge_prepare(kernel_bridge_session_t *session,
                           const worker_block_t *workers,
                           const pid_t pids[MAX_WORKERS]);
bool kernel_bridge_stop(kernel_bridge_session_t *session);
bool publish_kernel_decisions(kernel_bridge_session_t *session,
                              worker_block_t *workers,
                              const pid_t pids[MAX_WORKERS],
                              uint64_t frame_sequence,
                              uint64_t frame_max_age_ns,
                              const signal_bus_t *bus,
                              const signal_payload_t *signal,
                              const coord_metrics_t *metrics,
                              uint64_t policy_generation);

#endif
