/* SPDX-License-Identifier: GPL-2.0 */
/* Validate the selected action against a fresh directive. */
#ifndef ORCHESTRA_DECISION_BPF_H
#define ORCHESTRA_DECISION_BPF_H

static __always_inline void orchestra_validate_action(
    struct task_struct *p, struct decision_snapshot_v8 *decision)
{
    struct orchestra_telemetry_v8 *tel = global_v8_tel();
    uint64_t now = bpf_ktime_get_ns();
    int cpu;

    if (decision->directive.action >= ORCHESTRA_ACTION_COUNT) {
        if (tel)
            tel8_inc(&tel->invalid_policy_action_count);
        decision->directive.action = ORCHESTRA_ACTION_RUN;
        decision->fallback_reason = BRIDGE_FALLBACK_BAD_ACTION;
        return;
    }
    if ((decision->capability_flags & (1u << decision->directive.action)) == 0) {
        if (tel)
            tel8_inc(&tel->unsupported_action_count);
        decision->directive.action = ORCHESTRA_ACTION_RUN;
        decision->fallback_reason = BRIDGE_FALLBACK_UNSUPPORTED_ACTION;
        return;
    }
    if ((decision->action_capability_mask &
         (1u << decision->directive.action)) == 0) {
        if (tel)
            tel8_inc(&tel->unsupported_action_count);
        decision->directive.action = ORCHESTRA_ACTION_RUN;
        decision->fallback_reason = BRIDGE_FALLBACK_UNSUPPORTED_ACTION;
        return;
    }
    if (decision->directive.slice_ns != 0 &&
        !(decision->capability_flags & ORCHESTRA_KERNEL_CAP_ADAPTIVE_SLICE)) {
        if (tel)
            tel8_inc(&tel->unsupported_action_count);
        decision->directive.action = ORCHESTRA_ACTION_RUN;
        decision->directive.slice_ns = ORCHESTRA_V8_DEFAULT_SLICE_NS;
        decision->fallback_reason = BRIDGE_FALLBACK_UNSUPPORTED_ACTION;
        return;
    }
    if (decision->directive.action == ORCHESTRA_ACTION_SLEEP &&
        !(decision->capability_flags & ORCHESTRA_KERNEL_CAP_SLEEP_DEFER_COMPAT)) {
        if (tel)
            tel8_inc(&tel->unsupported_action_count);
        decision->directive.action = ORCHESTRA_ACTION_RUN;
        decision->fallback_reason = BRIDGE_FALLBACK_UNSUPPORTED_ACTION;
        return;
    }
    if (decision->directive.action == ORCHESTRA_ACTION_THROTTLE &&
        !(decision->capability_flags &
          ORCHESTRA_KERNEL_CAP_THROTTLE_DEFER_COMPAT)) {
        if (tel)
            tel8_inc(&tel->unsupported_action_count);
        decision->directive.action = ORCHESTRA_ACTION_RUN;
        decision->fallback_reason = BRIDGE_FALLBACK_UNSUPPORTED_ACTION;
        return;
    }
    if (decision->directive.action == ORCHESTRA_ACTION_YIELD) {
        struct orchestra_task_identity id = task_identity(p);
        struct orchestra_task_hot_v8 *hot = get_task_hot_v8(&id, 0);
        int repeated = 0;

        if (hot) {
            bpf_spin_lock(&hot->lock);
            repeated = hot->current_action == ORCHESTRA_ACTION_YIELD &&
                (hot->flags & ORCHESTRA_TASK_V8_F_ENQUEUED);
            if (repeated)
                hot->flags |= ORCHESTRA_TASK_V8_F_PROGRESS_GUARD;
            bpf_spin_unlock(&hot->lock);
        }
        if (repeated) {
            decision->directive.action = ORCHESTRA_ACTION_RUN;
            decision->directive.slice_ns = ORCHESTRA_V8_DEFAULT_SLICE_NS;
            decision->fallback_reason = BRIDGE_FALLBACK_PROGRESS_GUARD;
            if (tel)
                tel8_inc(&tel->policy_fallback_count);
            return;
        }
    }
    if (decision->directive.action == ORCHESTRA_ACTION_MIGRATE) {
        if (decision->directive.target_cpu == ORCHESTRA_CPU_ANY &&
            !(decision->capability_flags &
              ORCHESTRA_KERNEL_CAP_STATE_CPU_SELECTION)) {
            if (tel)
                tel8_inc(&tel->unsupported_action_count);
            decision->directive.action = ORCHESTRA_ACTION_RUN;
            decision->directive.target_cpu = ORCHESTRA_CPU_ANY;
            decision->fallback_reason = BRIDGE_FALLBACK_UNSUPPORTED_ACTION;
            return;
        }
        if (decision->directive.target_cpu == ORCHESTRA_CPU_ANY) {
            cpu = scx_bpf_pick_any_cpu(p->cpus_ptr, 0);
            if (cpu < 0) {
                decision->migration_outcome = ORCHESTRA_MIGRATE_V8_NO_TARGET;
                if (tel)
                    tel8_inc(&tel->policy_fallback_count);
                decision->directive.action = ORCHESTRA_ACTION_RUN;
                decision->directive.target_cpu = ORCHESTRA_CPU_ANY;
                decision->fallback_reason = BRIDGE_FALLBACK_BAD_CPU;
                return;
            }
            decision->directive.target_cpu = (uint32_t)cpu;
        }
        /* A remote waker can run this callback on another CPU. */
        cpu = scx_bpf_task_cpu(p);
        if (cpu >= 0 && decision->directive.target_cpu == (uint32_t)cpu) {
            decision->migration_outcome = ORCHESTRA_MIGRATE_V8_ALREADY_LOCAL;
            decision->directive.action = ORCHESTRA_ACTION_RUN;
            decision->directive.target_cpu = ORCHESTRA_CPU_ANY;
            return;
        }
        if (!cpu_allowed_online(p, decision->directive.target_cpu)) {
            decision->migration_outcome = cpu_is_online(
                decision->directive.target_cpu) ?
                ORCHESTRA_MIGRATE_V8_AFFINITY_REJECT :
                ORCHESTRA_MIGRATE_V8_CPU_OFFLINE;
            cpu = scx_bpf_pick_any_cpu(p->cpus_ptr, 0);
            if (cpu < 0 || !cpu_allowed_online(p, (uint32_t)cpu)) {
                decision->migration_outcome = ORCHESTRA_MIGRATE_V8_NO_TARGET;
                if (tel)
                    tel8_inc(&tel->policy_fallback_count);
                decision->directive.action = ORCHESTRA_ACTION_RUN;
                decision->directive.target_cpu = ORCHESTRA_CPU_ANY;
                decision->fallback_reason = BRIDGE_FALLBACK_BAD_CPU;
            } else {
                decision->directive.target_cpu = (uint32_t)cpu;
                decision->migration_outcome = ORCHESTRA_MIGRATE_V8_FALLBACK;
            }
        } else {
            decision->migration_outcome = ORCHESTRA_MIGRATE_V8_SELECTED;
        }
    }
    if (decision->directive.action == ORCHESTRA_ACTION_SLEEP &&
        (decision->directive.not_before_ns <= now ||
         decision->directive.not_before_ns - now > BRIDGE_SLEEP_MAX_NS)) {
        decision->directive.action = ORCHESTRA_ACTION_RUN;
        decision->directive.not_before_ns = 0;
        decision->fallback_reason = BRIDGE_FALLBACK_BAD_PARAMETERS;
    }
    if (decision->directive.action == ORCHESTRA_ACTION_THROTTLE &&
        (decision->directive.throttle_period_ns < BRIDGE_SLICE_MIN_NS ||
         decision->directive.throttle_budget_ns < BRIDGE_SLICE_MIN_NS ||
         decision->directive.throttle_budget_ns >=
             decision->directive.throttle_period_ns)) {
        decision->directive.action = ORCHESTRA_ACTION_RUN;
        decision->fallback_reason = BRIDGE_FALLBACK_BAD_PARAMETERS;
    }
}

