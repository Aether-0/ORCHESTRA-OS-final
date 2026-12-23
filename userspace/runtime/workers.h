/* SPDX-License-Identifier: MIT */
#ifndef ORCHESTRA_RUNTIME_WORKERS_H
#define ORCHESTRA_RUNTIME_WORKERS_H

#include "types.h"

int spawn_worker(signal_bus_t *bus, signal_reader_gates_t *gates,
                 worker_block_t *workers, int index,
                 const uint8_t master[MASTER_KEY_SIZE], run_mode_t mode,
                 uint64_t base_seed, pid_t *pid_out);
bool wait_for_workers_ready(worker_block_t *workers, int timeout_ms);
int actual_rt_exempt_count(const worker_block_t *workers);
bool workers_still_running(pid_t pids[MAX_WORKERS], int count);
bool stop_and_reap_workers(signal_bus_t *bus,
                           pid_t pids[MAX_WORKERS], int count);

#endif
