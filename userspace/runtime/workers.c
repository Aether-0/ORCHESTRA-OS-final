/* SPDX-License-Identifier: MIT */
/* Worker lifecycle, policy decisions and the real-time bypass path. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <math.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <unistd.h>
#include <time.h>
#include "../../kernel/sched_ext/include/orchestra_fair.h"

#include "workers.h"
#include "actions.h"
#include "clock.h"
#include "model_math.h"
#include "publication.h"
#include "shared.h"

static uint64_t rng_next(uint64_t *state) {
    uint64_t x = *state;
    x ^= x >> 12; x ^= x << 25; x ^= x >> 27;
    *state = x;
    return x * 2685821657736338717ull;
}

static double rng_uniform(uint64_t *state) {
    return (double)(rng_next(state) >> 11) * (1.0 / 9007199254740992.0);
}

static double rng_normal(uint64_t *state) {
    double u1 = fmax(1e-12, rng_uniform(state));
    double u2 = rng_uniform(state);
    return sqrt(-2.0 * log(u1)) * cos(2.0 * M_PI * u2);
}

static action_t greedy_action(const double qtable[QTABLE_SIZE], int state, uint64_t *rng) {
    double best = qtable[qindex(state, 0)];
    int candidates[ACTION_COUNT];
    int n = 1;
    candidates[0] = 0;
    for (int a = 1; a < ACTION_COUNT; ++a) {
        double q = qtable[qindex(state, a)];
        if (q > best + 1e-12) { best = q; candidates[0] = a; n = 1; }
        else if (fabs(q - best) <= 1e-12) candidates[n++] = a;
    }
    return (action_t)candidates[(int)(rng_uniform(rng) * n) % n];
}

/* Deferred service is repaid by CPU execution, never by waiting. Sample
 * after acknowledgement so time before the debit cannot fund another
 * request. The kernel owns the actual balance and the progress guard. */
static uint64_t worker_cpu_ns(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts) != 0) return UINT64_MAX;
    return (uint64_t)ts.tv_sec * UINT64_C(1000000000) + (uint64_t)ts.tv_nsec;
}

static bool idle_slot(uint64_t sequence, uint64_t previous, uint32_t hint,
                      int index, int count, uint64_t charged, uint64_t cpu) {
    if (count < 1 || index < 0 || index >= count || hint != ACT_SLEEP ||
        !sequence || !previous || sequence - 1 != previous)
        return false;
    /* Leave a service frame between idle slots. Handing off directly
     * would flip two workers at once (one waking, another deferring). */
    if (sequence % 2 || (sequence / 2 - 1) % (uint64_t)count != (uint64_t)index)
        return false;
    if (!charged) return true;
    return cpu != UINT64_MAX && cpu >= charged &&
           cpu - charged >= ORCH_FAIR_DEFER_NS / ORCH_FAIR_REPAY;
}

/* A zero row carries no learned preference. In kernel evaluation only,
 * break that tie using the publisher state and initial controller thresholds.
 * The kernel still applies its current (possibly newer) view on enqueue. */
static action_t bridge_evaluation_action(const double qtable[QTABLE_SIZE],
                                          int state, const signal_payload_t *frame,
                                          int controller, uint64_t *rng) {
    for (int i = 0; i < ACTION_COUNT; i++)
        if (qtable[qindex(state, i)] != 0.0) return greedy_action(qtable, state, rng);

    action_t candidates[ACTION_COUNT] = { ACT_RUN };
    int n = 1;
    if (controller == CONTROL_STATE_NORMAL) {
        candidates[n++] = ACT_SLEEP;
        if (llround(frame->decision_cpu * 1000.0) >= ORCHESTRA_DEFAULT_MIGRATION_PERMILLE) {
            cpu_set_t allowed;
            CPU_ZERO(&allowed);
            if (sched_getaffinity(0, sizeof(allowed), &allowed) == 0 && CPU_COUNT(&allowed) > 1)
                candidates[n++] = ACT_MIGRATE;
        }
    }
    if (controller == CONTROL_STATE_NORMAL || controller == CONTROL_STATE_DEGRADED ||
        controller == CONTROL_STATE_SATURATED)
        candidates[n++] = ACT_THROTTLE;
    if ((controller == CONTROL_STATE_NORMAL || controller == CONTROL_STATE_DEGRADED ||
         controller == CONTROL_STATE_RECOVERY) &&
        llround(frame->cpu_now * 1000.0) >= ORCHESTRA_DEFAULT_YIELD_PERMILLE)
        candidates[n++] = ACT_YIELD;
    /* With no learned preference, follow the measured signal consistently.
     * Random per-tick choices create transitions under constant demand. */
    for (int i = 0; i < n; ++i)
        if ((uint32_t)candidates[i] == frame->directive) return candidates[i];
    return ACT_RUN;
}