static ORCHESTRA_NOINLINE int load_directive(
    struct task_struct *p, struct directive_snapshot *out,
    uint32_t *fallback_reason);

/* Internal task-state provenance; does not change any map layout. */
#define ORCHESTRA_TASK_STATE_F_POLICY (1U << 31)

static ORCHESTRA_NOINLINE int orchestra_decide(
    struct task_struct *p, struct decision_snapshot_v8 *decision)
{
    uint32_t scratch_key = 0;
    struct orchestra_decision_work *work =
        bpf_map_lookup_elem(&orch_dec_work, &scratch_key);
    if (!work)
        return 0;
    struct directive_snapshot *bridge = &work->bridge;

    uint32_t reason = BRIDGE_FALLBACK_NO_DIRECTIVE;
    int have_policy;

    __builtin_memset(decision, 0, sizeof(*decision));
    struct orchestra_task_identity admission = task_identity(p);
    if (!bpf_map_lookup_elem(&orch_directives, &admission)) {
        decision->fallback_reason = BRIDGE_FALLBACK_NO_DIRECTIVE;
        return 0;
    }
    have_policy = orchestra_policy_lookup(p, decision);
    /* Validate the admission after the policy snapshot. Matching epoch and
     * policy generation below prevent mixing publications across commits. */
    if (!load_directive(p, bridge, &reason)) {
        decision->fallback_reason = reason;
        return 0;
    }
    if (have_policy && bridge->policy_generation != 0) {
        if (decision->directive.scheduler_epoch != bridge->scheduler_epoch ||
            decision->directive.policy_generation != bridge->policy_generation ||
            decision->directive.policy_mode != bridge->policy_mode) {
            decision->fallback_reason = BRIDGE_FALLBACK_POLICY_GENERATION;
            return 0;
        }
        /* A published but invalid/missing entry fails closed to the RUN
         * selected by policy_lookup, rather than bypassing the policy bank. */
        decision->directive.generation = bridge->generation;
        decision->directive.expiry_ns = bridge->expiry_ns;
        decision->directive.flags = bridge->flags;
        decision->directive.controller_state = bridge->controller_state;
    } else if (bridge->policy_generation != 0) {
        decision->fallback_reason = BRIDGE_FALLBACK_POLICY_MISSING;
        return 0;
    } else {
        decision->directive = *bridge;
        decision->source = ORCHESTRA_DECISION_SOURCE_BRIDGE;
        decision->fallback_reason = BRIDGE_FALLBACK_NONE;
        decision->valid = 1;
        if (!have_policy)
            decision->capability_flags = BRIDGE_REQUIRED_CAPS;
        decision->action_capability_mask = decision->capability_flags;
        decision->controller_state = bridge->controller_state;
        decision->policy_mode = bridge->policy_mode;
    }
    decision->policy_selected_action = decision->directive.action;
    decision->directive.policy_selected_action = decision->policy_selected_action;
    decision->directive.controller_generation = decision->controller_generation;
    orchestra_controller_gate(decision);
    orchestra_validate_action(p, decision);
    decision->capability_adjusted_action = decision->directive.action;
    decision->directive.capability_adjusted_action = decision->capability_adjusted_action;
    return 1;
}

