/* SPDX-License-Identifier: MIT */
/* Bounded decision inputs, state buckets and coordination arithmetic. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <math.h>

#include "model_math.h"

double clamp01(double x) {
    if (!isfinite(x)) return 0.0;
    if (x < 0.0) return 0.0;
    if (x > 1.0) return 1.0;
    return x;
}

action_t directive_from_signal(double cpu_pred, double memory, double thermal) {
    if (thermal > 0.90 || cpu_pred > 0.94) return ACT_THROTTLE;
    if (cpu_pred > 0.82 || memory > 0.90) return ACT_MIGRATE;
    if (cpu_pred > 0.68) return ACT_YIELD;
    if (cpu_pred < 0.20) return ACT_SLEEP;
    return ACT_RUN;
}

static int cpu_bucket(double cpu) {
    if (cpu < 0.20) return 0;
    if (cpu <= 0.68) return 1;
    if (cpu <= 0.82) return 2;
    if (cpu <= 0.94) return 3;
    return 4;
}

static int memory_bucket(double memory) {
    return memory > 0.90 ? 1 : 0;
}

static int thermal_bucket(double thermal) {
    if (thermal < 0.70) return 0;
    if (thermal <= 0.90) return 1;
    return 2;
}

int state_index(double cpu, double memory, double thermal) {
    int cpu_state = cpu_bucket(cpu);
    int memory_state = memory_bucket(memory);
    return (cpu_state * MEMORY_BUCKETS + memory_state) * THERMAL_BUCKETS
         + thermal_bucket(thermal);
}

int qindex(int state, int action) { return state * ACTION_COUNT + action; }

double epsilon_for_sequence(uint64_t sequence) {
    double eps = EPSILON_START * pow(EPSILON_DECAY, (double)sequence);
    return eps < EPSILON_MIN ? EPSILON_MIN : eps;
}

double decision_cpu_value(run_mode_t mode, double cpu_now,
                          double cpu_pred, double confidence,
                          uint32_t *prediction_used) {
    bool use_prediction = mode == MODE_ORCHESTRA
                       && isfinite(confidence)
                       && confidence >= PREDICTION_CONFIDENCE_MIN;
    *prediction_used = use_prediction ? 1u : 0u;
    return clamp01(use_prediction ? cpu_pred : cpu_now);
}

double normalized_geometric_mean(const double *factors, size_t count) {
    if (count == 0) return 1.0;
    double log_sum = 0.0;
    for (size_t i = 0; i < count; ++i) {
        double factor = clamp01(factors[i]);
        if (factor <= 0.0) return 0.0;
        log_sum += log(factor);
    }
    return clamp01(exp(log_sum / (double)count));
}
