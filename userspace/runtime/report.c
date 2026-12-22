/* SPDX-License-Identifier: MIT */
/* CSV v7 and publication diagnostics. No scheduling decisions. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <inttypes.h>
#include <math.h>
#include <stdio.h>

#include "report.h"
#include "clock.h"
#include "model_math.h"
#include "policy.h"

static const char *action_name(action_t a) {
    switch (a) {
        case ACT_RUN: return "RUN";
        case ACT_SLEEP: return "SLEEP";
        case ACT_MIGRATE: return "MIGRATE";
        case ACT_THROTTLE: return "THROTTLE";
        case ACT_YIELD: return "YIELD";
        default: return "UNKNOWN";
    }
}

static const char *fallback_reason_name(fallback_reason_t reason) {
    switch (reason) {
        case FALLBACK_REASON_NONE: return "NONE";
        case FALLBACK_REASON_NO_VALID_FRAME: return "NO_VALID_FRAME";
        case FALLBACK_REASON_LAST_KNOWN_GOOD_EXPIRED: return "LAST_KNOWN_GOOD_EXPIRED";
        case FALLBACK_REASON_MULTIPLE: return "MULTIPLE";
        default: return "INVALID";
    }
}

static const char* controller_state_name(controller_state_t s) {
    switch (s) {
        case CONTROL_STATE_NORMAL: return "NORMAL";
        case CONTROL_STATE_DEGRADED: return "DEGRADED";
        case CONTROL_STATE_SATURATED: return "SATURATED";
        case CONTROL_STATE_DISABLED: return "DISABLED";
        case CONTROL_STATE_ROLLBACK: return "ROLLBACK";
        case CONTROL_STATE_RECOVERY: return "RECOVERY";
        default: return "UNKNOWN";
    }
}

static const char* transition_reason_name(transition_reason_t r) {
    switch (r) {
        case TRANSITION_REASON_NONE: return "NONE";
        case TRANSITION_REASON_DEGRADED_COORDINATION: return "DEGRADED_COORDINATION";
        case TRANSITION_REASON_RECOVERED_COORDINATION: return "RECOVERED_COORDINATION";
        case TRANSITION_REASON_SATURATED_ACTUATOR: return "SATURATED_ACTUATOR";
        case TRANSITION_REASON_OSCILLATION: return "OSCILLATION";
        case TRANSITION_REASON_CRITICAL_FAULT: return "CRITICAL_FAULT";
        case TRANSITION_REASON_ROLLBACK: return "ROLLBACK";
        case TRANSITION_REASON_RECOVERY_COMPLETE: return "RECOVERY_COMPLETE";
        case TRANSITION_REASON_RECOVERY_FAILED: return "RECOVERY_FAILED";
        case TRANSITION_REASON_DEFAULT_RECOVERY: return "DEFAULT_RECOVERY";
        case TRANSITION_REASON_ROLLBACK_COMPLETE: return "ROLLBACK_COMPLETE";
        default: return "UNKNOWN";
    }
}

static void signal_diagnostic_add(uint64_t *total, uint64_t value) {
    if (*total > UINT64_MAX - value) {
        *total = UINT64_MAX;
        return;
    }
    *total += value;
}

/* Publication diagnostics deliberately stay out of metrics-v4.  They describe
 * bounded transport behavior, not scheduling outcomes, and are summarized
 * only after all worker writers have exited. */
