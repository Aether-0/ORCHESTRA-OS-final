/* SPDX-License-Identifier: MIT */
#ifndef ORCHESTRA_RUNTIME_MODEL_MATH_H
#define ORCHESTRA_RUNTIME_MODEL_MATH_H

#include "model.h"

double clamp01(double x);
int state_index(double cpu, double memory, double thermal);
int qindex(int state, int action);
double epsilon_for_sequence(uint64_t sequence);
double normalized_geometric_mean(const double *factors, size_t count);
action_t directive_from_signal(double cpu_pred, double memory, double thermal);
double decision_cpu_value(run_mode_t mode, double cpu_now,
                          double cpu_pred, double confidence,
                          uint32_t *prediction_used);

#endif