static action_t epsilon_greedy(const double qtable[QTABLE_SIZE], int state,
                               double epsilon, uint64_t *rng) {
    if (rng_uniform(rng) < epsilon) return (action_t)((int)(rng_uniform(rng) * ACTION_COUNT) % ACTION_COUNT);
    return greedy_action(qtable, state, rng);
}

static bool realtime_bypass_loop(signal_bus_t *bus, worker_state_t *ws,
                                 int worker_index) {
    struct sched_param sp = { .sched_priority = 1 };
    if (sched_setscheduler(0, SCHED_FIFO, &sp) != 0) {
        fprintf(stderr, "[rt-bypass] worker %d could not enter SCHED_FIFO: %s; worker remains ORCHESTRA-eligible\n",
                worker_index, strerror(errno));
        atomic_store(&ws->exempt_rt, 0);
        return false;
    }
    uint64_t rng = ((uint64_t)getpid() << 32) ^ monotonic_ns();
    atomic_store(&ws->exempt_rt, 1);
    atomic_store(&ws->alive, 1);
    while (!atomic_load(&bus->stop)) {
        atomic_store(&ws->previous_action, atomic_load(&ws->action));
        atomic_store(&ws->action, ACT_RUN);
        busy_work_ms(3, &rng);
        atomic_fetch_add(&ws->heartbeat, 1u);
        atomic_store(&ws->action, ACT_SLEEP);
        sleep_ms(17);
    }
    atomic_store(&ws->alive, 0);
    return true;
}

/*
 * Consensus owns every Q-table only after publishing consensus_lock and
 * observing every worker outside this critical section.  The second lock
 * check closes the race where consensus begins between the first check and
 * publication of q_update_active.
 */
static bool begin_qtable_access(const signal_bus_t *bus, worker_state_t *ws) {
    for (;;) {
        while (atomic_load_explicit(&bus->consensus_lock, memory_order_seq_cst)
               && !atomic_load_explicit(&bus->stop, memory_order_relaxed)) {
            sleep_ms(1);
        }
        if (atomic_load_explicit(&bus->stop, memory_order_relaxed)) return false;
        atomic_store_explicit(&ws->q_update_active, 1, memory_order_seq_cst);
        if (!atomic_load_explicit(&bus->consensus_lock, memory_order_seq_cst))
            return true;
        atomic_store_explicit(&ws->q_update_active, 0, memory_order_seq_cst);
    }
}

static void end_qtable_access(worker_state_t *ws) {
    atomic_store_explicit(&ws->q_update_active, 0, memory_order_seq_cst);
}

static bool action_due(const worker_snapshot_t *snapshot, bool kernel) {
    /* A fallback is a local safety loop until the next fresh decision.
     * A verified decision, including a failed action, is consumed once. */
    if (snapshot->fallback_active) return !kernel;
    return snapshot->accepted_sequence != 0 &&
           (!snapshot->action_attempted ||
            snapshot->action_sequence != snapshot->accepted_sequence);
}

