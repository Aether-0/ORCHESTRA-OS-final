/* SPDX-License-Identifier: GPL-2.0 */
/* Charge actual service and attribute action outcomes to the running task. */
#ifndef ORCHESTRA_EXECUTION_BPF_H
#define ORCHESTRA_EXECUTION_BPF_H

void BPF_STRUCT_OPS(orchestra_sched_running, struct task_struct *p)
{
    struct orchestra_task_identity id = task_identity(p);
    struct bridge_task_state *state = get_task_state(&id, 0);
    struct bridge_telemetry *tel = global_tel();
    uint64_t now = bpf_ktime_get_ns();
    uint64_t telemetry_generation = 0;
    uint64_t state_generation = 0;
    uint64_t eligible_ns = 0;
    uint32_t action = ORCHESTRA_ACTION_RUN;
    uint32_t requested_cpu = ORCHESTRA_CPU_ANY;
    int32_t cpu = bpf_get_smp_processor_id();
    int migrate_target = 0;
    int migrate_other = 0;

#if ORCHESTRA_FAIR
    /* Also account ordinary tasks outside the admission maps. */
    fair_running(p, now);
#endif
    if (tel)
        tel_inc(&tel->running_count);
    /* Ordinary tasks still receive fair accounting. Avoid three
     * admission-specific map lookups on each untracked switch. */
    if (!state)
        return;
    struct bridge_task_telemetry *task_tel = get_task_tel(&id, 0);
    if (!task_tel)
        return;
    bpf_spin_lock(&state->lock);
    int stream = (state->flags & BRIDGE_TASK_F_STREAM) != 0;
    state_generation = state->generation;
    action = state->action;
    requested_cpu = state->requested_cpu;
    eligible_ns = state->eligible_ns;
    bpf_spin_unlock(&state->lock);
    bpf_spin_lock(&task_tel->lock);
    telemetry_generation = task_tel->generation;
    bpf_spin_unlock(&task_tel->lock);
    if (!state_generation || state_generation != telemetry_generation)
        return;
    struct orchestra_task_hot_v8 *hot = get_task_hot_v8(&id, 0);
    struct orchestra_task_diag_v8 *diag = get_task_diag_v8(&id, 0);
    if (hot) {
        bpf_spin_lock(&hot->lock);
        hot->flags |= ORCHESTRA_TASK_V8_F_RUNNING;
        hot->flags &= ~(ORCHESTRA_TASK_V8_F_DEFERRED |
                        ORCHESTRA_TASK_V8_F_THROTTLED |
                        ORCHESTRA_TASK_V8_F_ENQUEUED);
        hot->target_cpu = (uint32_t)cpu;
        hot->last_running_ns = now;
        hot->running_since_ns = now;
        bpf_spin_unlock(&hot->lock);
    }
    if (diag) {
        bpf_spin_lock(&diag->lock);
        diag->running_count++;
        bpf_spin_unlock(&diag->lock);
    }
    bpf_spin_lock(&state->lock);
#if ORCHESTRA_FAIR
    if (action == ORCHESTRA_ACTION_THROTTLE && eligible_ns &&
        now >= eligible_ns) {
        state->period_start_ns = now;
        state->runtime_used_ns = 0;
        state->eligible_ns = 0;
    }
#endif
    state->running_since_ns = now;
    state->flags |= BRIDGE_TASK_F_RUNNING;
    bpf_spin_unlock(&state->lock);
    bpf_spin_lock(&task_tel->lock);
    /* Observe running only after a matching dispatch. Never credit a
     * previous generation when the command changes during a callback. */
    if (task_tel->generation != state_generation || task_tel->action != action ||
        !(task_tel->observed & bridge_observed_bit(BRIDGE_OBS_DISPATCHED, action))) {
        bpf_spin_unlock(&task_tel->lock);
        return;
    }
    /* A retired SLEEP can re-enqueue as RUN. Count every callback in
     * telemetry, but each signal-bound generation votes only once. */
    int vote = !stream || !(task_tel->observed & (31u << BRIDGE_OBS_RUNNING));
    uint32_t prior_effective = task_tel->effective_count;
    uint32_t prior_errors = task_tel->error_count;
    task_tel->actual_cpu = cpu;
    task_tel->running_ns = now;
    task_tel->running_count++;

    switch (action) {
    case ORCHESTRA_ACTION_MIGRATE:
        if ((uint32_t)cpu == requested_cpu) {
            task_tel->effective_count++;
            migrate_target = 1;
        } else {
            task_tel->error_count++;
            migrate_other = 1;
        }
        break;
    case ORCHESTRA_ACTION_SLEEP:
    case ORCHESTRA_ACTION_THROTTLE:
        if (now < eligible_ns)
            task_tel->error_count++;
        else
            task_tel->effective_count++;
        break;
    case ORCHESTRA_ACTION_RUN:
    case ORCHESTRA_ACTION_YIELD:
        task_tel->effective_count++;
        break;
    default:
        task_tel->error_count++;
        break;
    }
    task_tel->observed |= bridge_observed_bit(BRIDGE_OBS_RUNNING, action);
    if (task_tel->effective_count != prior_effective)
        task_tel->observed |= bridge_observed_bit(BRIDGE_OBS_EFFECTIVE, action);
    if (task_tel->error_count != prior_errors) {
#if ORCHESTRA_FAIR == 2
        /* The shared DSQ honours service order. An idle CPU kick
         * expresses a preference only. Keep the miss observable and
         * never give a migration credit for running elsewhere. */
        task_tel->observed |= migrate_other ? BRIDGE_OBS_HINT_MISS : BRIDGE_OBS_ERROR;
#else
        task_tel->observed |= BRIDGE_OBS_ERROR;
#endif
    }
    bpf_spin_unlock(&task_tel->lock);
    if (tel && migrate_target)
        tel_inc(&tel->migrate_running_target_count);
    if (tel && migrate_other)
        tel_inc(&tel->migrate_running_other_count);
    orchestra_record_execution_v8(&id, action, cpu,
        migrate_target ? ORCHESTRA_MIGRATE_V8_SELECTED :
        (migrate_other ? ORCHESTRA_MIGRATE_V8_FALLBACK :
                         ORCHESTRA_MIGRATE_V8_NONE), vote);
}

