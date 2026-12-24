/* SPDX-License-Identifier: GPL-2.0 */
/* Select a policy bank and apply controller constraints. */
#ifndef ORCHESTRA_POLICY_BPF_H
#define ORCHESTRA_POLICY_BPF_H

static __always_inline int snapshot_policy_meta_v8(
    struct policy_meta_snapshot_v8 *out)
{
    struct orchestra_policy_meta_v8 *meta;
    uint32_t key = 0;

    __builtin_memset(out, 0, sizeof(*out));
    meta = bpf_map_lookup_elem(&orch_meta_v8, &key);
    if (!meta)
        return 0;
    bpf_spin_lock(&meta->lock);
    if (meta->magic == ORCHESTRA_ABI_MAGIC &&
        meta->abi_version == ORCHESTRA_KERNEL_ABI_VERSION &&
        meta->value_size == sizeof(*meta) &&
        meta->policy_schema_version == ORCHESTRA_KERNEL_POLICY_SCHEMA_VERSION &&
        meta->active_bank < ORCHESTRA_KERNEL_POLICY_BANK_COUNT &&
        meta->entry_count <= ORCHESTRA_KERNEL_MAX_POLICY_STATES &&
        meta->policy_mode < ORCHESTRA_POLICY_COUNT &&
        meta->controller_state < ORCHESTRA_CTRL_COUNT &&
        meta->controller_schema_version ==
            ORCHESTRA_KERNEL_CONTROLLER_SCHEMA_VERSION) {
        out->active_bank = meta->active_bank;
        out->entry_count = meta->entry_count;
        out->policy_mode = meta->policy_mode;
        out->controller_state = meta->controller_state;
        out->controller_schema_version = meta->controller_schema_version;
        out->flags = meta->flags;
        out->scheduler_epoch = meta->scheduler_epoch;
        out->policy_generation = meta->policy_generation;
        out->previous_generation = meta->previous_generation;
        out->published_ns = meta->published_ns;
        out->capability_flags = meta->capability_flags;
        out->valid = 1;
    }
    bpf_spin_unlock(&meta->lock);
    return out->valid;
}

static __always_inline int policy_meta_equal_v8(
    const struct policy_meta_snapshot_v8 *a,
    const struct policy_meta_snapshot_v8 *b)
{
    return a->valid && b->valid && a->active_bank == b->active_bank &&
           a->entry_count == b->entry_count && a->flags == b->flags &&
           a->capability_flags == b->capability_flags &&
           a->published_ns == b->published_ns &&
           a->previous_generation == b->previous_generation &&
           a->policy_generation == b->policy_generation &&
           a->scheduler_epoch == b->scheduler_epoch &&
           a->policy_mode == b->policy_mode &&
           a->controller_state == b->controller_state;
}

static __always_inline void policy_default_v8(
    const struct runtime_snapshot_v8 *state,
    struct directive_snapshot *out)
{
    __builtin_memset(out, 0, sizeof(*out));
    out->scheduler_epoch = state->scheduler_epoch;
    out->state_generation = state->state_generation;
    out->controller_generation = state->controller_generation;
    out->generation = state->state_generation ? state->state_generation : 1;
    out->slice_ns = ORCHESTRA_V8_DEFAULT_SLICE_NS;
    out->action = ORCHESTRA_ACTION_RUN;
    out->target_cpu = ORCHESTRA_CPU_ANY;
    out->controller_state = state->controller_state;
    out->policy_mode = state->policy_mode;
    out->policy_generation = state->policy_generation;
}

static ORCHESTRA_NOINLINE int orchestra_policy_lookup(
    struct task_struct *p, struct decision_snapshot_v8 *decision)
{
    uint32_t scratch_key = 0;
    struct orchestra_decision_work *work =
        bpf_map_lookup_elem(&orch_dec_work, &scratch_key);
    if (!work)
        return 0;
    struct runtime_snapshot_v8 *state = &work->policy_state;
    struct policy_meta_snapshot_v8 *meta = &work->meta;
    struct policy_meta_snapshot_v8 *verify_meta = &work->verify_meta;
    struct control_snapshot *policy_control = &work->policy_control;
    struct control_snapshot *verify_control = &work->verify_control;

