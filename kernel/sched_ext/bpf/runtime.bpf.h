/* SPDX-License-Identifier: GPL-2.0 */
/* Signal observations and runtime state publication. */
#ifndef ORCHESTRA_RUNTIME_BPF_H
#define ORCHESTRA_RUNTIME_BPF_H

static __always_inline void publish_runtime_state_v8(
    const struct runtime_snapshot_v8 *state)
{
    struct orchestra_runtime_state_v8 *runtime;
    struct orchestra_telemetry_v8 *tel = global_v8_tel();
    uint32_t key = 0;
    uint64_t previous_signal_generation;
    uint32_t signal_flags;

    runtime = bpf_map_lookup_elem(&orch_runtime_v8, &key);
    if (!runtime) {
        if (tel)
            tel8_inc(&tel->telemetry_drop_count);
        return;
    }
    bpf_spin_lock(&runtime->lock);
    previous_signal_generation = runtime->signal_generation;
    signal_flags = ORCHESTRA_RUNTIME_V8_F_SIGNAL_VALID |
                   ORCHESTRA_RUNTIME_V8_F_PREDICTION_VALID |
                   ORCHESTRA_RUNTIME_V8_F_PREDICTION_FALLBACK;
    runtime->magic = ORCHESTRA_ABI_MAGIC;
    runtime->abi_version = ORCHESTRA_KERNEL_ABI_VERSION;
    runtime->value_size = sizeof(*runtime);
    runtime->state_schema_version = ORCHESTRA_KERNEL_STATE_SCHEMA_VERSION;
    /* A stale reader result must not overwrite a newer accepted signal that
     * another scheduling callback already published.  Equal generations are
     * allowed because the same frame may be consumed by multiple tasks. */
    if (state->signal_generation < previous_signal_generation)
        runtime->flags = (runtime->flags & signal_flags) |
                         (state->flags & ~signal_flags);
    else
        runtime->flags = state->flags;
    if (state->signal_generation >= previous_signal_generation) {
        runtime->cpu_now_permille = state->cpu_now_permille;
        runtime->cpu_pred_permille = state->cpu_pred_permille;
        runtime->queue_pressure_permille = state->queue_pressure_permille;
        runtime->memory_pressure_permille = state->memory_pressure_permille;
        runtime->thermal_permille = state->thermal_permille;
        runtime->prediction_confidence_permille =
            state->prediction_confidence_permille;
        runtime->observed_cpu_permille = state->observed_cpu_permille;
        runtime->predicted_cpu_permille = state->predicted_cpu_permille;
        runtime->prediction_fallback_reason = state->prediction_fallback_reason;
    }
    runtime->scheduler_epoch = state->scheduler_epoch;
    runtime->state_generation = state->state_generation;
    if (state->signal_generation >= previous_signal_generation) {
        runtime->signal_generation = state->signal_generation;
        runtime->prediction_generation = state->prediction_generation;
        runtime->prediction_published_ns = state->prediction_published_ns;
        runtime->prediction_expires_ns = state->prediction_expires_ns;
        runtime->prediction_model_version = state->prediction_model_version;
    }
    runtime->state_index = state->state_index;
    runtime->s1_permille = state->s1_permille;
    runtime->s2_permille = state->s2_permille;
    runtime->s3_permille = state->s3_permille;
    runtime->s4_permille = state->s4_permille;
    runtime->q_permille = state->q_permille;
    runtime->coordination_generation = state->coordination_generation;
    runtime->deficit_class = state->deficit_class;
    runtime->controller_state = state->controller_state;
    runtime->controller_schema_version =
        ORCHESTRA_KERNEL_CONTROLLER_SCHEMA_VERSION;
    runtime->controller_generation = state->controller_generation;
    runtime->policy_mode = state->policy_mode;
    runtime->policy_schema_version = ORCHESTRA_KERNEL_POLICY_SCHEMA_VERSION;
    runtime->policy_generation = state->policy_generation;
    runtime->published_ns = state->published_ns;
    runtime->expires_ns = state->expires_ns;
    bpf_spin_unlock(&runtime->lock);
}

