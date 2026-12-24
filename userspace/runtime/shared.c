/* SPDX-License-Identifier: MIT */
/* Initialize the shared mappings and read coherent worker observations. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <limits.h>
#include <linux/futex.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sched.h>

#include "shared.h"
#include "clock.h"
#include "model_math.h"

_Static_assert(sizeof(_Atomic uint32_t) == 4 && _Alignof(_Atomic uint32_t) >= 4,
               "Linux shared futex requires an aligned 32-bit word");

void signal_runtime_event(_Atomic uint32_t *word) {
    atomic_fetch_add_explicit(word, 1u, memory_order_release);
    (void)syscall(SYS_futex, word, FUTEX_WAKE, INT_MAX, NULL, NULL, 0);
}

/* A small group publishes two waves of progress per tick. A separate
 * wake for every member repeatedly preempts the rest of the group. The
 * acquire/release increments order all preceding publications before the
 * final scan. Sequence reads are wake hints only. The parent verifies
 * every complete snapshot and retains its absolute timeout. */
void signal_bridge_progress(worker_block_t *workers, uint64_t sequence, bool completed) {
    if (!sequence || workers->worker_count > 8 || workers->rt_exempt_count) {
        signal_runtime_event(&workers->progress_event);
        return;
    }
    atomic_fetch_add_explicit(&workers->progress_event, 1u, memory_order_acq_rel);
    for (int i = 0; i < workers->worker_count; ++i) {
        worker_state_t *w = &workers->worker[i];
        if (!atomic_load_explicit(&w->alive, memory_order_acquire)) break;
        uint64_t observed = completed
            ? atomic_load_explicit(&w->action_sequence, memory_order_acquire)
            : atomic_load_explicit(&w->accepted_sequence, memory_order_acquire);
        if (observed < sequence) return;
    }
    (void)syscall(SYS_futex, &workers->progress_event, FUTEX_WAKE, 1, NULL, NULL, 0);
}

void wait_runtime_event(const _Atomic uint32_t *word, uint32_t seen,
                        uint64_t deadline_ns) {
    uint64_t now = monotonic_ns();
    if (now >= deadline_ns) return;
    /* Never wait indefinitely when the peer exits. FUTEX_PRIVATE_FLAG is
     * invalid here because the mappings span several processes. */
    uint64_t remaining = deadline_ns - now;
    if (remaining > UINT64_C(100000000)) remaining = UINT64_C(100000000);
    /* Preemption before the syscall must not start a fresh relative wait.
     * WAIT_BITSET defaults to CLOCK_MONOTONIC. */
    uint64_t wake_ns = now + remaining;
    struct timespec until = {
        .tv_sec = (time_t)(wake_ns / UINT64_C(1000000000)),
        .tv_nsec = (long)(wake_ns % UINT64_C(1000000000))
    };
    if (syscall(SYS_futex, word, FUTEX_WAIT_BITSET, seen, &until, NULL,
                FUTEX_BITSET_MATCH_ANY) == -1 &&
        errno != EAGAIN && errno != EINTR && errno != ETIMEDOUT) {
        /* Restricted environments may lack futex. Retain bounded polling. */
        now = monotonic_ns();
        if (now < wake_ns)
            sleep_until_ns(now + (wake_ns - now > 500000 ? 500000 : wake_ns - now));
    }
}

static void initialize_signal_reader_diagnostics(signal_reader_diagnostics_t *diagnostics) {
    atomic_init(&diagnostics->read_attempts, 0);
    atomic_init(&diagnostics->verified_reads, 0);
    atomic_init(&diagnostics->retries, 0);
    atomic_init(&diagnostics->retry_exhaustions, 0);
    atomic_init(&diagnostics->unstable_slot_observations, 0);
    atomic_init(&diagnostics->contention_safe_fallbacks, 0);
    atomic_init(&diagnostics->invalid_fields, 0);
    atomic_init(&diagnostics->invalid_schema, 0);
    atomic_init(&diagnostics->invalid_tier, 0);
    atomic_init(&diagnostics->invalid_source, 0);
    atomic_init(&diagnostics->invalid_directive, 0);
    atomic_init(&diagnostics->invalid_sequence, 0);
    atomic_init(&diagnostics->stale_frames, 0);
    atomic_init(&diagnostics->invalid_key_epochs, 0);
    atomic_init(&diagnostics->hmac_failures, 0);
}

