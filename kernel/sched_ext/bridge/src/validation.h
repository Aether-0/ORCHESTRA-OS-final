/* SPDX-License-Identifier: GPL-2.0 */
#ifndef ORCHESTRA_BRIDGE_VALIDATION_H
#define ORCHESTRA_BRIDGE_VALIDATION_H

#include "types.h"

bool parse_u64(const char *text, uint64_t min, uint64_t max,
               uint64_t *out);
bool valid_control(const struct bridge_control *control);
bool monotonic_ns(uint64_t *out);
bool valid_policy_meta_v8(const struct orchestra_policy_meta_v8 *meta,
                          uint64_t epoch);
bool next_policy_generation(uint64_t current, uint64_t *next);
bool checked_add_u64(uint64_t a, uint64_t b, uint64_t *out);
bool stream_sleep_elapsed(const struct options *opts, uint64_t now);
bool canonical_to_wire(enum orchestra_action_id action, uint32_t *wire);
bool directive_equal(const struct bridge_directive *a,
                     const struct bridge_directive *b);
bool signal_equal(const struct bridge_signal_frame *a,
                  const struct bridge_signal_frame *b);
bool signal_permille_valid(uint32_t value);
bool stream_signal_fields_valid(const struct bridge_stream_request *request);

#endif