void BPF_STRUCT_OPS(orchestra_sched_stopping, struct task_struct *p,
                    bool runnable)
{
    struct orchestra_task_identity id = task_identity(p);
    struct bridge_task_state *state = get_task_state(&id, 0);
    struct bridge_telemetry *tel = global_tel();
    uint64_t now = bpf_ktime_get_ns();
    uint64_t delta = 0;
    uint64_t running_since = 0;

#if ORCHESTRA_FAIR
    fair_stopping(p);
#endif
    if (tel)
        tel_inc(&tel->stopping_count);
    if (!state)
        return;
    bpf_spin_lock(&state->lock);
    if (!(state->flags & BRIDGE_TASK_F_RUNNING)) {
        bpf_spin_unlock(&state->lock);
        return;
    }
    running_since = state->running_since_ns;
    if (now >= running_since)
        delta = now - running_since;
    if (ORCHESTRA_U64_MAX - state->runtime_used_ns < delta)
        state->runtime_used_ns = ORCHESTRA_U64_MAX;
    else
        state->runtime_used_ns += delta;
    state->running_since_ns = 0;
    state->flags &= ~BRIDGE_TASK_F_RUNNING;
    bpf_spin_unlock(&state->lock);
    struct bridge_task_telemetry *task_tel = get_task_tel(&id, 0);
    struct orchestra_task_hot_v8 *hot = get_task_hot_v8(&id, 0);
    if (hot) {
        bpf_spin_lock(&hot->lock);
        hot->flags &= ~ORCHESTRA_TASK_V8_F_RUNNING;
        hot->running_since_ns = 0;
        bpf_spin_unlock(&hot->lock);
    }
    if (task_tel) {
        bpf_spin_lock(&task_tel->lock);
        task_tel->stopped_ns = now;
        if (ORCHESTRA_U64_MAX - task_tel->runtime_ns < delta)
            task_tel->runtime_ns = ORCHESTRA_U64_MAX;
        else
            task_tel->runtime_ns += delta;
        bpf_spin_unlock(&task_tel->lock);
    }
    (void)runnable;
}

#endif