static void initialize_signal_publisher_diagnostics(signal_publisher_diagnostics_t *diagnostics) {
    atomic_init(&diagnostics->publication_attempts, 0);
    atomic_init(&diagnostics->publications, 0);
    atomic_init(&diagnostics->publication_contention, 0);
    atomic_init(&diagnostics->generation_exhaustions, 0);
}

static void initialize_selected_signal_publication(selected_signal_publication_t *publication) {
#if ORCHESTRA_SIGNAL_PUBLICATION_LEGACY
    atomic_init(&publication->publish_version, 0);
    for (size_t i = 0; i < SIGNAL_WIRE_SIZE; ++i)
        atomic_init(&publication->wire[i], 0);
    for (size_t i = 0; i < HMAC_SIZE; ++i)
        atomic_init(&publication->hmac[i], 0);
#else
    atomic_init(&publication->publication_token.value, 0);
    for (size_t slot = 0; slot < SIGNAL_PUBLICATION_SLOT_COUNT; ++slot) {
        atomic_init(&publication->slot[slot].sequence.value, 0);
        for (size_t word = 0; word < SIGNAL_FRAME_WORD_COUNT; ++word)
            atomic_init(&publication->slot[slot].words[word], 0);
    }
#endif
}

static void initialize_signal_reader_gates(signal_reader_gates_t *gates) {
    for (size_t slot = 0; slot < SIGNAL_PUBLICATION_SLOT_COUNT; ++slot)
        atomic_init(&gates->access_state[slot].value, 0);
}

void initialize_shared_state(signal_bus_t *bus, signal_reader_gates_t *gates,
                             worker_block_t *workers, int worker_count,
                             int rt_exempt_count) {
    memset(bus, 0, sizeof(*bus));
    memset(gates, 0, sizeof(*gates));
    memset(workers, 0, sizeof(*workers));
    initialize_selected_signal_publication(&bus->publication);
    initialize_signal_reader_gates(gates);
    initialize_signal_publisher_diagnostics(&bus->diagnostics);
    atomic_init(&bus->consensus_lock, 0);
    atomic_init(&bus->stop, 0);
    atomic_init(&bus->frame_event, 0);
    atomic_init(&workers->progress_event, 0);
    atomic_init(&workers->reply_event, 0);
    atomic_init(&bus->policy_mode, POLICY_MODE_TRAIN);
    atomic_init(&bus->controller_state, CONTROL_STATE_NORMAL);
    atomic_init(&bus->policy_update_allowed, 1);
    atomic_init(&bus->policy_exploration_enabled, 1);
    atomic_init(&bus->policy_consensus_enabled, 1);
    atomic_init(&bus->kernel_bridge_enabled, 0);
    workers->worker_count = worker_count;
    workers->rt_exempt_count = rt_exempt_count;
    for (int i = 0; i < worker_count; ++i) {
        worker_state_t *worker = &workers->worker[i];
        atomic_init(&worker->decision_version, 0);
        atomic_init(&worker->action, ACT_SLEEP);
        atomic_init(&worker->previous_action, ACT_SLEEP);
        atomic_init(&worker->has_previous_action, 0);
        atomic_init(&worker->proposed_action, ACT_SLEEP);
        atomic_init(&worker->state_index, 0);
        atomic_init(&worker->next_state_index, 0);
        atomic_init(&worker->cpu_target, 0);
        atomic_init(&worker->exempt_rt, 0);
        atomic_init(&worker->alive, 0);
        atomic_init(&worker->heartbeat, 0);
        atomic_init(&worker->accepted_sequence, 0);
        atomic_init(&worker->rejected_frames, 0);
        atomic_init(&worker->q_update_active, 0);
        atomic_init(&worker->fallback_active, 0);
        atomic_init(&worker->fallback_reason, FALLBACK_REASON_NONE);
        atomic_init(&worker->action_attempted, 0);
        atomic_init(&worker->action_attempt_result, ACTION_ATTEMPT_NOT_ATTEMPTED);
        atomic_init(&worker->action_attempt_success, 0);
        atomic_init(&worker->action_errno, 0);
        atomic_init(&worker->cpu_before_action, -1);
        atomic_init(&worker->requested_cpu, -1);
        atomic_init(&worker->requested_cpu_valid, 0);
        atomic_init(&worker->cpu_after_action, -1);
        atomic_init(&worker->migration_observed, 0);
        atomic_init(&worker->requested_sleep_ns, 0);
        atomic_init(&worker->observed_sleep_ns, 0);
        atomic_init(&worker->yield_attempted, 0);
        atomic_init(&worker->throttle_attempted, 0);
        atomic_init(&worker->effective_action_result, EFFECTIVE_RESULT_NOT_ATTEMPTED);
        atomic_init(&worker->action_sequence, 0);
        atomic_init(&worker->kernel_publish_sequence, 0);
        atomic_init(&worker->kernel_publish_status, EXIT_FAILURE);
        atomic_init(&worker->reward, 0.0);
        atomic_init(&worker->reward_sequence, 0);
        initialize_signal_reader_diagnostics(&worker->publication_diagnostics);
    }
}

