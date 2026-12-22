/* SPDX-License-Identifier: MIT */
/* Run one Linux action and record the observed outcome. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <math.h>
#include <sched.h>
#include <time.h>
#include <unistd.h>

#include "actions.h"
#include "clock.h"

void busy_work_ms(int ms, uint64_t *rng) {
    uint64_t start = monotonic_ns();
    uint64_t duration_ns = (uint64_t)(unsigned int)ms * 1000000u;
    volatile double x = (double)((*rng & 0xffffu) + 1u);
    while ((monotonic_ns() - start) < duration_ns) {
        for (int i = 0; i < 2500; ++i) x = sin(x) * cos(x + 0.0001) + sqrt(fabs(x) + 1.0);
    }
    *rng ^= (uint64_t)(fabs(x) * 1000003.0) + 0x9e3779b97f4a7c15ull;
}

static bool action_sleep_ns(uint64_t requested_ns, uint64_t *observed_ns,
                            int *action_error) {
    if (requested_ns > MAX_ACTION_SLEEP_NS) {
        *observed_ns = 0;
        *action_error = EINVAL;
        return false;
    }
    struct timespec remaining = {
        .tv_sec = (time_t)(requested_ns / UINT64_C(1000000000)),
        .tv_nsec = (long)(requested_ns % UINT64_C(1000000000))
    };
    uint64_t start = monotonic_ns();
    int saved_error = 0;
    bool complete = false;
    for (int attempt = 0; attempt < 4; ++attempt) {
        if (nanosleep(&remaining, &remaining) == 0) {
            complete = true;
            break;
        }
        saved_error = errno;
        if (saved_error != EINTR || stop_requested()) break;
    }
    uint64_t end = monotonic_ns();
    *observed_ns = end >= start ? end - start : 0;
    *action_error = complete ? 0 : (saved_error != 0 ? saved_error : EIO);
    return complete;
}

static bool sleep_elapsed_is_undershoot(uint64_t requested_ns, uint64_t observed_ns) {
    return requested_ns > SLEEP_UNDERSLEEP_TOLERANCE_NS
        && observed_ns < requested_ns - SLEEP_UNDERSLEEP_TOLERANCE_NS;
}

static bool sleep_elapsed_is_excessive_overshoot(uint64_t requested_ns,
                                                  uint64_t observed_ns) {
    return requested_ns <= UINT64_MAX - SLEEP_OVERSLEEP_MAX_NS
        && observed_ns > requested_ns + SLEEP_OVERSLEEP_MAX_NS;
}

static effective_action_result_t classify_effective_action(
    const action_observation_t *observation) {
    if (observation->fallback_reason != FALLBACK_REASON_NONE)
        return EFFECTIVE_RESULT_FALLBACK;
    if (observation->selected_action < ACT_RUN || observation->selected_action >= ACTION_COUNT)
        return EFFECTIVE_RESULT_INVALID_ACTION;
    if (!observation->action_attempted)
        return EFFECTIVE_RESULT_NOT_ATTEMPTED;
    if (observation->selected_action == ACT_MIGRATE && !observation->requested_cpu_valid)
        return EFFECTIVE_RESULT_INVALID_REQUESTED_CPU;
    if (observation->action_attempt_result != ACTION_ATTEMPT_SUCCEEDED
        || observation->action_errno != 0)
        return EFFECTIVE_RESULT_ACTION_ERROR;
    if (observation->selected_action == ACT_SLEEP
        || observation->selected_action == ACT_THROTTLE) {
        if (sleep_elapsed_is_undershoot(observation->requested_sleep_ns,
                                        observation->observed_sleep_ns))
            return EFFECTIVE_RESULT_UNDERSLEEP;
        if (sleep_elapsed_is_excessive_overshoot(observation->requested_sleep_ns,
                                                 observation->observed_sleep_ns))
            return EFFECTIVE_RESULT_EXCESSIVE_OVERSLEEP;
    }
    if (observation->selected_action == ACT_MIGRATE && !observation->migration_observed)
        return EFFECTIVE_RESULT_MIGRATION_NOT_OBSERVED;
    return EFFECTIVE_RESULT_SUCCESS;
}

static int choose_migration_cpu(int current_cpu, int worker_index,
                                bool *requested_cpu_valid) {
    cpu_set_t set;
    if (sched_getaffinity(0, sizeof(set), &set) != 0) {
        *requested_cpu_valid = false;
        return -1;
    }
    int first_allowed = -1;
    for (int cpu = 0; cpu < CPU_SETSIZE; ++cpu) {
        if (!CPU_ISSET((size_t)(unsigned int)cpu, &set)) continue;
        if (first_allowed < 0) first_allowed = cpu;
        if (current_cpu >= 0 && cpu != current_cpu
            && ((cpu + worker_index) % 2 == 0 || first_allowed == current_cpu)) {
            *requested_cpu_valid = true;
            return cpu;
        }
    }
    *requested_cpu_valid = first_allowed >= 0;
    return first_allowed;
}

action_observation_t perform_action(action_t action, int worker_index,
                                    uint64_t *rng,
                                    fallback_reason_t fallback_reason) {
    action_observation_t observation = {
        .selected_action = action,
        .action_attempted = true,
        .action_attempt_result = ACTION_ATTEMPT_SUCCEEDED,
        .action_errno = 0,
        .cpu_before_action = sched_getcpu(),
        .requested_cpu = -1,
        .requested_cpu_valid = false,
        .cpu_after_action = -1,
        .migration_observed = false,
        .requested_sleep_ns = 0,
        .observed_sleep_ns = 0,
        .yield_attempted = false,
        .throttle_attempted = false,
        .fallback_reason = fallback_reason,
        .effective_action_result = EFFECTIVE_RESULT_NOT_ATTEMPTED
    };
    int sleep_error = 0;
    switch (action) {
        case ACT_RUN:
            busy_work_ms(10, rng);
            break;
        case ACT_SLEEP:
            observation.requested_sleep_ns = UINT64_C(35000000);
            if (!action_sleep_ns(observation.requested_sleep_ns,
                                 &observation.observed_sleep_ns, &sleep_error)) {
                observation.action_attempt_result = ACTION_ATTEMPT_FAILED;
                observation.action_errno = sleep_error;
            }
            break;
        case ACT_MIGRATE: {
            cpu_set_t original_set;
            bool affinity_changed = false;

            if (sched_getaffinity(0, sizeof(original_set), &original_set) != 0) {
                observation.action_attempt_result = ACTION_ATTEMPT_FAILED;
                observation.action_errno = errno;
                break;
            }
            observation.requested_cpu = choose_migration_cpu(observation.cpu_before_action,
                                                              worker_index,
                                                              &observation.requested_cpu_valid);
            if (!observation.requested_cpu_valid) {
                observation.action_attempt_result = ACTION_ATTEMPT_FAILED;
                observation.action_errno = EINVAL;
                break;
            }
            cpu_set_t set;
            CPU_ZERO(&set);
            CPU_SET((size_t)(unsigned int)observation.requested_cpu, &set);
            if (sched_setaffinity(0, sizeof(set), &set) != 0) {
                observation.action_attempt_result = ACTION_ATTEMPT_FAILED;
                observation.action_errno = errno;
                break;
            }
            affinity_changed = true;
            busy_work_ms(5, rng);
            if (sched_yield() != 0) {
                observation.action_attempt_result = ACTION_ATTEMPT_FAILED;
                observation.action_errno = errno;
            }
            observation.cpu_after_action = sched_getcpu();
            observation.migration_observed = observation.cpu_after_action
                == observation.requested_cpu;
            /* MIGRATE is one decision, not a permanent affinity policy. */
            if (affinity_changed) {
                int restore_error = 0;
                bool restored = false;
                for (int attempt = 0; attempt < 3; ++attempt) {
                    if (sched_setaffinity(0, sizeof(original_set),
                                          &original_set) == 0) {
                        restored = true;
                        break;
                    }
                    restore_error = errno;
                    if (restore_error != EINTR)
                        break;
                }
                if (!restored) {
                    /* Continuing would silently turn one MIGRATE decision
                     * into permanent affinity policy.  Stop the run after
                     * recording the failed action; process exit removes the
                     * narrowed affinity state. */
                    observation.action_attempt_result = ACTION_ATTEMPT_FAILED;
                    observation.action_errno = restore_error != 0 ?
                        restore_error : EIO;
                    observation.fatal_process_state = true;
                }
            }
            break;
        }
        case ACT_THROTTLE:
            observation.throttle_attempted = true;
            busy_work_ms(2, rng);
            observation.requested_sleep_ns = UINT64_C(25000000);
            if (!action_sleep_ns(observation.requested_sleep_ns,
                                 &observation.observed_sleep_ns, &sleep_error)) {
                observation.action_attempt_result = ACTION_ATTEMPT_FAILED;
                observation.action_errno = sleep_error;
            }
            break;
        case ACT_YIELD:
            busy_work_ms(3, rng);
            observation.yield_attempted = true;
            if (sched_yield() != 0) {
                observation.action_attempt_result = ACTION_ATTEMPT_FAILED;
                observation.action_errno = errno;
            }
            observation.requested_sleep_ns = UINT64_C(4000000);
            (void)action_sleep_ns(observation.requested_sleep_ns,
                                  &observation.observed_sleep_ns, &sleep_error);
            break;
        default:
            observation.action_attempt_result = ACTION_ATTEMPT_FAILED;
            observation.action_errno = EINVAL;
            break;
    }
    observation.cpu_after_action = observation.cpu_after_action >= 0
        ? observation.cpu_after_action : sched_getcpu();
    observation.effective_action_result = classify_effective_action(&observation);
    return observation;
}
