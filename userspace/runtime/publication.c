/* SPDX-License-Identifier: MIT */
/* Encode, publish and verify one generation of signal data. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "publication.h"
#include "clock.h"
#include "integrity.h"
#include "wire.h"

static void derive_epoch_key(const uint8_t master[MASTER_KEY_SIZE], uint32_t epoch,
                             uint8_t key[HMAC_SIZE]) {
    uint8_t msg[4] = {
        (uint8_t)(epoch >> 24), (uint8_t)(epoch >> 16),
        (uint8_t)(epoch >> 8), (uint8_t)epoch
    };
    hmac_sha256(master, MASTER_KEY_SIZE, msg, sizeof(msg), key);
}

static void serialize_payload(const signal_payload_t *payload,
                              uint8_t wire[SIGNAL_WIRE_SIZE]) {
    uint8_t *cursor = wire;
    wire_put_u32(&cursor, payload->magic);
    wire_put_u32(&cursor, payload->schema_version);
    wire_put_u32(&cursor, payload->tier);
    wire_put_u32(&cursor, payload->source_id);
    wire_put_u64(&cursor, payload->sequence);
    wire_put_u64(&cursor, payload->monotonic_ns);
    wire_put_u64(&cursor, payload->max_age_ns);
    wire_put_u32(&cursor, payload->key_epoch);
    wire_put_u32(&cursor, payload->directive);
    wire_put_u32(&cursor, payload->state_schema_version);
    wire_put_u32(&cursor, payload->prediction_used);
    wire_put_double(&cursor, payload->cpu_now);
    wire_put_double(&cursor, payload->cpu_pred);
    wire_put_double(&cursor, payload->decision_cpu);
    wire_put_double(&cursor, payload->memory_pressure);
    wire_put_double(&cursor, payload->thermal_proxy);
    wire_put_double(&cursor, payload->confidence);
    wire_put_double(&cursor, payload->jitter_sigma);
    wire_put_double(&cursor, payload->switch_penalty);
    wire_put_double(&cursor, payload->consensus_blend);
    if ((size_t)(cursor - wire) != SIGNAL_WIRE_SIZE) abort();
}

static void deserialize_payload(const uint8_t wire[SIGNAL_WIRE_SIZE],
                                signal_payload_t *payload) {
    const uint8_t *cursor = wire;
    memset(payload, 0, sizeof(*payload));
    payload->magic = wire_get_u32(&cursor);
    payload->schema_version = wire_get_u32(&cursor);
    payload->tier = wire_get_u32(&cursor);
    payload->source_id = wire_get_u32(&cursor);
    payload->sequence = wire_get_u64(&cursor);
    payload->monotonic_ns = wire_get_u64(&cursor);
    payload->max_age_ns = wire_get_u64(&cursor);
    payload->key_epoch = wire_get_u32(&cursor);
    payload->directive = wire_get_u32(&cursor);
    payload->state_schema_version = wire_get_u32(&cursor);
    payload->prediction_used = wire_get_u32(&cursor);
    payload->cpu_now = wire_get_double(&cursor);
    payload->cpu_pred = wire_get_double(&cursor);
    payload->decision_cpu = wire_get_double(&cursor);
    payload->memory_pressure = wire_get_double(&cursor);
    payload->thermal_proxy = wire_get_double(&cursor);
    payload->confidence = wire_get_double(&cursor);
    payload->jitter_sigma = wire_get_double(&cursor);
    payload->switch_penalty = wire_get_double(&cursor);
    payload->consensus_blend = wire_get_double(&cursor);
    if ((size_t)(cursor - wire) != SIGNAL_WIRE_SIZE) abort();
}

static void sign_payload(const signal_payload_t *payload,
                         const uint8_t master[MASTER_KEY_SIZE], uint8_t out[HMAC_SIZE]) {
    uint8_t epoch_key[HMAC_SIZE];
    uint8_t wire[SIGNAL_WIRE_SIZE];
    derive_epoch_key(master, payload->key_epoch, epoch_key);
    serialize_payload(payload, wire);
    hmac_sha256(epoch_key, sizeof(epoch_key), wire, sizeof(wire), out);
    explicit_bzero(epoch_key, sizeof(epoch_key));
}

typedef enum {
    SIGNAL_VALIDATION_OK = 0,
    SIGNAL_VALIDATION_FIELDS,
    SIGNAL_VALIDATION_SCHEMA,
    SIGNAL_VALIDATION_DIRECTIVE,
    SIGNAL_VALIDATION_TIER,
    SIGNAL_VALIDATION_SOURCE,
    SIGNAL_VALIDATION_SEQUENCE,
    SIGNAL_VALIDATION_STALE,
    SIGNAL_VALIDATION_KEY_EPOCH,
    SIGNAL_VALIDATION_HMAC
} signal_validation_result_t;

typedef enum {
    SIGNAL_SNAPSHOT_EMPTY = 0,
    SIGNAL_SNAPSHOT_COPIED = 1,
    SIGNAL_SNAPSHOT_UNSTABLE = -1
} signal_snapshot_result_t;

typedef enum {
    SIGNAL_HOOK_WRITER_LOCKED = 0,
    SIGNAL_HOOK_WRITER_ODD,
    SIGNAL_HOOK_WRITER_WORD,
    SIGNAL_HOOK_WRITER_COMPLETE,
    SIGNAL_HOOK_READER_TOKEN,
    SIGNAL_HOOK_READER_PINNED,
    SIGNAL_HOOK_READER_SEQUENCE,
    SIGNAL_HOOK_READER_WORD,
    SIGNAL_HOOK_READER_FINAL_CHECK
} signal_publication_hook_stage_t;

#ifdef ORCHESTRA_UNIT_TEST
typedef void (*signal_publication_test_hook_t)(signal_publication_hook_stage_t stage);
static signal_publication_test_hook_t g_signal_publication_test_hook = NULL;

static void signal_publication_test_hook(signal_publication_hook_stage_t stage) {
    if (g_signal_publication_test_hook != NULL)
        g_signal_publication_test_hook(stage);
}
#else
static void signal_publication_test_hook(signal_publication_hook_stage_t stage) {
    (void)stage;
}
#endif

void signal_diagnostic_increment(_Atomic uint64_t *counter) {
    if (counter == NULL) return;
    uint64_t observed = atomic_load_explicit(counter, memory_order_relaxed);
    for (unsigned int attempt = 0; attempt < 4u; ++attempt) {
        if (observed == UINT64_MAX) return;
        uint64_t desired = observed + UINT64_C(1);
        if (atomic_compare_exchange_weak_explicit(counter, &observed, desired,
                                                  memory_order_relaxed,
                                                  memory_order_relaxed)) {
            return;
        }
    }
}

static signal_validation_result_t payload_field_validation(
    const signal_payload_t *payload) {
    const double normalized[] = {
        payload->cpu_now, payload->cpu_pred, payload->decision_cpu,
        payload->memory_pressure, payload->thermal_proxy, payload->confidence
    };
    if (payload->magic != SIGNAL_MAGIC
        || payload->schema_version != SIGNAL_SCHEMA_VERSION
        || payload->state_schema_version != STATE_SCHEMA_VERSION) {
        return SIGNAL_VALIDATION_SCHEMA;
    }
    if (payload->directive >= ACTION_COUNT)
        return SIGNAL_VALIDATION_DIRECTIVE;
    if (payload->prediction_used > 1u
        || payload->max_age_ns == 0
        || payload->max_age_ns > MAX_FRAME_AGE_NS) {
        return SIGNAL_VALIDATION_FIELDS;
    }
    for (size_t i = 0; i < sizeof(normalized) / sizeof(normalized[0]); ++i) {
        if (!isfinite(normalized[i]) || normalized[i] < 0.0 || normalized[i] > 1.0)
            return SIGNAL_VALIDATION_FIELDS;
    }
    if (!(isfinite(payload->jitter_sigma)
        && payload->jitter_sigma >= 0.0 && payload->jitter_sigma <= 0.20
        && isfinite(payload->switch_penalty)
        && payload->switch_penalty >= 0.0 && payload->switch_penalty <= 0.30
        && isfinite(payload->consensus_blend)
        && payload->consensus_blend >= 0.0 && payload->consensus_blend <= 0.15)) {
        return SIGNAL_VALIDATION_FIELDS;
    }
    return SIGNAL_VALIDATION_OK;
}

bool payload_fields_valid(const signal_payload_t *payload) {
    return payload_field_validation(payload) == SIGNAL_VALIDATION_OK;
}

/* Canonical bytes are never represented by a native C structure in shared
 * storage.  These explicit shifts retain the established big-endian payload
 * and the separate HMAC byte sequence while avoiding aliasing or alignment
 * assumptions for the atomic 64-bit words. */
