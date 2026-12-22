/* SPDX-License-Identifier: MIT */
/* Big-endian numeric fields shared by signal and policy codecs. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <string.h>

#include "wire.h"

void wire_put_u32(uint8_t **cursor, uint32_t value) {
    (*cursor)[0] = (uint8_t)(value >> 24);
    (*cursor)[1] = (uint8_t)(value >> 16);
    (*cursor)[2] = (uint8_t)(value >> 8);
    (*cursor)[3] = (uint8_t)value;
    *cursor += 4;
}

void wire_put_u64(uint8_t **cursor, uint64_t value) {
    for (int shift = 56; shift >= 0; shift -= 8) {
        *(*cursor)++ = (uint8_t)(value >> shift);
    }
}

void wire_put_double(uint8_t **cursor, double value) {
    uint64_t bits;
    _Static_assert(sizeof(bits) == sizeof(value), "binary64 storage required");
    memcpy(&bits, &value, sizeof(bits));
    wire_put_u64(cursor, bits);
}

uint32_t wire_get_u32(const uint8_t **cursor) {
    uint32_t value = ((uint32_t)(*cursor)[0] << 24)
                   | ((uint32_t)(*cursor)[1] << 16)
                   | ((uint32_t)(*cursor)[2] << 8)
                   | (uint32_t)(*cursor)[3];
    *cursor += 4;
    return value;
}

uint64_t wire_get_u64(const uint8_t **cursor) {
    uint64_t value = 0;
    for (int i = 0; i < 8; ++i) value = (value << 8) | (*cursor)[i];
    *cursor += 8;
    return value;
}

double wire_get_double(const uint8_t **cursor) {
    uint64_t bits = wire_get_u64(cursor);
    double value;
    memcpy(&value, &bits, sizeof(value));
    return value;
}
