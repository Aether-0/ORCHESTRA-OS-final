/* SPDX-License-Identifier: MIT */
#ifndef ORCHESTRA_RUNTIME_CONTROLLER_H
#define ORCHESTRA_RUNTIME_CONTROLLER_H

#include "types.h"

bool consensus_blend_qtables(signal_bus_t *bus, worker_block_t *workers, double blend);
controller_event_t controller_machine_update(signal_payload_t *next, const coord_metrics_t *m, double jitter_floor, uint64_t controller_step, controller_machine_t *machine, controller_window_t *window, oscillation_window_t *osc_window, bool frame_valid);

#endif
