/* SPDX-License-Identifier: MIT */
/* Compute coordination and reward from observed worker actions. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <math.h>
#include <string.h>

#include "metrics.h"
#include "clock.h"
#include "model_math.h"
#include "publication.h"
#include "shared.h"

/* ------------------------ Coordination and reward ---------------------- */

static double normalized_entropy_from_counts(const int counts[ACTION_COUNT], int total) {
    if (total <= 1) return 0.0;
    double h = 0.0;
    for (int i = 0; i < ACTION_COUNT; ++i) {
        if (counts[i] == 0) continue;
        double p = (double)counts[i] / (double)total;
        h -= p * log(p);
    }
    return h / log((double)ACTION_COUNT);
}

static bool add_u64_bounded(uint64_t *total, uint64_t addend, uint64_t maximum) {
    if (addend > maximum || *total > maximum - addend) return false;
    *total += addend;
    return true;
}

static bool valid_action_attempt_result(action_attempt_result_t result) {
    return result >= ACTION_ATTEMPT_NOT_ATTEMPTED
        && result <= ACTION_ATTEMPT_FAILED;
}

static bool valid_effective_result(effective_action_result_t result) {
    return result >= EFFECTIVE_RESULT_NOT_ATTEMPTED
        && result <= EFFECTIVE_RESULT_INVALID_REQUESTED_CPU;
}

static double fraction_or_one(int numerator, int denominator) {
    if (denominator <= 0) return 1.0;
    return clamp01((double)numerator / (double)denominator);
}

/* The parent creates `frame`, while each accepted worker sequence proves that
 * the worker verified its authenticated wire frame.  This helper additionally
 * requires the parent-side representation to be structurally valid and fresh
 * before a directive transition can justify any burst. */
bool metric_frame_is_valid_and_fresh(const signal_payload_t *frame) {
    if (!payload_fields_valid(frame)
        || frame->tier != SIGNAL_TIER_CORE_LOCAL
        || frame->source_id != SIGNAL_SOURCE_LOCAL
        || frame->sequence == 0) {
        return false;
    }
    uint64_t now = monotonic_ns();
    return frame->monotonic_ns <= now
        && now - frame->monotonic_ns <= frame->max_age_ns;
}

void burst_tracker_record(burst_tracker_t *tracker,
                          const signal_payload_t *frame,
                          const coord_metrics_t *metrics) {
    if (tracker == NULL) return;
    /* Advance the reporting watermark even for a rejected sample. */
    tracker->reported_rejections = metrics->rejected_total;
    if (!metrics->current_directive_valid) return;

    tracker->previous_directive_valid = true;
    tracker->previous_directive = (action_t)frame->directive;
    tracker->previous_sequence = frame->sequence;

    burst_history_entry_t *entry = &tracker->history[tracker->next_index];
    entry->valid = true;
    entry->large_burst = metrics->large_burst_event;
    entry->old_action = metrics->dominant_old_action;
    entry->new_action = metrics->dominant_new_action;
    entry->sequence = frame->sequence;
    tracker->next_index = (tracker->next_index + 1u) % BURST_HISTORY_SIZE;
}

