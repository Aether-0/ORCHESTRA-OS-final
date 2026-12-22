/* SPDX-License-Identifier: MIT */
#ifndef ORCHESTRA_RUNTIME_REPORT_H
#define ORCHESTRA_RUNTIME_REPORT_H

#include "types.h"

void print_signal_publication_diagnostics(const signal_bus_t *bus,
                                          const worker_block_t *workers);
void print_header(void);
void print_row(uint64_t tick, run_mode_t mode, const signal_payload_t *applied,
               const signal_payload_t *next, const coord_metrics_t *m,
               const controller_event_t *event, double forecast_error,
               uint64_t missed_deadlines, worker_block_t *workers,
               const controller_machine_t *machine,
               const signal_bus_t *bus, const policy_session_t *policy);

#endif