    struct orchestra_policy_entry_v8 *entry;
    struct orchestra_telemetry_v8 *tel = global_v8_tel();
    uint32_t key;
    int coherent = 0;
    int have_entry = 0;
    int invalid_entry = 0;

    __builtin_memset(decision, 0, sizeof(*decision));
    if (!orchestra_read_runtime_state(p, state))
        return 0;
    orchestra_build_state(state);
    publish_runtime_state_v8(state);
    publish_runtime_state_v10(state);
    decision->state_index = state->state_index;
    decision->capability_flags = state->capability_flags;
    decision->action_capability_mask = state->capability_flags;
    decision->controller_state = state->controller_state;
    decision->policy_mode = state->policy_mode;
    decision->cpu_now_permille = state->cpu_now_permille;
    decision->queue_pressure_permille = state->queue_pressure_permille;
    decision->controller_generation = state->controller_generation;
    if (tel)
        tel8_inc(&tel->policy_lookup_count);

    if (!snapshot_policy_meta_v8(meta) ||
        meta->scheduler_epoch != state->scheduler_epoch ||
        !(meta->flags & ORCHESTRA_POLICY_META_V8_F_ACTIVE_VALID) ||
        (meta->capability_flags & ORCHESTRA_KERNEL_REQUIRED_CAPS) !=
            ORCHESTRA_KERNEL_REQUIRED_CAPS) {
        policy_default_v8(state, &decision->directive);
        decision->fallback_reason = BRIDGE_FALLBACK_POLICY_MISSING;
        decision->source = ORCHESTRA_DECISION_SOURCE_POLICY;
        decision->valid = 1;
        return 1;
    }

    /* The policy metadata and the bridge control record are a cross-map
     * publication.  If the second half of a commit failed, never execute the
     * newly selected bank under the old control generation/state-> */
    if (meta->policy_generation != state->policy_generation ||
        meta->policy_mode != state->policy_mode ||
        (!snapshot_control(policy_control) ||
         meta->controller_state != policy_control->controller_state)) {
        policy_default_v8(state, &decision->directive);
        decision->fallback_reason = BRIDGE_FALLBACK_POLICY_GENERATION;
        decision->source = ORCHESTRA_DECISION_SOURCE_POLICY;
        decision->valid = 1;
        return 1;
    }

