/* SPDX-License-Identifier: GPL-2.0 */
/* Task access, accounting and execution provenance. */
#ifndef ORCHESTRA_TELEMETRY_BPF_H
#define ORCHESTRA_TELEMETRY_BPF_H

static __always_inline uint64_t clamp_slice(uint64_t requested)
{
    if (requested == 0)
        return BRIDGE_SLICE_RUN_NS;
    if (requested < BRIDGE_SLICE_MIN_NS)
        return BRIDGE_SLICE_MIN_NS;
    if (requested > BRIDGE_SLICE_MAX_NS)
        return BRIDGE_SLICE_MAX_NS;
    return requested;
}

static __always_inline int cpu_is_online(uint32_t cpu)
{
    const struct cpumask *online;
    int valid = 0;

    if (cpu == ORCHESTRA_CPU_ANY || cpu >= (uint32_t)scx_bpf_nr_cpu_ids())
        return 0;
    online = scx_bpf_get_online_cpumask();
    if (online) {
        valid = bpf_cpumask_test_cpu(cpu, online);
        scx_bpf_put_cpumask(online);
    }
    return valid;
}

static __always_inline int cpu_allowed_online(struct task_struct *p,
                                               uint32_t cpu)
{
    return cpu_is_online(cpu) && bpf_cpumask_test_cpu(cpu, p->cpus_ptr);
}

static ORCHESTRA_NOINLINE struct bridge_task_state *get_task_state(
    const struct orchestra_task_identity *id, int create)
{
    struct bridge_task_state zero = {};
    struct bridge_task_state *state;

    state = bpf_map_lookup_elem(&orch_task_state, id);
    if (!state && create) {
        if (bpf_map_update_elem(&orch_task_state, id, &zero,
                                BPF_NOEXIST) != 0) {
            struct bridge_telemetry *tel = global_tel();
            if (tel)
                tel_inc(&tel->map_error_count);
            return NULL;
        }
        state = bpf_map_lookup_elem(&orch_task_state, id);
    }
    return state;
}

/* A new directive generation (or a changed action) starts a fresh accounting
 * period for a changed action. THROTTLE renewals retain runtime_used_ns so
 * a publisher cannot refund consumed service by advancing generation. Keep
 * this transition before dispatch/defer to correlate state and telemetry. */
static __always_inline void sync_task_state_for_action(
    struct bridge_task_state *state, uint64_t generation, uint32_t action,
    uint32_t requested_cpu, uint64_t now)
{
    if (!state)
        return;
    bpf_spin_lock(&state->lock);
    orchestra_sync_task_accounting(state, generation, action, requested_cpu, now);
    bpf_spin_unlock(&state->lock);
}

static ORCHESTRA_NOINLINE struct bridge_task_telemetry *get_task_tel(
    const struct orchestra_task_identity *id, int create)
{
    struct bridge_task_telemetry zero = {
        .dispatched_cpu = -1,
        .actual_cpu = -1,
    };
    struct bridge_task_telemetry *task_tel;

    task_tel = bpf_map_lookup_elem(&orch_task_tel, id);
    if (!task_tel && create) {
        if (bpf_map_update_elem(&orch_task_tel, id, &zero,
                                BPF_NOEXIST) != 0)
            return NULL;
        task_tel = bpf_map_lookup_elem(&orch_task_tel, id);
    }
    return task_tel;
}

