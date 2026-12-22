/* SPDX-License-Identifier: MIT */
#ifndef ORCHESTRA_RUNTIME_INTEGRITY_H
#define ORCHESTRA_RUNTIME_INTEGRITY_H

#include "model.h"

void hmac_sha256(const uint8_t *key, size_t key_len,
                 const uint8_t *data, size_t data_len,
                 uint8_t out[32]);
bool constant_time_equal(const uint8_t *a, const uint8_t *b, size_t n);
void policy_sha256(const double qtable[QTABLE_SIZE], uint8_t out[32]);
bool random_key(uint8_t key[MASTER_KEY_SIZE]);

#endif