static ORCHESTRA_NOINLINE void publish_runtime_state_v10(
    const struct runtime_snapshot_v8 *state)
{
    struct orchestra_runtime_state_v10 *runtime;
    struct orchestra_coordination_metrics_v10 metrics = {};
    struct orchestra_controller_view_v10 controller = {};
    uint32_t key = 0;
    uint64_t now = bpf_ktime_get_ns();

    runtime = bpf_map_lookup_elem(&orch_runtime10, &key);
    if (!runtime)
        return;
    (void)orchestra_coord_read_global_summary(now, &metrics);
    (void)orchestra_controller_read_view_v10(&controller);
    bpf_spin_lock(&runtime->lock);
    runtime->magic = ORCHESTRA_ABI_MAGIC;
    runtime->abi_version = ORCHESTRA_CONTROL_ABI_VERSION;
    runtime->value_size = sizeof(*runtime);
    runtime->schema_version = ORCHESTRA_RUNTIME_SCHEMA_VERSION;
    runtime->flags = state->flags;
    runtime->scope = metrics.scope;
    runtime->domain_id = metrics.domain_id;
    runtime->scheduler_epoch = state->scheduler_epoch;
    runtime->window_generation = metrics.window_generation;
    runtime->window_start_ns = metrics.window_start_ns;
    runtime->window_end_ns = metrics.window_end_ns;
    runtime->eligible_observations = metrics.eligible_observations;
    runtime->executed_observations = metrics.executed_observations;
    runtime->s1_permille = metrics.s1_permille;
    runtime->s2_permille = metrics.s2_permille;
    runtime->s3_permille = metrics.s3_permille;
    runtime->s4_permille = metrics.s4_permille;
    runtime->q_permille = metrics.q_permille;
    runtime->deficit_class = metrics.deficit_class;
    runtime->primary_deficit = metrics.primary_deficit;
    runtime->secondary_deficit = metrics.secondary_deficit;
    runtime->deficit_severity = metrics.deficit_severity;
    runtime->deficit_persistence = metrics.deficit_persistence;
    runtime->controller_state = controller.state;
    runtime->controller_flags = controller.flags;
    runtime->controller_generation = controller.generation;
    runtime->policy_generation = state->policy_generation;
    runtime->signal_generation = state->signal_generation;
    runtime->prediction_generation = state->prediction_generation;
    runtime->published_ns = now;
    bpf_spin_unlock(&runtime->lock);
}

static ORCHESTRA_NOINLINE int orchestra_read_runtime_state(
    struct task_struct *p, struct runtime_snapshot_v8 *out)
{
    uint32_t scratch_key = 0;
    struct orchestra_decision_work *work =
        bpf_map_lookup_elem(&orch_dec_work, &scratch_key);
    if (!work)
        return 0;
    struct control_snapshot *ctl = &work->read_control;
    struct orchestra_controller_view_v10 *controller = &work->controller;
    struct orchestra_coordination_metrics_v10 *coordination = &work->coordination;
    struct signal_snapshot *signal = &work->read_signal;

    uint32_t signal_reason = BRIDGE_FALLBACK_SIGNAL_STALE;
    uint64_t now = bpf_ktime_get_ns();
#if ORCHESTRA_FAIR
    int32_t queued = scx_bpf_dsq_nr_queued(ORCH_FAIR_DSQ);
#else
    int32_t queued = scx_bpf_dsq_nr_queued(SCX_DSQ_GLOBAL);
#endif
    int signal_present;
    int controller_present;
    int native_summary;
    int accepted_signal = 0;

    __builtin_memset(signal, 0, sizeof(*signal));
    __builtin_memset(out, 0, sizeof(*out));
    if (!snapshot_control(ctl))
        return 0;

    out->scheduler_epoch = ctl->scheduler_epoch;
    out->state_generation = ctl->last_generation;
    out->controller_state = ctl->controller_state;
    out->controller_generation = ctl->last_generation;
    out->policy_mode = ctl->policy_mode;
    out->capability_flags = ctl->capabilities;
    out->policy_generation = ctl->policy_generation;
    out->published_ns = now;
    out->expires_ns = 0;

    controller_present = orchestra_controller_read_view_v10(controller);
    if (controller_present) {
        out->controller_state = controller->state;
        out->controller_generation = controller->generation;
    }