static ORCHESTRA_NOINLINE void orchestra_record_result(
    const struct orchestra_task_identity *id,
    const struct directive_snapshot *dir, uint32_t state_index,
    uint32_t source, uint32_t fallback_reason)
{
    struct orchestra_task_hot_v8 *hot = get_task_hot_v8(id, 1);
    struct orchestra_task_diag_v8 *diag = get_task_diag_v8(id, 1);
    struct orchestra_task_coord_v10 *coord_task = get_task_coord_v10(id, 1);
    struct orchestra_runtime_state_v8 *runtime;
    struct orchestra_telemetry_v8 *tel = global_v8_tel();
    uint32_t zero = 0;
    uint64_t signal_generation = 0;
    uint64_t now = bpf_ktime_get_ns();
    uint32_t previous_action = ORCHESTRA_ACTION_RUN;
    uint32_t coordination_previous_action = ORCHESTRA_ACTION_RUN;
    uint32_t coordination_previous_policy_state = 0;
    uint64_t previous_policy_generation = 0;
    uint64_t previous_signal_generation = 0;
    uint64_t previous_controller_generation = 0;
    int action_changed = 0;

    runtime = bpf_map_lookup_elem(&orch_runtime_v8, &zero);
    if (runtime) {
        bpf_spin_lock(&runtime->lock);
        signal_generation = runtime->signal_generation;
        bpf_spin_unlock(&runtime->lock);
    }
    if (hot) {
        bpf_spin_lock(&hot->lock);
        hot->magic = ORCHESTRA_ABI_MAGIC;
        hot->abi_version = ORCHESTRA_KERNEL_ABI_VERSION;
        hot->value_size = sizeof(*hot);
        hot->task_schema_version = ORCHESTRA_KERNEL_TASK_SCHEMA_VERSION;
        hot->tgid = id->tgid;
        hot->tid = id->tid;
        hot->start_boottime_ns = id->start_boottime_ns;
        hot->scheduler_epoch = dir->scheduler_epoch;
        previous_policy_generation = hot->policy_generation;
        previous_signal_generation = hot->signal_generation;
        previous_controller_generation = hot->controller_generation;
        hot->signal_generation = signal_generation;
        hot->policy_generation = dir->policy_generation;
        hot->controller_generation = dir->controller_generation;
        hot->policy_index = state_index;
        previous_action = hot->current_action;
        action_changed = previous_action != dir->action;
        hot->previous_action = previous_action;
        hot->current_action = dir->action;
        hot->controller_override_action = dir->controller_override_action;
        hot->target_cpu = dir->target_cpu;
        hot->slice_ns = clamp_slice(dir->slice_ns);
        hot->last_enqueue_ns = now;
        hot->state_transition_ns = now;
        hot->flags |= ORCHESTRA_TASK_V8_F_ENQUEUED;
        hot->flags &= ~(ORCHESTRA_TASK_V8_F_FALLBACK |
                        ORCHESTRA_TASK_V8_F_CONTROLLER_OVERRIDE |
                        ORCHESTRA_TASK_V8_F_POLICY_CACHE_VALID);
        if (fallback_reason != BRIDGE_FALLBACK_NONE)
            hot->flags |= ORCHESTRA_TASK_V8_F_FALLBACK;
        if (fallback_reason == BRIDGE_FALLBACK_CONTROLLER_OVERRIDE)
            hot->flags |= ORCHESTRA_TASK_V8_F_CONTROLLER_OVERRIDE;
        if (dir->action == ORCHESTRA_ACTION_SLEEP)
            hot->sleep_deadline_ns = dir->not_before_ns;
        else
            hot->sleep_deadline_ns = 0;
        if (dir->action == ORCHESTRA_ACTION_THROTTLE)
            hot->throttle_deadline_ns = orchestra_controller_deadline_v10(
                now, dir->throttle_period_ns);
        else
            hot->throttle_deadline_ns = 0;
        if (source == ORCHESTRA_DECISION_SOURCE_POLICY &&
            fallback_reason == BRIDGE_FALLBACK_NONE &&
            dir->action != ORCHESTRA_ACTION_SLEEP &&
            dir->action != ORCHESTRA_ACTION_THROTTLE)
            hot->flags |= ORCHESTRA_TASK_V8_F_POLICY_CACHE_VALID;
        bpf_spin_unlock(&hot->lock);
        if (tel)
            tel8_inc(&tel->task_state_update_count);
    }
    if (diag) {
        bpf_spin_lock(&diag->lock);
        diag->magic = ORCHESTRA_ABI_MAGIC;
        diag->abi_version = ORCHESTRA_KERNEL_ABI_VERSION;
        diag->value_size = sizeof(*diag);
        diag->task_schema_version = ORCHESTRA_KERNEL_TASK_SCHEMA_VERSION;
        diag->last_migration_outcome = dir->migration_outcome;
        diag->action_transition_count += (uint64_t)action_changed;
        diag->enqueue_count++;
        if (dir->action == ORCHESTRA_ACTION_MIGRATE)
            diag->migration_request_count++;
        if (dir->action == ORCHESTRA_ACTION_YIELD)
            diag->yield_count++;
        if (dir->action == ORCHESTRA_ACTION_THROTTLE)
            diag->throttle_request_count++;
        if (dir->action == ORCHESTRA_ACTION_SLEEP)
            diag->sleep_request_count++;
        if (fallback_reason == BRIDGE_FALLBACK_BAD_CPU ||
            (dir->action == ORCHESTRA_ACTION_MIGRATE &&
             dir->migration_outcome != ORCHESTRA_MIGRATE_V8_NONE &&
             dir->migration_outcome != ORCHESTRA_MIGRATE_V8_SELECTED &&
             dir->migration_outcome != ORCHESTRA_MIGRATE_V8_ALREADY_LOCAL))
            diag->migration_fallback_count++;
        if (fallback_reason != BRIDGE_FALLBACK_NONE) {
            diag->fallback_count++;
            diag->last_fallback_reason = fallback_reason;
        }
        if (fallback_reason == BRIDGE_FALLBACK_UNSUPPORTED_ACTION)
            diag->unsupported_action_count++;
        if (fallback_reason == BRIDGE_FALLBACK_BAD_ACTION ||
            fallback_reason == BRIDGE_FALLBACK_POLICY_GENERATION)
            diag->invalid_policy_count++;
        if (fallback_reason == BRIDGE_FALLBACK_CONTROLLER_OVERRIDE)
            diag->controller_override_count++;
        if (fallback_reason == BRIDGE_FALLBACK_PROGRESS_GUARD)
            diag->repeated_yield_guard_count++;
        bpf_spin_unlock(&diag->lock);
    }
    if (coord_task) {
        bpf_spin_lock(&coord_task->lock);
        coordination_previous_action = coord_task->actual_executed_action <
            ORCHESTRA_ACTION_COUNT ? coord_task->actual_executed_action :
            coord_task->previous_action;
        coordination_previous_policy_state = coord_task->policy_state;
        coord_task->magic = ORCHESTRA_ABI_MAGIC;
        coord_task->abi_version = ORCHESTRA_CONTROL_ABI_VERSION;
        coord_task->value_size = sizeof(*coord_task);
        coord_task->schema_version = ORCHESTRA_COORD_SCHEMA_VERSION;
        coord_task->tgid = id->tgid;
        coord_task->tid = id->tid;
        coord_task->start_boottime_ns = id->start_boottime_ns;
        coord_task->policy_state = state_index;
        coord_task->previous_policy_state = coordination_previous_policy_state;
        coord_task->policy_selected_action =
            dir->policy_selected_action < ORCHESTRA_ACTION_COUNT ?
                dir->policy_selected_action : dir->action;
        coord_task->controller_adjusted_action =
            dir->controller_adjusted_action < ORCHESTRA_ACTION_COUNT ?
                dir->controller_adjusted_action : dir->action;
        coord_task->capability_adjusted_action =
            dir->capability_adjusted_action < ORCHESTRA_ACTION_COUNT ?
                dir->capability_adjusted_action : dir->action;
        /* Execution is recorded after dispatch.  Until then this field is an
         * explicit sentinel and cannot be mistaken for an effective action. */
        coord_task->actual_executed_action = ORCHESTRA_ACTION_COUNT;
        coord_task->previous_action = coordination_previous_action;
        coord_task->current_action = dir->action;
        coord_task->last_fallback_reason = fallback_reason;
        coord_task->last_decision_ns = now;
        bpf_spin_unlock(&coord_task->lock);
    }
    if (tel) {
        if (previous_controller_generation != 0 &&
            previous_controller_generation != dir->controller_generation)
            tel8_inc(&tel->state_generation_change_count);
        if (previous_policy_generation != 0 &&
            previous_policy_generation != dir->policy_generation)
            tel8_inc(&tel->policy_generation_change_count);
        if (previous_signal_generation != 0 &&
            previous_signal_generation != signal_generation)
            tel8_inc(&tel->signal_generation_change_count);
        tel8_action_inc(tel->action_requested_count, dir->action);
        if (fallback_reason != BRIDGE_FALLBACK_NONE)
            tel8_action_inc(tel->action_fallback_count, dir->action);
        if (dir->policy_mode == ORCHESTRA_POLICY_TRAIN)
            tel8_inc(&tel->lifecycle_train_count);
        else if (dir->policy_mode == ORCHESTRA_POLICY_ADAPT)
            tel8_inc(&tel->lifecycle_adapt_count);
        else
            tel8_inc(&tel->lifecycle_evaluate_count);
        if (source == ORCHESTRA_DECISION_SOURCE_POLICY &&
            fallback_reason != BRIDGE_FALLBACK_NONE)
            tel8_inc(&tel->policy_fallback_count);
    }
}

