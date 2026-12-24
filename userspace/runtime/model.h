/* SPDX-License-Identifier: MIT */
#ifndef ORCHESTRA_RUNTIME_MODEL_H
#define ORCHESTRA_RUNTIME_MODEL_H

/* Value types and constants shared by the research runtime. */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "../../kernel/sched_ext/include/orchestra_abi.h"

#define MAX_WORKERS 64
#define MAX_CAL_SAMPLES 1024
#define ACTION_COUNT ((int)ORCHESTRA_ACTION_COUNT)
#define CPU_BUCKETS 5
#define MEMORY_BUCKETS 2
#define THERMAL_BUCKETS 3
#define STATE_COUNT (CPU_BUCKETS * MEMORY_BUCKETS * THERMAL_BUCKETS)
#define QTABLE_SIZE (STATE_COUNT * ACTION_COUNT)
#define HMAC_SIZE 32
#define MASTER_KEY_SIZE 32
#define SIGNAL_WIRE_SIZE 128
#define SIGNAL_FRAME_SIZE (SIGNAL_WIRE_SIZE + HMAC_SIZE)
#define SIGNAL_FRAME_WORD_SIZE 8u
#define SIGNAL_FRAME_WORD_COUNT (SIGNAL_FRAME_SIZE / SIGNAL_FRAME_WORD_SIZE)
#define SIGNAL_PUBLICATION_SLOT_COUNT 2u
#define SIGNAL_PUBLICATION_RETRY_LIMIT 10u
#define SIGNAL_CACHE_ALIGNMENT 64u

/* The selected implementation defaults to the generation-stamped transport.
 * The legacy byte-wise path is retained only as a reference/equivalence build
 * (`-DORCHESTRA_SIGNAL_PUBLICATION_LEGACY=1`), never as a runtime mode. */
#ifndef ORCHESTRA_SIGNAL_PUBLICATION_LEGACY
#define ORCHESTRA_SIGNAL_PUBLICATION_LEGACY 0
#endif

#if ORCHESTRA_SIGNAL_PUBLICATION_LEGACY != 0 && ORCHESTRA_SIGNAL_PUBLICATION_LEGACY != 1
#error "ORCHESTRA_SIGNAL_PUBLICATION_LEGACY must be 0 or 1"
#endif

#define SIGNAL_TOKEN_SLOT_MASK UINT64_C(1)
#define SIGNAL_TOKEN_GENERATION_SHIFT 1u
#define SIGNAL_MAX_GENERATION (UINT64_MAX >> SIGNAL_TOKEN_GENERATION_SHIFT)
/* Gate bit 63 is a writer-exclusive lease; lower bits count bounded reader
 * pins.  The gate is separate from the read-only frame mapping. */
#define SIGNAL_SLOT_WRITER_LOCK UINT64_C(0x8000000000000000)
#define SIGNAL_SLOT_READER_MAX (SIGNAL_SLOT_WRITER_LOCK - UINT64_C(1))

#define SIGNAL_MAGIC 0x4f524348u /* "ORCH" */
#define SIGNAL_SCHEMA_VERSION 1u
#define STATE_SCHEMA_VERSION 2u
#define SIGNAL_TIER_CORE_LOCAL 1u
#define SIGNAL_SOURCE_LOCAL 0u

#define DEFAULT_WORKERS 12
#define DEFAULT_RT_EXEMPT 2
#define DEFAULT_DURATION_SEC 30
#define DEFAULT_INTERVAL_MS 100
#define DEFAULT_CALIBRATION_SEC 3
#define PREDICTOR_MODEL_VERSION 1u
#define CONTROLLER_PERIOD_TICKS 20
#define KEY_EPOCH_TICKS 100

