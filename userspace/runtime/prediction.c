/* SPDX-License-Identifier: MIT */
/* Collect Linux pressure observations and calibrate the fixed-gain predictor. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <inttypes.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "prediction.h"
#include "clock.h"
#include "model_math.h"

bool read_cpu_sample(cpu_sample_t *s) {
    FILE *f = fopen("/proc/stat", "r");
    if (!f) return false;
    cpu_sample_t parsed = {0};
    char label[16];
    int n = fscanf(f,
                   "%15s %" SCNu64 " %" SCNu64 " %" SCNu64 " %" SCNu64
                   " %" SCNu64 " %" SCNu64 " %" SCNu64 " %" SCNu64,
                   label, &parsed.user, &parsed.nice, &parsed.system,
                   &parsed.idle, &parsed.iowait, &parsed.irq,
                   &parsed.softirq, &parsed.steal);
    fclose(f);
    if (n != 9 || strcmp(label, "cpu") != 0) return false;
    *s = parsed;
    return true;
}

double cpu_usage_between(const cpu_sample_t *a, const cpu_sample_t *b) {
    uint64_t idle_a = a->idle + a->iowait;
    uint64_t idle_b = b->idle + b->iowait;
    uint64_t non_a = a->user + a->nice + a->system + a->irq + a->softirq + a->steal;
    uint64_t non_b = b->user + b->nice + b->system + b->irq + b->softirq + b->steal;
    uint64_t total_a = idle_a + non_a;
    uint64_t total_b = idle_b + non_b;
    if (total_b <= total_a || idle_b < idle_a) return 0.0;
    uint64_t total_delta = total_b - total_a;
    uint64_t idle_delta = idle_b - idle_a;
    if (idle_delta >= total_delta) return 0.0;
    return clamp01((double)(total_delta - idle_delta) / (double)total_delta);
}

double read_memory_pressure(void) {
    FILE *f = fopen("/proc/meminfo", "r");
    if (!f) return 0.0;
    char key[64], unit[16];
    unsigned long long value, total = 0, available = 0;
    while (fscanf(f, "%63s %llu %15s", key, &value, unit) == 3) {
        if (strcmp(key, "MemTotal:") == 0) total = value;
        else if (strcmp(key, "MemAvailable:") == 0) available = value;
        if (total && available) break;
    }
    fclose(f);
    return total ? clamp01(1.0 - (double)available / (double)total) : 0.0;
}

static int compare_double(const void *a, const void *b) {
    double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}

static double median(double *x, int n) {
    qsort(x, (size_t)n, sizeof(double), compare_double);
    return n % 2 ? x[n/2] : 0.5 * (x[n/2 - 1] + x[n/2]);
}

double robust_noise_sigma(const double *x, int n) {
    if (n < 4) return 0.02;
    double diffs[MAX_CAL_SAMPLES], absdev[MAX_CAL_SAMPLES];
    int m = n - 1;
    for (int i = 0; i < m; ++i) diffs[i] = x[i+1] - x[i];
    double copy[MAX_CAL_SAMPLES];
    memcpy(copy, diffs, (size_t)m * sizeof(double));
    double med = median(copy, m);
    for (int i = 0; i < m; ++i) absdev[i] = fabs(diffs[i] - med);
    double mad = median(absdev, m);
    return fmax(0.001, mad * 1.4826 / sqrt(2.0));
}

double calibrate_fixed_gain(const double *x, int n) {
    if (n < 4) return 0.90;
    double best_gain = 0.90, best_mse = HUGE_VAL;
    for (int gi = 1; gi <= 99; ++gi) {
        double k = gi / 100.0;
        double estimate = x[0];
        double sum = 0.0;
        int count = 0;
        for (int i = 1; i < n; ++i) {
            double forecast = estimate;
            double e = x[i] - forecast;
            sum += e * e;
            count++;
            estimate = estimate + k * e;
        }
        double mse = sum / fmax(1, count);
        if (mse < best_mse) { best_mse = mse; best_gain = k; }
    }
    return best_gain;
}

static int calibration_sample_target(int seconds) {
    if (seconds <= 0) return 0;
    uint64_t requested = (uint64_t)(unsigned int)seconds * UINT64_C(20);
    return requested > MAX_CAL_SAMPLES ? MAX_CAL_SAMPLES : (int)requested;
}

double evaluate_fixed_gain_held_out(const double *calibration,
                                    int calibration_count,
                                    const double *evaluation,
                                    int evaluation_count,
                                    double gain) {
    if (calibration_count <= 0 || evaluation_count <= 0 ||
        !isfinite(gain) || gain <= 0.0 || gain >= 1.0)
        return HUGE_VAL;
    double estimate = calibration[calibration_count - 1];
    double sum = 0.0;
    for (int i = 0; i < evaluation_count; ++i) {
        /* Score the forecast before incorporating the held-out observation. */
        double error = evaluation[i] - estimate;
        sum += error * error;
        estimate += gain * error;
    }
    return sum / (double)evaluation_count;
}

/* Convert one-step error into a bounded validity score using only error scale
 * measured on the held-out calibration suffix.  This is deliberately not an
 * online covariance estimator: no runtime sample mutates the calibrated scale. */
double calibrated_prediction_confidence(double absolute_error,
                                        double held_out_mse,
                                        double observation_sigma) {
    if (!isfinite(absolute_error) || absolute_error < 0.0 ||
        !isfinite(held_out_mse) || held_out_mse < 0.0 ||
        !isfinite(observation_sigma) || observation_sigma <= 0.0)
        return 0.0;
    double scale = fmax(sqrt(held_out_mse), observation_sigma);
    scale = fmax(scale, 0.001);
    double normalized = absolute_error / scale;
    if (!isfinite(normalized) || normalized >= 8.0) return 0.0;
    return clamp01(exp(-0.5 * normalized * normalized));
}

int collect_calibration_trace(double samples[MAX_CAL_SAMPLES], int seconds) {
    cpu_sample_t prev, cur;
    if (!read_cpu_sample(&prev)) return 0;
    int target = calibration_sample_target(seconds);
    int n = 0;
    while (n < target && !stop_requested()) {
        sleep_ms(50);
        if (!read_cpu_sample(&cur)) continue;
        samples[n++] = cpu_usage_between(&prev, &cur);
        prev = cur;
    }
    return n;
}
