/* SPDX-License-Identifier: MIT */
#ifndef ORCHESTRA_RUNTIME_SHARED_H
#define ORCHESTRA_RUNTIME_SHARED_H

#include "types.h"

/* These words only notify. Consumers must recheck the authoritative
 * sequence and its verified payload even after a successful wake. */
void signal_runtime_event(_Atomic uint32_t *word);
void signal_bridge_progress(worker_block_t *workers, uint64_t sequence, bool completed);
void wait_runtime_event(const _Atomic uint32_t *word, uint32_t seen,
                        uint64_t deadline_ns);

void record_worker_decision(worker_state_t *ws, action_t action, int state,
                            bool fallback_active,
                            fallback_reason_t fallback_reason,
                            uint64_t accepted_sequence);
void record_worker_action_observation(worker_state_t *ws,
                                      const action_observation_t *observation,
                                      uint64_t sequence);
bool read_worker_snapshot(const worker_state_t *ws, worker_snapshot_t *out);
void initialize_shared_state(signal_bus_t *bus, signal_reader_gates_t *gates,
                             worker_block_t *workers, int worker_count,
                             int rt_exempt_count);
bool shared_atomics_are_lock_free(signal_bus_t *bus,
                                  signal_reader_gates_t *gates,
                                  worker_block_t *workers);
void wait_for_worker_decisions(const worker_block_t *workers,
                               uint64_t sequence, uint64_t deadline_ns);
void wait_for_worker_sequence(const worker_block_t *workers,
                              uint64_t sequence, uint64_t deadline_ns);

#endif
