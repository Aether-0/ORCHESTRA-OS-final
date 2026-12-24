/* SPDX-License-Identifier: GPL-2.0 */
/* Bounded deadline queue drain and timer lifecycle. */
#ifndef ORCHESTRA_DEFERRED_BPF_H
#define ORCHESTRA_DEFERRED_BPF_H

static ORCHESTRA_NOINLINE void orchestra_drain_deferred(uint64_t now)
{
    struct task_struct *p;
    struct bridge_telemetry *global = global_tel();
    uint32_t scanned = 0;

    bpf_rcu_read_lock();
    bpf_for_each(scx_dsq, p, BRIDGE_DEFERRED_DSQ, 0) {
        struct orchestra_task_identity id = task_identity(p);
        struct bridge_task_state *state = get_task_state(&id, 0);
        uint64_t generation = 0;
        uint64_t eligible = 0;
        uint64_t enqueued = 0;
#if !ORCHESTRA_FAIR
        uint64_t destination = SCX_DSQ_GLOBAL;
#endif
        uint32_t action = ORCHESTRA_ACTION_RUN;
        uint32_t old_flags = 0;
        uint32_t old_cpu = ORCHESTRA_CPU_ANY;
        uint32_t reason = BRIDGE_FALLBACK_MAP_ERROR;
        int32_t cpu = -1;
        int current = 0;

        if (scanned++ >= BRIDGE_DEFER_SCAN_MAX)
            break;
        if (global)
            tel_inc(&global->deferred_timer_scanned_count);
        if (state) {
            bpf_spin_lock(&state->lock);
            generation = state->generation;
            eligible = state->eligible_ns;
            action = state->action;
            old_flags = state->flags;
            old_cpu = state->dispatched_cpu;
            enqueued = state->last_enqueue_ns;
            bpf_spin_unlock(&state->lock);
            current = deferred_directive_is_current(
                p, generation, action, eligible,
                (old_flags & ORCHESTRA_TASK_STATE_F_POLICY) != 0, &reason);
            if (current && !orchestra_controller_action_allowed_v10(
                    orchestra_controller_read_state_v10(), action)) {
                current = 0;
                reason = BRIDGE_FALLBACK_CONTROLLER_OVERRIDE;
            }
        }
        /* Revoke stale work promptly, including entries whose original
         * eligibility deadline is still in the future. */
        if (current && eligible > now) {
            if (global)
                tel_inc(&global->deferred_timer_future_count);
            continue;
        }
#if ORCHESTRA_FAIR
        /* Even a revoked directive releases into fair service. Never bind
         * the task to the CPU chosen only as a wake-up hint. */
        cpu = scx_bpf_pick_any_cpu(p->cpus_ptr, 0);
        if (cpu >= 0 && !cpu_allowed_online(p, (uint32_t)cpu))
            cpu = -1;
#else
        if (current) {
            cpu = scx_bpf_pick_any_cpu(p->cpus_ptr, 0);
            if (cpu >= 0 && cpu_allowed_online(p, (uint32_t)cpu))
                destination = SCX_DSQ_LOCAL_ON | (uint32_t)cpu;
            else {
                current = 0;
                reason = BRIDGE_FALLBACK_BAD_CPU;
                if (global)
                    tel_inc(&global->deferred_cpu_failure_count);
            }
        }
#endif
        /* Publish the action before the move: another CPU can run the task
         * immediately. Queue insertion is not execution evidence. */
        if (state) {
            bpf_spin_lock(&state->lock);
            /* A property change can re-enqueue this task while its earlier
             * directive is being checked. Never overwrite the new epoch. */
            if (state->generation != generation ||
                state->last_enqueue_ns != enqueued ||
                state->eligible_ns != eligible ||
                !(state->flags & BRIDGE_TASK_F_DEFERRED)) {
                bpf_spin_unlock(&state->lock);
                continue;
            }
            state->flags &= ~(BRIDGE_TASK_F_DEFERRED |
                              BRIDGE_TASK_F_THROTTLED);
            state->action = current ? action : ORCHESTRA_ACTION_RUN;
#if ORCHESTRA_FAIR
            state->dispatched_cpu = ORCHESTRA_CPU_ANY;
#else
            state->dispatched_cpu = current ? (uint32_t)cpu : ORCHESTRA_CPU_ANY;
#endif
            bpf_spin_unlock(&state->lock);
        }
        if (!current)
            record_fallback(&id, reason, 1);
#if ORCHESTRA_FAIR
        if (!fair_release(BPF_FOR_EACH_ITER, p, current, eligible, now)) {
            if (state) {
                bpf_spin_lock(&state->lock);
                if (state->generation == generation &&
                    state->last_enqueue_ns == enqueued &&
                    state->eligible_ns == eligible &&
                    !(state->flags & BRIDGE_TASK_F_RUNNING)) {
                    state->flags = old_flags;
                    state->action = action;
                    state->dispatched_cpu = old_cpu;
                }
                bpf_spin_unlock(&state->lock);
            }
            if (global)
                tel_inc(&global->deferred_release_failure_count);
            continue;
        }
#else
        if (!orchestra_dsq_move_from_dsq(BPF_FOR_EACH_ITER, p,
                                         destination, 0)) {
            /* A local destination can disappear during hotplug. */
            current = 0;
            reason = BRIDGE_FALLBACK_BAD_CPU;
            if (state) {
                bpf_spin_lock(&state->lock);
                if (state->generation != generation ||
                    state->last_enqueue_ns != enqueued ||
                    state->eligible_ns != eligible ||
                    (state->flags & BRIDGE_TASK_F_RUNNING)) {
                    bpf_spin_unlock(&state->lock);
                    continue;
                }
                state->action = ORCHESTRA_ACTION_RUN;
                state->dispatched_cpu = ORCHESTRA_CPU_ANY;
                bpf_spin_unlock(&state->lock);
            }
            record_fallback(&id, reason, 1);
            if (destination == SCX_DSQ_GLOBAL ||
                !orchestra_dsq_move_from_dsq(BPF_FOR_EACH_ITER, p,
                                             SCX_DSQ_GLOBAL, 0)) {
                if (state) {
                    bpf_spin_lock(&state->lock);
                    if (state->generation == generation &&
                        state->last_enqueue_ns == enqueued &&
                        state->eligible_ns == eligible &&
                        !(state->flags & BRIDGE_TASK_F_RUNNING)) {
                        state->flags = old_flags;
                        state->action = action;
                        state->dispatched_cpu = old_cpu;
                    }
                    bpf_spin_unlock(&state->lock);
                }
                if (global)
                    tel_inc(&global->deferred_release_failure_count);
                continue;
            }
        }
#endif
        if (action == ORCHESTRA_ACTION_SLEEP)
            retire_released_sleep_directive(&id, generation);
        record_dispatched(&id, generation,
                          current ? action : ORCHESTRA_ACTION_RUN,
#if ORCHESTRA_FAIR
                          -1, ORCHESTRA_MIGRATE_V8_NONE);
#else
                          current ? cpu : -1, ORCHESTRA_MIGRATE_V8_NONE);
#endif
        if (global) {
            tel_inc(&global->deferred_release_count);
            if (!current)
                tel_inc(&global->run_dispatched_count);
        }
#if ORCHESTRA_FAIR
        if (cpu >= 0)
#else
        if (current)
#endif
            scx_bpf_kick_cpu(cpu, SCX_KICK_IDLE);
    }
    bpf_rcu_read_unlock();
}

