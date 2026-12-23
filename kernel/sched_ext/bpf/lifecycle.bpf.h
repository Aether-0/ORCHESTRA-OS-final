/* SPDX-License-Identifier: GPL-2.0 */
/* Initialize maps and track exact task lifetimes. */
#ifndef ORCHESTRA_LIFECYCLE_BPF_H
#define ORCHESTRA_LIFECYCLE_BPF_H

s32 BPF_STRUCT_OPS_SLEEPABLE(orchestra_sched_init)
{
    struct bridge_control *ctl;
    struct bridge_signal_frame *signal;
    struct orchestra_runtime_state_v8 *runtime;
    struct orchestra_runtime_state_v10 *runtime10;
    struct orchestra_policy_meta_v8 *meta;
    struct orchestra_telemetry_v8 *kernel_tel;
    struct bridge_telemetry *tel = global_tel();
    uint32_t key = 0;
    uint64_t epoch = bpf_ktime_get_ns();
    int ret;

    if (tel)
        tel_inc(&tel->load_count);
    if (!epoch)
        epoch = 1;

    ctl = bpf_map_lookup_elem(&orch_control, &key);
    if (!ctl)
        return -ESRCH;
    bpf_spin_lock(&ctl->lock);
    ctl->magic = ORCHESTRA_ABI_MAGIC;
    ctl->abi_version = ORCHESTRA_ABI_VERSION;
    ctl->value_size = sizeof(*ctl);
#if ORCHESTRA_FAIR == 1
    /* The control plane must reject a directive stream on the fair-only
     * comparison build. Only eligible RUN service is provided here. */
    ctl->capability_flags = BRIDGE_CAP_RUN | BRIDGE_CAP_STRONG_IDENTITY;
#else
    ctl->capability_flags = ORCHESTRA_KERNEL_V10_REQUIRED_CAPS |
                            BRIDGE_LEGACY_REQUIRED_CAPS;
#endif
    ctl->scheduler_epoch = epoch;
    ctl->last_generation = 0;
    ctl->publisher_heartbeat_ns = 0;
    ctl->publisher_lease_ns = 0;
    ctl->policy_generation = 0;
    ctl->controller_state = ORCHESTRA_CTRL_NORMAL;
    ctl->policy_mode = ORCHESTRA_POLICY_EVALUATE;
    ctl->publication_status = BRIDGE_PUB_OK;
    ctl->scx_api_version = ORCHESTRA_SCX_API_VERSION;
    bpf_spin_unlock(&ctl->lock);

    signal = bpf_map_lookup_elem(&orch_signal, &key);
    if (!signal)
        return -ESRCH;
    bpf_spin_lock(&signal->lock);
    signal->magic = ORCHESTRA_ABI_MAGIC;
    signal->abi_version = ORCHESTRA_ABI_VERSION;
    signal->value_size = sizeof(*signal);
    signal->flags = 0;
    signal->tier = 0;
    signal->source_id = 0;
    signal->scheduler_epoch = epoch;
    signal->sequence = 0;
    signal->published_ns = 0;
    signal->expires_ns = 0;
    signal->key_epoch = 0;
    signal->directive = ORCHESTRA_ACTION_RUN;
    signal->state_schema_version = 0;
    signal->prediction_used = 0;
    signal->confidence_permille = 0;
    signal->cpu_now_permille = 0;
    signal->cpu_pred_permille = 0;
    signal->decision_cpu_permille = 0;
    signal->memory_pressure_permille = 0;
    signal->thermal_permille = 0;
    signal->s1_permille = 0;
    signal->s2_permille = 0;
    signal->s3_permille = 0;
    signal->s4_permille = 0;
    signal->q_permille = 0;
    signal->controller_state = ORCHESTRA_CTRL_NORMAL;
    signal->policy_mode = ORCHESTRA_POLICY_EVALUATE;
    signal->policy_generation = 0;
    signal->reserved = 0;
    bpf_spin_unlock(&signal->lock);

    runtime = bpf_map_lookup_elem(&orch_runtime_v8, &key);
    if (!runtime)
        return -ESRCH;
    bpf_spin_lock(&runtime->lock);
    runtime->magic = ORCHESTRA_ABI_MAGIC;
    runtime->abi_version = ORCHESTRA_KERNEL_ABI_VERSION;
    runtime->value_size = sizeof(*runtime);
    runtime->state_schema_version = ORCHESTRA_KERNEL_STATE_SCHEMA_VERSION;
    runtime->flags = ORCHESTRA_RUNTIME_V8_F_CONTROLLER_VALID |
                     ORCHESTRA_RUNTIME_V8_F_POLICY_VALID;
    runtime->scheduler_epoch = epoch;
    runtime->state_generation = 0;
    runtime->signal_generation = 0;
    runtime->prediction_generation = 0;
    runtime->prediction_fallback_reason = BRIDGE_FALLBACK_SIGNAL_STALE;
    runtime->controller_state = ORCHESTRA_CTRL_NORMAL;
    runtime->controller_schema_version =
        ORCHESTRA_KERNEL_CONTROLLER_SCHEMA_VERSION;
    runtime->controller_generation = 0;
    runtime->policy_mode = ORCHESTRA_POLICY_EVALUATE;
    runtime->policy_schema_version = ORCHESTRA_KERNEL_POLICY_SCHEMA_VERSION;
    runtime->policy_generation = 0;
    runtime->published_ns = epoch;
    runtime->expires_ns = 0;
    bpf_spin_unlock(&runtime->lock);

    meta = bpf_map_lookup_elem(&orch_meta_v8, &key);
    if (!meta)
        return -ESRCH;
    bpf_spin_lock(&meta->lock);
    meta->magic = ORCHESTRA_ABI_MAGIC;
    meta->abi_version = ORCHESTRA_KERNEL_ABI_VERSION;
    meta->value_size = sizeof(*meta);
    meta->policy_schema_version = ORCHESTRA_KERNEL_POLICY_SCHEMA_VERSION;
    meta->active_bank = 0;
    meta->entry_count = ORCHESTRA_KERNEL_MAX_POLICY_STATES;
    meta->policy_mode = ORCHESTRA_POLICY_EVALUATE;
    meta->controller_state = ORCHESTRA_CTRL_NORMAL;
    meta->controller_schema_version =
        ORCHESTRA_KERNEL_CONTROLLER_SCHEMA_VERSION;
    meta->flags = ORCHESTRA_POLICY_META_V8_F_ACTIVE_VALID |
                  ORCHESTRA_POLICY_META_V8_F_EVALUATE;
    meta->scheduler_epoch = epoch;
    meta->policy_generation = 0;
    meta->previous_generation = 0;
    meta->published_ns = epoch;
#if ORCHESTRA_FAIR == 1
    meta->flags = 0;
    meta->capability_flags = 0;
#else
    meta->capability_flags = ORCHESTRA_KERNEL_V10_REQUIRED_CAPS;
#endif
    bpf_spin_unlock(&meta->lock);

    kernel_tel = global_v8_tel();
    if (!kernel_tel)
        return -ESRCH;
    bpf_spin_lock(&kernel_tel->lock);
    kernel_tel->magic = ORCHESTRA_ABI_MAGIC;
    kernel_tel->abi_version = ORCHESTRA_KERNEL_ABI_VERSION;
    kernel_tel->value_size = sizeof(*kernel_tel);
    kernel_tel->telemetry_schema_version =
        ORCHESTRA_KERNEL_TELEMETRY_SCHEMA_VERSION;
    bpf_spin_unlock(&kernel_tel->lock);

    runtime10 = bpf_map_lookup_elem(&orch_runtime10, &key);
    if (!runtime10)
        return -ESRCH;
    bpf_spin_lock(&runtime10->lock);
    runtime10->magic = ORCHESTRA_ABI_MAGIC;
    runtime10->abi_version = ORCHESTRA_CONTROL_ABI_VERSION;
    runtime10->value_size = sizeof(*runtime10);
    runtime10->schema_version = ORCHESTRA_RUNTIME_SCHEMA_VERSION;
    runtime10->flags = ORCHESTRA_CONTROLLER_F_VALID;
    runtime10->scope = ORCHESTRA_COORD_SCOPE_GLOBAL;
    runtime10->domain_id = ORCHESTRA_COORD_GLOBAL_DOMAIN_SLOT;
    runtime10->scheduler_epoch = epoch;
    runtime10->controller_state = ORCHESTRA_CTRL_NORMAL;
    runtime10->controller_flags = ORCHESTRA_CONTROLLER_F_VALID;
    runtime10->controller_generation = 1;
    runtime10->published_ns = epoch;
    bpf_spin_unlock(&runtime10->lock);

    orchestra_controller_init_v10(epoch);

#if ORCHESTRA_FAIR
    ret = scx_bpf_create_dsq(ORCH_FAIR_DSQ, -1);
    if (ret || ORCHESTRA_FAIR == 1)
        return ret;
#endif
    ret = scx_bpf_create_dsq(BRIDGE_DEFERRED_DSQ, -1);
    if (ret)
        return ret;
    return orchestra_start_deferred_timer(key);
}

