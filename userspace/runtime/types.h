/* SPDX-License-Identifier: MIT */
#ifndef ORCHESTRA_RUNTIME_TYPES_H
#define ORCHESTRA_RUNTIME_TYPES_H

/* Process-shared layouts. Preserve the separate read-only frame mapping
 * and writable reader gates, including in legacy reference builds. */
#include <stdalign.h>
#include <stdatomic.h>
#include <sys/types.h>
#include "model.h"

/* Alignment is a performance separation only: correctness comes from the
 * acquire/release protocol and atomic words, not from a cache-line-size
 * assumption. */
typedef struct {
    _Alignas(SIGNAL_CACHE_ALIGNMENT) _Atomic uint64_t value;
} signal_cacheline_atomic_u64_t;

typedef struct {
    _Atomic uint64_t publish_version; /* odd while byte-wise writer updates */
    _Atomic uint8_t wire[SIGNAL_WIRE_SIZE];
    _Atomic uint8_t hmac[HMAC_SIZE];
} legacy_signal_publication_t;

typedef struct {
    signal_cacheline_atomic_u64_t sequence;
    _Alignas(SIGNAL_CACHE_ALIGNMENT)
        _Atomic uint64_t words[SIGNAL_FRAME_WORD_COUNT];
} generation_signal_slot_t;

typedef struct {
    signal_cacheline_atomic_u64_t publication_token;
    generation_signal_slot_t slot[SIGNAL_PUBLICATION_SLOT_COUNT];
} generation_signal_publication_t;

/* This companion mapping remains writable to readers after they make the
 * canonical signal-frame mapping read-only.  Bit 63 is a writer lease; the
 * remaining bits are reader pins.  The lease prevents slot reuse while a
 * reader copies atomic words, avoiding a C11 seqlock-style torn snapshot. */
typedef struct {
    signal_cacheline_atomic_u64_t access_state[SIGNAL_PUBLICATION_SLOT_COUNT];
} signal_reader_gates_t;

typedef struct {
    _Atomic uint64_t read_attempts;
    _Atomic uint64_t verified_reads;
    _Atomic uint64_t retries;
    _Atomic uint64_t retry_exhaustions;
    _Atomic uint64_t unstable_slot_observations;
    _Atomic uint64_t contention_safe_fallbacks;
    _Atomic uint64_t invalid_fields;
    _Atomic uint64_t invalid_schema;
    _Atomic uint64_t invalid_tier;
    _Atomic uint64_t invalid_source;
    _Atomic uint64_t invalid_directive;
    _Atomic uint64_t invalid_sequence;
    _Atomic uint64_t stale_frames;
    _Atomic uint64_t invalid_key_epochs;
    _Atomic uint64_t hmac_failures;
} signal_reader_diagnostics_t;

typedef struct {
    _Atomic uint64_t publication_attempts;
    _Atomic uint64_t publications;
    _Atomic uint64_t publication_contention;
    _Atomic uint64_t generation_exhaustions;
} signal_publisher_diagnostics_t;

#if ORCHESTRA_SIGNAL_PUBLICATION_LEGACY
typedef legacy_signal_publication_t selected_signal_publication_t;
#else
typedef generation_signal_publication_t selected_signal_publication_t;
#endif

typedef struct {
    selected_signal_publication_t publication;
    signal_publisher_diagnostics_t diagnostics;
    _Atomic int consensus_lock;
    _Atomic int stop;
    _Atomic int policy_mode;
    _Atomic int controller_state;
    _Atomic int policy_update_allowed;
    _Atomic int policy_exploration_enabled;
    _Atomic int policy_consensus_enabled;
    _Atomic int kernel_bridge_enabled;
    _Atomic uint32_t frame_event;
} signal_bus_t;

typedef struct {
    _Atomic uint64_t decision_version; /* per-worker seqlock: odd=update */
    _Atomic int action;
    _Atomic int previous_action;
    _Atomic int has_previous_action;
    _Atomic int proposed_action;
    _Atomic int state_index;
    _Atomic int next_state_index;
    _Atomic int cpu_target;
    _Atomic int exempt_rt;
    _Atomic int alive;
    _Atomic uint64_t heartbeat;
    _Atomic uint64_t accepted_sequence;
    _Atomic uint64_t rejected_frames;
    _Atomic int q_update_active;
    _Atomic int fallback_active;
    _Atomic int fallback_reason;
    _Atomic int action_attempted;
    _Atomic int action_attempt_result;
    _Atomic int action_attempt_success;
    _Atomic int action_errno;
    _Atomic int cpu_before_action;
    _Atomic int requested_cpu;
    _Atomic int requested_cpu_valid;
    _Atomic int cpu_after_action;
    _Atomic int migration_observed;
    _Atomic uint64_t requested_sleep_ns;
    _Atomic uint64_t observed_sleep_ns;
    _Atomic int yield_attempted;
    _Atomic int throttle_attempted;
    _Atomic int effective_action_result;
    _Atomic uint64_t action_sequence;
    _Atomic uint64_t kernel_publish_sequence;
    _Atomic int kernel_publish_status;
    _Atomic double reward;
    _Atomic uint64_t reward_sequence;
    signal_reader_diagnostics_t publication_diagnostics;
    double qtable[QTABLE_SIZE];
} worker_state_t;

_Static_assert(_Alignof(signal_cacheline_atomic_u64_t) >= SIGNAL_CACHE_ALIGNMENT,
               "publication metadata requires the requested optimization alignment");
_Static_assert(_Alignof(generation_signal_publication_t)
                   >= SIGNAL_CACHE_ALIGNMENT,
               "publication token must retain its declared alignment");

typedef struct {
    int worker_count;
    int rt_exempt_count;
    _Atomic uint32_t progress_event;
    _Atomic uint32_t reply_event;
    worker_state_t worker[MAX_WORKERS];
} worker_block_t;

typedef struct {
    int request_fd;
    int response_fd;
    pid_t pid;
    uint64_t next_sequence;
    uint64_t last_generation;
    bool prepared;
    bool active;
} kernel_bridge_session_t;

typedef enum {
    SIGNAL_PUBLISH_OK = 0,
    SIGNAL_PUBLISH_CONTENDED = 1,
    SIGNAL_PUBLISH_GENERATION_EXHAUSTED = 2
} signal_publish_result_t;

typedef enum {
    FRAME_UNSTABLE = -2,
    FRAME_INVALID = -1,
    FRAME_NO_NEW = 0,
    FRAME_VALID = 1
} frame_read_result_t;

#endif