#define RL_ALPHA 0.20
#define RL_GAMMA 0.90
#define EPSILON_START 0.30
#define EPSILON_MIN 0.02
#define EPSILON_DECAY 0.998
#define LOCAL_REWARD_MATCH 0.60
#define LOCAL_REWARD_MISMATCH -0.60
#define DIFFERENCE_WEIGHT 0.30
#define JITTER_MULTIPLIER_DEFAULT 1.50
#define CONTROLLER_BETA0 0.02
#define PREDICTION_CONFIDENCE_MIN 0.50
#define FRAME_MAX_AGE_MULTIPLIER 3u
#define MAX_FRAME_AGE_NS 10000000000ull
#define CONTROLLER_THRESHOLD 0.82
#define SLEEP_UNDERSLEEP_TOLERANCE_NS UINT64_C(1000000)
#define SLEEP_OVERSLEEP_MAX_NS UINT64_C(250000000)
#define MAX_ACTION_SLEEP_NS UINT64_C(500000000)

_Static_assert(SIGNAL_FRAME_SIZE == 160u,
               "schema-1 payload plus HMAC must remain 160 bytes");
_Static_assert(SIGNAL_FRAME_SIZE % SIGNAL_FRAME_WORD_SIZE == 0u,
               "the signal frame must split into exact machine words");
_Static_assert(SIGNAL_FRAME_WORD_COUNT == 20u,
               "the optimized transport uses exactly twenty 64-bit words");
_Static_assert(sizeof(uint64_t) == SIGNAL_FRAME_WORD_SIZE,
               "the signal transport requires 64-bit uint64_t");

/* Experimental S4_burst parameters.  They are deliberately independent of
 * the historical S4 and of Q.  The bounded history is owned by the parent
 * process, which is the only metrics writer. */
#define BURST_HISTORY_SIZE 8u
#define BURST_WINDOW_SEQUENCE_DISTANCE 4u
#define LARGE_BURST_CHANGE_FRACTION 0.50
#define LARGE_BURST_DOMINANT_FRACTION 0.75
#define BURST_PENALTY_WEIGHT 0.80
#define JUSTIFIED_BURST_FACTOR 0.20
#define OSCILLATION_PENALTY_WEIGHT 0.15
#define MAX_OSCILLATION_PENALTY 0.50
typedef enum orchestra_action_id action_t;
#define ACT_RUN ORCHESTRA_ACTION_RUN
#define ACT_SLEEP ORCHESTRA_ACTION_SLEEP
#define ACT_MIGRATE ORCHESTRA_ACTION_MIGRATE
#define ACT_THROTTLE ORCHESTRA_ACTION_THROTTLE
#define ACT_YIELD ORCHESTRA_ACTION_YIELD

_Static_assert(ACT_RUN == 0 && ACT_SLEEP == 1 && ACT_MIGRATE == 2 &&
               ACT_THROTTLE == 3 && ACT_YIELD == 4,
               "userspace action ABI must equal the C/BPF wire ABI");
typedef enum {
    ACTION_ATTEMPT_NOT_ATTEMPTED = 0,
    ACTION_ATTEMPT_SUCCEEDED = 1,
    ACTION_ATTEMPT_FAILED = 2
} action_attempt_result_t;

typedef enum {
    FALLBACK_REASON_NONE = 0,
    FALLBACK_REASON_NO_VALID_FRAME = 1,
    FALLBACK_REASON_LAST_KNOWN_GOOD_EXPIRED = 2,
    /* Aggregate-only value; a worker never publishes this reason. */
    FALLBACK_REASON_MULTIPLE = 3
} fallback_reason_t;

typedef enum {
    EFFECTIVE_RESULT_NOT_ATTEMPTED = 0,
    EFFECTIVE_RESULT_SUCCESS = 1,
    EFFECTIVE_RESULT_FALLBACK = 2,
    EFFECTIVE_RESULT_INVALID_ACTION = 3,
    EFFECTIVE_RESULT_ACTION_ERROR = 4,
    EFFECTIVE_RESULT_UNDERSLEEP = 5,
    EFFECTIVE_RESULT_EXCESSIVE_OVERSLEEP = 6,
    EFFECTIVE_RESULT_MIGRATION_NOT_OBSERVED = 7,
    EFFECTIVE_RESULT_INVALID_REQUESTED_CPU = 8
} effective_action_result_t;