    signal_present = snapshot_signal(signal);
    if (signal_present && signal_is_valid(signal, ctl, now,
                                          &signal_reason)) {
        if (signal->sequence < runtime_signal_generation(ctl->scheduler_epoch)) {
            signal_reason = BRIDGE_FALLBACK_SIGNAL_REPLAY;
        } else if (controller_present && signal->prediction_used &&
            signal->confidence_permille <
                controller->prediction_confidence_threshold) {
            signal_reason = BRIDGE_FALLBACK_SIGNAL_INVALID;
        } else {
            uint64_t until = signal->expires_ns;
            if (controller_present && signal->prediction_used)
                until = orchestra_forecast_until_v10(signal->published_ns,
                    signal->expires_ns, controller->prediction_horizon_ns);
            if (now >= until)
                signal_reason = BRIDGE_FALLBACK_SIGNAL_STALE;
            else {
                out->prediction_expires_ns = until;
                accepted_signal = 1;
            }
        }
    }
    orchestra_coord_record_signal(
        accepted_signal, signal_present && !accepted_signal &&
            signal_reason == BRIDGE_FALLBACK_SIGNAL_STALE,
        signal->confidence_permille, signal->cpu_now_permille,
        signal->cpu_pred_permille, signal->prediction_used,
        signal->published_ns, signal->expires_ns, signal->sequence);
    if (accepted_signal) {
        out->flags |= ORCHESTRA_RUNTIME_V8_F_SIGNAL_VALID;
        out->cpu_now_permille = signal->cpu_now_permille;
        out->cpu_pred_permille = signal->cpu_pred_permille;
        out->queue_pressure_permille = signal->decision_cpu_permille;
        out->memory_pressure_permille = signal->memory_pressure_permille;
        out->thermal_permille = signal->thermal_permille;
        out->prediction_confidence_permille = signal->confidence_permille;
        out->observed_cpu_permille = signal->cpu_now_permille;
        out->predicted_cpu_permille = signal->cpu_pred_permille;
        out->signal_generation = signal->sequence;
        out->prediction_generation = signal->prediction_used ?
            signal->sequence : 0;
        out->prediction_published_ns = signal->published_ns;
        out->prediction_model_version = signal->source_id;
        out->flags |= ORCHESTRA_RUNTIME_V8_F_CONTROLLER_VALID;
        if (signal->prediction_used) {
            out->flags |= ORCHESTRA_RUNTIME_V8_F_PREDICTION_VALID;
        } else {
            out->flags |= ORCHESTRA_RUNTIME_V8_F_PREDICTION_FALLBACK;
            out->prediction_fallback_reason = BRIDGE_FALLBACK_SIGNAL_INVALID;
            if (global_v8_tel())
                tel8_inc(&global_v8_tel()->prediction_fallback_count);
        }
        out->published_ns = signal->published_ns;
        out->expires_ns = signal->expires_ns;
    } else {
        /* Observed values are the fail-safe input when prediction/signal data
         * is absent or stale; the policy engine never waits for bridge input. */
        out->flags |= ORCHESTRA_RUNTIME_V8_F_PREDICTION_FALLBACK;
        out->prediction_fallback_reason = signal_reason;
        out->prediction_confidence_permille = 0;
        if (global_v8_tel()) {
            tel8_inc(&global_v8_tel()->prediction_fallback_count);
            tel8_inc(&global_v8_tel()->signal_fallback_count);
        }
    }
    native_summary = orchestra_coord_read_global_summary(now, coordination);
    if (native_summary) {
        out->s1_permille = coordination->s1_permille;
        out->s2_permille = coordination->s2_permille;
        out->s3_permille = coordination->s3_permille;
        out->s4_permille = coordination->s4_permille;
        out->q_permille = coordination->q_permille;
        out->deficit_class = coordination->deficit_class;
        out->coordination_generation = coordination->window_generation;
        out->flags |= ORCHESTRA_RUNTIME_V8_F_COORDINATION_VALID;
    } else if (accepted_signal) {
        /* Before the first completed native window, retain the signal as a
         * diagnostic fallback but do not present it as a computed Q. */
        out->coordination_generation = 0;
    }
    if (queued > 0)
        out->queue_pressure_permille = queued >= 1000 ? 1000u :
            (uint32_t)queued;
    if (p) {
        /* A task-local scheduler sample remains available even without a
         * userspace signal->  The kernel API exposes CPU identity reliably;
         * queue pressure remains the bounded signal-derived value above. */
        (void)p;
    }
    return 1;
}

static __always_inline void orchestra_build_state(
    struct runtime_snapshot_v8 *out)
{
    uint32_t cpu_bucket = out->cpu_now_permille / 250u;
    uint32_t memory_bucket = out->memory_pressure_permille / 250u;
    uint32_t thermal_bucket = out->thermal_permille / 250u;
    uint32_t confidence_bit = out->prediction_confidence_permille >= 500u;
    /* Seven bits encode CPU/memory/thermal/confidence; one bit preserves the
     * normal-vs-protected controller partition.  Exact controller semantics
     * remain in the gate, while the lookup index is <=255. */
    uint32_t controller_bucket = out->controller_state == ORCHESTRA_CTRL_NORMAL ?
        0u : 1u;

    if (cpu_bucket > 3u)
        cpu_bucket = 3u;
    if (memory_bucket > 3u)
        memory_bucket = 3u;
    if (thermal_bucket > 3u)
        thermal_bucket = 3u;
    out->state_index = cpu_bucket | (memory_bucket << 2) |
        (thermal_bucket << 4) | (confidence_bit << 6) |
        (controller_bucket << 7);
    /* v10 publishes the diagnosed class from the finalized coordination
     * window.  A zero value before the first completed window means that no
     * deficit has yet been diagnosed; it is not a Q bucket. */
    out->flags |= ORCHESTRA_RUNTIME_V8_F_CONTROLLER_VALID;
}

static ORCHESTRA_NOINLINE void orchestra_publish_observation(
    struct task_struct *p)
{
    struct orchestra_task_identity id = task_identity(p);
    struct runtime_snapshot_v8 *state;
    uint32_t key = 0;

    if (!bpf_map_lookup_elem(&orch_directives, &id))
        return;
    state = bpf_map_lookup_elem(&orch_runtime_scratch, &key);
    if (!state || !orchestra_read_runtime_state(p, state))
        return;
    orchestra_build_state(state);
    publish_runtime_state_v8(state);
    publish_runtime_state_v10(state);
}

static ORCHESTRA_NOINLINE void orchestra_flush_observation(void)
{
    struct runtime_snapshot_v8 *state;
    uint32_t key = 0;

    state = bpf_map_lookup_elem(&orch_runtime_scratch, &key);
    if (!state)
        return;
    orchestra_build_state(state);
    publish_runtime_state_v8(state);
    publish_runtime_state_v10(state);
}

#endif