coord_metrics_t compute_metrics(worker_block_t *workers,
                                const signal_payload_t *frame,
                                double forecast_error,
                                int interval_ms,
                                const burst_tracker_t *burst_tracker) {
    coord_metrics_t m = {0};
    int eligible = 0, compliant = 0, changed = 0;
    int state_totals[STATE_COUNT] = {0};
    int state_actions[STATE_COUNT][ACTION_COUNT] = {{0}};
    int transition_counts[ACTION_COUNT][ACTION_COUNT] = {{0}};
    double signal_reach_sum = 0.0;
    m.dominant_old_action = -1;
    m.dominant_new_action = -1;
    for (int i = 0; i < workers->worker_count; ++i) {
        worker_state_t *w = &workers->worker[i];
        worker_snapshot_t snapshot;
        if (!read_worker_snapshot(w, &snapshot) || snapshot.exempt_rt || !snapshot.alive)
            continue;
        if (snapshot.action < ACT_RUN || snapshot.action >= ACTION_COUNT ||
            snapshot.state_index < 0 || snapshot.state_index >= STATE_COUNT ||
            (snapshot.has_previous_action &&
             (snapshot.previous_action < ACT_RUN ||
              snapshot.previous_action >= ACTION_COUNT))) {
            /* Corrupt state cannot index fixed metric tables. */
            continue;
        }
        action_t a = snapshot.action;
        action_t prev = snapshot.previous_action;
        if (a >= 0 && a < ACTION_COUNT) m.counts[a]++;
        if (snapshot.state_index >= 0 && snapshot.state_index < STATE_COUNT
            && a >= 0 && a < ACTION_COUNT) {
            state_totals[snapshot.state_index]++;
            state_actions[snapshot.state_index][a]++;
        }
        if (!snapshot.fallback_active && snapshot.accepted_sequence == frame->sequence
            && a == (action_t)frame->directive)
            compliant++;
        if (snapshot.has_previous_action && a != prev) changed++;
        if (snapshot.has_previous_action && a >= ACT_RUN && a < ACTION_COUNT
            && prev >= ACT_RUN && prev < ACTION_COUNT && a != prev) {
            transition_counts[prev][a]++;
            m.changed_eligible_workers++;
        }
        if (snapshot.fallback_active) {
            m.fallback_workers++;
            if (m.fallback_reason == FALLBACK_REASON_NONE) {
                m.fallback_reason = snapshot.fallback_reason;
            } else if (m.fallback_reason != snapshot.fallback_reason) {
                m.fallback_reason = FALLBACK_REASON_MULTIPLE;
            }
        }
        uint64_t accepted = snapshot.accepted_sequence;
        if (accepted == frame->sequence) m.accepted_workers++;
        uint64_t gap = frame->sequence > accepted ? frame->sequence - accepted : 0;
        signal_reach_sum += exp(-0.7 * (double)gap);

        /* A result is current only when a verified current frame selected it.
         * Rejected, stale, fallback, and not-yet-completed actions contribute
         * no effective success. */
        bool current_action = !snapshot.fallback_active
            && accepted == frame->sequence
            && snapshot.action_sequence == frame->sequence
            && snapshot.action_attempted
            && valid_action_attempt_result(snapshot.action_attempt_result)
            && (snapshot.action_attempt_success
                == (snapshot.action_attempt_result == ACTION_ATTEMPT_SUCCEEDED))
            && valid_effective_result(snapshot.effective_action_result);
        if (current_action) {
            m.action_attempt_count++;
            if (snapshot.action_errno != 0) m.action_error_count++;
            if (snapshot.effective_action_result == EFFECTIVE_RESULT_SUCCESS)
                m.effective_action_success_count++;
            if (a == ACT_MIGRATE) {
                m.migration_attempt_count++;
                if (snapshot.requested_cpu_valid) {
                    m.migration_valid_requested_cpu_count++;
                    if (snapshot.action_attempt_result == ACTION_ATTEMPT_SUCCEEDED
                        && snapshot.action_errno == 0)
                        m.migration_affinity_success_count++;
                    if (snapshot.migration_observed
                        && snapshot.cpu_after_action == snapshot.requested_cpu)
                        m.migration_observed_success_count++;
                }
            } else if (a == ACT_SLEEP) {
                m.sleep_attempt_count++;
                if (snapshot.effective_action_result == EFFECTIVE_RESULT_SUCCESS)
                    m.sleep_effective_success_count++;
                (void)add_u64_bounded(&m.requested_sleep_ns_total,
                                      snapshot.requested_sleep_ns,
                                      (uint64_t)MAX_WORKERS * MAX_ACTION_SLEEP_NS);
                (void)add_u64_bounded(&m.observed_sleep_ns_total,
                                      snapshot.observed_sleep_ns,
                                      (uint64_t)MAX_WORKERS
                                      * (MAX_ACTION_SLEEP_NS + SLEEP_OVERSLEEP_MAX_NS));
            } else if (a == ACT_YIELD) {
                m.yield_attempt_count++;
                if (snapshot.yield_attempted
                    && snapshot.effective_action_result == EFFECTIVE_RESULT_SUCCESS)
                    m.yield_call_success_count++;
            } else if (a == ACT_THROTTLE) {
                m.throttle_attempt_count++;
                if (snapshot.throttle_attempted
                    && snapshot.effective_action_result == EFFECTIVE_RESULT_SUCCESS)
                    m.throttle_operation_success_count++;
            }
        }
        eligible++;
    }

    double age_sec = fmax(0.0, (double)(monotonic_ns() - frame->monotonic_ns) / 1e9);
    double expected_age = (double)interval_ms / 1000.0;
    double freshness = exp(-2.0 * fmax(0.0, age_sec - expected_age));
    double accuracy = exp(-4.0 * forecast_error);
    double signal_reach = eligible ? signal_reach_sum / eligible : 1.0;
    m.s1 = clamp01(freshness * accuracy * frame->confidence * signal_reach);
    m.s2_selected = eligible ? (double)compliant / eligible : 1.0;
    /* Compliance is attributable only to the currently accepted frame. */
    m.s2 = m.s2_selected;
    m.s2_effective = eligible == 0 ? 1.0
        : clamp01((double)m.effective_action_success_count / (double)eligible);
    m.s3_global = clamp01(1.0 - normalized_entropy_from_counts(m.counts, eligible));
    double conditioned_sum = 0.0;
    int conditioned_workers = 0;
    for (int state = 0; state < STATE_COUNT; ++state) {
        int group_size = state_totals[state];
        if (group_size == 0) continue;
        /* A singleton is perfectly coherent within its observed state cohort. */
        double coherence = group_size == 1 ? 1.0
            : clamp01(1.0 - normalized_entropy_from_counts(state_actions[state], group_size));
        conditioned_sum += coherence * (double)group_size;
        conditioned_workers += group_size;
    }
    m.s3_conditioned = conditioned_workers > 0
        ? clamp01(conditioned_sum / (double)conditioned_workers) : 1.0;
    /* Canonical S3 is state-conditioned coherence. Global entropy remains
     * diagnostic only and cannot reward meaningless population uniformity. */
    m.s3 = m.s3_conditioned;
    m.s4 = eligible ? 1.0 - (double)changed / eligible : 1.0;
    m.eligible_workers = eligible;

    /* S4_burst uses only valid canonical action transitions.  In normal
     * emitted rows this count equals historical `changed`; retaining the
     * transition matrix makes malformed actions non-justifying rather than
     * indexing outside fixed storage. */
    m.change_fraction = eligible > 0
        ? clamp01((double)m.changed_eligible_workers / (double)eligible) : 0.0;

    /* Freeze this row once. A delayed rejection must not turn a valid
     * decision into a contradictory CSV row during a later read. */
    for (int i = 0; i < workers->worker_count; ++i)
        m.rejected_total += atomic_load(&workers->worker[i].rejected_frames);
    m.current_directive_valid = metric_frame_is_valid_and_fresh(frame)
        && (!burst_tracker || m.rejected_total == burst_tracker->reported_rejections)
        && eligible > 0
        && m.accepted_workers == eligible
        && m.fallback_workers == 0;
    m.previous_directive_valid = burst_tracker != NULL
        && burst_tracker->previous_directive_valid;
    m.directive_transition_valid = m.current_directive_valid
        && m.previous_directive_valid
        && (action_t)frame->directive != burst_tracker->previous_directive;

    for (int old_action = ACT_RUN; old_action < ACTION_COUNT; ++old_action) {
        for (int new_action = ACT_RUN; new_action < ACTION_COUNT; ++new_action) {
            int count = transition_counts[old_action][new_action];
            if (count == 0) continue;
            if (count > m.dominant_transition_count) {
                m.dominant_transition_count = count;
                m.dominant_old_action = old_action;
                m.dominant_new_action = new_action;
            }
            if (m.directive_transition_valid
                && new_action == (int)frame->directive
                && old_action != (int)frame->directive) {
                m.justified_changed_workers += count;
            }
        }
    }
    m.dominant_transition_fraction = m.changed_eligible_workers > 0
        ? clamp01((double)m.dominant_transition_count
                  / (double)m.changed_eligible_workers) : 0.0;
    m.justified_change_fraction = m.changed_eligible_workers > 0
        ? clamp01((double)m.justified_changed_workers
                  / (double)m.changed_eligible_workers) : 0.0;
    m.large_burst_event = m.changed_eligible_workers > 1
        && m.change_fraction >= LARGE_BURST_CHANGE_FRACTION
        && m.dominant_transition_fraction >= LARGE_BURST_DOMINANT_FRACTION;

    if (m.large_burst_event) {
        m.rolling_window_burst_count = 1;
        /* A row without a current large burst has neutral rolling diagnostics.
         * This avoids reporting a stale prior burst as if it were current. */
    }
    if (m.large_burst_event && burst_tracker != NULL) {
        for (size_t i = 0; i < BURST_HISTORY_SIZE; ++i) {
            const burst_history_entry_t *entry = &burst_tracker->history[i];
            if (!entry->valid || entry->sequence >= frame->sequence) continue;
            uint64_t sequence_gap = frame->sequence - entry->sequence;
            if (sequence_gap > BURST_WINDOW_SEQUENCE_DISTANCE) continue;
            if (entry->large_burst) {
                m.rolling_window_burst_count++;
                if (m.large_burst_event
                    && entry->old_action == m.dominant_new_action
                    && entry->new_action == m.dominant_old_action) {
                    m.rolling_window_oscillation_count++;
                }
            }
        }
    }
    m.repeated_oscillation_event = m.large_burst_event
        && m.rolling_window_oscillation_count > 0;
    m.oscillation_penalty = m.repeated_oscillation_event
        ? fmin(MAX_OSCILLATION_PENALTY,
               OSCILLATION_PENALTY_WEIGHT
               * (double)m.rolling_window_oscillation_count) : 0.0;

    /* A lone changed worker cannot demonstrate synchronization.  This
     * population-scale term is zero for zero/one eligible worker and for a
     * single changed worker; it rises to one only for a full cohort switch. */
    double population_scale = (eligible > 1 && m.changed_eligible_workers > 1)
        ? (double)(m.changed_eligible_workers - 1) / (double)(eligible - 1) : 0.0;
    double justification_factor = JUSTIFIED_BURST_FACTOR
        + (1.0 - JUSTIFIED_BURST_FACTOR) * (1.0 - m.justified_change_fraction);
    double burst_penalty = BURST_PENALTY_WEIGHT * m.change_fraction
        * population_scale * m.dominant_transition_fraction * justification_factor;
    m.s4_burst = clamp01(1.0 - burst_penalty - m.oscillation_penalty);

    m.migration_observed_success_fraction = fraction_or_one(
        m.migration_observed_success_count, m.migration_attempt_count);
    m.sleep_effectiveness_fraction = fraction_or_one(
        m.sleep_effective_success_count, m.sleep_attempt_count);
    m.yield_call_success_fraction = fraction_or_one(
        m.yield_call_success_count, m.yield_attempt_count);
    m.throttle_operation_success_fraction = fraction_or_one(
        m.throttle_operation_success_count, m.throttle_attempt_count);
    m.fallback_fraction = eligible > 0
        ? clamp01((double)m.fallback_workers / (double)eligible) : 0.0;
    /* Burst-aware stability is now part of canonical S4/Q/control. The
     * conservative minimum preserves the exact all-stable/all-switch bounds. */
    if (m.s4_burst < m.s4) m.s4 = m.s4_burst;
    const double factors[] = {m.s1, m.s2, m.s3, m.s4};
    m.q = normalized_geometric_mean(factors, sizeof(factors) / sizeof(factors[0]));
    return m;
}

