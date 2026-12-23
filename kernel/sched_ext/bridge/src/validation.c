/* SPDX-License-Identifier: GPL-2.0 */
/* Shared wire conversions, time arithmetic and record checks. No map I/O. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdlib.h>
#include <time.h>

#include "validation.h"

const char *const action_names[ORCHESTRA_ACTION_COUNT] = {
    [ORCHESTRA_ACTION_RUN] = "RUN",
    [ORCHESTRA_ACTION_SLEEP] = "SLEEP",
    [ORCHESTRA_ACTION_MIGRATE] = "MIGRATE",
    [ORCHESTRA_ACTION_THROTTLE] = "THROTTLE",
    [ORCHESTRA_ACTION_YIELD] = "YIELD"
};

const char *const controller_names[ORCHESTRA_CTRL_COUNT] = {
    "NORMAL", "DEGRADED", "SATURATED", "DISABLED", "ROLLBACK", "RECOVERY"
};

bool checked_add_u64(uint64_t a, uint64_t b, uint64_t *out)
{
    if (!out || UINT64_MAX - a < b)
        return false;
    *out = a + b;
    return true;
}

bool monotonic_ns(uint64_t *out)
{
    struct timespec ts;

    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0 || ts.tv_sec < 0)
        return false;
    if ((uint64_t)ts.tv_sec > UINT64_MAX / UINT64_C(1000000000))
        return false;
    return checked_add_u64((uint64_t)ts.tv_sec * UINT64_C(1000000000),
                           (uint64_t)ts.tv_nsec, out);
}

bool parse_u64(const char *text, uint64_t min, uint64_t max,
               uint64_t *out)
{
    char *end = NULL;
    unsigned long long value;

    if (!text || !out || !*text || isspace((unsigned char)text[0]) ||
        text[0] == '-')
        return false;
    errno = 0;
    value = strtoull(text, &end, 10);
    if (errno != 0 || end == text || *end != '\0' || value < min || value > max)
        return false;
    *out = (uint64_t)value;
    return true;
}

/* Only a signal-bound stream may recover from a short transport delay.
 * Direct CLI requests and malformed, zero or stale deadlines still fail. */
bool stream_sleep_elapsed(const struct options *opts, uint64_t now)
{
    return opts->stream && opts->require_signal &&
           opts->action == ORCHESTRA_ACTION_SLEEP && opts->not_before_ns &&
           opts->not_before_ns <= now &&
           now - opts->not_before_ns < opts->expiry_duration_ns &&
           now - opts->not_before_ns < BRIDGE_SIGNAL_MAX_AGE_NS;
}

bool canonical_to_wire(enum orchestra_action_id action, uint32_t *wire)
{
    if (!wire)
        return false;
    switch (action) {
    case ORCHESTRA_ACTION_RUN:      *wire = ORCHESTRA_ACTION_RUN; return true;
    case ORCHESTRA_ACTION_SLEEP:    *wire = ORCHESTRA_ACTION_SLEEP; return true;
    case ORCHESTRA_ACTION_MIGRATE:  *wire = ORCHESTRA_ACTION_MIGRATE; return true;
    case ORCHESTRA_ACTION_THROTTLE: *wire = ORCHESTRA_ACTION_THROTTLE; return true;
    case ORCHESTRA_ACTION_YIELD:    *wire = ORCHESTRA_ACTION_YIELD; return true;
    default: return false;
    }
}

bool valid_control(const struct bridge_control *control)
{
    if (!control)
        return false;
    return control->magic == ORCHESTRA_ABI_MAGIC &&
           control->abi_version == ORCHESTRA_ABI_VERSION &&
           control->value_size == sizeof(*control) &&
           control->scx_api_version == ORCHESTRA_SCX_API_VERSION &&
           control->scheduler_epoch != 0 &&
           control->controller_state < ORCHESTRA_CTRL_COUNT &&
           control->policy_mode < ORCHESTRA_POLICY_COUNT &&
           control->publication_status <= BRIDGE_PUB_MAP_FULL &&
           (control->capability_flags & BRIDGE_REQUIRED_CAPS) ==
               BRIDGE_REQUIRED_CAPS;
}