typedef enum {
    MODE_ORCHESTRA = 0,
    MODE_BASELINE = 1
} run_mode_t;

typedef enum {
    POLICY_MODE_TRAIN = 0,
    POLICY_MODE_ADAPT = 1,
    POLICY_MODE_EVALUATE = 2
} policy_mode_t;

_Static_assert((int)POLICY_MODE_TRAIN == (int)ORCHESTRA_POLICY_TRAIN &&
               (int)POLICY_MODE_ADAPT == (int)ORCHESTRA_POLICY_ADAPT &&
               (int)POLICY_MODE_EVALUATE == (int)ORCHESTRA_POLICY_EVALUATE,
               "policy mode ABI drift");

typedef enum {
    POLICY_LOAD_OK = 0,
    POLICY_LOAD_SKIP = 1,
    POLICY_LOAD_MAGIC = 2,
    POLICY_LOAD_VERSION = 3,
    POLICY_LOAD_SCHEMA = 4,
    POLICY_LOAD_TRUNCATED = 5,
    POLICY_LOAD_OVERSIZED = 6,
    POLICY_LOAD_OVERFLOW = 7,
    POLICY_LOAD_STATE_COUNT = 8,
    POLICY_LOAD_ACTION_COUNT = 9,
    POLICY_LOAD_DIMENSIONS = 10,
    POLICY_LOAD_NON_FINITE = 11,
    POLICY_LOAD_DIGEST = 12,
    POLICY_LOAD_TRAILING = 13,
    POLICY_LOAD_MISSING = 14
} policy_load_status_t;

typedef enum {
    POLICY_SAVE_OK = 0,
    POLICY_SAVE_WRITE_ERROR = 1,
    POLICY_SAVE_RENAME_ERROR = 2,
    POLICY_SAVE_TEMP_FAILED = 3,
    POLICY_SAVE_VALIDATION_FAILED = 4
} policy_save_status_t;

typedef enum {
    POLICY_SUPPRESS_NONE = 0,
    POLICY_SUPPRESS_MODE = 1,
    POLICY_SUPPRESS_STATE = 2,
    POLICY_SUPPRESS_FRAME_INVALID = 3,
    POLICY_SUPPRESS_CADENCE = 4,
    POLICY_SUPPRESS_DELTA = 5,
    POLICY_SUPPRESS_EXPLORATION_DISABLED = 6
} policy_suppress_reason_t;

#define POLICY_MAGIC 0x504f4c59u /* "POLY" */
#define POLICY_FORMAT_VERSION 1u
#define POLICY_SCHEMA_VERSION 1u
#define POLICY_HEADER_SIZE 64u
#define POLICY_MAX_FILE_SIZE (POLICY_HEADER_SIZE + (size_t)QTABLE_SIZE * 8u + 32u)
#define POLICY_ADAPT_CADENCE 5u
#define POLICY_ADAPT_MAX_DELTA 0.10
typedef struct {
    uint32_t magic;
    uint32_t schema_version;
    uint32_t tier;
    uint32_t source_id;
    uint64_t sequence;
    uint64_t monotonic_ns;
    uint64_t max_age_ns;
    uint32_t key_epoch;
    uint32_t directive;
    uint32_t state_schema_version;
    uint32_t prediction_used;
    double cpu_now;
    double cpu_pred;
    double decision_cpu;
    double memory_pressure;
    double thermal_proxy;
    double confidence;
    double jitter_sigma;
    double switch_penalty;
    double consensus_blend;
} signal_payload_t;

typedef struct {
    uint64_t user, nice, system, idle, iowait, irq, softirq, steal;
} cpu_sample_t;

