/* SPDX-License-Identifier: GPL-2.0 */
/* Queue eligible work and defer tasks with outstanding deadlines. */
#ifndef ORCHESTRA_DISPATCH_BPF_H
#define ORCHESTRA_DISPATCH_BPF_H

static __always_inline void retire_released_sleep_directive(
    const struct orchestra_task_identity *id, uint64_t generation)
{
    struct bridge_directive *dir = bpf_map_lookup_elem(&orch_directives, id);

    if (!dir)
        return;

    /* SLEEP is a one-shot eligibility transition.  Retire only the exact
     * generation that was released; a newer userspace directive must remain
     * authoritative.  Converting it to RUN keeps the task work-conserving
     * after release and prevents every later enqueue from reporting the
     * already-expired not_before value as a parameter failure. */
    bpf_spin_lock(&dir->lock);
    if (dir->action == ORCHESTRA_ACTION_SLEEP &&
        dir->generation == generation && identity_equal(&dir->identity, id)) {
        dir->action = ORCHESTRA_ACTION_RUN;
        dir->slice_ns = BRIDGE_SLICE_RUN_NS;
        dir->not_before_ns = 0;
        dir->throttle_period_ns = 0;
        dir->throttle_budget_ns = 0;
    }
    bpf_spin_unlock(&dir->lock);
}

/* A deferred entry outlives the enqueue callback that accepted it.  Re-read
 * the complete directive at release time so a clear, replacement, expiry, or
 * controller transition cannot cause the timer to execute an old action.  A
 * false result is deliberately handled by the caller as a work-conserving
 * RUN fallback. */
static __always_inline int deferred_directive_is_current(
    struct task_struct *p, uint64_t generation, uint32_t action,
    uint64_t eligible_ns, int policy_source, uint32_t *reason)
{
    uint32_t zero = 0;
    struct directive_snapshot *current =
        bpf_map_lookup_elem(&orch_defer_snap, &zero);
    uint32_t current_reason = BRIDGE_FALLBACK_UNSTABLE_PUBLICATION;

    if (!reason || !current)
        return 0;
    *reason = current_reason;
    if (!load_directive(p, current, &current_reason)) {
        *reason = current_reason;
        return 0;
    }
    if (current->generation != generation ||
        (!policy_source && current->action != action)) {
        *reason = BRIDGE_FALLBACK_UNSTABLE_PUBLICATION;
        return 0;
    }
    if (policy_source) {
        struct orchestra_policy_meta_v8 *meta =
            bpf_map_lookup_elem(&orch_meta_v8, &zero);
        int coherent = 0;

        if (meta) {
            bpf_spin_lock(&meta->lock);
            coherent = meta->magic == ORCHESTRA_ABI_MAGIC &&
                meta->abi_version == ORCHESTRA_KERNEL_ABI_VERSION &&
                meta->value_size == sizeof(*meta) &&
                (meta->flags & ORCHESTRA_POLICY_META_V8_F_ACTIVE_VALID) &&
                meta->scheduler_epoch == current->scheduler_epoch &&
                meta->policy_generation == current->policy_generation &&
                meta->policy_mode == current->policy_mode &&
                meta->controller_state == current->controller_state;
            bpf_spin_unlock(&meta->lock);
        }
        if (!coherent) {
            *reason = BRIDGE_FALLBACK_POLICY_GENERATION;
            return 0;
        }
    }
    /* The native controller can shorten/replace the effective defer time.
     * The immutable source generation identifies the original directive;
     * comparing its original deadline to the adjusted deadline is invalid. */
    if (action == ORCHESTRA_ACTION_SLEEP && eligible_ns == 0) {
        *reason = BRIDGE_FALLBACK_UNSTABLE_PUBLICATION;
        return 0;
    }
    *reason = BRIDGE_FALLBACK_NONE;
    return 1;
}

static __always_inline void dispatch_run(struct task_struct *p,
                                         uint64_t enq_flags,
                                         int direct_local, int32_t cpu)
{
    struct bridge_telemetry *tel = global_tel();

#if ORCHESTRA_FAIR
    (void)direct_local;
    fair_insert(p, enq_flags, BRIDGE_SLICE_RUN_NS, 0);
#else
    orchestra_dsq_insert(p, direct_local ? SCX_DSQ_LOCAL : SCX_DSQ_GLOBAL,
                         BRIDGE_SLICE_RUN_NS, enq_flags);
#endif
    if (tel)
        tel_inc(&tel->run_dispatched_count);
    (void)cpu;
}

