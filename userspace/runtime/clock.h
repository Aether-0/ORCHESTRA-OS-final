/* SPDX-License-Identifier: MIT */
#ifndef ORCHESTRA_RUNTIME_CLOCK_H
#define ORCHESTRA_RUNTIME_CLOCK_H

#include <stdint.h>
#include <stdbool.h>

void sleep_ms(int ms);
bool stop_requested(void);
uint64_t monotonic_ns(void);
void sleep_until_ns(uint64_t deadline_ns);
void install_stop_handlers(void);

#endif