#if !ORCHESTRA_SIGNAL_PUBLICATION_LEGACY || defined(ORCHESTRA_UNIT_TEST)
static void signal_frame_bytes_to_words(
    const uint8_t bytes[SIGNAL_FRAME_SIZE], uint64_t words[SIGNAL_FRAME_WORD_COUNT]) {
    for (size_t word = 0; word < SIGNAL_FRAME_WORD_COUNT; ++word) {
        uint64_t value = 0;
        for (size_t byte = 0; byte < SIGNAL_FRAME_WORD_SIZE; ++byte) {
            value = (value << 8u) | (uint64_t)bytes[word * SIGNAL_FRAME_WORD_SIZE + byte];
        }
        words[word] = value;
    }
}

static void signal_frame_words_to_bytes(
    const uint64_t words[SIGNAL_FRAME_WORD_COUNT], uint8_t bytes[SIGNAL_FRAME_SIZE]) {
    for (size_t word = 0; word < SIGNAL_FRAME_WORD_COUNT; ++word) {
        for (size_t byte = 0; byte < SIGNAL_FRAME_WORD_SIZE; ++byte) {
            unsigned int shift = (unsigned int)((SIGNAL_FRAME_WORD_SIZE - UINT64_C(1) - byte)
                                                * UINT64_C(8));
            bytes[word * SIGNAL_FRAME_WORD_SIZE + byte] =
                (uint8_t)(words[word] >> shift);
        }
    }
}
#endif