void print_signal_publication_diagnostics(const signal_bus_t *bus,
                                          const worker_block_t *workers) {
    uint64_t read_attempts = 0;
    uint64_t verified_reads = 0;
    uint64_t retries = 0;
    uint64_t retry_exhaustions = 0;
    uint64_t unstable_slots = 0;
    uint64_t safe_fallbacks = 0;
    uint64_t invalid_fields = 0;
    uint64_t invalid_schema = 0;
    uint64_t invalid_tier = 0;
    uint64_t invalid_source = 0;
    uint64_t invalid_directive = 0;
    uint64_t invalid_sequence = 0;
    uint64_t stale_frames = 0;
    uint64_t invalid_epochs = 0;
    uint64_t hmac_failures = 0;
    for (int index = 0; index < workers->worker_count; ++index) {
        const signal_reader_diagnostics_t *diagnostics =
            &workers->worker[index].publication_diagnostics;
        signal_diagnostic_add(&read_attempts, atomic_load_explicit(
            &diagnostics->read_attempts, memory_order_relaxed));
        signal_diagnostic_add(&verified_reads, atomic_load_explicit(
            &diagnostics->verified_reads, memory_order_relaxed));
        signal_diagnostic_add(&retries, atomic_load_explicit(
            &diagnostics->retries, memory_order_relaxed));
        signal_diagnostic_add(&retry_exhaustions, atomic_load_explicit(
            &diagnostics->retry_exhaustions, memory_order_relaxed));
        signal_diagnostic_add(&unstable_slots, atomic_load_explicit(
            &diagnostics->unstable_slot_observations, memory_order_relaxed));
        signal_diagnostic_add(&safe_fallbacks, atomic_load_explicit(
            &diagnostics->contention_safe_fallbacks, memory_order_relaxed));
        signal_diagnostic_add(&invalid_fields, atomic_load_explicit(
            &diagnostics->invalid_fields, memory_order_relaxed));
        signal_diagnostic_add(&invalid_schema, atomic_load_explicit(
            &diagnostics->invalid_schema, memory_order_relaxed));
        signal_diagnostic_add(&invalid_tier, atomic_load_explicit(
            &diagnostics->invalid_tier, memory_order_relaxed));
        signal_diagnostic_add(&invalid_source, atomic_load_explicit(
            &diagnostics->invalid_source, memory_order_relaxed));
        signal_diagnostic_add(&invalid_directive, atomic_load_explicit(
            &diagnostics->invalid_directive, memory_order_relaxed));
        signal_diagnostic_add(&invalid_sequence, atomic_load_explicit(
            &diagnostics->invalid_sequence, memory_order_relaxed));
        signal_diagnostic_add(&stale_frames, atomic_load_explicit(
            &diagnostics->stale_frames, memory_order_relaxed));
        signal_diagnostic_add(&invalid_epochs, atomic_load_explicit(
            &diagnostics->invalid_key_epochs, memory_order_relaxed));
        signal_diagnostic_add(&hmac_failures, atomic_load_explicit(
            &diagnostics->hmac_failures, memory_order_relaxed));
    }
#if ORCHESTRA_SIGNAL_PUBLICATION_LEGACY
    const char *implementation = "legacy-bytewise-reference";
#else
    const char *implementation = "generation-stamped";
#endif
    fprintf(stderr,
            "[signal-publication] path=%s publications=%" PRIu64 "/%" PRIu64
            " contention=%" PRIu64 " generation-exhaustion=%" PRIu64
            " read-attempts=%" PRIu64 " verified=%" PRIu64 " retries=%" PRIu64
            " retry-exhaustion=%" PRIu64 " unstable-slot=%" PRIu64
            " safe-fallback=%" PRIu64 " invalid={fields:%" PRIu64
            ",schema:%" PRIu64 ",tier:%" PRIu64 ",source:%" PRIu64
            ",directive:%" PRIu64 ",sequence:%" PRIu64 ",stale:%" PRIu64
            ",epoch:%" PRIu64 ",hmac:%" PRIu64 "}\n",
            implementation,
            atomic_load_explicit(&bus->diagnostics.publications, memory_order_relaxed),
            atomic_load_explicit(&bus->diagnostics.publication_attempts,
                                 memory_order_relaxed),
            atomic_load_explicit(&bus->diagnostics.publication_contention,
                                 memory_order_relaxed),
            atomic_load_explicit(&bus->diagnostics.generation_exhaustions,
                                 memory_order_relaxed),
            read_attempts, verified_reads, retries, retry_exhaustions, unstable_slots,
            safe_fallbacks, invalid_fields, invalid_schema, invalid_tier, invalid_source,
            invalid_directive, invalid_sequence, stale_frames, invalid_epochs,
            hmac_failures);
}

static const char *controller_reason_name(uint32_t reason) {
    switch (reason) {
        case CONTROL_REASON_NONE: return "NONE";
        case CONTROL_REASON_S3: return "S3";
        case CONTROL_REASON_S4: return "S4";
        case CONTROL_REASON_S3 | CONTROL_REASON_S4: return "S3+S4";
        default: return "INVALID";
    }
}