bool coordination_sample_complete(const worker_block_t *workers,
                                  const coord_metrics_t *metrics) {
    (void)workers;
    return metrics->eligible_workers > 0
        && metrics->accepted_workers == metrics->eligible_workers;
}

#ifdef ORCHESTRA_UNIT_TEST
/* Kept as a test oracle for the aggregate implementation below. */
static double population_utility_reference(const action_t actions[MAX_WORKERS],
                                           const action_t previous[MAX_WORKERS],
                                           const int states[MAX_WORKERS],
                                           int n, action_t directive) {
    if (n <= 0) return 1.0;
    int state_totals[STATE_COUNT] = {0};
    int state_actions[STATE_COUNT][ACTION_COUNT] = {{0}};
    int compliant = 0, changed = 0;
    for (int i = 0; i < n; ++i) {
        state_totals[states[i]]++;
        state_actions[states[i]][actions[i]]++;
        if (actions[i] == directive) compliant++;
        if (actions[i] != previous[i]) changed++;
    }
    double s2 = (double)compliant / n;
    double coherent = 0.0;
    for (int state = 0; state < STATE_COUNT; ++state) {
        if (state_totals[state] == 0) continue;
        double state_coherence = state_totals[state] == 1 ? 1.0
            : clamp01(1.0 - normalized_entropy_from_counts(state_actions[state],
                                                            state_totals[state]));
        coherent += state_coherence * (double)state_totals[state];
    }
    double s3 = clamp01(coherent / (double)n);
    double s4 = 1.0 - (double)changed / n;
    const double factors[] = {s2, s3, s4};
    return normalized_geometric_mean(factors, sizeof(factors) / sizeof(factors[0]));
}
#endif

