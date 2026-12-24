/* SPDX-License-Identifier: GPL-2.0 */
#ifndef ORCHESTRA_BRIDGE_TYPES_H
#define ORCHESTRA_BRIDGE_TYPES_H

#include <stdint.h>
#include <stdbool.h>
#include "orchestra_map_schema.h"

#define BRIDGE_LOCK_PATH     "/run/lock/orchestra_bridge.lock"
#define BRIDGE_OPS_NAME      "orchestra_scx_v8"
#define BRIDGE_LEGACY_OPS_NAME "orchestra_scx_stage7"
#define DEFAULT_EXPIRY_NS    UINT64_C(30000000000)
#define DEFAULT_LEASE_NS     UINT64_C(30000000000)
#define DEFAULT_SIGNAL_MAX_AGE_NS UINT64_C(1000000000)

enum exit_code {
    EXIT_OK = 0,
    EXIT_ARGS = 1,
    EXIT_NO_SCHED = 2,
    EXIT_MAP_MISSING = 3,
    EXIT_SCHEMA = 4,
    EXIT_POLICY = 5,
    EXIT_TASK = 6,
    EXIT_ACTION = 7,
    EXIT_PUB_FAIL = 8,
    EXIT_PERM = 9,
    EXIT_GEN_OVERFLOW = 10
};

struct map_set {
    int fd[MAP_ROLE_COUNT];
};

struct stream_cursor {
    uint64_t epoch;
    uint64_t offset;
    uint64_t sequence;
    uint64_t generation;
};

struct stream_ticket {
    struct orchestra_task_identity identity;
    uint64_t generation;
    uint32_t requested;
    uint32_t published;
};

struct stream_binding {
    struct orchestra_task_identity identity;
    int pidfd;
};

struct scheduler_files {
    int state;
    int ops;
};

struct options {
    const struct scheduler_files *session_owner;
    uint64_t session_epoch;
    const struct map_set *session_maps;
    struct stream_binding *binding;
    struct stream_cursor *cursor;
    struct stream_ticket *ticket;
    bool status;
    bool publish;
    bool clear;
    bool opt_in;
    bool pin_maps;
    bool stream;
    bool policy_entry;
    bool policy_commit;
    bool policy_abort;
    bool signal_publish;
    bool require_signal;
    bool dry_run;
    bool quiet;
    bool target_set;
    bool policy_state_set;
    bool controller_set;
    bool policy_mode_set;
    bool policy_generation_set;
    enum orchestra_action_id action;
    bool action_set;
    uint32_t target_tid;
    uint32_t target_cpu;
    uint32_t policy_state_index;
    uint64_t slice_ns;
    uint64_t not_before_ns;
    uint64_t throttle_period_ns;
    uint64_t throttle_budget_ns;
    uint64_t expiry_duration_ns;
    uint64_t lease_ns;
    uint32_t controller_state;
    uint32_t policy_mode;
    uint64_t policy_generation;
    uint64_t signal_sequence;
    uint64_t signal_max_age_ns;
    uint32_t signal_tier;
    uint32_t signal_source_id;
    uint32_t signal_key_epoch;
    uint32_t signal_directive;
    uint32_t signal_state_schema_version;
    uint32_t signal_prediction_used;
    uint32_t signal_confidence_permille;
    uint32_t signal_cpu_now_permille;
    uint32_t signal_cpu_pred_permille;
    uint32_t signal_decision_cpu_permille;
    uint32_t signal_memory_pressure_permille;
    uint32_t signal_thermal_permille;
    uint32_t signal_s1_permille;
    uint32_t signal_s2_permille;
    uint32_t signal_s3_permille;
    uint32_t signal_s4_permille;
    uint32_t signal_q_permille;
    uint32_t map_ids[MAP_ROLE_COUNT];
};

extern const char *const action_names[ORCHESTRA_ACTION_COUNT];
extern const char *const controller_names[ORCHESTRA_CTRL_COUNT];

#endif