static __always_inline int defer_task(
    struct task_struct *p, const struct orchestra_task_identity *id,
    struct bridge_task_state *state, uint64_t eligible_ns,
    uint64_t generation, uint32_t action, uint64_t enq_flags)
{
    struct bridge_telemetry *tel = global_tel();

    (void)id;
    if (!state || eligible_ns <= bpf_ktime_get_ns()) {
#if ORCHESTRA_FAIR
        struct orch_service *s = fair_state(p);
        if (s)
            s->defer_until = 0;
#endif
        return 0;
    }
    bpf_spin_lock(&state->lock);
    state->generation = generation;
    state->action = action;
    state->eligible_ns = eligible_ns;
    state->flags |= BRIDGE_TASK_F_DEFERRED;
    bpf_spin_unlock(&state->lock);
    orchestra_dsq_insert_vtime(p, BRIDGE_DEFERRED_DSQ,
                               BRIDGE_SLICE_RUN_NS, eligible_ns, enq_flags);
    if (tel)
        tel_inc(&tel->deferred_count);
    /* Insertion into the deferred DSQ is queued/deferred, not CPU dispatch. */
    return 1;
}

static __always_inline void orchestra_execute_action(
    struct task_struct *p, uint64_t enq_flags,
    const struct directive_snapshot *dir, int have_directive,
    uint32_t fallback_reason, int direct_insert, int direct_local,
    int32_t selected_cpu, uint32_t state_index, uint32_t source)
{
    struct orchestra_task_identity id = task_identity(p);
    struct bridge_telemetry *tel = global_tel();
    struct bridge_task_state *state;
    uint64_t now = bpf_ktime_get_ns();
    uint64_t slice;

#if ORCHESTRA_FAIR
    /* No admitted or fallback action may bypass the shared priority queue. */
    direct_local = 0;
    direct_insert = 0;
#endif
    if (tel)
        tel_inc(&tel->placement_count);
    if (tel && direct_insert)
        tel_inc(&tel->select_cpu_direct_insert_count);
    if (have_directive)
        orchestra_record_result(&id, dir, state_index, source, fallback_reason);
    if (!have_directive) {
        /* A cleared/expired admission must also clear the previous effective
         * action before RUN is visible on another CPU. Do not allocate
         * adaptive state for ordinary, unadmitted host tasks. */
        state = get_task_state(&id, 0);
        if (state) {
            bpf_spin_lock(&state->lock);
            orchestra_clear_task_action(state);
            bpf_spin_unlock(&state->lock);
        }
        record_fallback(&id, fallback_reason,
                        fallback_reason != BRIDGE_FALLBACK_NO_DIRECTIVE);
        dispatch_run(p, enq_flags, direct_local, selected_cpu);
        return;
    }

    record_accepted(&id, dir);
    if (fallback_reason != BRIDGE_FALLBACK_NONE)
        record_fallback(&id, fallback_reason, 1);
    state = get_task_state(&id, 1);
    if (!state) {
        record_fallback(&id, BRIDGE_FALLBACK_MAP_ERROR, 1);
        dispatch_run(p, enq_flags, direct_local, selected_cpu);
        record_dispatched(&id, dir->generation, ORCHESTRA_ACTION_RUN,
                          -1, dir->migration_outcome);
        return;
    }
    sync_task_state_for_action(state, dir->generation, dir->action,
                               dir->target_cpu, now);
    bpf_spin_lock(&state->lock);
    state->flags &= ~(ORCHESTRA_TASK_STATE_F_POLICY | BRIDGE_TASK_F_STREAM);
    if (source == ORCHESTRA_DECISION_SOURCE_BRIDGE &&
        (dir->flags & BRIDGE_DIRECTIVE_F_REQUIRE_SIGNAL))
        state->flags |= BRIDGE_TASK_F_STREAM;
    if (source == ORCHESTRA_DECISION_SOURCE_POLICY &&
        fallback_reason == BRIDGE_FALLBACK_NONE)
        state->flags |= ORCHESTRA_TASK_STATE_F_POLICY;
    bpf_spin_unlock(&state->lock);
    slice = clamp_slice(dir->slice_ns);

    switch (dir->action) {
    case ORCHESTRA_ACTION_RUN:
#if ORCHESTRA_FAIR
        fair_insert(p, enq_flags, slice, 0);
#else
        orchestra_dsq_insert(p, direct_local ? SCX_DSQ_LOCAL : SCX_DSQ_GLOBAL,
                             slice, enq_flags);
#endif
        if (tel)
            tel_inc(&tel->run_dispatched_count);
        bpf_spin_lock(&state->lock);
        state->dispatched_cpu = direct_local ? (uint32_t)selected_cpu : ORCHESTRA_CPU_ANY;
        bpf_spin_unlock(&state->lock);
        record_dispatched(&id, dir->generation, dir->action,
                          direct_local ? selected_cpu : -1,
                          dir->migration_outcome);
        return;

    case ORCHESTRA_ACTION_YIELD:
#if ORCHESTRA_FAIR
        fair_insert(p, enq_flags, BRIDGE_SLICE_MIN_NS, 1);
#else
        /* Queue-tail relinquish with the minimum legal opportunity.  A lone
         * task remains work-conserving, while peers get priority over it. */
        orchestra_dsq_insert(p, SCX_DSQ_GLOBAL, BRIDGE_SLICE_MIN_NS,
                             enq_flags & ~SCX_ENQ_HEAD);
#endif
        if (tel)
            tel_inc(&tel->yield_dispatched_count);
        bpf_spin_lock(&state->lock);
        state->dispatched_cpu = ORCHESTRA_CPU_ANY;
        bpf_spin_unlock(&state->lock);
        record_dispatched(&id, dir->generation, dir->action, -1,
                          dir->migration_outcome);
        return;

    case ORCHESTRA_ACTION_SLEEP:
        if (dir->not_before_ns <= now ||
            dir->not_before_ns - now > BRIDGE_SLEEP_MAX_NS) {
            sync_task_state_for_action(state, dir->generation,
                                       ORCHESTRA_ACTION_RUN, ORCHESTRA_CPU_ANY, now);
            record_fallback(&id, BRIDGE_FALLBACK_BAD_PARAMETERS, 1);
            dispatch_run(p, enq_flags, direct_local, selected_cpu);
            record_dispatched(&id, dir->generation, ORCHESTRA_ACTION_RUN,
                          -1, dir->migration_outcome);
            return;
        }
#if ORCHESTRA_FAIR
        if (!fair_reserve(p, dir->not_before_ns, slice))
            goto service_guard;
#endif
        if (tel) {
            tel_inc(&tel->sleep_accepted_count);
            tel_inc(&tel->sleep_deferred_count);
        }
        if (!defer_task(p, &id, state, dir->not_before_ns,
                        dir->generation, dir->action, enq_flags)) {
            sync_task_state_for_action(state, dir->generation,
                                       ORCHESTRA_ACTION_RUN, ORCHESTRA_CPU_ANY, now);
            record_fallback(&id, BRIDGE_FALLBACK_MAP_ERROR, 1);
            dispatch_run(p, enq_flags, direct_local, selected_cpu);
            record_dispatched(&id, dir->generation, ORCHESTRA_ACTION_RUN,
                          -1, dir->migration_outcome);
        } else {
            orchestra_record_defer_v8(&id, dir->action, dir->not_before_ns);
        }
        return;

    case ORCHESTRA_ACTION_THROTTLE: {
        uint64_t period = dir->throttle_period_ns;
        uint64_t budget = dir->throttle_budget_ns;
        uint64_t elapsed;
        uint64_t remaining;

        if (period < BRIDGE_SLICE_MIN_NS || period > BRIDGE_THROTTLE_MAX_NS ||
            budget < BRIDGE_SLICE_MIN_NS || budget >= period) {
            sync_task_state_for_action(state, dir->generation,
                                       ORCHESTRA_ACTION_RUN, ORCHESTRA_CPU_ANY, now);
            record_fallback(&id, BRIDGE_FALLBACK_BAD_PARAMETERS, 1);
            dispatch_run(p, enq_flags, direct_local, selected_cpu);
            record_dispatched(&id, dir->generation, ORCHESTRA_ACTION_RUN,
                          -1, dir->migration_outcome);
            return;
        }
        if (tel)
            tel_inc(&tel->throttle_accepted_count);
        bpf_spin_lock(&state->lock);
        elapsed = now - state->period_start_ns;
        if (elapsed >= period) {
            state->period_start_ns = now;
            state->runtime_used_ns = 0;
        }
        remaining = state->runtime_used_ns;
        bpf_spin_unlock(&state->lock);
        if (remaining >= budget) {
            bpf_spin_lock(&state->lock);
            elapsed = state->period_start_ns + period;
            bpf_spin_unlock(&state->lock);
#if ORCHESTRA_FAIR
            if (!fair_reserve(p, elapsed, slice < budget ? slice : budget))
                goto service_guard;
#endif
            bpf_spin_lock(&state->lock);
            state->flags |= BRIDGE_TASK_F_THROTTLED;
            bpf_spin_unlock(&state->lock);
            if (tel)
                tel_inc(&tel->throttle_deferred_count);
            if (!defer_task(p, &id, state,
                            elapsed,
                            dir->generation, dir->action, enq_flags)) {
                sync_task_state_for_action(state, dir->generation,
                                           ORCHESTRA_ACTION_RUN, ORCHESTRA_CPU_ANY, now);
                record_fallback(&id, BRIDGE_FALLBACK_MAP_ERROR, 1);
                dispatch_run(p, enq_flags, direct_local, selected_cpu);
                record_dispatched(&id, dir->generation, ORCHESTRA_ACTION_RUN,
                          -1, dir->migration_outcome);
            } else {
                orchestra_record_defer_v8(&id, dir->action, elapsed);
            }
            return;
        }
        remaining = budget - remaining;
        if (slice > remaining)
            slice = remaining;
#if ORCHESTRA_FAIR
        fair_insert(p, enq_flags, slice, 0);
#else
        orchestra_dsq_insert(p, direct_local ? SCX_DSQ_LOCAL : SCX_DSQ_GLOBAL,
                             slice, enq_flags);
#endif
        bpf_spin_lock(&state->lock);
        state->dispatched_cpu = direct_local ? (uint32_t)selected_cpu : ORCHESTRA_CPU_ANY;
        bpf_spin_unlock(&state->lock);
        record_dispatched(&id, dir->generation, dir->action,
                          direct_local ? selected_cpu : -1,
                          dir->migration_outcome);
        return;
    }

    case ORCHESTRA_ACTION_MIGRATE:
        if (!cpu_allowed_online(p, dir->target_cpu)) {
            if (tel)
                tel_inc(&tel->invalid_cpu_count);
            sync_task_state_for_action(state, dir->generation,
                                       ORCHESTRA_ACTION_RUN, ORCHESTRA_CPU_ANY, now);
            record_fallback(&id, BRIDGE_FALLBACK_BAD_CPU, 1);
            /* A target which became illegal between selection and insertion
             * must not receive a LOCAL direct dispatch. */
            dispatch_run(p, enq_flags, 0, -1);
            record_dispatched(&id, dir->generation, ORCHESTRA_ACTION_RUN,
                          -1, dir->migration_outcome);
            return;
        }
        if (tel)
            tel_inc(&tel->migrate_accepted_count);
#if ORCHESTRA_FAIR
        /* A validated idle kick expresses preference, never entitlement. */
        fair_insert(p, enq_flags, slice, 0);
        scx_bpf_kick_cpu((int32_t)dir->target_cpu, SCX_KICK_IDLE);
        bpf_spin_lock(&state->lock);
        state->dispatched_cpu = ORCHESTRA_CPU_ANY;
        bpf_spin_unlock(&state->lock);
        if (tel)
            tel_inc(&tel->migrate_dispatched_count);
        record_dispatched(&id, dir->generation, dir->action, -1,
                          dir->migration_outcome);
        return;
#else
        /* select_cpu pairs SCX_DSQ_LOCAL with its returned target.  Normal
         * re-enqueues have no returned CPU, so use the explicit LOCAL_ON DSQ
         * after repeating the online/affinity check above. */
        if (!direct_local || selected_cpu != (int32_t)dir->target_cpu) {
            orchestra_dsq_insert(p, SCX_DSQ_LOCAL_ON | dir->target_cpu,
                                 slice, enq_flags);
            bpf_spin_lock(&state->lock);
            state->dispatched_cpu = dir->target_cpu;
            bpf_spin_unlock(&state->lock);
            if (tel)
                tel_inc(&tel->migrate_dispatched_count);
            record_dispatched(&id, dir->generation, dir->action,
                              (int32_t)dir->target_cpu,
                              dir->migration_outcome);
            return;
        }
        orchestra_dsq_insert(p, SCX_DSQ_LOCAL, slice, enq_flags);
        bpf_spin_lock(&state->lock);
        state->dispatched_cpu = dir->target_cpu;
        bpf_spin_unlock(&state->lock);
        if (tel)
            tel_inc(&tel->migrate_dispatched_count);
        record_dispatched(&id, dir->generation, dir->action, selected_cpu,
                          dir->migration_outcome);
        return;
#endif

    default:
        if (tel)
            tel_inc(&tel->invalid_action_count);
        record_fallback(&id, BRIDGE_FALLBACK_BAD_ACTION, 1);
        dispatch_run(p, enq_flags, direct_local, selected_cpu);
        record_dispatched(&id, dir->generation, ORCHESTRA_ACTION_RUN,
                          -1, dir->migration_outcome);
        return;
    }
#if ORCHESTRA_FAIR
service_guard:
    sync_task_state_for_action(state, dir->generation, ORCHESTRA_ACTION_RUN,
                               ORCHESTRA_CPU_ANY, now);
    record_fallback(&id, BRIDGE_FALLBACK_PROGRESS_GUARD, 1);
    dispatch_run(p, enq_flags, 0, -1);
    record_dispatched(&id, dir->generation, ORCHESTRA_ACTION_RUN, -1,
                      dir->migration_outcome);
#endif
}

#endif