/* A task arriving just after an empty sample waits at most one idle
 * interval for its next inspection, plus kernel scheduling latency. */
#define ORCH_DEFER_IDLE_NS UINT64_C(1000000)

static int deferred_timerfn(void *map, int *key, struct bpf_timer *timer)
{
    uint64_t now = bpf_ktime_get_ns();
    (void)map;
    (void)key;
    /* The outer control loop is periodic even if global RUN stays busy.
     * Separate calls bound stack depth without bypassing feedback gates. */
    orchestra_coord_finalize_global_live(now);
    struct bridge_telemetry *global = global_tel();
    if (global)
        tel_inc(&global->deferred_timer_tick_count);
    /* A negative depth is inconclusive. Keep scanning at the busy rate. */
    int pending = scx_bpf_dsq_nr_queued(BRIDGE_DEFERRED_DSQ);
    if (pending != 0)
        orchestra_drain_deferred(now);
    uint64_t interval = pending == 0 ? ORCH_DEFER_IDLE_NS : BRIDGE_DEFER_TICK_NS;
    if (bpf_timer_start(timer, interval, 0) != 0)
        scx_bpf_error("ORCHESTRA deferred timer re-arm failed");
    return 0;
}

static ORCHESTRA_NOINLINE int orchestra_start_deferred_timer(uint32_t key)
{
    struct bridge_defer_timer *defer;
    int ret;

    defer = bpf_map_lookup_elem(&orch_defer_tmr, &key);
    if (!defer)
        return -ESRCH;
    ret = bpf_timer_init(&defer->timer, &orch_defer_tmr, CLOCK_MONOTONIC);
    if (ret)
        return ret;
    ret = bpf_timer_set_callback(&defer->timer, deferred_timerfn);
    if (ret)
        return ret;
    return bpf_timer_start(&defer->timer, BRIDGE_DEFER_TICK_NS, 0);
}

#endif
