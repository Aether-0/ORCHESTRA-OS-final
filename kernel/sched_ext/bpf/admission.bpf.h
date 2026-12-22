/* SPDX-License-Identifier: GPL-2.0 */
/* Task lookup, coherent snapshots, identity and action admission. */
#ifndef ORCHESTRA_ADMISSION_BPF_H
#define ORCHESTRA_ADMISSION_BPF_H

static __always_inline struct orchestra_telemetry_v8 *global_v8_tel(void)
{
    uint32_t key = 0;

    return bpf_map_lookup_elem(&orch_tel_v8, &key);
}

static __always_inline void tel8_inc(uint64_t *counter)
{
    if (counter)
        __sync_fetch_and_add(counter, 1);
}

static __always_inline void tel8_action_inc(uint64_t counters[ORCHESTRA_ACTION_COUNT],
                                             uint32_t action)
{
    if (action < ORCHESTRA_ACTION_COUNT)
        tel8_inc(&counters[action]);
}

static ORCHESTRA_NOINLINE struct orchestra_task_hot_v8 *get_task_hot_v8(
    const struct orchestra_task_identity *id, int create)
{
    struct orchestra_task_hot_v8 zero = {
        .magic = ORCHESTRA_ABI_MAGIC,
        .abi_version = ORCHESTRA_KERNEL_ABI_VERSION,
        .value_size = sizeof(struct orchestra_task_hot_v8),
        .task_schema_version = ORCHESTRA_KERNEL_TASK_SCHEMA_VERSION,
        .tgid = id->tgid,
        .tid = id->tid,
        .start_boottime_ns = id->start_boottime_ns,
        .target_cpu = ORCHESTRA_CPU_ANY,
        .current_action = ORCHESTRA_ACTION_RUN,
        .previous_action = ORCHESTRA_ACTION_RUN,
        .controller_override_action = ORCHESTRA_ACTION_RUN,
    };
    struct orchestra_task_hot_v8 *hot;

    hot = bpf_map_lookup_elem(&orch_task_v8, id);
    if (!hot && create) {
        if (bpf_map_update_elem(&orch_task_v8, id, &zero, BPF_NOEXIST) != 0)
            return NULL;
        hot = bpf_map_lookup_elem(&orch_task_v8, id);
        if (hot) {
            struct orchestra_telemetry_v8 *tel = global_v8_tel();
            if (tel)
                tel8_inc(&tel->task_state_create_count);
        }
    }
    return hot;
}

static ORCHESTRA_NOINLINE struct orchestra_task_diag_v8 *get_task_diag_v8(
    const struct orchestra_task_identity *id, int create)
{
    struct orchestra_task_diag_v8 zero = {
        .magic = ORCHESTRA_ABI_MAGIC,
        .abi_version = ORCHESTRA_KERNEL_ABI_VERSION,
        .value_size = sizeof(struct orchestra_task_diag_v8),
        .task_schema_version = ORCHESTRA_KERNEL_TASK_SCHEMA_VERSION,
    };
    struct orchestra_task_diag_v8 *diag;

    diag = bpf_map_lookup_elem(&orch_diag_v8, id);
    if (!diag && create) {
        if (bpf_map_update_elem(&orch_diag_v8, id, &zero, BPF_NOEXIST) != 0)
            return NULL;
        diag = bpf_map_lookup_elem(&orch_diag_v8, id);
    }
    return diag;
}

static ORCHESTRA_NOINLINE struct orchestra_task_coord_v10 *
get_task_coord_v10(const struct orchestra_task_identity *id, int create)
{
    struct orchestra_task_coord_v10 zero = {
        .magic = ORCHESTRA_ABI_MAGIC,
        .abi_version = ORCHESTRA_CONTROL_ABI_VERSION,
        .value_size = sizeof(struct orchestra_task_coord_v10),
        .schema_version = ORCHESTRA_COORD_SCHEMA_VERSION,
        .tgid = id->tgid,
        .tid = id->tid,
        .start_boottime_ns = id->start_boottime_ns,
        .policy_selected_action = ORCHESTRA_ACTION_RUN,
        .controller_adjusted_action = ORCHESTRA_ACTION_RUN,
        .capability_adjusted_action = ORCHESTRA_ACTION_RUN,
        .actual_executed_action = ORCHESTRA_ACTION_RUN,
        .previous_action = ORCHESTRA_ACTION_RUN,
        .current_action = ORCHESTRA_ACTION_RUN,
    };
    struct orchestra_task_coord_v10 *state;

    state = bpf_map_lookup_elem(&orch_task_coord, id);
    if (!state && create) {
        if (bpf_map_update_elem(&orch_task_coord, id, &zero,
                                BPF_NOEXIST) != 0)
            return NULL;
        state = bpf_map_lookup_elem(&orch_task_coord, id);
    }
    return state;
}

static __always_inline int cpu_is_online(uint32_t cpu);
static __always_inline int cpu_allowed_online(struct task_struct *p,
                                               uint32_t cpu);
