/* SPDX-License-Identifier: MIT */
/* Controller transitions, rate limits and consensus blending. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <math.h>
#include <sched.h>
#include <string.h>

#include "controller.h"
#include "clock.h"
#include "model_math.h"

bool consensus_blend_qtables(signal_bus_t *bus, worker_block_t *workers, double blend) {
    if (blend <= 0.0) return false;
    atomic_store(&bus->consensus_lock, 1);
    bool active = false;
    for (int spin = 0; spin < 200; ++spin) {
        active = false;
        for (int i = 0; i < workers->worker_count; ++i) {
            if (atomic_load(&workers->worker[i].q_update_active)) { active = true; break; }
        }
        if (!active) break;
        sleep_ms(1);
    }
    if (active) {
        atomic_store(&bus->consensus_lock, 0);
        return false;
    }
    double mean[QTABLE_SIZE] = {0};
    int n = 0;
    for (int i = 0; i < workers->worker_count; ++i) {
        worker_state_t *w = &workers->worker[i];
        if (atomic_load(&w->exempt_rt)) continue;
        for (int q = 0; q < QTABLE_SIZE; ++q) mean[q] += w->qtable[q];
        n++;
    }
    if (!n) { atomic_store(&bus->consensus_lock, 0); return false; }
    for (int q = 0; q < QTABLE_SIZE; ++q) mean[q] /= n;
    for (int i = 0; i < workers->worker_count; ++i) {
        worker_state_t *w = &workers->worker[i];
        if (atomic_load(&w->exempt_rt)) continue;
        for (int q = 0; q < QTABLE_SIZE; ++q) {
            w->qtable[q] = (1.0 - blend) * w->qtable[q] + blend * mean[q];
        }
    }
    atomic_store(&bus->consensus_lock, 0);
    return true;
}

static void window_add(controller_window_t *w, double s3, double s4, double s4_burst) {
    w->s3[w->index] = s3;
    w->s4[w->index] = s4;
    w->s4_burst[w->index] = s4_burst;
    w->index = (w->index + 1) % CONTROLLER_WINDOW_SIZE;
    if (w->count < CONTROLLER_WINDOW_SIZE) w->count++;
}

static void osc_add(oscillation_window_t *w, actuator_vector_t vec) {
    w->history[w->index] = vec;
    w->index = (w->index + 1) % CONTROLLER_OSCILLATION_WINDOW;
    if (w->count < CONTROLLER_OSCILLATION_WINDOW) w->count++;
}

static double window_avg(const double *arr, size_t count) {
    if (count == 0) return 1.0;
    double sum = 0.0;
    for (size_t i = 0; i < count; i++) sum += arr[i];
    return sum / (double)count;
}

static void apply_state_transition(controller_machine_t *machine, controller_state_t new_state, transition_reason_t reason) {
    if (machine->state == new_state) return;
    machine->previous_state = machine->state;
    machine->state = new_state;
    machine->transition_reason = reason;
    machine->state_residence_time = 0;
}

controller_event_t controller_machine_update(signal_payload_t *next, const coord_metrics_t *m, double jitter_floor, uint64_t controller_step, controller_machine_t *machine, controller_window_t *window, oscillation_window_t *osc_window, bool frame_valid) {
    controller_event_t event = { .updated = false, .step = controller_step, .reason = CONTROL_REASON_NONE };

    machine->update_accepted = 0;
    machine->update_suppressed = 0;
    machine->suppression_reason = 0;
    machine->rollback_event = 0;
    machine->oscillation_event = 0;
    machine->state_residence_time++;

    if (!frame_valid) {
        machine->invalid_frame_fault_count++;
        machine->update_suppressed = 1;
        machine->suppression_reason = 1; /* invalid frame */
        if (machine->invalid_frame_fault_count > 10 && machine->state != CONTROL_STATE_DISABLED) {
            apply_state_transition(machine, CONTROL_STATE_DISABLED, TRANSITION_REASON_CRITICAL_FAULT);
        }
        return event;
    }

    machine->invalid_frame_fault_count = 0;
    machine->valid_control_history_count++;
    machine->update_accepted = 1;

    window_add(window, m->s3, m->s4, m->s4_burst);

    double avg_s3 = window_avg(window->s3, window->count);
    double avg_s4 = window_avg(window->s4, window->count);

    if (machine->state == CONTROL_STATE_NORMAL) {
        if (window->count == CONTROLLER_WINDOW_SIZE && (avg_s3 < CONTROLLER_THRESHOLD || avg_s4 < CONTROLLER_THRESHOLD) && machine->state_residence_time > 2) {
            apply_state_transition(machine, CONTROL_STATE_DEGRADED, TRANSITION_REASON_DEGRADED_COORDINATION);
        }
    } else if (machine->state == CONTROL_STATE_DEGRADED) {
        if (avg_s3 >= CONTROLLER_THRESHOLD && avg_s4 >= CONTROLLER_THRESHOLD && machine->state_residence_time > 3) {
            apply_state_transition(machine, CONTROL_STATE_NORMAL, TRANSITION_REASON_RECOVERED_COORDINATION);
        } else if (machine->saturation_persistence > 5) {
            apply_state_transition(machine, CONTROL_STATE_SATURATED, TRANSITION_REASON_SATURATED_ACTUATOR);
        }
    } else if (machine->state == CONTROL_STATE_SATURATED) {
        if (avg_s3 >= CONTROLLER_THRESHOLD && avg_s4 >= CONTROLLER_THRESHOLD) {
            apply_state_transition(machine, CONTROL_STATE_NORMAL, TRANSITION_REASON_RECOVERED_COORDINATION);
        } else if (machine->state_residence_time > 5) {
            apply_state_transition(machine, CONTROL_STATE_ROLLBACK, TRANSITION_REASON_SATURATED_ACTUATOR);
        }
    } else if (machine->state == CONTROL_STATE_ROLLBACK) {
        machine->rollback_event = 1;
        if (machine->last_known_good_available) {
            machine->requested = machine->last_known_good;
            machine->rollback_reason = TRANSITION_REASON_ROLLBACK;
        } else {
            machine->requested.jitter_sigma = JITTER_MULTIPLIER_DEFAULT * 0.02;
            machine->requested.switch_penalty = 0.0;
            machine->requested.consensus_blend = 0.0;
            machine->rollback_reason = TRANSITION_REASON_DEFAULT_RECOVERY;
        }
        apply_state_transition(machine, CONTROL_STATE_RECOVERY, TRANSITION_REASON_ROLLBACK_COMPLETE);
    } else if (machine->state == CONTROL_STATE_RECOVERY) {
        machine->recovery_progress = clamp01((double)machine->state_residence_time / 10.0);
        if (machine->state_residence_time > 10) {
            if (avg_s3 >= CONTROLLER_THRESHOLD && avg_s4 >= CONTROLLER_THRESHOLD) {
                apply_state_transition(machine, CONTROL_STATE_NORMAL, TRANSITION_REASON_RECOVERY_COMPLETE);
            } else {
                apply_state_transition(machine, CONTROL_STATE_DISABLED, TRANSITION_REASON_RECOVERY_FAILED);
            }
        }
    }

    if (machine->state == CONTROL_STATE_NORMAL || machine->state == CONTROL_STATE_DEGRADED) {
        double beta = CONTROLLER_BETA0 / sqrt(1.0 + (double)controller_step);
        event.updated = true;
        event.beta = beta;
        if (m->s3 < CONTROLLER_THRESHOLD) event.reason |= CONTROL_REASON_S3;
        if (m->s4 < CONTROLLER_THRESHOLD) event.reason |= CONTROL_REASON_S4;

        /* Jitter may repair a herd only while directive compliance is healthy;
         * otherwise more perturbation would amplify the S2 failure. */
        bool jitter_can_increase = (event.reason & CONTROL_REASON_S4)
                                && m->s2 >= CONTROLLER_THRESHOLD;
        double raw_jitter = machine->applied.jitter_sigma
            + (jitter_can_increase ? beta * 0.20 : -beta * 0.05);

        double raw_switch = machine->applied.switch_penalty + ((event.reason != CONTROL_REASON_NONE) ? beta * 0.15 : -beta * 0.04);
        double raw_consensus = machine->applied.consensus_blend + ((event.reason & CONTROL_REASON_S3) ? beta * 0.10 : -beta * 0.03);

        machine->requested.jitter_sigma = raw_jitter;
        machine->requested.switch_penalty = raw_switch;
        machine->requested.consensus_blend = raw_consensus;
    } else if (machine->state == CONTROL_STATE_DISABLED) {
        machine->update_suppressed = 1;
        machine->suppression_reason = 2; /* disabled */
    }

    double jitter_min = clamp01(jitter_floor);
    if (jitter_min > 0.20) jitter_min = 0.20;

    machine->applied.jitter_sigma = machine->requested.jitter_sigma;
    if (machine->applied.jitter_sigma < jitter_min) machine->applied.jitter_sigma = jitter_min;
    if (machine->applied.jitter_sigma > 0.20) machine->applied.jitter_sigma = 0.20;

    machine->applied.switch_penalty = machine->requested.switch_penalty;
    if (machine->applied.switch_penalty < 0.0) machine->applied.switch_penalty = 0.0;
    if (machine->applied.switch_penalty > 0.30) machine->applied.switch_penalty = 0.30;

    machine->applied.consensus_blend = machine->requested.consensus_blend;
    if (machine->applied.consensus_blend < 0.0) machine->applied.consensus_blend = 0.0;
    if (machine->applied.consensus_blend > 0.15) machine->applied.consensus_blend = 0.15;

    event.jitter_saturated = (machine->requested.jitter_sigma < jitter_min || machine->requested.jitter_sigma > 0.20);
    event.switch_saturated = (machine->requested.switch_penalty < 0.0 || machine->requested.switch_penalty > 0.30);
    event.consensus_saturated = (machine->requested.consensus_blend < 0.0 || machine->requested.consensus_blend > 0.15);

    machine->saturation_bitmask = (event.jitter_saturated ? 1 : 0) | (event.switch_saturated ? 2 : 0) | (event.consensus_saturated ? 4 : 0);
    machine->saturation_direction = 0;
    if (machine->requested.jitter_sigma > 0.20
        || machine->requested.switch_penalty > 0.30
        || machine->requested.consensus_blend > 0.15)
        machine->saturation_direction = 1;
    if (machine->requested.jitter_sigma < jitter_min
        || machine->requested.switch_penalty < 0.0
        || machine->requested.consensus_blend < 0.0)
        machine->saturation_direction = machine->saturation_direction == 1 ? 0 : -1;
    if (machine->saturation_bitmask != 0 && event.reason != CONTROL_REASON_NONE) {
        machine->saturation_persistence++;
    } else {
        machine->saturation_persistence = 0;
    }

    osc_add(osc_window, machine->applied);
    if (osc_window->count == CONTROLLER_OSCILLATION_WINDOW) {
        int reversals = 0;
        for (size_t i = 2; i < CONTROLLER_OSCILLATION_WINDOW; i++) {
            double d1 = osc_window->history[(osc_window->index + i - 1) % CONTROLLER_OSCILLATION_WINDOW].jitter_sigma - osc_window->history[(osc_window->index + i - 2) % CONTROLLER_OSCILLATION_WINDOW].jitter_sigma;
            double d2 = osc_window->history[(osc_window->index + i) % CONTROLLER_OSCILLATION_WINDOW].jitter_sigma - osc_window->history[(osc_window->index + i - 1) % CONTROLLER_OSCILLATION_WINDOW].jitter_sigma;
            if (d1 * d2 < 0) reversals++;
        }
        machine->oscillation_score = (double)reversals / (double)CONTROLLER_OSCILLATION_WINDOW;
        if (reversals > 4) {
            machine->oscillation_event = 1;
            if (machine->state == CONTROL_STATE_DEGRADED && machine->state_residence_time > 4) {
                 apply_state_transition(machine, CONTROL_STATE_DISABLED, TRANSITION_REASON_OSCILLATION);
            }
        }
    }

    if (machine->state == CONTROL_STATE_NORMAL && machine->state_residence_time > 5 && machine->saturation_persistence == 0 && machine->oscillation_event == 0) {
        machine->last_known_good = machine->applied;
        machine->last_known_good_available = 1;
    }

    next->jitter_sigma = machine->applied.jitter_sigma;
    next->switch_penalty = machine->applied.switch_penalty;
    next->consensus_blend = machine->applied.consensus_blend;

    return event;
}