static ORCHESTRA_NOINLINE void orchestra_record_execution_v8(
    const struct orchestra_task_identity *id, uint32_t action, int32_t cpu,
    uint32_t migration_outcome, int vote)
{
    struct orchestra_task_hot_v8 *hot = get_task_hot_v8(id, 0);
    struct orchestra_task_diag_v8 *diag = get_task_diag_v8(id, 0);
    struct orchestra_task_coord_v10 *coord_task = get_task_coord_v10(id, 0);
    struct orchestra_telemetry_v8 *tel = global_v8_tel();
    uint64_t now = bpf_ktime_get_ns();
    uint32_t policy_action = action;
    uint32_t capability_action = action;
    uint32_t controller_action = action;
    uint32_t state_index = 0;
    uint32_t previous_policy_state = 0;
    uint32_t previous_action = ORCHESTRA_ACTION_RUN;
    uint32_t fallback_reason = BRIDGE_FALLBACK_NONE;

    if (hot) {
        bpf_spin_lock(&hot->lock);
        hot->target_cpu = cpu < 0 ? ORCHESTRA_CPU_ANY : (uint32_t)cpu;
        hot->last_running_ns = now;
        hot->flags &= ~(ORCHESTRA_TASK_V8_F_DEFERRED |
                        ORCHESTRA_TASK_V8_F_THROTTLED);
        bpf_spin_unlock(&hot->lock);
    }
    if (diag) {
        bpf_spin_lock(&diag->lock);
        if (migration_outcome != ORCHESTRA_MIGRATE_V8_NONE)
            diag->last_migration_outcome = migration_outcome;
        if (action == ORCHESTRA_ACTION_MIGRATE &&
            migration_outcome == ORCHESTRA_MIGRATE_V8_SELECTED)
            diag->migration_success_count++;
        bpf_spin_unlock(&diag->lock);
    }
    if (tel)
        tel8_action_inc(tel->action_executed_count, action);
    if (!vote)
        return;
    if (coord_task) {
        bpf_spin_lock(&coord_task->lock);
        policy_action = coord_task->policy_selected_action;
        controller_action = coord_task->controller_adjusted_action;
        capability_action = coord_task->capability_adjusted_action;
        state_index = coord_task->policy_state;
        previous_policy_state = coord_task->previous_policy_state;
        previous_action = coord_task->previous_action;
        if (coord_task->last_execution_ns == 0) {
            previous_action = action;
            previous_policy_state = state_index;
        }
        fallback_reason = coord_task->last_fallback_reason;
        coord_task->actual_executed_action = action;
        coord_task->previous_action = action;
        coord_task->previous_policy_state = state_index;
        coord_task->last_execution_ns = now;
        if (action == ORCHESTRA_ACTION_MIGRATE) {
            coord_task->last_migration_ns = now;
            coord_task->last_migration_target = cpu < 0 ?
                ORCHESTRA_CPU_ANY : (uint32_t)cpu;
        }
        bpf_spin_unlock(&coord_task->lock);
    }
#ifdef __BPF__
    {
        struct orchestra_coord_action_context action_context = {
            .state = NULL,
            .policy_action = policy_action,
            .controller_action = controller_action,
            .capability_action = capability_action,
            .actual_action = action,
            .state_index = state_index,
            .previous_action = previous_action,
            .previous_policy_state = previous_policy_state,
            .fallback_reason = fallback_reason,
        };

        orchestra_coord_record_action(&action_context, now);
    }
#else
    orchestra_coord_record_action(policy_action, controller_action,
                                  capability_action, action, state_index,
                                  previous_action, previous_policy_state,
                                  fallback_reason, now);
#endif
    orchestra_coord_record_execution(policy_action, capability_action, action,
                                     now);
}

