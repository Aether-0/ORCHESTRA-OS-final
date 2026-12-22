/* SPDX-License-Identifier: MIT */
#ifndef ORCHESTRA_RUNTIME_WIRE_H
#define ORCHESTRA_RUNTIME_WIRE_H

#include <stdint.h>

void wire_put_u32(uint8_t **cursor, uint32_t value);
void wire_put_u64(uint8_t **cursor, uint64_t value);
void wire_put_double(uint8_t **cursor, double value);
uint32_t wire_get_u32(const uint8_t **cursor);
uint64_t wire_get_u64(const uint8_t **cursor);
double wire_get_double(const uint8_t **cursor);

#endif