void print_header(void) {
    printf("tick,mode,cpu_now,cpu_pred,decision_cpu,prediction_used,confidence,forecast_error,frame_age_ms,mem,thermal,directive,run,sleep,migrate,throttle,yield,eligible_workers,fallback_workers,S1,S2,S3,S4,Q,jitter_sigma,switch_penalty,consensus_blend,next_jitter_sigma,next_switch_penalty,next_consensus_blend,controller_updated,controller_step,controller_reason,controller_beta,jitter_saturated,switch_saturated,consensus_saturated,consensus_applied,rejected_frames,missed_deadlines,metrics_schema,S3_global,S3_conditioned,S2_selected,S2_effective,action_attempt_count,effective_action_success_count,action_error_count,migration_attempt_count,migration_valid_requested_cpu_count,migration_affinity_success_count,migration_observed_success_count,migration_observed_success_fraction,sleep_attempt_count,sleep_effective_success_count,sleep_effectiveness_fraction,requested_sleep_ns_total,observed_sleep_ns_total,yield_attempt_count,yield_call_success_count,yield_call_success_fraction,throttle_attempt_count,throttle_operation_success_count,throttle_operation_success_fraction,fallback_fraction,fallback_reason,S4_burst,change_fraction,dominant_transition_fraction,justified_change_fraction,oscillation_penalty,dominant_old_action,dominant_new_action,changed_eligible_workers,justified_changed_workers,dominant_transition_count,rolling_window_burst_count,rolling_window_oscillation_count,current_directive_valid,previous_directive_valid,directive_transition_valid,large_burst_event,repeated_oscillation_event,controller_state,previous_state,transition_reason,state_residence_time,valid_control_history_count,invalid_frame_fault_count,saturation_bitmask,saturation_direction,saturation_persistence,oscillation_score,oscillation_event,rollback_event,rollback_reason,recovery_progress,last_known_good_available,requested_jitter,applied_jitter,requested_switch,applied_switch,requested_consensus,applied_consensus,update_accepted,update_suppressed,suppression_reason,policy_mode,policy_schema_version,policy_generation,policy_update_allowed,policy_update_applied,policy_update_suppression_reason,policy_exploration_enabled,policy_train_update_count,policy_adapt_update_count,policy_load_status,policy_save_status,policy_digest_prefix,policy_format_version,coordination_semantics_version\n");
}