static ORCHESTRA_NOINLINE void orchestra_record_defer_v8(
    const struct orchestra_task_identity *id, uint32_t action,
    uint64_t deadline_ns)
{
    struct orchestra_task_hot_v8 *hot = get_task_hot_v8(id, 0);
    struct orchestra_task_diag_v8 *diag = get_task_diag_v8(id, 0);

    if (hot) {
        bpf_spin_lock(&hot->lock);
        hot->flags |= ORCHESTRA_TASK_V8_F_DEFERRED;
        if (action == ORCHESTRA_ACTION_THROTTLE) {
            hot->flags |= ORCHESTRA_TASK_V8_F_THROTTLED;
            hot->throttle_deadline_ns = deadline_ns;
        } else if (action == ORCHESTRA_ACTION_SLEEP) {
            hot->sleep_deadline_ns = deadline_ns;
        }
        bpf_spin_unlock(&hot->lock);
    }
    if (diag) {
        bpf_spin_lock(&diag->lock);
        if (action == ORCHESTRA_ACTION_THROTTLE)
            diag->throttle_defer_count++;
        else if (action == ORCHESTRA_ACTION_SLEEP)
            diag->sleep_defer_count++;
        bpf_spin_unlock(&diag->lock);
    }
}

static __always_inline void record_fallback(
    const struct orchestra_task_identity *id, uint32_t reason,
    int directive_was_present)
{
    struct bridge_telemetry *tel = global_tel();
    struct orchestra_task_coord_v10 *coord = get_task_coord_v10(id, 0);
    struct bridge_task_telemetry *task_tel;

    if (tel && directive_was_present)
        tel_inc(&tel->fallback_count);
    if (coord) {
        bpf_spin_lock(&coord->lock);
        coord->last_fallback_reason = reason;
        bpf_spin_unlock(&coord->lock);
    }
    /* Avoid filling telemetry with every untargeted full-switch task. */
    if (!directive_was_present)
        return;
    task_tel = get_task_tel(id, 1);
    if (task_tel) {
        bpf_spin_lock(&task_tel->lock);
        task_tel->fallback_count++;
        task_tel->observed = (task_tel->observed & ~BRIDGE_OBS_REASON_MASK) |
            BRIDGE_OBS_FALLBACK | ((reason & 31u) << BRIDGE_OBS_REASON_SHIFT);
        task_tel->fallback_reason = reason;
        bpf_spin_unlock(&task_tel->lock);
    }
}