    if (meta->entry_count != 0 && state->state_index >= meta->entry_count) {
        if (tel)
            tel8_inc(&tel->invalid_policy_index_count);
        policy_default_v8(state, &decision->directive);
        decision->fallback_reason = BRIDGE_FALLBACK_POLICY_MISSING;
        decision->source = ORCHESTRA_DECISION_SOURCE_POLICY;
        decision->valid = 1;
        return 1;
    }

#pragma unroll
    for (int attempt = 0; attempt < 2; attempt++) {
        __builtin_memset(verify_meta, 0, sizeof(*verify_meta));
        coherent = 0;
        have_entry = 0;
        invalid_entry = 0;
        if (!snapshot_control(policy_control) ||
            !snapshot_policy_meta_v8(meta) ||
            policy_control->scheduler_epoch != state->scheduler_epoch ||
            policy_control->policy_generation != state->policy_generation ||
            policy_control->policy_mode != state->policy_mode ||
            meta->scheduler_epoch != policy_control->scheduler_epoch ||
            meta->policy_generation != policy_control->policy_generation ||
            meta->policy_mode != policy_control->policy_mode ||
            meta->controller_state != policy_control->controller_state ||
            !(meta->flags & ORCHESTRA_POLICY_META_V8_F_ACTIVE_VALID))
            continue;
        key = meta->active_bank * ORCHESTRA_KERNEL_MAX_POLICY_STATES +
            state->state_index;
        entry = bpf_map_lookup_elem(&orch_entry_v8, &key);
        if (entry) {
            bpf_spin_lock(&entry->lock);
            decision->directive.flags = entry->flags;
            decision->directive.scheduler_epoch = state->scheduler_epoch;
            decision->directive.state_generation = state->state_generation;
            decision->directive.controller_generation =
                state->controller_generation;
            decision->directive.generation = entry->policy_generation ?
                entry->policy_generation : state->state_generation;
            decision->directive.action = entry->action;
            decision->directive.target_cpu = entry->target_cpu;
            decision->directive.slice_ns = entry->slice_ns;
            decision->directive.not_before_ns = entry->not_before_ns;
            decision->directive.throttle_period_ns = entry->throttle_period_ns;
            decision->directive.throttle_budget_ns = entry->throttle_budget_ns;
            decision->directive.controller_state = state->controller_state;
            decision->directive.policy_mode = state->policy_mode;
            decision->directive.policy_generation = meta->policy_generation;
            decision->action_capability_mask = entry->capability_mask ?
                entry->capability_mask : state->capability_flags;
            have_entry = entry->value_size != 0;
            if (entry->value_size != 0 &&
                (entry->magic != ORCHESTRA_ABI_MAGIC ||
                 entry->abi_version != ORCHESTRA_KERNEL_ABI_VERSION ||
                 entry->value_size != sizeof(*entry) ||
                 entry->policy_schema_version !=
                     ORCHESTRA_KERNEL_POLICY_SCHEMA_VERSION ||
                 !(entry->flags & ORCHESTRA_POLICY_V8_F_VALID) ||
                 (entry->flags & ~(ORCHESTRA_POLICY_V8_F_VALID |
                                   ORCHESTRA_POLICY_V8_F_TARGET_CPU |
                                   ORCHESTRA_POLICY_V8_F_DEFERRED |
                                   ORCHESTRA_POLICY_V8_F_THROTTLE_BUDGET)) != 0))
                invalid_entry = 1;
            if (entry->value_size != 0 && !invalid_entry &&
                entry->policy_generation == meta->policy_generation &&
                entry->state_index == state->state_index)
                coherent = 1;
            bpf_spin_unlock(&entry->lock);
        }
        if (snapshot_policy_meta_v8(verify_meta) &&
            snapshot_control(verify_control) &&
            policy_meta_equal_v8(meta, verify_meta) &&
            control_snapshot_equal(policy_control, verify_control))
            break;
        coherent = 0;
    }

    if (invalid_entry) {
        if (tel)
            tel8_inc(&tel->invalid_policy_index_count);
        policy_default_v8(state, &decision->directive);
        decision->fallback_reason = BRIDGE_FALLBACK_BAD_ABI;
    } else if (!coherent || !have_entry) {
        if (tel) {
            if (!coherent)
                tel8_inc(&tel->policy_generation_mismatch_count);
        }
        policy_default_v8(state, &decision->directive);
        decision->fallback_reason = coherent ? BRIDGE_FALLBACK_POLICY_MISSING :
            BRIDGE_FALLBACK_POLICY_GENERATION;
    } else if (decision->directive.action >= ORCHESTRA_ACTION_COUNT) {
        if (tel) {
            tel8_inc(&tel->invalid_policy_action_count);
            tel8_inc(&tel->policy_fallback_count);
        }
        policy_default_v8(state, &decision->directive);
        decision->fallback_reason = BRIDGE_FALLBACK_BAD_ACTION;
    } else {
        decision->fallback_reason = BRIDGE_FALLBACK_NONE;
        if (decision->directive.action == ORCHESTRA_ACTION_THROTTLE &&
            (decision->directive.throttle_period_ns == 0 ||
             decision->directive.throttle_budget_ns == 0)) {
            decision->directive.throttle_period_ns =
                ORCHESTRA_V8_DEFAULT_THROTTLE_PERIOD_NS;
            decision->directive.throttle_budget_ns =
                ORCHESTRA_V8_DEFAULT_THROTTLE_BUDGET_NS;
        }
    }
    decision->source = ORCHESTRA_DECISION_SOURCE_POLICY;
    decision->valid = 1;
    return 1;
}