typedef struct {
    double s1, s2, s2_selected, s2_effective, s3, s3_global, s3_conditioned, s4, q;
    int counts[ACTION_COUNT];
    int eligible_workers;
    int accepted_workers;
    uint64_t rejected_total;
    int fallback_workers;
    int action_attempt_count;
    int effective_action_success_count;
    int action_error_count;
    int migration_attempt_count;
    int migration_valid_requested_cpu_count;
    int migration_affinity_success_count;
    int migration_observed_success_count;
    int sleep_attempt_count;
    int sleep_effective_success_count;
    int yield_attempt_count;
    int yield_call_success_count;
    int throttle_attempt_count;
    int throttle_operation_success_count;
    uint64_t requested_sleep_ns_total;
    uint64_t observed_sleep_ns_total;
    double migration_observed_success_fraction;
    double sleep_effectiveness_fraction;
    double yield_call_success_fraction;
    double throttle_operation_success_fraction;
    double fallback_fraction;
    fallback_reason_t fallback_reason;
    /* v4 experimental, userspace-observable burst diagnostics. */
    double s4_burst;
    double change_fraction;
    double dominant_transition_fraction;
    double justified_change_fraction;
    double oscillation_penalty;
    int dominant_old_action;
    int dominant_new_action;
    int changed_eligible_workers;
    int justified_changed_workers;
    int dominant_transition_count;
    int rolling_window_burst_count;
    int rolling_window_oscillation_count;
    bool current_directive_valid;
    bool previous_directive_valid;
    bool directive_transition_valid;
    bool large_burst_event;
    bool repeated_oscillation_event;
} coord_metrics_t;

typedef struct {
    bool valid;
    bool large_burst;
    int old_action;
    int new_action;
    uint64_t sequence;
} burst_history_entry_t;

/* One parent writer, no shared-memory publication: this has no worker data
 * race and uses fixed storage independent of the worker population. */
typedef struct {
    bool previous_directive_valid;
    action_t previous_directive;
    uint64_t previous_sequence;
    uint64_t reported_rejections;
    burst_history_entry_t history[BURST_HISTORY_SIZE];
    size_t next_index;
} burst_tracker_t;

enum {
    CONTROL_REASON_NONE = 0u,
    CONTROL_REASON_S3 = 1u << 0,
    CONTROL_REASON_S4 = 1u << 1
};

typedef enum {
    CONTROL_STATE_NORMAL = 0,
    CONTROL_STATE_DEGRADED = 1,
    CONTROL_STATE_SATURATED = 2,
    CONTROL_STATE_DISABLED = 3,
    CONTROL_STATE_ROLLBACK = 4,
    CONTROL_STATE_RECOVERY = 5
} controller_state_t;

_Static_assert((int)CONTROL_STATE_NORMAL == (int)ORCHESTRA_CTRL_NORMAL &&
               (int)CONTROL_STATE_DEGRADED == (int)ORCHESTRA_CTRL_DEGRADED &&
               (int)CONTROL_STATE_SATURATED == (int)ORCHESTRA_CTRL_SATURATED &&
               (int)CONTROL_STATE_DISABLED == (int)ORCHESTRA_CTRL_DISABLED &&
               (int)CONTROL_STATE_ROLLBACK == (int)ORCHESTRA_CTRL_ROLLBACK &&
               (int)CONTROL_STATE_RECOVERY == (int)ORCHESTRA_CTRL_RECOVERY,
               "controller state ABI drift");

typedef enum {
    TRANSITION_REASON_NONE = 0,
    TRANSITION_REASON_DEGRADED_COORDINATION = 1,
    TRANSITION_REASON_RECOVERED_COORDINATION = 2,
    TRANSITION_REASON_SATURATED_ACTUATOR = 3,
    TRANSITION_REASON_OSCILLATION = 4,
    TRANSITION_REASON_CRITICAL_FAULT = 5,
    TRANSITION_REASON_ROLLBACK = 6,
    TRANSITION_REASON_RECOVERY_COMPLETE = 7,
    TRANSITION_REASON_RECOVERY_FAILED = 8,
    TRANSITION_REASON_DEFAULT_RECOVERY = 9,
    TRANSITION_REASON_ROLLBACK_COMPLETE = 10
} transition_reason_t;