static __always_inline uint64_t clamp_slice(uint64_t requested);

static __always_inline struct bridge_telemetry *global_tel(void)
{
    uint32_t key = 0;

    return bpf_map_lookup_elem(&orch_telemetry, &key);
}

static __always_inline int snapshot_signal(struct signal_snapshot *out)
{
    struct bridge_signal_frame *frame;
    uint32_t key = 0;

    frame = bpf_map_lookup_elem(&orch_signal, &key);
    if (!frame)
        return 0;
    bpf_spin_lock(&frame->lock);
    out->magic = frame->magic;
    out->abi_version = frame->abi_version;
    out->value_size = frame->value_size;
    out->flags = frame->flags;
    out->tier = frame->tier;
    out->source_id = frame->source_id;
    out->scheduler_epoch = frame->scheduler_epoch;
    out->sequence = frame->sequence;
    out->published_ns = frame->published_ns;
    out->expires_ns = frame->expires_ns;
    out->key_epoch = frame->key_epoch;
    out->directive = frame->directive;
    out->state_schema_version = frame->state_schema_version;
    out->prediction_used = frame->prediction_used;
    out->confidence_permille = frame->confidence_permille;
    out->cpu_now_permille = frame->cpu_now_permille;
    out->cpu_pred_permille = frame->cpu_pred_permille;
    out->decision_cpu_permille = frame->decision_cpu_permille;
    out->memory_pressure_permille = frame->memory_pressure_permille;
    out->thermal_permille = frame->thermal_permille;
    out->s1_permille = frame->s1_permille;
    out->s2_permille = frame->s2_permille;
    out->s3_permille = frame->s3_permille;
    out->s4_permille = frame->s4_permille;
    out->q_permille = frame->q_permille;
    out->controller_state = frame->controller_state;
    out->policy_mode = frame->policy_mode;
    out->policy_generation = frame->policy_generation;
    bpf_spin_unlock(&frame->lock);
    return 1;
}

static __always_inline int signal_is_valid(
    const struct signal_snapshot *signal,
    const struct control_snapshot *ctl, uint64_t now, uint32_t *reason)
{
    if (signal->published_ns == 0 || signal->published_ns > now ||
        signal->expires_ns <= now ||
        now - signal->published_ns > BRIDGE_SIGNAL_MAX_AGE_NS) {
        *reason = BRIDGE_FALLBACK_SIGNAL_STALE;
        return 0;
    }
    if (signal->magic != ORCHESTRA_ABI_MAGIC ||
        signal->abi_version != ORCHESTRA_ABI_VERSION ||
        signal->value_size != sizeof(struct bridge_signal_frame) ||
        (signal->flags & ~(BRIDGE_SIGNAL_F_PREDICTION_VALID |
                           BRIDGE_SIGNAL_F_METRICS_VALID |
                           BRIDGE_SIGNAL_F_CONTROLLER_VALID)) != 0 ||
        (signal->flags & (BRIDGE_SIGNAL_F_METRICS_VALID |
                          BRIDGE_SIGNAL_F_CONTROLLER_VALID)) !=
            (BRIDGE_SIGNAL_F_METRICS_VALID |
             BRIDGE_SIGNAL_F_CONTROLLER_VALID) ||
        (signal->prediction_used &&
         !(signal->flags & BRIDGE_SIGNAL_F_PREDICTION_VALID)) ||
        signal->scheduler_epoch != ctl->scheduler_epoch ||
        signal->sequence == 0 || signal->expires_ns <= signal->published_ns ||
        signal->expires_ns - signal->published_ns > BRIDGE_SIGNAL_MAX_AGE_NS ||
        signal->expires_ns - now > BRIDGE_SIGNAL_MAX_AGE_NS) {
        *reason = BRIDGE_FALLBACK_SIGNAL_INVALID;
        return 0;
    }
    if (signal->confidence_permille > BRIDGE_SIGNAL_SCALE ||
        signal->cpu_now_permille > BRIDGE_SIGNAL_SCALE ||
        signal->cpu_pred_permille > BRIDGE_SIGNAL_SCALE ||
        signal->decision_cpu_permille > BRIDGE_SIGNAL_SCALE ||
        signal->memory_pressure_permille > BRIDGE_SIGNAL_SCALE ||
        signal->thermal_permille > BRIDGE_SIGNAL_SCALE ||
        signal->s1_permille > BRIDGE_SIGNAL_SCALE ||
        signal->s2_permille > BRIDGE_SIGNAL_SCALE ||
        signal->s3_permille > BRIDGE_SIGNAL_SCALE ||
        signal->s4_permille > BRIDGE_SIGNAL_SCALE ||
        signal->q_permille > BRIDGE_SIGNAL_SCALE ||
        signal->directive >= ORCHESTRA_ACTION_COUNT ||
        signal->prediction_used > 1 ||
        signal->state_schema_version == 0 ||
        signal->controller_state >= ORCHESTRA_CTRL_COUNT ||
        signal->policy_mode >= ORCHESTRA_POLICY_COUNT ||
        signal->controller_state != ctl->controller_state ||
        signal->policy_mode != ctl->policy_mode ||
        signal->policy_generation != ctl->policy_generation) {
        *reason = BRIDGE_FALLBACK_SIGNAL_INVALID;
        return 0;
    }
    return 1;
}