static bool selected_signal_publication_atomics_are_lock_free(
    selected_signal_publication_t *publication) {
#if ORCHESTRA_SIGNAL_PUBLICATION_LEGACY
    if (!atomic_is_lock_free(&publication->publish_version)) return false;
    for (size_t i = 0; i < SIGNAL_WIRE_SIZE; ++i)
        if (!atomic_is_lock_free(&publication->wire[i])) return false;
    for (size_t i = 0; i < HMAC_SIZE; ++i)
        if (!atomic_is_lock_free(&publication->hmac[i])) return false;
#else
    if (!atomic_is_lock_free(&publication->publication_token.value)) return false;
    for (size_t slot = 0; slot < SIGNAL_PUBLICATION_SLOT_COUNT; ++slot) {
        if (!atomic_is_lock_free(&publication->slot[slot].sequence.value)) return false;
        for (size_t word = 0; word < SIGNAL_FRAME_WORD_COUNT; ++word)
            if (!atomic_is_lock_free(&publication->slot[slot].words[word])) return false;
    }
#endif
    return true;
}

bool shared_atomics_are_lock_free(signal_bus_t *bus,
                                  signal_reader_gates_t *gates,
                                  worker_block_t *workers) {
    bool gates_lock_free = true;
    for (size_t slot = 0; slot < SIGNAL_PUBLICATION_SLOT_COUNT; ++slot)
        gates_lock_free = gates_lock_free
                       && atomic_is_lock_free(&gates->access_state[slot].value);
    return selected_signal_publication_atomics_are_lock_free(&bus->publication)
        && gates_lock_free
        && atomic_is_lock_free(&bus->frame_event)
        && atomic_is_lock_free(&workers->progress_event)
        && atomic_is_lock_free(&workers->reply_event)
        && atomic_is_lock_free(&bus->consensus_lock)
        && atomic_is_lock_free(&workers->worker[0].decision_version)
        && atomic_is_lock_free(&workers->worker[0].action)
        && atomic_is_lock_free(&workers->worker[0].reward)
        && atomic_is_lock_free(&workers->worker[0].requested_sleep_ns)
        && atomic_is_lock_free(&workers->worker[0].action_sequence)
        && atomic_is_lock_free(&bus->policy_mode)
        && atomic_is_lock_free(&bus->controller_state);
}

void record_worker_decision(worker_state_t *ws, action_t action, int state,
                            bool fallback_active,
                            fallback_reason_t fallback_reason,
                            uint64_t accepted_sequence) {
    int had_previous = atomic_load_explicit(&ws->has_previous_action,
                                             memory_order_relaxed);
    action_t previous = had_previous
        ? (action_t)atomic_load_explicit(&ws->action, memory_order_relaxed)
        : action;
    atomic_fetch_add_explicit(&ws->decision_version, 1u, memory_order_acq_rel);
    atomic_store_explicit(&ws->previous_action, previous, memory_order_relaxed);
    atomic_store_explicit(&ws->has_previous_action, 1, memory_order_relaxed);
    atomic_store_explicit(&ws->proposed_action, action, memory_order_relaxed);
    atomic_store_explicit(&ws->state_index, state, memory_order_relaxed);
    atomic_store_explicit(&ws->action, action, memory_order_relaxed);
    atomic_store_explicit(&ws->fallback_active, fallback_active ? 1 : 0,
                          memory_order_relaxed);
    atomic_store_explicit(&ws->fallback_reason, fallback_reason, memory_order_relaxed);
    atomic_store_explicit(&ws->accepted_sequence, accepted_sequence,
                          memory_order_relaxed);
    /* An outcome is attributable only after this decision's action completes. */
    atomic_store_explicit(&ws->action_attempted, 0, memory_order_relaxed);
    atomic_store_explicit(&ws->action_attempt_result, ACTION_ATTEMPT_NOT_ATTEMPTED,
                          memory_order_relaxed);
    atomic_store_explicit(&ws->action_attempt_success, 0, memory_order_relaxed);
    atomic_store_explicit(&ws->action_errno, 0, memory_order_relaxed);
    /* Capture the worker CPU while publishing its decision. A controller
     * choosing a migration target runs in a different process. */
    atomic_store_explicit(&ws->cpu_before_action, action == ACT_MIGRATE ? sched_getcpu() : -1,
                          memory_order_relaxed);
    atomic_store_explicit(&ws->requested_cpu, -1, memory_order_relaxed);
    atomic_store_explicit(&ws->requested_cpu_valid, 0, memory_order_relaxed);
    atomic_store_explicit(&ws->cpu_after_action, -1, memory_order_relaxed);
    atomic_store_explicit(&ws->migration_observed, 0, memory_order_relaxed);
    atomic_store_explicit(&ws->requested_sleep_ns, 0, memory_order_relaxed);
    atomic_store_explicit(&ws->observed_sleep_ns, 0, memory_order_relaxed);
    atomic_store_explicit(&ws->yield_attempted, 0, memory_order_relaxed);
    atomic_store_explicit(&ws->throttle_attempted, 0, memory_order_relaxed);
    atomic_store_explicit(&ws->effective_action_result, EFFECTIVE_RESULT_NOT_ATTEMPTED,
                          memory_order_relaxed);
    atomic_store_explicit(&ws->action_sequence, 0, memory_order_relaxed);
    atomic_fetch_add_explicit(&ws->decision_version, 1u, memory_order_release);
}