static void prepare_canonical_signal_frame(
    const signal_payload_t *payload, const uint8_t master[MASTER_KEY_SIZE], bool tamper,
    uint8_t bytes[SIGNAL_FRAME_SIZE]) {
    signal_payload_t published = *payload;
    sign_payload(payload, master, bytes + SIGNAL_WIRE_SIZE);
    if (tamper) {
        published.cpu_pred = published.cpu_pred <= 0.50
                           ? published.cpu_pred + 0.33
                           : published.cpu_pred - 0.33;
    }
    serialize_payload(&published, bytes);
}

/* Slot-gate helpers are not needed by a production legacy-reference build;
 * unit builds retain both paths for exact equivalence coverage. */
#if !ORCHESTRA_SIGNAL_PUBLICATION_LEGACY || defined(ORCHESTRA_UNIT_TEST)
static bool signal_gate_try_pin_reader(signal_reader_gates_t *gates, size_t slot) {
    _Atomic uint64_t *access = &gates->access_state[slot].value;
    uint64_t observed = atomic_load_explicit(access, memory_order_acquire);
    for (unsigned int attempt = 0; attempt < 4u; ++attempt) {
        if ((observed & SIGNAL_SLOT_WRITER_LOCK) != 0u
            || observed >= SIGNAL_SLOT_READER_MAX) {
            return false;
        }
        uint64_t desired = observed + UINT64_C(1);
        if (atomic_compare_exchange_weak_explicit(access, &observed, desired,
                                                  memory_order_acq_rel,
                                                  memory_order_acquire)) {
            return true;
        }
    }
    return false;
}

static void signal_gate_unpin_reader(signal_reader_gates_t *gates, size_t slot) {
    /* The reader acquired one low-bit pin before this matching release.  The
     * writer lease cannot coexist with a positive pin count, so this bounded
     * ownership invariant makes an underflow impossible in a correct caller.
     * fetch_sub avoids a retry loop while other readers leave concurrently. */
    uint64_t prior = atomic_fetch_sub_explicit(&gates->access_state[slot].value,
                                               UINT64_C(1), memory_order_release);
    if (prior == 0u || (prior & SIGNAL_SLOT_WRITER_LOCK) != 0u)
        abort();
}

static bool signal_gate_try_lock_writer(signal_reader_gates_t *gates, size_t slot) {
    uint64_t expected = 0;
    return atomic_compare_exchange_strong_explicit(
        &gates->access_state[slot].value, &expected, SIGNAL_SLOT_WRITER_LOCK,
        memory_order_acq_rel, memory_order_acquire);
}