bool valid_policy_meta_v8(const struct orchestra_policy_meta_v8 *meta,
                          uint64_t epoch)
{
    if (!meta)
        return false;
    return meta->magic == ORCHESTRA_ABI_MAGIC &&
           meta->abi_version == ORCHESTRA_KERNEL_ABI_VERSION &&
           meta->value_size == sizeof(*meta) &&
           meta->policy_schema_version == ORCHESTRA_KERNEL_POLICY_SCHEMA_VERSION &&
           meta->active_bank < ORCHESTRA_KERNEL_POLICY_BANK_COUNT &&
           meta->entry_count <= ORCHESTRA_KERNEL_MAX_POLICY_STATES &&
           meta->scheduler_epoch == epoch &&
           (meta->capability_flags & ORCHESTRA_KERNEL_REQUIRED_CAPS) ==
               ORCHESTRA_KERNEL_REQUIRED_CAPS;
}

bool next_policy_generation(uint64_t current, uint64_t *next)
{
    if (!next || current == UINT64_MAX)
        return false;
    *next = current + 1;
    return *next != 0;
}

bool directive_equal(const struct bridge_directive *a,
                     const struct bridge_directive *b)
{
    if (!a || !b)
        return false;
    return a->abi_version == b->abi_version &&
           a->value_size == b->value_size && a->flags == b->flags &&
           a->scheduler_epoch == b->scheduler_epoch &&
           a->generation == b->generation &&
           memcmp(&a->identity, &b->identity, sizeof(a->identity)) == 0 &&
           a->action == b->action && a->target_cpu == b->target_cpu &&
           a->slice_ns == b->slice_ns &&
           a->not_before_ns == b->not_before_ns &&
           a->throttle_period_ns == b->throttle_period_ns &&
           a->throttle_budget_ns == b->throttle_budget_ns &&
           a->expiry_ns == b->expiry_ns &&
           a->controller_state == b->controller_state &&
           a->policy_mode == b->policy_mode &&
           a->policy_generation == b->policy_generation;
}

bool signal_equal(const struct bridge_signal_frame *a,
                  const struct bridge_signal_frame *b)
{
    /* The leading map lock is synchronization metadata, not payload. */
    if (!a || !b)
        return false;
    return memcmp((const uint8_t *)a + sizeof(a->lock),
                  (const uint8_t *)b + sizeof(b->lock),
                  sizeof(*a) - sizeof(a->lock)) == 0;
}

bool signal_permille_valid(uint32_t value)
{
    return value <= BRIDGE_SIGNAL_SCALE;
}

bool stream_signal_fields_valid(const struct bridge_stream_request *request)
{
    if (!request)
        return false;
    return (request->stream_flags &
            ~(BRIDGE_STREAM_F_PUBLISH_SIGNAL | BRIDGE_STREAM_F_REQUIRE_SIGNAL |
              BRIDGE_STREAM_F_SESSION)) == 0 &&
           request->signal_sequence != 0 &&
           request->signal_max_age_ns != 0 &&
           request->signal_max_age_ns <= BRIDGE_SIGNAL_MAX_AGE_NS &&
           request->signal_directive < ORCHESTRA_ACTION_COUNT &&
           request->signal_state_schema_version != 0 &&
           request->signal_prediction_used <= 1 &&
           signal_permille_valid(request->signal_confidence_permille) &&
           signal_permille_valid(request->signal_cpu_now_permille) &&
           signal_permille_valid(request->signal_cpu_pred_permille) &&
           signal_permille_valid(request->signal_decision_cpu_permille) &&
           signal_permille_valid(request->signal_memory_pressure_permille) &&
           signal_permille_valid(request->signal_thermal_permille) &&
           signal_permille_valid(request->signal_s1_permille) &&
           signal_permille_valid(request->signal_s2_permille) &&
           signal_permille_valid(request->signal_s3_permille) &&
           signal_permille_valid(request->signal_s4_permille) &&
           signal_permille_valid(request->signal_q_permille);
}