void record_worker_action_observation(worker_state_t *ws,
                                      const action_observation_t *observation,
                                      uint64_t sequence) {
    atomic_fetch_add_explicit(&ws->decision_version, 1u, memory_order_acq_rel);
    atomic_store_explicit(&ws->action_attempted, observation->action_attempted ? 1 : 0,
                          memory_order_relaxed);
    atomic_store_explicit(&ws->action_attempt_result, observation->action_attempt_result,
                          memory_order_relaxed);
    atomic_store_explicit(&ws->action_attempt_success,
                          observation->action_attempt_result == ACTION_ATTEMPT_SUCCEEDED ? 1 : 0,
                          memory_order_relaxed);
    atomic_store_explicit(&ws->action_errno, observation->action_errno,
                          memory_order_relaxed);
    atomic_store_explicit(&ws->cpu_before_action, observation->cpu_before_action,
                          memory_order_relaxed);
    atomic_store_explicit(&ws->requested_cpu, observation->requested_cpu,
                          memory_order_relaxed);
    atomic_store_explicit(&ws->requested_cpu_valid,
                          observation->requested_cpu_valid ? 1 : 0,
                          memory_order_relaxed);
    atomic_store_explicit(&ws->cpu_after_action, observation->cpu_after_action,
                          memory_order_relaxed);
    atomic_store_explicit(&ws->migration_observed,
                          observation->migration_observed ? 1 : 0,
                          memory_order_relaxed);
    atomic_store_explicit(&ws->requested_sleep_ns, observation->requested_sleep_ns,
                          memory_order_relaxed);
    atomic_store_explicit(&ws->observed_sleep_ns, observation->observed_sleep_ns,
                          memory_order_relaxed);
    atomic_store_explicit(&ws->yield_attempted, observation->yield_attempted ? 1 : 0,
                          memory_order_relaxed);
    atomic_store_explicit(&ws->throttle_attempted,
                          observation->throttle_attempted ? 1 : 0,
                          memory_order_relaxed);
    atomic_store_explicit(&ws->fallback_reason, observation->fallback_reason,
                          memory_order_relaxed);
    atomic_store_explicit(&ws->effective_action_result,
                          observation->effective_action_result, memory_order_relaxed);
    atomic_store_explicit(&ws->action_sequence, sequence, memory_order_relaxed);
    atomic_fetch_add_explicit(&ws->decision_version, 1u, memory_order_release);
}