static void signal_gate_unlock_writer(signal_reader_gates_t *gates, size_t slot) {
    atomic_store_explicit(&gates->access_state[slot].value, 0, memory_order_release);
}

static signal_publish_result_t generation_publish_canonical_frame(
    generation_signal_publication_t *publication, signal_reader_gates_t *gates,
    const uint8_t bytes[SIGNAL_FRAME_SIZE]) {
    uint64_t token = atomic_load_explicit(&publication->publication_token.value,
                                          memory_order_acquire);
    uint64_t generation = token >> SIGNAL_TOKEN_GENERATION_SHIFT;
    if (generation >= SIGNAL_MAX_GENERATION)
        return SIGNAL_PUBLISH_GENERATION_EXHAUSTED;

    size_t slot = token == 0u ? 0u
                              : (size_t)(UINT64_C(1) - (token & SIGNAL_TOKEN_SLOT_MASK));
    uint64_t next_generation = generation + UINT64_C(1);
    uint64_t completed_sequence = next_generation << SIGNAL_TOKEN_GENERATION_SHIFT;
    uint64_t next_token = completed_sequence | (uint64_t)slot;
    if (!signal_gate_try_lock_writer(gates, slot))
        return SIGNAL_PUBLISH_CONTENDED;

    signal_publication_test_hook(SIGNAL_HOOK_WRITER_LOCKED);
    generation_signal_slot_t *target = &publication->slot[slot];
    atomic_store_explicit(&target->sequence.value, completed_sequence | UINT64_C(1),
                          memory_order_release);
    signal_publication_test_hook(SIGNAL_HOOK_WRITER_ODD);

    uint64_t words[SIGNAL_FRAME_WORD_COUNT];
    signal_frame_bytes_to_words(bytes, words);
    for (size_t word = 0; word < SIGNAL_FRAME_WORD_COUNT; ++word) {
        atomic_store_explicit(&target->words[word], words[word], memory_order_relaxed);
        signal_publication_test_hook(SIGNAL_HOOK_WRITER_WORD);
    }
    atomic_store_explicit(&target->sequence.value, completed_sequence,
                          memory_order_release);
    atomic_store_explicit(&publication->publication_token.value, next_token,
                          memory_order_release);
    signal_publication_test_hook(SIGNAL_HOOK_WRITER_COMPLETE);
    signal_gate_unlock_writer(gates, slot);
    return SIGNAL_PUBLISH_OK;
}