typedef struct {
    double jitter_sigma;
    double switch_penalty;
    double consensus_blend;
} actuator_vector_t;

#define CONTROLLER_WINDOW_SIZE 10
#define CONTROLLER_OSCILLATION_WINDOW 8

typedef struct {
    double s3[CONTROLLER_WINDOW_SIZE];
    double s4[CONTROLLER_WINDOW_SIZE];
    double s4_burst[CONTROLLER_WINDOW_SIZE];
    size_t index;
    size_t count;
} controller_window_t;

typedef struct {
    actuator_vector_t history[CONTROLLER_OSCILLATION_WINDOW];
    size_t index;
    size_t count;
} oscillation_window_t;

typedef struct {
    controller_state_t state;
    controller_state_t previous_state;
    transition_reason_t transition_reason;
    uint64_t state_residence_time;
    uint64_t valid_control_history_count;
    uint64_t invalid_frame_fault_count;
    uint32_t saturation_bitmask;
    int saturation_direction;
    uint64_t saturation_persistence;
    double oscillation_score;
    int oscillation_event;
    int rollback_event;
    transition_reason_t rollback_reason;
    double recovery_progress;
    int last_known_good_available;
    actuator_vector_t requested;
    actuator_vector_t applied;
    actuator_vector_t last_known_good;
    int update_accepted;
    int update_suppressed;
    int suppression_reason;
} controller_machine_t;

typedef struct {
    bool updated;
    uint64_t step;
    uint32_t reason;
    double beta;
    bool jitter_saturated;
    bool switch_saturated;
    bool consensus_saturated;
    bool consensus_applied;
} controller_event_t;

typedef struct {
    action_t action;
    action_t previous_action;
    int state_index;
    bool alive;
    bool exempt_rt;
    bool fallback_active;
    bool has_previous_action;
    uint64_t accepted_sequence;
    bool action_attempted;
    action_attempt_result_t action_attempt_result;
    bool action_attempt_success;
    int action_errno;
    int cpu_before_action;
    int requested_cpu;
    bool requested_cpu_valid;
    int cpu_after_action;
    bool migration_observed;
    uint64_t requested_sleep_ns;
    uint64_t observed_sleep_ns;
    bool yield_attempted;
    bool throttle_attempted;
    fallback_reason_t fallback_reason;
    effective_action_result_t effective_action_result;
    uint64_t action_sequence;
} worker_snapshot_t;

typedef struct {
    action_t selected_action;
    bool action_attempted;
    action_attempt_result_t action_attempt_result;
    int action_errno;
    int cpu_before_action;
    int requested_cpu;
    bool requested_cpu_valid;
    int cpu_after_action;
    bool migration_observed;
    uint64_t requested_sleep_ns;
    uint64_t observed_sleep_ns;
    bool yield_attempted;
    bool throttle_attempted;
    fallback_reason_t fallback_reason;
    effective_action_result_t effective_action_result;
    bool fatal_process_state;
} action_observation_t;

/* Per-experiment counters, owned by the parent process only. */
typedef struct {
    uint64_t generation;
    uint64_t train_count;
    uint64_t adapt_count;
    uint64_t digest_prefix;
    int update_applied;
    policy_suppress_reason_t suppression_reason;
    policy_load_status_t load_status;
    policy_save_status_t save_status;
} policy_session_t;

typedef struct {
    int worker_count;
    int rt_exempt;
    int duration_sec;
    int interval_ms;
    int calibration_sec;
    int tamper_every;
    uint64_t requested_seed;
    run_mode_t mode;
    policy_mode_t policy_mode;
    const char *policy_in_path;
    const char *policy_out_path;
    const char *kernel_bridge_path;
    bool prepare_bridge;
} run_options_t;

#endif