bool read_worker_snapshot(const worker_state_t *ws, worker_snapshot_t *out) {
    for (int attempt = 0; attempt < 20; ++attempt) {
        uint64_t v1 = atomic_load_explicit(&ws->decision_version, memory_order_acquire);
        if (v1 & 1u) continue;
        worker_snapshot_t snapshot = {
            .action = (action_t)atomic_load_explicit(&ws->action, memory_order_relaxed),
            .previous_action = (action_t)atomic_load_explicit(&ws->previous_action,
                                                               memory_order_relaxed),
            .has_previous_action = atomic_load_explicit(&ws->has_previous_action,
                                                        memory_order_relaxed) != 0,
            .state_index = atomic_load_explicit(&ws->state_index, memory_order_relaxed),
            .alive = atomic_load_explicit(&ws->alive, memory_order_relaxed) != 0,
            .exempt_rt = atomic_load_explicit(&ws->exempt_rt, memory_order_relaxed) != 0,
            .fallback_active = atomic_load_explicit(&ws->fallback_active,
                                                    memory_order_relaxed) != 0,
            .accepted_sequence = atomic_load_explicit(&ws->accepted_sequence,
                                                      memory_order_relaxed),
            .action_attempted = atomic_load_explicit(&ws->action_attempted,
                                                      memory_order_relaxed) != 0,
            .action_attempt_result = (action_attempt_result_t)atomic_load_explicit(
                &ws->action_attempt_result, memory_order_relaxed),
            .action_attempt_success = atomic_load_explicit(&ws->action_attempt_success,
                                                            memory_order_relaxed) != 0,
            .action_errno = atomic_load_explicit(&ws->action_errno, memory_order_relaxed),
            .cpu_before_action = atomic_load_explicit(&ws->cpu_before_action,
                                                      memory_order_relaxed),
            .requested_cpu = atomic_load_explicit(&ws->requested_cpu,
                                                  memory_order_relaxed),
            .requested_cpu_valid = atomic_load_explicit(&ws->requested_cpu_valid,
                                                        memory_order_relaxed) != 0,
            .cpu_after_action = atomic_load_explicit(&ws->cpu_after_action,
                                                     memory_order_relaxed),
            .migration_observed = atomic_load_explicit(&ws->migration_observed,
                                                        memory_order_relaxed) != 0,
            .requested_sleep_ns = atomic_load_explicit(&ws->requested_sleep_ns,
                                                        memory_order_relaxed),
            .observed_sleep_ns = atomic_load_explicit(&ws->observed_sleep_ns,
                                                       memory_order_relaxed),
            .yield_attempted = atomic_load_explicit(&ws->yield_attempted,
                                                     memory_order_relaxed) != 0,
            .throttle_attempted = atomic_load_explicit(&ws->throttle_attempted,
                                                        memory_order_relaxed) != 0,
            .fallback_reason = (fallback_reason_t)atomic_load_explicit(
                &ws->fallback_reason, memory_order_relaxed),
            .effective_action_result = (effective_action_result_t)atomic_load_explicit(
                &ws->effective_action_result, memory_order_relaxed),
            .action_sequence = atomic_load_explicit(&ws->action_sequence,
                                                    memory_order_relaxed)
        };
        atomic_thread_fence(memory_order_acquire);
        uint64_t v2 = atomic_load_explicit(&ws->decision_version, memory_order_acquire);
        if (v1 == v2 && !(v2 & 1u)) {
            *out = snapshot;
            return true;
        }
    }
    return false;
}

static bool workers_at_sequence(const worker_block_t *workers,
                                uint64_t sequence, bool require_action) {
    int eligible = 0;

    for (int i = 0; i < workers->worker_count; ++i) {
        worker_snapshot_t snapshot;

        if (!read_worker_snapshot(&workers->worker[i], &snapshot)) return false;
        if (snapshot.exempt_rt || !snapshot.alive) continue;
        eligible++;
        if (snapshot.accepted_sequence != sequence) return false;
        if (require_action && (snapshot.action_sequence != sequence ||
                               !snapshot.action_attempted)) return false;
    }
    return eligible > 0;
}

static bool workers_completed_sequence(const worker_block_t *workers,
                                       uint64_t sequence) {
    return workers_at_sequence(workers, sequence, true);
}

static void wait_for_progress(const worker_block_t *workers, uint64_t sequence,
                              uint64_t deadline_ns, bool require_action) {
    while (!stop_requested() && monotonic_ns() < deadline_ns) {
        uint32_t seen = atomic_load_explicit(&workers->progress_event, memory_order_acquire);
        if (require_action ? workers_completed_sequence(workers, sequence)
                           : workers_at_sequence(workers, sequence, false)) return;
        wait_runtime_event(&workers->progress_event, seen, deadline_ns);
    }
}

void wait_for_worker_decisions(const worker_block_t *workers,
                               uint64_t sequence, uint64_t deadline_ns) {
    wait_for_progress(workers, sequence, deadline_ns, false);
}

void wait_for_worker_sequence(const worker_block_t *workers,
                              uint64_t sequence, uint64_t deadline_ns) {
    wait_for_progress(workers, sequence, deadline_ns, true);
}