static signal_snapshot_result_t generation_copy_canonical_frame(
    const generation_signal_publication_t *publication, signal_reader_gates_t *gates,
    uint8_t bytes[SIGNAL_FRAME_SIZE], signal_reader_diagnostics_t *diagnostics) {
    signal_diagnostic_increment(diagnostics == NULL ? NULL : &diagnostics->read_attempts);
    for (unsigned int attempt = 0; attempt < SIGNAL_PUBLICATION_RETRY_LIMIT; ++attempt) {
        uint64_t token_first = atomic_load_explicit(&publication->publication_token.value,
                                                    memory_order_acquire);
        signal_publication_test_hook(SIGNAL_HOOK_READER_TOKEN);
        if (token_first == 0u)
            return SIGNAL_SNAPSHOT_EMPTY;
        uint64_t generation = token_first >> SIGNAL_TOKEN_GENERATION_SHIFT;
        size_t slot = (size_t)(token_first & SIGNAL_TOKEN_SLOT_MASK);
        uint64_t expected_sequence = generation << SIGNAL_TOKEN_GENERATION_SHIFT;
        if (generation == 0u || !signal_gate_try_pin_reader(gates, slot)) {
            signal_diagnostic_increment(diagnostics == NULL
                                        ? NULL : &diagnostics->unstable_slot_observations);
            signal_diagnostic_increment(diagnostics == NULL ? NULL : &diagnostics->retries);
            continue;
        }
        signal_publication_test_hook(SIGNAL_HOOK_READER_PINNED);
        uint64_t token_pinned = atomic_load_explicit(&publication->publication_token.value,
                                                     memory_order_acquire);
        if (token_pinned != token_first) {
            signal_gate_unpin_reader(gates, slot);
            signal_diagnostic_increment(diagnostics == NULL
                                        ? NULL : &diagnostics->unstable_slot_observations);
            signal_diagnostic_increment(diagnostics == NULL ? NULL : &diagnostics->retries);
            continue;
        }
        const generation_signal_slot_t *source = &publication->slot[slot];
        uint64_t sequence_first = atomic_load_explicit(&source->sequence.value,
                                                       memory_order_acquire);
        signal_publication_test_hook(SIGNAL_HOOK_READER_SEQUENCE);
        if (sequence_first != expected_sequence || (sequence_first & UINT64_C(1)) != 0u) {
            signal_gate_unpin_reader(gates, slot);
            signal_diagnostic_increment(diagnostics == NULL
                                        ? NULL : &diagnostics->unstable_slot_observations);
            signal_diagnostic_increment(diagnostics == NULL ? NULL : &diagnostics->retries);
            continue;
        }
        uint64_t words[SIGNAL_FRAME_WORD_COUNT];
        for (size_t word = 0; word < SIGNAL_FRAME_WORD_COUNT; ++word) {
            words[word] = atomic_load_explicit(&source->words[word], memory_order_relaxed);
            signal_publication_test_hook(SIGNAL_HOOK_READER_WORD);
        }
        signal_publication_test_hook(SIGNAL_HOOK_READER_FINAL_CHECK);
        uint64_t sequence_second = atomic_load_explicit(&source->sequence.value,
                                                        memory_order_acquire);
        uint64_t token_final = atomic_load_explicit(&publication->publication_token.value,
                                                    memory_order_acquire);
        signal_gate_unpin_reader(gates, slot);
        if (token_first != token_pinned || token_first != token_final
            || sequence_first != sequence_second
            || sequence_second != expected_sequence
            || (sequence_second & UINT64_C(1)) != 0u) {
            signal_diagnostic_increment(diagnostics == NULL
                                        ? NULL : &diagnostics->unstable_slot_observations);
            signal_diagnostic_increment(diagnostics == NULL ? NULL : &diagnostics->retries);
            continue;
        }
        signal_frame_words_to_bytes(words, bytes);
        return SIGNAL_SNAPSHOT_COPIED;
    }
    signal_diagnostic_increment(diagnostics == NULL ? NULL : &diagnostics->retry_exhaustions);
    return SIGNAL_SNAPSHOT_UNSTABLE;
}
#endif

#if ORCHESTRA_SIGNAL_PUBLICATION_LEGACY || defined(ORCHESTRA_UNIT_TEST)
static signal_publish_result_t legacy_publish_canonical_frame(
    legacy_signal_publication_t *publication,
    const uint8_t bytes[SIGNAL_FRAME_SIZE]) {
    uint64_t current = atomic_load_explicit(&publication->publish_version,
                                            memory_order_acquire);
    if (current >= UINT64_MAX - UINT64_C(1))
        return SIGNAL_PUBLISH_GENERATION_EXHAUSTED;
    atomic_fetch_add_explicit(&publication->publish_version, UINT64_C(1),
                              memory_order_acq_rel);
    signal_publication_test_hook(SIGNAL_HOOK_WRITER_ODD);
    for (size_t i = 0; i < SIGNAL_WIRE_SIZE; ++i) {
        atomic_store_explicit(&publication->wire[i], bytes[i], memory_order_relaxed);
        signal_publication_test_hook(SIGNAL_HOOK_WRITER_WORD);
    }
    for (size_t i = 0; i < HMAC_SIZE; ++i) {
        atomic_store_explicit(&publication->hmac[i], bytes[SIGNAL_WIRE_SIZE + i],
                              memory_order_relaxed);
        signal_publication_test_hook(SIGNAL_HOOK_WRITER_WORD);
    }
    atomic_fetch_add_explicit(&publication->publish_version, UINT64_C(1),
                              memory_order_release);
    signal_publication_test_hook(SIGNAL_HOOK_WRITER_COMPLETE);
    return SIGNAL_PUBLISH_OK;
}

