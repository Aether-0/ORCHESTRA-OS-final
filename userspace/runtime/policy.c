/* SPDX-License-Identifier: MIT */
/* Policy codec, validated restore, atomic checkpoint and worker gates. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "policy.h"
#include "integrity.h"
#include "wire.h"

const char *policy_mode_name(policy_mode_t m) {
    switch (m) {
        case POLICY_MODE_TRAIN: return "TRAIN";
        case POLICY_MODE_ADAPT: return "ADAPT";
        case POLICY_MODE_EVALUATE: return "EVALUATE";
        default: return "UNKNOWN";
    }
}

const char *policy_load_status_name(policy_load_status_t s) {
    switch (s) {
        case POLICY_LOAD_OK: return "OK";
        case POLICY_LOAD_SKIP: return "SKIP";
        case POLICY_LOAD_MAGIC: return "MAGIC";
        case POLICY_LOAD_VERSION: return "VERSION";
        case POLICY_LOAD_SCHEMA: return "SCHEMA";
        case POLICY_LOAD_TRUNCATED: return "TRUNCATED";
        case POLICY_LOAD_OVERSIZED: return "OVERSIZED";
        case POLICY_LOAD_OVERFLOW: return "OVERFLOW";
        case POLICY_LOAD_STATE_COUNT: return "STATE_COUNT";
        case POLICY_LOAD_ACTION_COUNT: return "ACTION_COUNT";
        case POLICY_LOAD_DIMENSIONS: return "DIMENSIONS";
        case POLICY_LOAD_NON_FINITE: return "NON_FINITE";
        case POLICY_LOAD_DIGEST: return "DIGEST";
        case POLICY_LOAD_TRAILING: return "TRAILING";
        case POLICY_LOAD_MISSING: return "MISSING";
        default: return "UNKNOWN";
    }
}

const char *policy_save_status_name(policy_save_status_t s) {
    switch (s) {
        case POLICY_SAVE_OK: return "OK";
        case POLICY_SAVE_WRITE_ERROR: return "WRITE_ERROR";
        case POLICY_SAVE_RENAME_ERROR: return "RENAME_ERROR";
        case POLICY_SAVE_TEMP_FAILED: return "TEMP_FAILED";
        case POLICY_SAVE_VALIDATION_FAILED: return "VALIDATION_FAILED";
        default: return "UNKNOWN";
    }
}

const char *policy_suppress_reason_name(policy_suppress_reason_t r) {
    switch (r) {
        case POLICY_SUPPRESS_NONE: return "NONE";
        case POLICY_SUPPRESS_MODE: return "MODE";
        case POLICY_SUPPRESS_STATE: return "STATE";
        case POLICY_SUPPRESS_FRAME_INVALID: return "FRAME_INVALID";
        case POLICY_SUPPRESS_CADENCE: return "CADENCE";
        case POLICY_SUPPRESS_DELTA: return "DELTA";
        case POLICY_SUPPRESS_EXPLORATION_DISABLED: return "EXPLORATION_DISABLED";
        default: return "UNKNOWN";
    }
}

static int policy_update_is_allowed(policy_mode_t pmode, controller_state_t cstate,
                                    bool frame_valid) {
    if (!frame_valid) return 0;
    if (pmode != POLICY_MODE_TRAIN && pmode != POLICY_MODE_ADAPT) return 0;
    if ((unsigned int)cstate >= ORCHESTRA_CTRL_COUNT) return 0;
    if (cstate == CONTROL_STATE_SATURATED) return 0;
    if (cstate == CONTROL_STATE_ROLLBACK) return 0;
    if (cstate == CONTROL_STATE_DISABLED) return 0;
    if (pmode == POLICY_MODE_ADAPT && cstate == CONTROL_STATE_DEGRADED) return 0;
    return 1;
}

static int policy_exploration_enabled_for_mode(policy_mode_t pmode) {
    return pmode == POLICY_MODE_TRAIN ? 1 : 0;
}

static int policy_consensus_enabled_for_mode(policy_mode_t pmode) {
    return pmode != POLICY_MODE_EVALUATE ? 1 : 0;
}

static int policy_serialize(const double qtable[QTABLE_SIZE], uint8_t *buf,
                            size_t buf_size, size_t *out_len, uint64_t generation,
                            uint64_t train_count, uint64_t adapt_count) {
    if (buf_size < POLICY_MAX_FILE_SIZE) return 0;
    memset(buf, 0, buf_size);
    uint8_t *cursor = buf;
    wire_put_u32(&cursor, POLICY_MAGIC);
    wire_put_u32(&cursor, POLICY_FORMAT_VERSION);
    wire_put_u32(&cursor, POLICY_SCHEMA_VERSION);
    wire_put_u32(&cursor, POLICY_HEADER_SIZE);
    wire_put_u32(&cursor, (uint32_t)((size_t)QTABLE_SIZE * 8u));
    wire_put_u32(&cursor, (uint32_t)STATE_COUNT);
    wire_put_u32(&cursor, (uint32_t)ACTION_COUNT);
    wire_put_u64(&cursor, generation);
    wire_put_u64(&cursor, train_count);
    wire_put_u64(&cursor, adapt_count);
    uint8_t *payload = buf + POLICY_HEADER_SIZE;
    for (int i = 0; i < QTABLE_SIZE; i++) {
        uint64_t bits;
        if (!isfinite(qtable[i])) return 0;
        memcpy(&bits, &qtable[i], sizeof(bits));
        wire_put_u64(&payload, bits);
    }
    uint8_t digest[32];
    policy_sha256(qtable, digest);
    memcpy(buf + POLICY_HEADER_SIZE + (size_t)QTABLE_SIZE * 8u, digest, 32u);
    *out_len = POLICY_HEADER_SIZE + (size_t)QTABLE_SIZE * 8u + 32u;
    return 1;
}

static policy_load_status_t policy_deserialize(const uint8_t *buf, size_t buf_len,
                                               double qtable[QTABLE_SIZE],
                                               uint64_t *out_generation,
                                               uint64_t *out_train_count,
                                               uint64_t *out_adapt_count) {
    if (buf_len < POLICY_HEADER_SIZE) return POLICY_LOAD_TRUNCATED;
    const uint8_t *cursor = buf;
    uint32_t magic = wire_get_u32(&cursor);
    if (magic != POLICY_MAGIC) return POLICY_LOAD_MAGIC;
    uint32_t fmt_ver = wire_get_u32(&cursor);
    if (fmt_ver != POLICY_FORMAT_VERSION) return POLICY_LOAD_VERSION;
    uint32_t schema_ver = wire_get_u32(&cursor);
    if (schema_ver != POLICY_SCHEMA_VERSION) return POLICY_LOAD_SCHEMA;
    uint32_t header_len = wire_get_u32(&cursor);
    if ((size_t)header_len != POLICY_HEADER_SIZE) return POLICY_LOAD_VERSION;
    uint32_t payload_len = wire_get_u32(&cursor);
    if ((uint64_t)payload_len > (uint64_t)QTABLE_SIZE * UINT64_C(8))
        return POLICY_LOAD_OVERSIZED;
    if (payload_len != (uint32_t)((size_t)QTABLE_SIZE * 8u))
        return POLICY_LOAD_DIMENSIONS;
    uint32_t state_count = wire_get_u32(&cursor);
    if (state_count != (uint32_t)STATE_COUNT) return POLICY_LOAD_STATE_COUNT;
    uint32_t action_count = wire_get_u32(&cursor);
    if (action_count != (uint32_t)ACTION_COUNT) return POLICY_LOAD_ACTION_COUNT;
    uint64_t generation = wire_get_u64(&cursor);
    uint64_t train_count = wire_get_u64(&cursor);
    uint64_t adapt_count = wire_get_u64(&cursor);
    size_t needed = (size_t)header_len + (size_t)payload_len + 32u;
    if (buf_len < needed) return POLICY_LOAD_TRUNCATED;
    if (buf_len > needed) return POLICY_LOAD_TRAILING;

    const uint8_t *payload = buf + header_len;
    double parsed[QTABLE_SIZE];
    for (int i = 0; i < QTABLE_SIZE; i++) {
        const uint8_t *fcursor = payload + (size_t)i * 8u;
        uint64_t bits = wire_get_u64(&fcursor);
        double val;
        memcpy(&val, &bits, sizeof(val));
        if (!isfinite(val)) return POLICY_LOAD_NON_FINITE;
        parsed[i] = val;
    }
    uint8_t expected[32];
    policy_sha256(parsed, expected);
    const uint8_t *stored_digest = buf + header_len + (size_t)payload_len;
    if (!constant_time_equal(stored_digest, expected, 32u))
        return POLICY_LOAD_DIGEST;

    memcpy(qtable, parsed, sizeof(parsed));
    *out_generation = generation;
    *out_train_count = train_count;
    *out_adapt_count = adapt_count;
    return POLICY_LOAD_OK;
}

static policy_save_status_t policy_save_atomic(const double qtable[QTABLE_SIZE],
                                               const char *path,
                                               uint64_t generation,
                                               uint64_t train_count,
                                               uint64_t adapt_count) {
    uint8_t buf[POLICY_MAX_FILE_SIZE];
    size_t out_len = 0;
    if (!policy_serialize(qtable, buf, sizeof(buf), &out_len,
                          generation, train_count, adapt_count))
        return POLICY_SAVE_VALIDATION_FAILED;

    char tmp_path[1024];
    int written = snprintf(tmp_path, sizeof(tmp_path), "%s.tmp.XXXXXX", path);
    if (written < 0 || (size_t)written >= sizeof(tmp_path)) return POLICY_SAVE_WRITE_ERROR;
    int fd = mkstemp(tmp_path);
    if (fd < 0) return POLICY_SAVE_TEMP_FAILED;
    if (fchmod(fd, S_IRUSR | S_IWUSR) != 0) {
        close(fd); unlink(tmp_path); return POLICY_SAVE_WRITE_ERROR;
    }
    size_t offset = 0;
    while (offset < out_len) {
        ssize_t count = write(fd, buf + offset, out_len - offset);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) { close(fd); unlink(tmp_path); return POLICY_SAVE_WRITE_ERROR; }
        offset += (size_t)count;
    }
    if (fsync(fd) != 0 || lseek(fd, 0, SEEK_SET) < 0) {
        close(fd); unlink(tmp_path); return POLICY_SAVE_WRITE_ERROR;
    }
    uint8_t verify_buf[POLICY_MAX_FILE_SIZE];
    offset = 0;
    while (offset < out_len) {
        ssize_t count = read(fd, verify_buf + offset, out_len - offset);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) { close(fd); unlink(tmp_path); return POLICY_SAVE_TEMP_FAILED; }
        offset += (size_t)count;
    }
    if (close(fd) != 0 || memcmp(buf, verify_buf, out_len) != 0) {
        unlink(tmp_path); return POLICY_SAVE_TEMP_FAILED;
    }

    if (rename(tmp_path, path) != 0) { unlink(tmp_path); return POLICY_SAVE_RENAME_ERROR; }
    return POLICY_SAVE_OK;
}

static int aggregate_adaptive_policy(const worker_block_t *workers,
                                     double output[QTABLE_SIZE]) {
    int policy_workers = 0;
    memset(output, 0, sizeof(double) * (size_t)QTABLE_SIZE);
    for (int i = 0; i < workers->worker_count; ++i) {
        if (atomic_load_explicit(&workers->worker[i].exempt_rt,
                                 memory_order_relaxed))
            continue;
        for (int q = 0; q < QTABLE_SIZE; q++)
            output[q] += workers->worker[i].qtable[q];
        policy_workers++;
    }
    if (policy_workers > 0) {
        for (int q = 0; q < QTABLE_SIZE; q++)
            output[q] /= (double)policy_workers;
    }
    return policy_workers;
}

/* Validate the whole file before committing any counters or worker state.
 * Read one extra byte to detect an oversized input even without a seek. */