static void adaptive_worker_loop(signal_bus_t *bus, signal_reader_gates_t *gates,
                                 worker_block_t *workers,
                                 int worker_index,
                                 const uint8_t master[MASTER_KEY_SIZE],
                                 run_mode_t mode, uint64_t base_seed) {
    worker_state_t *ws = &workers->worker[worker_index];
    const bool kernel = atomic_load_explicit(&bus->kernel_bridge_enabled, memory_order_acquire);
    if (mprotect(bus, sizeof(*bus), PROT_READ) != 0) {
        fprintf(stderr, "worker %d: mprotect signal bus failed: %s\n", worker_index, strerror(errno));
        _exit(2);
    }

    uint64_t rng = base_seed
                 ? base_seed ^ (UINT64_C(0x9e3779b97f4a7c15)
                                * (uint64_t)(unsigned int)(worker_index + 1))
                 : ((uint64_t)(unsigned int)getpid() << 32) ^ monotonic_ns()
                   ^ (uint64_t)(unsigned int)worker_index;
    if (rng == 0) rng = UINT64_C(0x6a09e667f3bcc909);
    uint64_t last_sequence = 0;
    uint64_t last_rejected_sequence = 0;
    int last_state = 0;
    action_t last_action = ACT_SLEEP;
    uint32_t prior_hint = ACT_RUN;
    uint64_t last_defer_cpu = 0;
    bool have_transition = false;
    signal_payload_t last_good = {0};
    bool have_last_good = false;
    atomic_store(&ws->exempt_rt, 0);
    atomic_store(&ws->action, ACT_SLEEP);
    atomic_store(&ws->previous_action, ACT_SLEEP);
    atomic_store(&ws->alive, 1);

    while (!atomic_load(&bus->stop)) {
        uint32_t seen_frame = atomic_load_explicit(&bus->frame_event, memory_order_acquire);
        /* The invalid-frame diagnostics may inspect the rejected snapshot. */
        signal_payload_t frame = {0};
        frame_read_result_t frame_result = read_verified_frame_with_diagnostics(
            bus, gates, master, last_sequence, &frame, &ws->publication_diagnostics);

        if (frame_result == FRAME_VALID) {
            uint64_t transition_sequence = last_sequence;
            last_sequence = frame.sequence;
            last_good = frame;
            have_last_good = true;
            double perceived_cpu = clamp01(frame.decision_cpu
                                          + rng_normal(&rng) * frame.jitter_sigma);
            double perceived_memory = clamp01(frame.memory_pressure
                                             + rng_normal(&rng)
                                               * frame.jitter_sigma);
            double perceived_thermal = clamp01(frame.thermal_proxy
                                              + rng_normal(&rng)
                                                * frame.jitter_sigma);
            int current_state = state_index(perceived_cpu, perceived_memory,
                                            perceived_thermal);
            atomic_store(&ws->next_state_index, current_state);

            action_t proposed;
            if (mode == MODE_ORCHESTRA) {
                if (!begin_qtable_access(bus, ws)) break;
                int allow_update = atomic_load_explicit(&bus->policy_update_allowed,
                                                        memory_order_relaxed);
                int allow_explore = atomic_load_explicit(&bus->policy_exploration_enabled,
                                                          memory_order_relaxed);
                uint64_t reward_sequence = atomic_load_explicit(
                    &ws->reward_sequence, memory_order_acquire);
                if (have_transition && reward_sequence == transition_sequence && allow_update) {
                    double reward = atomic_load(&ws->reward);
                    double max_next = ws->qtable[qindex(current_state, 0)];
                    for (int a = 1; a < ACTION_COUNT; ++a) {
                        double q = ws->qtable[qindex(current_state, a)];
                        if (q > max_next) max_next = q;
                    }
                    int qi = qindex(last_state, (int)last_action);
                    double old = ws->qtable[qi];
                    ws->qtable[qi] = old + RL_ALPHA * (reward + RL_GAMMA * max_next - old);
                    atomic_store_explicit(&ws->reward_sequence, 0,
                                          memory_order_release);
                }
                if (allow_explore) {
                    proposed = epsilon_greedy(ws->qtable, current_state,
                                              epsilon_for_sequence(frame.sequence), &rng);
                } else if (kernel && atomic_load(&bus->policy_mode) == POLICY_MODE_EVALUATE) {
                    /* Require two consecutive idle hints for an untrained
                     * SLEEP. A learned row always retains precedence. */
                    signal_payload_t stable = frame;
                    if (frame.directive == ACT_SLEEP &&
                        !idle_slot(frame.sequence, transition_sequence, prior_hint,
                                   worker_index, workers->worker_count, last_defer_cpu,
                                   worker_cpu_ns()))
                        stable.directive = ACT_RUN;
                    prior_hint = frame.directive;
                    proposed = bridge_evaluation_action(ws->qtable, current_state, &stable,
                                                       atomic_load(&bus->controller_state), &rng);
                } else {
                    proposed = greedy_action(ws->qtable, current_state, &rng);
                }
                end_qtable_access(ws);
            } else {
                proposed = (action_t)frame.directive;
            }

            record_worker_decision(ws, proposed, current_state, false,
                                   FALLBACK_REASON_NONE,
                                   frame.sequence);

            if (kernel) signal_bridge_progress(workers, frame.sequence, false);
            last_state = current_state;
            last_action = proposed;
            have_transition = true;
        } else if (frame_result == FRAME_INVALID) {
            if (frame.sequence != last_rejected_sequence) {
                atomic_fetch_add(&ws->rejected_frames, 1u);
                last_rejected_sequence = frame.sequence;
            }
            sleep_ms(2);
        } else if (frame_result == FRAME_NO_NEW &&
                   (kernel || (have_last_good && !atomic_load(&ws->fallback_active)))) {
            /* A parked bridge worker should not repeatedly enqueue itself
             * during the next map update. Keep the expiry check live. */
            uint64_t until = monotonic_ns() + UINT64_C(100000000);
            if (have_last_good && !atomic_load(&ws->fallback_active))
                until = last_good.monotonic_ns + last_good.max_age_ns;
            if (!atomic_load(&bus->stop))
                wait_runtime_event(&bus->frame_event, seen_frame, until);
            if (atomic_load_explicit(&bus->frame_event, memory_order_acquire) != seen_frame)
                continue;
        } else {
            sleep_ms(2);
        }

        if (frame_result != FRAME_VALID) {
            bool expired = !have_last_good;
            if (have_last_good) {
                uint64_t now = monotonic_ns();
                expired = now < last_good.monotonic_ns
                       || now - last_good.monotonic_ns > last_good.max_age_ns;
            }
            if (expired && !atomic_load(&ws->fallback_active)) {
                fallback_reason_t reason = have_last_good
                    ? FALLBACK_REASON_LAST_KNOWN_GOOD_EXPIRED
                    : FALLBACK_REASON_NO_VALID_FRAME;
                if (frame_result == FRAME_UNSTABLE) {
                    signal_diagnostic_increment(
                        &ws->publication_diagnostics.contention_safe_fallbacks);
                }
                record_worker_decision(ws, ACT_THROTTLE,
                                       atomic_load(&ws->state_index), true,
                                       reason,
                                       last_sequence);
            }
        }

        worker_snapshot_t action_snapshot;
        if (read_worker_snapshot(ws, &action_snapshot) && action_due(&action_snapshot, kernel)) {
            action_observation_t observation;
            if (kernel) {
                uint64_t wait_ns = frame_result == FRAME_VALID ? frame.max_age_ns
                    : (have_last_good ? last_good.max_age_ns
                                      : UINT64_C(100000000));
                uint64_t deadline = last_good.monotonic_ns + wait_ns;
                while (monotonic_ns() < deadline && !atomic_load(&bus->stop)) {
                    uint32_t seen = atomic_load_explicit(&workers->reply_event,
                                                          memory_order_acquire);
                    if (atomic_load_explicit(&ws->kernel_publish_sequence,
                                             memory_order_acquire) >=
                        action_snapshot.accepted_sequence) break;
                    wait_runtime_event(&workers->reply_event, seen, deadline);
                }
                bool accepted = atomic_load_explicit(
                    &ws->kernel_publish_sequence, memory_order_acquire)
                    == action_snapshot.accepted_sequence
                    && atomic_load_explicit(&ws->kernel_publish_status,
                                            memory_order_relaxed) == 0;
                if (action_snapshot.action == ACT_SLEEP || action_snapshot.action == ACT_THROTTLE) {
                    last_defer_cpu = worker_cpu_ns();
                    if (!last_defer_cpu) last_defer_cpu = 1;
                }
                observation = (action_observation_t) {
                    .selected_action = action_snapshot.action,
                    .action_attempted = true,
                    .action_attempt_result = accepted
                        ? ACTION_ATTEMPT_SUCCEEDED : ACTION_ATTEMPT_FAILED,
                    .action_errno = accepted ? 0 : EIO,
                    .cpu_before_action = action_snapshot.cpu_before_action,
                    .requested_cpu = -1,
                    .requested_cpu_valid = false,
                    .cpu_after_action = sched_getcpu(),
                    .fallback_reason = action_snapshot.fallback_active
                        ? action_snapshot.fallback_reason : FALLBACK_REASON_NONE,
                    /* Request acceptance is not kernel execution proof. */
                    .effective_action_result = EFFECTIVE_RESULT_NOT_ATTEMPTED
                };
            } else {
                observation = perform_action(
                    action_snapshot.action, worker_index, &rng,
                    action_snapshot.fallback_active ? action_snapshot.fallback_reason
                                                    : FALLBACK_REASON_NONE);
            }
            record_worker_action_observation(ws, &observation,
                                             action_snapshot.accepted_sequence);
            if (kernel) signal_bridge_progress(workers, action_snapshot.accepted_sequence, true);
            else signal_runtime_event(&workers->progress_event);
            if (observation.fatal_process_state) {
                /* The worker's signal bus is read-only. Only the parent
                 * can stop its siblings or decide to persist a policy. */
                atomic_store_explicit(&ws->alive, 0, memory_order_release);
                _exit(2);
            }
        }
        atomic_fetch_add(&ws->heartbeat, 1u);
    }

    atomic_store(&ws->alive, 0);
    _exit(0);
}

