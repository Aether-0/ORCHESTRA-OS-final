/* SPDX-License-Identifier: MIT */
/* Validate command line options before starting an experiment. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "experiment.h"

static void usage(const char *prog) {
    fprintf(stderr,
        "Usage: %s [options]\n"
        "  --workers N          total real processes, 4..64 (default %d)\n"
        "  --rt-exempt N        hard-RT bypass processes (default %d)\n"
        "  --duration SEC       run time, 0 until Ctrl+C (default %d)\n"
        "  --interval-ms MS     signal tick, 50..2000 (default %d)\n"
        "  --calibration SEC    pre-run calibration trace (default %d)\n"
        "  --mode orchestra     paper adaptive mode (default)\n"
        "  --mode baseline      instrumented observed-state reactive reference\n"
        "  --tamper-every N     corrupt each Nth signal; 0 disables\n"
        "  --seed N             worker-policy RNG seed; 0 selects and records one\n"
        "  --policy-mode MODE   train|adapt|evaluate (default train)\n"
        "  --policy-in PATH     load policy file\n"
        "  --policy-out PATH    save policy file at exit\n"
        "  --prepare-bridge     verify kernel worker identities before the first tick\n"
        "  --kernel-bridge PATH publish decisions through bridge --stream; disables userspace action emulation\n"
        "  --help\n",
        prog, DEFAULT_WORKERS, DEFAULT_RT_EXEMPT, DEFAULT_DURATION_SEC,
        DEFAULT_INTERVAL_MS, DEFAULT_CALIBRATION_SEC);
}

static bool parse_int_arg(const char *text, int *out) {
    if (text == NULL || *text == '\0' || isspace((unsigned char)*text))
        return false;
    char *end = NULL;
    errno = 0;
    long value = strtol(text, &end, 10);
    if (errno != 0 || end == text || *end != '\0' || value < INT_MIN || value > INT_MAX)
        return false;
    *out = (int)value;
    return true;
}

static bool parse_u64_arg(const char *text, uint64_t *out) {
    if (text == NULL || *text == '\0' || text[0] == '-' ||
        isspace((unsigned char)*text))
        return false;
    char *end = NULL;
    errno = 0;
    unsigned long long value = strtoull(text, &end, 10);
    if (errno != 0 || end == text || *end != '\0') return false;
    *out = (uint64_t)value;
    return true;
}

int main(int argc, char **argv) {
    run_options_t opts = {
        .worker_count = DEFAULT_WORKERS,
        .rt_exempt = DEFAULT_RT_EXEMPT,
        .duration_sec = DEFAULT_DURATION_SEC,
        .interval_ms = DEFAULT_INTERVAL_MS,
        .calibration_sec = DEFAULT_CALIBRATION_SEC,
        .mode = MODE_ORCHESTRA,
        .policy_mode = POLICY_MODE_TRAIN,
    };

    for (int i = 1; i < argc; ++i) {
        if (!strcmp(argv[i], "--workers") && i + 1 < argc) {
            if (!parse_int_arg(argv[++i], &opts.worker_count)) { usage(argv[0]); return 2; }
        } else if (!strcmp(argv[i], "--rt-exempt") && i + 1 < argc) {
            if (!parse_int_arg(argv[++i], &opts.rt_exempt)) { usage(argv[0]); return 2; }
        } else if (!strcmp(argv[i], "--duration") && i + 1 < argc) {
            if (!parse_int_arg(argv[++i], &opts.duration_sec)) { usage(argv[0]); return 2; }
        } else if (!strcmp(argv[i], "--interval-ms") && i + 1 < argc) {
            if (!parse_int_arg(argv[++i], &opts.interval_ms)) { usage(argv[0]); return 2; }
        } else if (!strcmp(argv[i], "--calibration") && i + 1 < argc) {
            if (!parse_int_arg(argv[++i], &opts.calibration_sec)) { usage(argv[0]); return 2; }
        } else if (!strcmp(argv[i], "--tamper-every") && i + 1 < argc) {
            if (!parse_int_arg(argv[++i], &opts.tamper_every)) { usage(argv[0]); return 2; }
        } else if (!strcmp(argv[i], "--seed") && i + 1 < argc) {
            if (!parse_u64_arg(argv[++i], &opts.requested_seed)) { usage(argv[0]); return 2; }
        } else if (!strcmp(argv[i], "--mode") && i + 1 < argc) {
            const char *m = argv[++i];
            if (!strcmp(m, "orchestra")) opts.mode = MODE_ORCHESTRA;
            else if (!strcmp(m, "baseline")) opts.mode = MODE_BASELINE;
            else { usage(argv[0]); return 2; }
        } else if (!strcmp(argv[i], "--policy-mode") && i + 1 < argc) {
            const char *pm = argv[++i];
            if (!strcmp(pm, "train")) opts.policy_mode = POLICY_MODE_TRAIN;
            else if (!strcmp(pm, "adapt")) opts.policy_mode = POLICY_MODE_ADAPT;
            else if (!strcmp(pm, "evaluate")) opts.policy_mode = POLICY_MODE_EVALUATE;
            else { usage(argv[0]); return 2; }
        } else if (!strcmp(argv[i], "--policy-in") && i + 1 < argc) {
            opts.policy_in_path = argv[++i];
        } else if (!strcmp(argv[i], "--policy-out") && i + 1 < argc) {
            opts.policy_out_path = argv[++i];
        } else if (!strcmp(argv[i], "--kernel-bridge") && i + 1 < argc) {
            opts.kernel_bridge_path = argv[++i];
        } else if (!strcmp(argv[i], "--prepare-bridge")) {
            opts.prepare_bridge = true;
        } else if (!strcmp(argv[i], "--help")) { usage(argv[0]); return 0; }
        else { usage(argv[0]); return 2; }
    }

    if ((opts.prepare_bridge && !opts.kernel_bridge_path) ||
        opts.worker_count < 4 || opts.worker_count > MAX_WORKERS ||
        opts.rt_exempt < 0 || opts.rt_exempt >= opts.worker_count ||
        opts.duration_sec < 0 || opts.interval_ms < 50 || opts.interval_ms > 2000 ||
        opts.calibration_sec < 1 || opts.tamper_every < 0) {
        usage(argv[0]);
        return 2;
    }
    return run_experiment(&opts);
}