policy_load_status_t restore_policy(const char *path,
                                    worker_block_t *workers,
                                    policy_session_t *session) {
    uint8_t bytes[POLICY_MAX_FILE_SIZE + 1u];
    double table[QTABLE_SIZE];
    FILE *file = fopen(path, "rb");
    if (!file) return POLICY_LOAD_MISSING;
    size_t count = fread(bytes, 1, sizeof(bytes), file);
    int failed = ferror(file);
    if (fclose(file) != 0 || failed) return POLICY_LOAD_TRUNCATED;
    if (count > POLICY_MAX_FILE_SIZE) return POLICY_LOAD_OVERSIZED;

    policy_load_status_t status = policy_deserialize(
        bytes, count, table, &session->generation, &session->train_count,
        &session->adapt_count);
    if (status != POLICY_LOAD_OK) return status;

    /* policy_deserialize verified the trailing digest. Use the same byte
     * order on every host for the prefix rendered in the metrics stream. */
    const uint8_t *digest = bytes + count - 32u;
    session->digest_prefix = wire_get_u64(&digest);
    for (int i = 0; i < workers->worker_count; ++i)
        memcpy(workers->worker[i].qtable, table, sizeof(table));
    return POLICY_LOAD_OK;
}

policy_save_status_t save_policy(const char *path,
                                 const worker_block_t *workers,
                                 const policy_session_t *session) {
    double table[QTABLE_SIZE];
    if (aggregate_adaptive_policy(workers, table) == 0)
        return POLICY_SAVE_VALIDATION_FAILED;
    return policy_save_atomic(table, path, session->generation,
                              session->train_count, session->adapt_count);
}

