/* SPDX-License-Identifier: GPL-2.0 */
/* Decision snapshots, task state and per-CPU scratch storage. */
#ifndef ORCHESTRA_STATE_BPF_H
#define ORCHESTRA_STATE_BPF_H

struct directive_snapshot {
    uint32_t flags;
    uint64_t scheduler_epoch;
    uint64_t state_generation;
    uint64_t controller_generation;
    uint64_t generation;
    uint64_t slice_ns;
    uint64_t not_before_ns;
    uint64_t throttle_period_ns;
    uint64_t throttle_budget_ns;
    uint64_t expiry_ns;
    uint32_t action;
    uint32_t target_cpu;
    uint32_t controller_state;
    uint32_t policy_mode;
    uint64_t policy_generation;
    uint32_t migration_outcome;
    uint32_t controller_override_action;
    uint32_t policy_selected_action;
    uint32_t controller_adjusted_action;
    uint32_t capability_adjusted_action;
    uint32_t actual_executed_action;
    uint32_t previous_policy_state;
};

/* Timer-only scratch: no scheduler callback shares this value. The timer
 * re-arms after returning, so its snapshot cannot overlap on one CPU. */
struct {
    __uint(type, BPF_MAP_TYPE_PERCPU_ARRAY);
    __uint(max_entries, 1);
    __type(key, uint32_t);
    __type(value, struct directive_snapshot);
} orch_defer_snap SEC(".maps");

struct signal_snapshot {
    uint32_t magic;
    uint32_t abi_version;
    uint32_t value_size;
    uint32_t flags;
    uint32_t tier;
    uint32_t source_id;
    uint64_t scheduler_epoch;
    uint64_t sequence;
    uint64_t published_ns;
    uint64_t expires_ns;
    uint32_t key_epoch;
    uint32_t directive;
    uint32_t state_schema_version;
    uint32_t prediction_used;
    uint32_t confidence_permille;
    uint32_t cpu_now_permille;
    uint32_t cpu_pred_permille;
    uint32_t decision_cpu_permille;
    uint32_t memory_pressure_permille;
    uint32_t thermal_permille;
    uint32_t s1_permille;
    uint32_t s2_permille;
    uint32_t s3_permille;
    uint32_t s4_permille;
    uint32_t q_permille;
    uint32_t controller_state;
    uint32_t policy_mode;
    uint64_t policy_generation;
};

struct control_snapshot {
    uint64_t scheduler_epoch;
    uint64_t last_generation;
    uint64_t heartbeat_ns;
    uint64_t lease_ns;
    uint64_t policy_generation;
    uint32_t controller_state;
    uint32_t policy_mode;
    uint32_t capabilities;
    uint32_t publication_status;
    uint32_t valid;
};

struct runtime_snapshot_v8 {
    uint32_t flags;
    uint32_t cpu_now_permille;
    uint32_t cpu_pred_permille;
    uint32_t queue_pressure_permille;
    uint32_t memory_pressure_permille;
    uint32_t thermal_permille;
    uint32_t prediction_confidence_permille;
    uint32_t observed_cpu_permille;
    uint32_t predicted_cpu_permille;
    uint32_t prediction_fallback_reason;
    uint64_t scheduler_epoch;
    uint64_t state_generation;
    uint64_t controller_generation;
    uint64_t signal_generation;
    uint64_t prediction_generation;
    uint64_t prediction_published_ns;
    uint64_t prediction_expires_ns;
    uint32_t prediction_model_version;
    uint32_t state_index;
    uint32_t s1_permille;
    uint32_t s2_permille;
    uint32_t s3_permille;
    uint32_t s4_permille;
    uint32_t q_permille;
    uint64_t coordination_generation;
    uint32_t deficit_class;
    uint32_t controller_state;
    uint32_t policy_mode;
    uint32_t capability_flags;
    uint64_t policy_generation;
    uint64_t published_ns;
    uint64_t expires_ns;
};

struct policy_meta_snapshot_v8 {
    uint32_t active_bank;
    uint32_t entry_count;
    uint32_t policy_mode;
    uint32_t controller_state;
    uint32_t controller_schema_version;
    uint32_t flags;
    uint64_t scheduler_epoch;
    uint64_t policy_generation;
    uint64_t previous_generation;
    uint64_t published_ns;
    uint32_t capability_flags;
    uint32_t valid;
};

struct decision_snapshot_v8 {
    struct directive_snapshot directive;
    uint32_t state_index;
    uint32_t capability_flags;
    uint32_t action_capability_mask;
    uint32_t controller_state;
    uint32_t policy_mode;
    uint32_t source;
    uint32_t fallback_reason;
    uint32_t migration_outcome;
    uint32_t policy_selected_action;
    uint32_t controller_adjusted_action;
    uint32_t capability_adjusted_action;
    uint32_t previous_policy_state;
    uint32_t cpu_now_permille;
    uint32_t queue_pressure_permille;
    uint64_t controller_generation;
    uint32_t valid;
};

/* Non-sleepable callbacks run without migration. Each nested stage owns
 * distinct fields; the deferred timer has its own scratch map. */
struct orchestra_decision_work {
    struct decision_snapshot_v8 decision;
    struct directive_snapshot bridge;
    struct runtime_snapshot_v8 policy_state;
    struct policy_meta_snapshot_v8 meta, verify_meta;
    struct control_snapshot policy_control, verify_control;
    struct control_snapshot read_control;
    struct signal_snapshot read_signal;
    struct orchestra_controller_view_v10 controller;
    struct orchestra_coordination_metrics_v10 coordination;
};
struct {
    __uint(type, BPF_MAP_TYPE_PERCPU_ARRAY);
    __uint(max_entries, 1);
    __type(key, uint32_t);
    __type(value, struct orchestra_decision_work);
} orch_dec_work SEC(".maps");

struct {
    __uint(type, BPF_MAP_TYPE_PERCPU_ARRAY);
    __uint(max_entries, 1);
    __type(key, uint32_t);
    __type(value, struct runtime_snapshot_v8);
} orch_runtime_scratch SEC(".maps");

#define ORCHESTRA_DECISION_SOURCE_BRIDGE 1u
#define ORCHESTRA_DECISION_SOURCE_POLICY 2u

#endif