static __always_inline void record_accepted(
    const struct orchestra_task_identity *id,
    const struct directive_snapshot *dir)
{
    struct bridge_task_telemetry *task_tel = get_task_tel(id, 1);
    uint64_t now = bpf_ktime_get_ns();

    if (!task_tel)
        return;
    bpf_spin_lock(&task_tel->lock);
    if (task_tel->generation != dir->generation)
        task_tel->observed = 0;
    task_tel->generation = dir->generation;
    task_tel->observed |= bridge_observed_bit(BRIDGE_OBS_ACCEPTED, dir->action);
    task_tel->action = dir->action;
    task_tel->requested_cpu = dir->target_cpu;
    task_tel->accepted_ns = now;
    task_tel->accepted_count++;
    task_tel->fallback_reason = BRIDGE_FALLBACK_NONE;
    bpf_spin_unlock(&task_tel->lock);
}

static __always_inline void record_dispatched(
    const struct orchestra_task_identity *id, uint64_t generation,
    uint32_t action, int32_t cpu, uint32_t migration_outcome)
{
    struct bridge_telemetry *tel = global_tel();
    struct bridge_task_telemetry *task_tel = get_task_tel(id, 1);
    uint64_t now = bpf_ktime_get_ns();

    if (tel)
        tel_inc(&tel->dispatched_action_count);
    if (task_tel) {
        bpf_spin_lock(&task_tel->lock);
        /* Only acceptance starts an observation window. A late timer
         * completion must never replace the next command's evidence. */
        if (!generation || task_tel->generation != generation) {
            bpf_spin_unlock(&task_tel->lock);
            return;
        }
        task_tel->observed |= bridge_observed_bit(BRIDGE_OBS_DISPATCHED, action);
        task_tel->action = action;
        task_tel->dispatched_cpu = cpu;
        task_tel->dispatched_ns = now;
        task_tel->dispatched_count++;
        bpf_spin_unlock(&task_tel->lock);
    }
    (void)migration_outcome;
}

#endif