int spawn_worker(signal_bus_t *bus, signal_reader_gates_t *gates,
                 worker_block_t *workers, int index,
                 const uint8_t master[MASTER_KEY_SIZE], run_mode_t mode,
                 uint64_t base_seed, pid_t *pid_out) {
    pid_t owner = getpid();
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        /* Avoid orphaned workers or streams if the parent dies before
         * normal cleanup. Cover the window between fork and prctl too. */
        if (prctl(PR_SET_PDEATHSIG, SIGKILL) != 0 || getppid() != owner)
            _exit(125);
        if (index < workers->rt_exempt_count
            && realtime_bypass_loop(bus, &workers->worker[index], index))
            _exit(0);
        adaptive_worker_loop(bus, gates, workers, index, master, mode,
                             base_seed);
    }
    *pid_out = pid;
    return 0;
}

bool wait_for_workers_ready(worker_block_t *workers, int timeout_ms) {
    uint64_t deadline = monotonic_ns()
                      + (uint64_t)(unsigned int)timeout_ms * 1000000u;
    while (monotonic_ns() < deadline) {
        int alive = 0;
        for (int i = 0; i < workers->worker_count; ++i)
            if (atomic_load(&workers->worker[i].alive)) alive++;
        if (alive == workers->worker_count) return true;
        sleep_ms(5);
    }
    return false;
}