void BPF_STRUCT_OPS(orchestra_sched_exit, struct scx_exit_info *ei)
{
    struct bridge_telemetry *tel = global_tel();

    if (!tel)
        return;
    tel_inc(&tel->unload_count);
    /* Linux groups user, operator and parent exits below the first
     * error kind. Include BPF errors and watchdog stalls. */
    if (ei && ei->kind >= SCX_EXIT_ERROR)
        tel_inc(&tel->scheduler_error_count);
}

void BPF_STRUCT_OPS(orchestra_sched_enable, struct task_struct *p)
{
    struct orchestra_pid_key key = { .tgid = p->tgid, .tid = p->pid };
    struct bridge_identity_record identity = {
        .start_boottime_ns = p->start_boottime,
    };
    struct bridge_control *ctl;
    struct bridge_telemetry *tel = global_tel();
    uint32_t zero = 0;

    ctl = bpf_map_lookup_elem(&orch_control, &zero);
    if (ctl)
        identity.scheduler_epoch = ctl->scheduler_epoch;
    if (bpf_map_update_elem(&orch_identity, &key, &identity, BPF_ANY) != 0 && tel)
        tel_inc(&tel->map_error_count);
    if (tel)
        tel_inc(&tel->task_enable_count);
}

void BPF_STRUCT_OPS(orchestra_sched_disable, struct task_struct *p)
{
    struct orchestra_task_identity id = task_identity(p);
    struct orchestra_pid_key key = { .tgid = p->tgid, .tid = p->pid };
    struct bridge_identity_record *record;
    struct bridge_telemetry *tel = global_tel();

    record = bpf_map_lookup_elem(&orch_identity, &key);
    if (record && record->start_boottime_ns == id.start_boottime_ns)
        bpf_map_delete_elem(&orch_identity, &key);
    bpf_map_delete_elem(&orch_directives, &id);
    bpf_map_delete_elem(&orch_task_state, &id);
    bpf_map_delete_elem(&orch_task_tel, &id);
    bpf_map_delete_elem(&orch_task_v8, &id);
    bpf_map_delete_elem(&orch_diag_v8, &id);
    bpf_map_delete_elem(&orch_task_coord, &id);
    if (tel)
        tel_inc(&tel->task_disable_count);
}

#endif