typedef struct {
    int eligible;
    int state_totals[STATE_COUNT];
    int state_actions[STATE_COUNT][ACTION_COUNT];
    int compliant;
    int changed;
} population_counters_t;

static double population_utility_from_counters(const population_counters_t *counters) {
    if (counters->eligible <= 0) return 1.0;
    double s2 = (double)counters->compliant / (double)counters->eligible;
    double coherent = 0.0;
    for (int state = 0; state < STATE_COUNT; ++state) {
        int count = counters->state_totals[state];
        if (count == 0) continue;
        double state_coherence = count == 1 ? 1.0
            : clamp01(1.0 - normalized_entropy_from_counts(
                counters->state_actions[state], count));
        coherent += state_coherence * (double)count;
    }
    double s3 = clamp01(coherent / (double)counters->eligible);
    double s4 = 1.0 - (double)counters->changed / (double)counters->eligible;
    const double factors[] = {s2, s3, s4};
    return normalized_geometric_mean(factors, sizeof(factors) / sizeof(factors[0]));
}

void assign_difference_rewards(worker_block_t *workers,
                               const signal_payload_t *frame) {
    action_t actions[MAX_WORKERS] = {0}, previous[MAX_WORKERS] = {0};
    int indices[MAX_WORKERS] = {0};
    int states[MAX_WORKERS] = {0};
    bool has_previous[MAX_WORKERS] = {false};
    int n = 0;
    for (int i = 0; i < workers->worker_count; ++i) {
        worker_state_t *w = &workers->worker[i];
        worker_snapshot_t snapshot;
        if (!read_worker_snapshot(w, &snapshot) || snapshot.exempt_rt || !snapshot.alive)
            continue;
        if (snapshot.action < ACT_RUN || snapshot.action >= ACTION_COUNT ||
            snapshot.state_index < 0 || snapshot.state_index >= STATE_COUNT ||
            (snapshot.has_previous_action &&
             (snapshot.previous_action < ACT_RUN ||
              snapshot.previous_action >= ACTION_COUNT)))
            continue;
        indices[n] = i;
        actions[n] = snapshot.action;
        previous[n] = snapshot.previous_action;
        states[n] = snapshot.state_index;
        has_previous[n] = snapshot.has_previous_action;
        n++;
    }
    population_counters_t counters = {.eligible = n};
    for (int j = 0; j < n; ++j) {
        counters.state_totals[states[j]]++;
        counters.state_actions[states[j]][actions[j]]++;
        if (actions[j] == (action_t)frame->directive) counters.compliant++;
        if (has_previous[j] && actions[j] != previous[j]) counters.changed++;
    }
    double global = population_utility_from_counters(&counters);
    for (int j = 0; j < n; ++j) {
        action_t original = actions[j];
        /* The fixed counterfactual alters only this worker's aggregate terms. */
        population_counters_t counterfactual = counters;
        counterfactual.state_actions[states[j]][original]--;
        counterfactual.state_actions[states[j]][ACT_YIELD]++;
        if (original == (action_t)frame->directive) counterfactual.compliant--;
        if (ACT_YIELD == (action_t)frame->directive) counterfactual.compliant++;
        if (has_previous[j] && original != previous[j]) counterfactual.changed--;
        if (has_previous[j] && ACT_YIELD != previous[j]) counterfactual.changed++;
        double counterfactual_utility = population_utility_from_counters(&counterfactual);
        double difference = (double)n * (global - counterfactual_utility);
        if (difference > LOCAL_REWARD_MATCH) difference = LOCAL_REWARD_MATCH;
        if (difference < LOCAL_REWARD_MISMATCH) difference = LOCAL_REWARD_MISMATCH;
        double local = (original == (action_t)frame->directive)
                     ? LOCAL_REWARD_MATCH : LOCAL_REWARD_MISMATCH;
        if (frame->thermal_proxy > 0.90 && original == ACT_RUN) local -= 0.40;
        if (has_previous[j] && original != previous[j])
            local -= frame->switch_penalty;
        double reward = (1.0 - DIFFERENCE_WEIGHT) * local + DIFFERENCE_WEIGHT * difference;
        atomic_store(&workers->worker[indices[j]].reward, reward);
        atomic_store_explicit(&workers->worker[indices[j]].reward_sequence,
                              frame->sequence, memory_order_release);
    }
}