int actual_rt_exempt_count(const worker_block_t *workers) {
    int count = 0;
    for (int i = 0; i < workers->worker_count; ++i) {
        if (atomic_load_explicit(&workers->worker[i].exempt_rt,
                                 memory_order_relaxed))
            count++;
    }
    return count;
}

/* Only the parent owns child status. Clear reaped slots before any kill
 * so that a recycled PID can never receive a cleanup signal. */
static int reap_workers_nonblocking(pid_t pids[MAX_WORKERS], int count,
                                    bool stopping, bool *failed) {
    int remaining = 0;
    for (int i = 0; i < count; ++i) {
        if (pids[i] <= 0) continue;
        pid_t result;
        int status = 0;
        do {
            result = waitpid(pids[i], &status, WNOHANG);
        } while (result < 0 && errno == EINTR);
        if (result == 0) {
            remaining++;
            continue;
        }
        if (result < 0 || !stopping || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
            fprintf(stderr, "Worker %d ended unexpectedly (pid=%ld, wait status=%d)\n",
                    i, (long)pids[i], result < 0 ? -1 : status);
            *failed = true;
        }
        pids[i] = 0;
    }
    return remaining;
}

bool workers_still_running(pid_t pids[MAX_WORKERS], int count) {
    bool failed = false;
    return reap_workers_nonblocking(pids, count, false, &failed) == count && !failed;
}

bool stop_and_reap_workers(signal_bus_t *bus,
                           pid_t pids[MAX_WORKERS], int count) {
    bool failed = !workers_still_running(pids, count);
    atomic_store(&bus->stop, 1);
    signal_runtime_event(&bus->frame_event);
    for (int i = 0; i < count; ++i) {
        if (pids[i] > 0 && kill(pids[i], SIGTERM) != 0 && errno != ESRCH)
            perror("kill(SIGTERM)");
    }

    uint64_t deadline = monotonic_ns() + UINT64_C(2000000000);
    int remaining = reap_workers_nonblocking(pids, count, true, &failed);
    while (remaining > 0 && monotonic_ns() < deadline) {
        sleep_ms(10);
        remaining = reap_workers_nonblocking(pids, count, true, &failed);
    }

    if (remaining > 0) {
        failed = true;
        for (int i = 0; i < count; ++i) {
            if (pids[i] > 0 && kill(pids[i], SIGKILL) != 0 && errno != ESRCH)
                perror("kill(SIGKILL)");
        }
        deadline = monotonic_ns() + UINT64_C(1000000000);
        while (remaining > 0 && monotonic_ns() < deadline) {
            sleep_ms(10);
            remaining = reap_workers_nonblocking(pids, count, true, &failed);
        }
    }

    if (remaining > 0)
        fprintf(stderr, "Warning: %d worker(s) could not be reaped within the bounded cleanup window.\n",
                remaining);
    return remaining == 0 && !failed;
}