static __always_inline uint64_t runtime_signal_generation(uint64_t epoch)
{
    struct orchestra_runtime_state_v8 *runtime;
    uint32_t key = 0;
    uint64_t generation = 0;

    runtime = bpf_map_lookup_elem(&orch_runtime_v8, &key);
    if (!runtime)
        return 0;
    bpf_spin_lock(&runtime->lock);
    if (runtime->magic == ORCHESTRA_ABI_MAGIC &&
        runtime->abi_version == ORCHESTRA_KERNEL_ABI_VERSION &&
        runtime->value_size == sizeof(*runtime) &&
        runtime->scheduler_epoch == epoch)
        generation = runtime->signal_generation;
    bpf_spin_unlock(&runtime->lock);
    return generation;
}

static __always_inline void tel_inc(uint64_t *counter)
{
    if (counter)
        __sync_fetch_and_add(counter, 1);
}

static __always_inline struct orchestra_task_identity task_identity(
    const struct task_struct *p)
{
    struct orchestra_task_identity id = {
        .tgid = p->tgid,
        .tid = p->pid,
        .start_boottime_ns = p->start_boottime,
    };

    return id;
}

static __always_inline int identity_equal(
    const struct orchestra_task_identity *a,
    const struct orchestra_task_identity *b)
{
    return a->tgid == b->tgid && a->tid == b->tid &&
           a->start_boottime_ns == b->start_boottime_ns;
}

static __always_inline int snapshot_control(struct control_snapshot *out)
{
    struct bridge_control *ctl;
    uint32_t key = 0;

    ctl = bpf_map_lookup_elem(&orch_control, &key);
    if (!ctl)
        return 0;

    bpf_spin_lock(&ctl->lock);
    if (ctl->magic == ORCHESTRA_ABI_MAGIC &&
        ctl->abi_version == ORCHESTRA_ABI_VERSION &&
        ctl->value_size == sizeof(*ctl) &&
        ctl->scx_api_version == ORCHESTRA_SCX_API_VERSION &&
        (ctl->capability_flags & BRIDGE_REQUIRED_CAPS) == BRIDGE_REQUIRED_CAPS &&
        ctl->controller_state < ORCHESTRA_CTRL_COUNT &&
        ctl->policy_mode < ORCHESTRA_POLICY_COUNT &&
        ctl->publication_status == BRIDGE_PUB_OK &&
        ctl->scheduler_epoch != 0) {
        out->scheduler_epoch = ctl->scheduler_epoch;
        out->last_generation = ctl->last_generation;
        out->heartbeat_ns = ctl->publisher_heartbeat_ns;
        out->lease_ns = ctl->publisher_lease_ns;
        out->policy_generation = ctl->policy_generation;
        out->controller_state = ctl->controller_state;
        out->policy_mode = ctl->policy_mode;
        out->capabilities = ctl->capability_flags;
        out->publication_status = ctl->publication_status;
        out->valid = 1;
    }
    bpf_spin_unlock(&ctl->lock);
    return out->valid;
}

static __always_inline int control_snapshot_equal(
    const struct control_snapshot *a, const struct control_snapshot *b)
{
    return a->valid && b->valid &&
           a->scheduler_epoch == b->scheduler_epoch &&
           a->last_generation == b->last_generation &&
           a->heartbeat_ns == b->heartbeat_ns &&
           a->lease_ns == b->lease_ns &&
           a->policy_generation == b->policy_generation &&
           a->controller_state == b->controller_state &&
           a->policy_mode == b->policy_mode &&
           a->capabilities == b->capabilities &&
           a->publication_status == b->publication_status;
}

static __always_inline int action_allowed(uint32_t action, uint32_t state)
{
    switch (state) {
    case ORCHESTRA_CTRL_NORMAL:
        return 1;
    case ORCHESTRA_CTRL_DEGRADED:
        return action == ORCHESTRA_ACTION_RUN ||
               action == ORCHESTRA_ACTION_YIELD ||
               action == ORCHESTRA_ACTION_THROTTLE;
    case ORCHESTRA_CTRL_SATURATED:
        return action == ORCHESTRA_ACTION_RUN ||
               action == ORCHESTRA_ACTION_THROTTLE;
    case ORCHESTRA_CTRL_RECOVERY:
        return action == ORCHESTRA_ACTION_RUN ||
               action == ORCHESTRA_ACTION_YIELD;
    case ORCHESTRA_CTRL_ROLLBACK:
    case ORCHESTRA_CTRL_DISABLED:
        return action == ORCHESTRA_ACTION_RUN;
    default:
        return action == ORCHESTRA_ACTION_RUN;
    }
}

#endif