/* The parent owns one session. Only the worker-visible gates are shared. */
void update_policy_gates(signal_bus_t *bus, policy_session_t *session,
                         controller_state_t state, bool frame_valid,
                         bool updated) {
    policy_mode_t mode = (policy_mode_t)atomic_load_explicit(
        &bus->policy_mode, memory_order_relaxed);
    int allowed = policy_update_is_allowed(mode, state, frame_valid);
    /* Refuse to wrap a restored generation or update count into a new lineage. */
    if (session->generation == UINT64_MAX ||
        (mode == POLICY_MODE_TRAIN && session->train_count == UINT64_MAX) ||
        (mode == POLICY_MODE_ADAPT && session->adapt_count == UINT64_MAX))
        allowed = 0;
    atomic_store_explicit(&bus->policy_update_allowed, allowed, memory_order_release);
    atomic_store_explicit(&bus->policy_exploration_enabled,
                          policy_exploration_enabled_for_mode(mode), memory_order_release);
    atomic_store_explicit(&bus->policy_consensus_enabled,
                          policy_consensus_enabled_for_mode(mode), memory_order_release);
    session->suppression_reason = POLICY_SUPPRESS_NONE;
    if (mode == POLICY_MODE_EVALUATE) session->suppression_reason = POLICY_SUPPRESS_MODE;
    else if (!frame_valid) session->suppression_reason = POLICY_SUPPRESS_FRAME_INVALID;
    else if (!allowed) session->suppression_reason = POLICY_SUPPRESS_STATE;

    session->update_applied = allowed && updated;
    if (session->update_applied) {
        session->generation++;
        if (mode == POLICY_MODE_TRAIN) session->train_count++;
        else if (mode == POLICY_MODE_ADAPT) session->adapt_count++;
    }
}
