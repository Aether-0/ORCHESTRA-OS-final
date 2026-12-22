/* SPDX-License-Identifier: MIT */
#ifndef ORCHESTRA_RUNTIME_PREDICTION_H
#define ORCHESTRA_RUNTIME_PREDICTION_H

#include "model.h"

bool read_cpu_sample(cpu_sample_t *s);
double cpu_usage_between(const cpu_sample_t *a, const cpu_sample_t *b);
double read_memory_pressure(void);
double robust_noise_sigma(const double *x, int n);
double calibrate_fixed_gain(const double *x, int n);
double evaluate_fixed_gain_held_out(const double *calibration,
                                    int calibration_count,
                                    const double *evaluation,
                                    int evaluation_count,
                                    double gain);
double calibrated_prediction_confidence(double absolute_error,
                                         double held_out_mse,
                                         double observation_sigma);
int collect_calibration_trace(double samples[MAX_CAL_SAMPLES], int seconds);

#endif