static __always_inline void orchestra_controller_gate(
    struct decision_snapshot_v8 *decision)
{
    uint32_t scratch_key = 0;
    struct orchestra_decision_work *work =
        bpf_map_lookup_elem(&orch_dec_work, &scratch_key);
    if (!work) {
        decision->directive.action = ORCHESTRA_ACTION_RUN;
        decision->fallback_reason = BRIDGE_FALLBACK_MAP_ERROR;
        return;
    }
    struct orchestra_controller_view_v10 *view = &work->controller;
    struct orchestra_telemetry_v8 *tel = global_v8_tel();
    uint32_t original = decision->directive.action;
    int publisher_allows = action_allowed(original,
                                          decision->directive.controller_state);
    uint64_t now = bpf_ktime_get_ns();
    int changed = 0;

    decision->policy_selected_action = original;
    decision->directive.policy_selected_action = original;
    decision->directive.controller_generation = decision->controller_generation;
    if (orchestra_controller_read_view_v10(view)) {
        decision->controller_state = view->state;
        decision->controller_generation = view->generation;
        decision->directive.controller_generation = view->generation;
        decision->directive.controller_state = view->state;
        if (!publisher_allows || orchestra_controller_should_fallback_v10(
                view, original, decision->cpu_now_permille,
                decision->queue_pressure_permille)) {
            decision->directive.action = ORCHESTRA_ACTION_RUN;
            decision->directive.controller_override_action = original;
            decision->directive.slice_ns = ORCHESTRA_V8_DEFAULT_SLICE_NS;
            decision->directive.target_cpu = ORCHESTRA_CPU_ANY;
            decision->directive.not_before_ns = 0;
            decision->directive.throttle_period_ns = 0;
            decision->directive.throttle_budget_ns = 0;
            decision->fallback_reason = BRIDGE_FALLBACK_CONTROLLER_OVERRIDE;
            changed = 1;
        } else if (original == ORCHESTRA_ACTION_THROTTLE) {
            decision->directive.throttle_period_ns =
                orchestra_controller_clamp_duration(
                    view->throttle_duration_ns, BRIDGE_SLICE_MIN_NS,
                    BRIDGE_THROTTLE_MAX_NS);
            decision->directive.throttle_budget_ns =
                decision->directive.throttle_period_ns / 5u;
            if (decision->directive.throttle_budget_ns < BRIDGE_SLICE_MIN_NS)
                decision->directive.throttle_budget_ns = BRIDGE_SLICE_MIN_NS;
        } else if (original == ORCHESTRA_ACTION_SLEEP) {
            uint64_t limit = orchestra_controller_deadline_v10(now,
                orchestra_controller_clamp_duration(
                    view->sleep_defer_ns, BRIDGE_SLICE_MIN_NS,
                    BRIDGE_SLEEP_MAX_NS));
            /* Policy entries express relative deferral. A bridge deadline
             * is absolute. The controller can shorten it, never restart it.
             * Keep an elapsed deadline for the normal validation fallback. */
            if (decision->source != ORCHESTRA_DECISION_SOURCE_BRIDGE ||
                decision->directive.not_before_ns > limit)
                decision->directive.not_before_ns = limit;
        }
    } else if (original != ORCHESTRA_ACTION_RUN) {
        decision->directive.action = ORCHESTRA_ACTION_RUN;
        decision->directive.controller_override_action = original;
        decision->directive.slice_ns = ORCHESTRA_V8_DEFAULT_SLICE_NS;
        decision->directive.target_cpu = ORCHESTRA_CPU_ANY;
        decision->directive.not_before_ns = 0;
        decision->directive.throttle_period_ns = 0;
        decision->directive.throttle_budget_ns = 0;
        decision->fallback_reason = BRIDGE_FALLBACK_CONTROLLER_OVERRIDE;
        changed = 1;
    }
    decision->controller_adjusted_action = decision->directive.action;
    decision->directive.controller_adjusted_action = decision->directive.action;
    if (!changed && decision->directive.controller_override_action != 0)
        changed = 1;
    if (changed)
        orchestra_controller_note_override_v10();
    if (tel) {
        if (changed)
            tel8_inc(&tel->controller_override_count);
        if (decision->controller_state == ORCHESTRA_CTRL_ROLLBACK && changed)
            tel8_inc(&tel->controller_rollback_count);
        if (decision->controller_state == ORCHESTRA_CTRL_RECOVERY && changed)
            tel8_inc(&tel->controller_recovery_count);
    }
}

#endif