static signal_snapshot_result_t legacy_copy_canonical_frame(
    const legacy_signal_publication_t *publication, uint8_t bytes[SIGNAL_FRAME_SIZE],
    signal_reader_diagnostics_t *diagnostics) {
    signal_diagnostic_increment(diagnostics == NULL ? NULL : &diagnostics->read_attempts);
    for (unsigned int attempt = 0; attempt < SIGNAL_PUBLICATION_RETRY_LIMIT; ++attempt) {
        uint64_t first = atomic_load_explicit(&publication->publish_version,
                                              memory_order_acquire);
        signal_publication_test_hook(SIGNAL_HOOK_READER_TOKEN);
        if ((first & UINT64_C(1)) != 0u) {
            signal_diagnostic_increment(diagnostics == NULL
                                        ? NULL : &diagnostics->unstable_slot_observations);
            signal_diagnostic_increment(diagnostics == NULL ? NULL : &diagnostics->retries);
            continue;
        }
        for (size_t i = 0; i < SIGNAL_WIRE_SIZE; ++i) {
            bytes[i] = atomic_load_explicit(&publication->wire[i], memory_order_relaxed);
            signal_publication_test_hook(SIGNAL_HOOK_READER_WORD);
        }
        for (size_t i = 0; i < HMAC_SIZE; ++i) {
            bytes[SIGNAL_WIRE_SIZE + i] = atomic_load_explicit(&publication->hmac[i],
                                                                memory_order_relaxed);
            signal_publication_test_hook(SIGNAL_HOOK_READER_WORD);
        }
        signal_publication_test_hook(SIGNAL_HOOK_READER_FINAL_CHECK);
        atomic_thread_fence(memory_order_acquire);
        uint64_t second = atomic_load_explicit(&publication->publish_version,
                                               memory_order_acquire);
        if (first == second && (second & UINT64_C(1)) == 0u)
            return SIGNAL_SNAPSHOT_COPIED;
        signal_diagnostic_increment(diagnostics == NULL
                                    ? NULL : &diagnostics->unstable_slot_observations);
        signal_diagnostic_increment(diagnostics == NULL ? NULL : &diagnostics->retries);
    }
    signal_diagnostic_increment(diagnostics == NULL ? NULL : &diagnostics->retry_exhaustions);
    return SIGNAL_SNAPSHOT_UNSTABLE;
}
#endif

static signal_publish_result_t selected_publish_canonical_frame(
    signal_bus_t *bus, signal_reader_gates_t *gates,
    const uint8_t bytes[SIGNAL_FRAME_SIZE]) {
#if ORCHESTRA_SIGNAL_PUBLICATION_LEGACY
    (void)gates;
    return legacy_publish_canonical_frame(&bus->publication, bytes);
#else
    return generation_publish_canonical_frame(&bus->publication, gates, bytes);
#endif
}

static signal_snapshot_result_t selected_copy_canonical_frame(
    const signal_bus_t *bus, signal_reader_gates_t *gates,
    uint8_t bytes[SIGNAL_FRAME_SIZE], signal_reader_diagnostics_t *diagnostics) {
#if ORCHESTRA_SIGNAL_PUBLICATION_LEGACY
    (void)gates;
    return legacy_copy_canonical_frame(&bus->publication, bytes, diagnostics);
#else
    return generation_copy_canonical_frame(&bus->publication, gates, bytes, diagnostics);
#endif
}

