/* SPDX-License-Identifier: MIT */
#ifndef ORCHESTRA_RUNTIME_METRICS_H
#define ORCHESTRA_RUNTIME_METRICS_H

#include "types.h"

bool metric_frame_is_valid_and_fresh(const signal_payload_t *frame);
void burst_tracker_record(burst_tracker_t *tracker,
                          const signal_payload_t *frame,
                          const coord_metrics_t *metrics);
coord_metrics_t compute_metrics(worker_block_t *workers,
                                const signal_payload_t *frame,
                                double forecast_error,
                                int interval_ms,
                                const burst_tracker_t *burst_tracker);
bool coordination_sample_complete(const worker_block_t *workers,
                                  const coord_metrics_t *metrics);
void assign_difference_rewards(worker_block_t *workers,
                               const signal_payload_t *frame);

#endif