void print_row(uint64_t tick, run_mode_t mode, const signal_payload_t *applied,
               const signal_payload_t *next, const coord_metrics_t *m,
               const controller_event_t *event, double forecast_error,
               uint64_t missed_deadlines, worker_block_t *workers,
               const controller_machine_t *machine,
               const signal_bus_t *bus, const policy_session_t *policy) {
    uint64_t rejected = 0;
    for (int i = 0; i < workers->worker_count; ++i)
        rejected += atomic_load(&workers->worker[i].rejected_frames);
    double frame_age_ms = fmax(0.0,
        (double)(monotonic_ns() - applied->monotonic_ns) / 1000000.0);
    /* Metrics are a declared eight-decimal wire format.  Compute the reported
     * aggregate from the same rounded factors a downstream validator sees. */
    double emitted_s1 = round(m->s1 * 1e8) / 1e8;
    double emitted_s2 = round(m->s2 * 1e8) / 1e8;
    double emitted_s3 = round(m->s3 * 1e8) / 1e8;
    double emitted_s4 = round(m->s4 * 1e8) / 1e8;
    const double emitted_factors[] = {
        emitted_s1, emitted_s2, emitted_s3, emitted_s4
    };
    double emitted_q = normalized_geometric_mean(
        emitted_factors, sizeof(emitted_factors) / sizeof(emitted_factors[0]));
    printf("%llu,%s,%.8f,%.8f,%.8f,%u,%.8f,%.8f,%.8f,%.8f,%.8f,%s,"
           "%d,%d,%d,%d,%d,%d,%d,"
           "%.8f,%.8f,%.8f,%.8f,%.8f,"
           "%.8f,%.8f,%.8f,%.8f,%.8f,%.8f,"
           "%d,%llu,%s,%.8f,%d,%d,%d,%d,%llu,%llu,%s,%.8f,%.8f,"
           "%.8f,%.8f,%d,%d,%d,%d,%d,%d,%d,%.8f,%d,%d,%.8f,%llu,%llu,"
           "%d,%d,%.8f,%d,%d,%.8f,%.8f,%s,"
           "%.8f,%.8f,%.8f,%.8f,%.8f,"
           "%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,"
           "%s,%s,%s,%llu,%llu,%llu,%u,%d,%llu,%.8f,%d,%d,%s,%.8f,%d,%.8f,%.8f,%.8f,%.8f,%.8f,%.8f,%d,%d,%d,%s,%u,%llu,%d,%d,%s,%d,%llu,%llu,%s,%s,%016llx,%u,%u\n",
           (unsigned long long)tick,
           mode == MODE_ORCHESTRA ? "orchestra" : "baseline",
           applied->cpu_now, applied->cpu_pred, applied->decision_cpu,
           applied->prediction_used, applied->confidence, forecast_error,
           frame_age_ms, applied->memory_pressure, applied->thermal_proxy,
           action_name((action_t)applied->directive),
           m->counts[ACT_RUN], m->counts[ACT_SLEEP], m->counts[ACT_MIGRATE],
           m->counts[ACT_THROTTLE], m->counts[ACT_YIELD],
           m->eligible_workers, m->fallback_workers,
           emitted_s1, emitted_s2, emitted_s3, emitted_s4, emitted_q,
           applied->jitter_sigma, applied->switch_penalty, applied->consensus_blend,
           next->jitter_sigma, next->switch_penalty, next->consensus_blend,
           event->updated ? 1 : 0, (unsigned long long)event->step,
           controller_reason_name(event->reason), event->beta,
           event->jitter_saturated ? 1 : 0,
           event->switch_saturated ? 1 : 0,
           event->consensus_saturated ? 1 : 0,
           event->consensus_applied ? 1 : 0,
           (unsigned long long)rejected,
           (unsigned long long)missed_deadlines,
           "orchestra.paper_cpu.metrics/v7", m->s3_global, m->s3_conditioned,
           m->s2_selected, m->s2_effective,
           m->action_attempt_count, m->effective_action_success_count,
           m->action_error_count, m->migration_attempt_count,
           m->migration_valid_requested_cpu_count,
           m->migration_affinity_success_count,
           m->migration_observed_success_count,
           m->migration_observed_success_fraction,
           m->sleep_attempt_count, m->sleep_effective_success_count,
           m->sleep_effectiveness_fraction,
           (unsigned long long)m->requested_sleep_ns_total,
           (unsigned long long)m->observed_sleep_ns_total,
           m->yield_attempt_count, m->yield_call_success_count,
           m->yield_call_success_fraction,
           m->throttle_attempt_count, m->throttle_operation_success_count,
           m->throttle_operation_success_fraction, m->fallback_fraction,
           fallback_reason_name(m->fallback_reason),
           m->s4_burst, m->change_fraction, m->dominant_transition_fraction,
           m->justified_change_fraction, m->oscillation_penalty,
           m->dominant_old_action, m->dominant_new_action,
           m->changed_eligible_workers, m->justified_changed_workers,
           m->dominant_transition_count, m->rolling_window_burst_count,
           m->rolling_window_oscillation_count,
           m->current_directive_valid ? 1 : 0,
           m->previous_directive_valid ? 1 : 0,
           m->directive_transition_valid ? 1 : 0,
           m->large_burst_event ? 1 : 0,
           m->repeated_oscillation_event ? 1 : 0,
           machine ? controller_state_name(machine->state) : "UNKNOWN",
           machine ? controller_state_name(machine->previous_state) : "UNKNOWN",
           machine ? transition_reason_name(machine->transition_reason) : "UNKNOWN",
           machine ? (unsigned long long)machine->state_residence_time : 0,
           machine ? (unsigned long long)machine->valid_control_history_count : 0,
           machine ? (unsigned long long)machine->invalid_frame_fault_count : 0,
           machine ? machine->saturation_bitmask : 0,
           machine ? machine->saturation_direction : 0,
           machine ? (unsigned long long)machine->saturation_persistence : 0,
           machine ? machine->oscillation_score : 0.0,
           machine ? machine->oscillation_event : 0,
           machine ? machine->rollback_event : 0,
           machine ? transition_reason_name(machine->rollback_reason) : "UNKNOWN",
           machine ? machine->recovery_progress : 0.0,
           machine ? machine->last_known_good_available : 0,
           machine ? machine->requested.jitter_sigma : 0.0,
           machine ? machine->applied.jitter_sigma : 0.0,
           machine ? machine->requested.switch_penalty : 0.0,
           machine ? machine->applied.switch_penalty : 0.0,
           machine ? machine->requested.consensus_blend : 0.0,
           machine ? machine->applied.consensus_blend : 0.0,
           machine ? machine->update_accepted : 0,
           machine ? machine->update_suppressed : 0,
           machine ? machine->suppression_reason : 0,
           policy_mode_name((policy_mode_t)atomic_load_explicit(&bus->policy_mode, memory_order_relaxed)),
           POLICY_SCHEMA_VERSION,
           (unsigned long long)policy->generation,
           atomic_load_explicit(&bus->policy_update_allowed, memory_order_relaxed),
           policy->update_applied,
           policy_suppress_reason_name((policy_suppress_reason_t)policy->suppression_reason),
           atomic_load_explicit(&bus->policy_exploration_enabled, memory_order_relaxed),
           (unsigned long long)policy->train_count,
           (unsigned long long)policy->adapt_count,
           policy_load_status_name((policy_load_status_t)policy->load_status),
           policy_save_status_name((policy_save_status_t)policy->save_status),
           (unsigned long long)policy->digest_prefix,
           POLICY_FORMAT_VERSION, 7u);
    fflush(stdout);
}