static frame_read_result_t validate_copied_signal_frame(
    const uint8_t bytes[SIGNAL_FRAME_SIZE], const uint8_t master[MASTER_KEY_SIZE],
    uint64_t last_sequence, signal_payload_t *out,
    signal_reader_diagnostics_t *diagnostics) {
    signal_payload_t payload;
    uint8_t expected[HMAC_SIZE];
    deserialize_payload(bytes, &payload);
    signal_validation_result_t field_result = payload_field_validation(&payload);
    if (field_result != SIGNAL_VALIDATION_OK) {
        *out = payload;
        if (field_result == SIGNAL_VALIDATION_SCHEMA) {
            signal_diagnostic_increment(diagnostics == NULL
                                        ? NULL : &diagnostics->invalid_schema);
        } else if (field_result == SIGNAL_VALIDATION_DIRECTIVE) {
            signal_diagnostic_increment(diagnostics == NULL
                                        ? NULL : &diagnostics->invalid_directive);
        } else {
            signal_diagnostic_increment(diagnostics == NULL
                                        ? NULL : &diagnostics->invalid_fields);
        }
        return FRAME_INVALID;
    }
    if (payload.tier != SIGNAL_TIER_CORE_LOCAL) {
        *out = payload;
        signal_diagnostic_increment(diagnostics == NULL ? NULL : &diagnostics->invalid_tier);
        return FRAME_INVALID;
    }
    if (payload.source_id != SIGNAL_SOURCE_LOCAL) {
        *out = payload;
        signal_diagnostic_increment(diagnostics == NULL ? NULL : &diagnostics->invalid_source);
        return FRAME_INVALID;
    }
    if (payload.sequence == 0u || payload.sequence < last_sequence) {
        *out = payload;
        signal_diagnostic_increment(diagnostics == NULL ? NULL : &diagnostics->invalid_sequence);
        return FRAME_INVALID;
    }
    if (payload.sequence == last_sequence)
        return FRAME_NO_NEW;
    uint64_t now = monotonic_ns();
    if (payload.monotonic_ns > now || now - payload.monotonic_ns > payload.max_age_ns) {
        *out = payload;
        signal_diagnostic_increment(diagnostics == NULL ? NULL : &diagnostics->stale_frames);
        return FRAME_INVALID;
    }
    if (payload.key_epoch != (uint32_t)(payload.sequence / KEY_EPOCH_TICKS)) {
        *out = payload;
        signal_diagnostic_increment(diagnostics == NULL ? NULL : &diagnostics->invalid_key_epochs);
        return FRAME_INVALID;
    }
    sign_payload(&payload, master, expected);
    if (!constant_time_equal(bytes + SIGNAL_WIRE_SIZE, expected, HMAC_SIZE)) {
        *out = payload;
        signal_diagnostic_increment(diagnostics == NULL ? NULL : &diagnostics->hmac_failures);
        return FRAME_INVALID;
    }
    *out = payload;
    signal_diagnostic_increment(diagnostics == NULL ? NULL : &diagnostics->verified_reads);
    return FRAME_VALID;
}

frame_read_result_t read_verified_frame_with_diagnostics(
    const signal_bus_t *bus, signal_reader_gates_t *gates,
    const uint8_t master[MASTER_KEY_SIZE], uint64_t last_sequence,
    signal_payload_t *out, signal_reader_diagnostics_t *diagnostics) {
    uint8_t bytes[SIGNAL_FRAME_SIZE];
    signal_snapshot_result_t snapshot = selected_copy_canonical_frame(bus, gates, bytes,
                                                                       diagnostics);
    if (snapshot == SIGNAL_SNAPSHOT_EMPTY)
        return FRAME_NO_NEW;
    if (snapshot == SIGNAL_SNAPSHOT_UNSTABLE)
        return FRAME_UNSTABLE;
    return validate_copied_signal_frame(bytes, master, last_sequence, out, diagnostics);
}

#ifdef ORCHESTRA_UNIT_TEST
static frame_read_result_t read_verified_frame(const signal_bus_t *bus,
                                               signal_reader_gates_t *gates,
                                               const uint8_t master[MASTER_KEY_SIZE],
                                               uint64_t last_sequence,
                                               signal_payload_t *out) {
    return read_verified_frame_with_diagnostics(bus, gates, master, last_sequence, out, NULL);
}
#endif

signal_publish_result_t publish_frame(signal_bus_t *bus,
                                      signal_reader_gates_t *gates,
                                      const signal_payload_t *payload,
                                      const uint8_t master[MASTER_KEY_SIZE],
                                      bool tamper) {
    uint8_t bytes[SIGNAL_FRAME_SIZE];
    signal_diagnostic_increment(&bus->diagnostics.publication_attempts);
    prepare_canonical_signal_frame(payload, master, tamper, bytes);
    signal_publish_result_t result = selected_publish_canonical_frame(bus, gates, bytes);
    if (result == SIGNAL_PUBLISH_OK)
        signal_diagnostic_increment(&bus->diagnostics.publications);
    else if (result == SIGNAL_PUBLISH_CONTENDED)
        signal_diagnostic_increment(&bus->diagnostics.publication_contention);
    else
        signal_diagnostic_increment(&bus->diagnostics.generation_exhaustions);
    return result;
}
