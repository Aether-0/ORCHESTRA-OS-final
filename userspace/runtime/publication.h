/* SPDX-License-Identifier: MIT */
#ifndef ORCHESTRA_RUNTIME_PUBLICATION_H
#define ORCHESTRA_RUNTIME_PUBLICATION_H

#include "types.h"

void signal_diagnostic_increment(_Atomic uint64_t *counter);
frame_read_result_t read_verified_frame_with_diagnostics(
    const signal_bus_t *bus, signal_reader_gates_t *gates,
    const uint8_t master[MASTER_KEY_SIZE], uint64_t last_sequence,
    signal_payload_t *out, signal_reader_diagnostics_t *diagnostics);
bool payload_fields_valid(const signal_payload_t *payload);
signal_publish_result_t publish_frame(signal_bus_t *bus,
                                      signal_reader_gates_t *gates,
                                      const signal_payload_t *payload,
                                      const uint8_t master[MASTER_KEY_SIZE],
                                      bool tamper);

#endif