static ORCHESTRA_NOINLINE int load_directive(
    struct task_struct *p, struct directive_snapshot *out,
    uint32_t *fallback_reason)
{
    struct bridge_telemetry *tel = global_tel();
    struct orchestra_task_identity id = task_identity(p);
    struct orchestra_task_identity value_id = {};
    struct control_snapshot ctl = {};
    struct control_snapshot verify_ctl = {};
    struct bridge_directive *dir;
    uint64_t now = bpf_ktime_get_ns();
    uint32_t abi_version = 0, value_size = 0;
    int coherent = 0;

    dir = bpf_map_lookup_elem(&orch_directives, &id);
    if (!dir) {
        *fallback_reason = BRIDGE_FALLBACK_NO_DIRECTIVE;
        return 0;
    }

    /* The control record and per-task value form one logical snapshot.  A
     * writer may update them between locks, so validate a control/directive/
     * control sequence and retry once.  Unstable publication safely falls
     * back to RUN; no shared cross-CPU cache is mutated. */
#pragma unroll
    for (int attempt = 0; attempt < 2; attempt++) {
        __builtin_memset(&ctl, 0, sizeof(ctl));
        __builtin_memset(&verify_ctl, 0, sizeof(verify_ctl));
        if (!snapshot_control(&ctl))
            continue;

        bpf_spin_lock(&dir->lock);
        abi_version = dir->abi_version;
        value_size = dir->value_size;
        out->flags = dir->flags;
        out->scheduler_epoch = dir->scheduler_epoch;
        out->state_generation = ctl.last_generation;
        out->generation = dir->generation;
        value_id = dir->identity;
        out->action = dir->action;
        out->target_cpu = dir->target_cpu;
        out->slice_ns = dir->slice_ns;
        out->not_before_ns = dir->not_before_ns;
        out->throttle_period_ns = dir->throttle_period_ns;
        out->throttle_budget_ns = dir->throttle_budget_ns;
        out->expiry_ns = dir->expiry_ns;
        out->controller_state = dir->controller_state;
        out->policy_mode = dir->policy_mode;
        out->policy_generation = dir->policy_generation;
        bpf_spin_unlock(&dir->lock);

        if (snapshot_control(&verify_ctl) &&
            control_snapshot_equal(&ctl, &verify_ctl) &&
            out->generation != 0 &&
            out->generation <= ctl.last_generation) {
            coherent = 1;
            break;
        }
    }
    if (!coherent) {
        *fallback_reason = BRIDGE_FALLBACK_UNSTABLE_PUBLICATION;
        return 0;
    }

    if (ctl.lease_ns == 0 || ctl.lease_ns > BRIDGE_LEASE_MAX_NS ||
        ctl.heartbeat_ns == 0 || ctl.heartbeat_ns > now ||
        now - ctl.heartbeat_ns > ctl.lease_ns) {
        *fallback_reason = BRIDGE_FALLBACK_STALE_LEASE;
        if (tel)
            tel_inc(&tel->stale_lease_count);
        return 0;
    }

    if (abi_version != ORCHESTRA_ABI_VERSION || value_size != sizeof(*dir) ||
        out->scheduler_epoch != ctl.scheduler_epoch) {
        *fallback_reason = BRIDGE_FALLBACK_BAD_ABI;
        return 0;
    }
    if (!identity_equal(&id, &value_id) || id.start_boottime_ns == 0) {
        *fallback_reason = BRIDGE_FALLBACK_BAD_IDENTITY;
        if (tel)
            tel_inc(&tel->invalid_identity_count);
        return 0;
    }
    if (out->expiry_ns <= now ||
        out->expiry_ns - now > BRIDGE_EXPIRY_MAX_NS) {
        *fallback_reason = BRIDGE_FALLBACK_EXPIRED;
        if (tel)
            tel_inc(&tel->expired_directive_count);
        return 0;
    }
    if (out->action >= ORCHESTRA_ACTION_COUNT) {
        *fallback_reason = BRIDGE_FALLBACK_BAD_ACTION;
        if (tel)
            tel_inc(&tel->invalid_action_count);
        return 0;
    }
    if (!action_allowed(out->action, ctl.controller_state) ||
        out->controller_state != ctl.controller_state ||
        out->policy_mode != ctl.policy_mode ||
        out->policy_generation != ctl.policy_generation) {
        *fallback_reason = BRIDGE_FALLBACK_CONTROLLER;
        return 0;
    }

    if (out->flags & BRIDGE_DIRECTIVE_F_REQUIRE_SIGNAL) {
        struct signal_snapshot signal = {};
        uint32_t signal_reason = BRIDGE_FALLBACK_SIGNAL_INVALID;

        if (!snapshot_signal(&signal) ||
            !signal_is_valid(&signal, &ctl, now, &signal_reason) ||
            signal.sequence < runtime_signal_generation(ctl.scheduler_epoch)) {
            if (signal.sequence < runtime_signal_generation(ctl.scheduler_epoch))
                signal_reason = BRIDGE_FALLBACK_SIGNAL_REPLAY;
            *fallback_reason = signal_reason;
            if (tel) {
                if (signal_reason == BRIDGE_FALLBACK_SIGNAL_STALE)
                    tel_inc(&tel->signal_stale_count);
                else
                    tel_inc(&tel->signal_invalid_count);
            }
            return 0;
        }
        if (tel)
            tel_inc(&tel->signal_accepted_count);
    }

    if (tel)
        tel_inc(&tel->accepted_directive_count);
    return 1;
}

#endif
