/* SPDX-License-Identifier: GPL-2.0 */
/* Parse CLI arguments and enforce privileges before dispatch. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <limits.h>
#include <stdio.h>
#include <strings.h>
#include <unistd.h>

#include "maps.h"
#include "policy.h"
#include "publication.h"
#include "status.h"
#include "stream.h"
#include "tasks.h"
#include "validation.h"

static bool parse_u32(const char *text, uint32_t min, uint32_t max,
                      uint32_t *out)
{
    uint64_t value;

    if (!parse_u64(text, min, max, &value))
        return false;
    *out = (uint32_t)value;
    return true;
}

static bool parse_action(const char *text, enum orchestra_action_id *action)
{
    uint32_t i;

    if (!text || !action)
        return false;
    for (i = 0; i < ORCHESTRA_ACTION_COUNT; i++) {
        if (action_names[i] && strcasecmp(text, action_names[i]) == 0) {
            *action = (enum orchestra_action_id)i;
            return true;
        }
    }
    return false;
}

static bool parse_controller(const char *text, uint32_t *state)
{
    uint32_t i;

    if (!text || !state)
        return false;
    for (i = 0; i < ORCHESTRA_CTRL_COUNT; i++) {
        if (strcasecmp(text, controller_names[i]) == 0) {
            *state = i;
            return true;
        }
    }
    return false;
}

static void usage(const char *program)
{
    fprintf(stderr,
        "Usage: %s COMMAND [OPTIONS]\n"
        "  --status [--target-pid TID]\n"
        "  --stream   (binary canonical-engine request/response stream)\n"
        "  --policy-entry --policy-state-index N --action RUN|SLEEP|MIGRATE|THROTTLE|YIELD\n"
        "      [--policy-commit] [--policy-mode ID] [--controller-state STATE]\n"
        "  --policy-commit   (atomically activate the inactive v8 policy bank)\n"
        "  --policy-abort    (restore the inactive bank from the active bank)\n"
        "  --publish --action RUN|SLEEP|MIGRATE|THROTTLE|YIELD --target-pid TID\n"
        "      [--target-cpu CPU] [--slice-ns NS] [--not-before-ns MONO_NS]\n"
        "      [--throttle-period-ns NS] [--throttle-budget-ns NS]\n"
        "      [--expiry-ns DURATION_NS] [--lease-ns NS] [--dry-run]\n"
        "      [--controller-state STATE] [--policy-mode ID] [--policy-generation N]\n"
        "      [--require-signal]\n"
        "  --signal-publish --signal-sequence N\n"
        "      [--signal-max-age-ns NS] [--signal-tier N] [--signal-source-id N]\n"
        "      [--signal-key-epoch N] [--signal-directive ACTION]\n"
        "      [--signal-state-schema-version N] [--signal-prediction-used 0|1]\n"
        "      [--signal-confidence-permille N] [--signal-cpu-now-permille N]\n"
        "      [--signal-cpu-pred-permille N] [--signal-decision-cpu-permille N]\n"
        "      [--signal-memory-pressure-permille N] [--signal-thermal-permille N]\n"
        "      [--signal-s1-permille N] [--signal-s2-permille N]\n"
        "      [--signal-s3-permille N] [--signal-s4-permille N]\n"
        "      [--signal-q-permille N]\n"
        "  --clear [--target-pid TID]\n"
        "  --opt-in --target-pid TID   (identity admission only; exact TID)\n"
        "  --pin-maps --control-map-id ID --directive-map-id ID\n"
        "      --identity-map-id ID --task-map-id ID --task-telemetry-map-id ID\n"
        "      --telemetry-map-id ID --defer-timer-map-id ID --signal-map-id ID\n"
        "      --runtime-v8-map-id ID --policy-meta-v8-map-id ID\n"
        "      --policy-entry-v8-map-id ID --task-v8-map-id ID\n"
        "      --diag-v8-map-id ID --tel-v8-map-id ID\n"
        "      --coord-v10-map-id ID --coord-cpu-v10-map-id ID\n"
        "      --controller-v10-map-id ID --controller-tel-v10-map-id ID\n"
        "      --runtime-v10-map-id ID --task-coord-v10-map-id ID\n"
        "      (timer map must already be pinned before attach; use orchestra_loader)\n",
        program);
}

static bool need_value(int argc, char **argv, int *index, const char **value)
{
    if (!argv || !index || !value || *index < 0 || *index + 1 >= argc)
        return false;
    *value = argv[++*index];
    return true;
}

static bool parse_options(int argc, char **argv, struct options *opts)
{
    int i;
    unsigned int commands = 0;

    if (argc < 1 || !argv || !opts)
        return false;
    memset(opts, 0, sizeof(*opts));
    opts->action = ORCHESTRA_ACTION_RUN;
    opts->target_cpu = ORCHESTRA_CPU_ANY;
    opts->expiry_duration_ns = DEFAULT_EXPIRY_NS;
    opts->lease_ns = DEFAULT_LEASE_NS;
    opts->controller_state = ORCHESTRA_CTRL_NORMAL;
    opts->policy_mode = ORCHESTRA_POLICY_EVALUATE;
    opts->signal_max_age_ns = DEFAULT_SIGNAL_MAX_AGE_NS;
    opts->signal_directive = ORCHESTRA_ACTION_RUN;
    opts->signal_state_schema_version = 1;
    opts->signal_confidence_permille = BRIDGE_SIGNAL_SCALE;
    opts->signal_cpu_now_permille = BRIDGE_SIGNAL_SCALE;
    opts->signal_cpu_pred_permille = BRIDGE_SIGNAL_SCALE;
    opts->signal_decision_cpu_permille = BRIDGE_SIGNAL_SCALE;
    opts->signal_memory_pressure_permille = BRIDGE_SIGNAL_SCALE;
    opts->signal_thermal_permille = BRIDGE_SIGNAL_SCALE;
    opts->signal_s1_permille = BRIDGE_SIGNAL_SCALE;
    opts->signal_s2_permille = BRIDGE_SIGNAL_SCALE;
    opts->signal_s3_permille = BRIDGE_SIGNAL_SCALE;
    opts->signal_s4_permille = BRIDGE_SIGNAL_SCALE;
    opts->signal_q_permille = BRIDGE_SIGNAL_SCALE;

    for (i = 1; i < argc; i++) {
        const char *value = NULL;
        uint32_t parsed32;

        if (!argv[i])
            return false;
        if (strcmp(argv[i], "--status") == 0) opts->status = true;
        else if (strcmp(argv[i], "--publish") == 0) opts->publish = true;
        else if (strcmp(argv[i], "--policy-entry") == 0) opts->policy_entry = true;
        else if (strcmp(argv[i], "--policy-commit") == 0) opts->policy_commit = true;
        else if (strcmp(argv[i], "--policy-abort") == 0) opts->policy_abort = true;
        else if (strcmp(argv[i], "--signal-publish") == 0) opts->signal_publish = true;
        else if (strcmp(argv[i], "--clear") == 0) opts->clear = true;
        else if (strcmp(argv[i], "--opt-in") == 0) opts->opt_in = true;
        else if (strcmp(argv[i], "--pin-maps") == 0) opts->pin_maps = true;
        else if (strcmp(argv[i], "--stream") == 0) opts->stream = true;
        else if (strcmp(argv[i], "--dry-run") == 0) opts->dry_run = true;
        else if (strcmp(argv[i], "--require-signal") == 0) opts->require_signal = true;
        else if (strcmp(argv[i], "--help") == 0) return false;
        else if (strcmp(argv[i], "--action") == 0) {
            if (!need_value(argc, argv, &i, &value) || !parse_action(value, &opts->action))
                return false;
            opts->action_set = true;
        } else if (strcmp(argv[i], "--target-pid") == 0) {
            if (!need_value(argc, argv, &i, &value) ||
                !parse_u32(value, 1, INT32_MAX, &opts->target_tid))
                return false;
            opts->target_set = true;
        } else if (strcmp(argv[i], "--target-cpu") == 0) {
            if (!need_value(argc, argv, &i, &value) ||
                !parse_u32(value, 0, UINT32_MAX - 1, &opts->target_cpu))
                return false;
        } else if (strcmp(argv[i], "--policy-state-index") == 0) {
            if (!need_value(argc, argv, &i, &value) ||
                !parse_u32(value, 0, ORCHESTRA_KERNEL_MAX_POLICY_STATES - 1,
                           &opts->policy_state_index))
                return false;
            opts->policy_state_set = true;
        } else if (strcmp(argv[i], "--slice-ns") == 0) {
            if (!need_value(argc, argv, &i, &value) ||
                !parse_u64(value, 0, BRIDGE_SLICE_MAX_NS, &opts->slice_ns))
                return false;
        } else if (strcmp(argv[i], "--not-before-ns") == 0) {
            if (!need_value(argc, argv, &i, &value) ||
                !parse_u64(value, 1, UINT64_MAX, &opts->not_before_ns))
                return false;
        } else if (strcmp(argv[i], "--throttle-period-ns") == 0 ||
                   strcmp(argv[i], "--throttle-interval-ns") == 0) {
            if (!need_value(argc, argv, &i, &value) ||
                !parse_u64(value, 1, BRIDGE_THROTTLE_MAX_NS,
                           &opts->throttle_period_ns))
                return false;
        } else if (strcmp(argv[i], "--throttle-budget-ns") == 0) {
            if (!need_value(argc, argv, &i, &value) ||
                !parse_u64(value, 1, BRIDGE_THROTTLE_MAX_NS,
                           &opts->throttle_budget_ns))
                return false;
        } else if (strcmp(argv[i], "--expiry-ns") == 0) {
            if (!need_value(argc, argv, &i, &value) ||
                !parse_u64(value, 1, BRIDGE_EXPIRY_MAX_NS,
                           &opts->expiry_duration_ns))
                return false;
        } else if (strcmp(argv[i], "--lease-ns") == 0) {
            if (!need_value(argc, argv, &i, &value) ||
                !parse_u64(value, 1, BRIDGE_LEASE_MAX_NS, &opts->lease_ns))
                return false;
        } else if (strcmp(argv[i], "--controller-state") == 0) {
            if (!need_value(argc, argv, &i, &value) ||
                !parse_controller(value, &opts->controller_state))
                return false;
            opts->controller_set = true;
        } else if (strcmp(argv[i], "--policy-mode") == 0) {
            if (!need_value(argc, argv, &i, &value) ||
                !parse_u32(value, 0, ORCHESTRA_POLICY_COUNT - 1, &opts->policy_mode))
                return false;
            opts->policy_mode_set = true;
        } else if (strcmp(argv[i], "--policy-generation") == 0) {
            if (!need_value(argc, argv, &i, &value) ||
                !parse_u64(value, 0, UINT64_MAX, &opts->policy_generation))
                return false;
            opts->policy_generation_set = true;
        } else if (strcmp(argv[i], "--signal-sequence") == 0) {
            if (!need_value(argc, argv, &i, &value) ||
                !parse_u64(value, 1, UINT64_MAX, &opts->signal_sequence))
                return false;
        } else if (strcmp(argv[i], "--signal-max-age-ns") == 0) {
            if (!need_value(argc, argv, &i, &value) ||
                !parse_u64(value, 1, BRIDGE_SIGNAL_MAX_AGE_NS,
                           &opts->signal_max_age_ns))
                return false;
        } else if (strcmp(argv[i], "--signal-tier") == 0) {
            if (!need_value(argc, argv, &i, &value) ||
                !parse_u32(value, 0, UINT32_MAX, &opts->signal_tier))
                return false;
        } else if (strcmp(argv[i], "--signal-source-id") == 0) {
            if (!need_value(argc, argv, &i, &value) ||
                !parse_u32(value, 0, UINT32_MAX, &opts->signal_source_id))
                return false;
        } else if (strcmp(argv[i], "--signal-key-epoch") == 0) {
            if (!need_value(argc, argv, &i, &value) ||
                !parse_u32(value, 0, UINT32_MAX, &opts->signal_key_epoch))
                return false;
        } else if (strcmp(argv[i], "--signal-directive") == 0) {
            enum orchestra_action_id action;
            if (!need_value(argc, argv, &i, &value) ||
                !parse_action(value, &action))
                return false;
            opts->signal_directive = (uint32_t)action;
        } else if (strcmp(argv[i], "--signal-state-schema-version") == 0) {
            if (!need_value(argc, argv, &i, &value) ||
                !parse_u32(value, 1, UINT32_MAX,
                           &opts->signal_state_schema_version))
                return false;
        } else if (strcmp(argv[i], "--signal-prediction-used") == 0) {
            if (!need_value(argc, argv, &i, &value) ||
                !parse_u32(value, 0, 1, &opts->signal_prediction_used))
                return false;
        } else if (strcmp(argv[i], "--signal-confidence-permille") == 0) {
            if (!need_value(argc, argv, &i, &value) ||
                !parse_u32(value, 0, BRIDGE_SIGNAL_SCALE,
                           &opts->signal_confidence_permille))
                return false;
        } else if (strcmp(argv[i], "--signal-cpu-now-permille") == 0) {
            if (!need_value(argc, argv, &i, &value) ||
                !parse_u32(value, 0, BRIDGE_SIGNAL_SCALE,
                           &opts->signal_cpu_now_permille))
                return false;
        } else if (strcmp(argv[i], "--signal-cpu-pred-permille") == 0) {
            if (!need_value(argc, argv, &i, &value) ||
                !parse_u32(value, 0, BRIDGE_SIGNAL_SCALE,
                           &opts->signal_cpu_pred_permille))
                return false;
        } else if (strcmp(argv[i], "--signal-decision-cpu-permille") == 0) {
            if (!need_value(argc, argv, &i, &value) ||
                !parse_u32(value, 0, BRIDGE_SIGNAL_SCALE,
                           &opts->signal_decision_cpu_permille))
                return false;
        } else if (strcmp(argv[i], "--signal-memory-pressure-permille") == 0) {
            if (!need_value(argc, argv, &i, &value) ||
                !parse_u32(value, 0, BRIDGE_SIGNAL_SCALE,
                           &opts->signal_memory_pressure_permille))
                return false;
        } else if (strcmp(argv[i], "--signal-thermal-permille") == 0) {
            if (!need_value(argc, argv, &i, &value) ||
                !parse_u32(value, 0, BRIDGE_SIGNAL_SCALE,
                           &opts->signal_thermal_permille))
                return false;
        } else if (strcmp(argv[i], "--signal-s1-permille") == 0) {
            if (!need_value(argc, argv, &i, &value) ||
                !parse_u32(value, 0, BRIDGE_SIGNAL_SCALE,
                           &opts->signal_s1_permille))
                return false;
        } else if (strcmp(argv[i], "--signal-s2-permille") == 0) {
            if (!need_value(argc, argv, &i, &value) ||
                !parse_u32(value, 0, BRIDGE_SIGNAL_SCALE,
                           &opts->signal_s2_permille))
                return false;
        } else if (strcmp(argv[i], "--signal-s3-permille") == 0) {
            if (!need_value(argc, argv, &i, &value) ||
                !parse_u32(value, 0, BRIDGE_SIGNAL_SCALE,
                           &opts->signal_s3_permille))
                return false;
        } else if (strcmp(argv[i], "--signal-s4-permille") == 0) {
            if (!need_value(argc, argv, &i, &value) ||
                !parse_u32(value, 0, BRIDGE_SIGNAL_SCALE,
                           &opts->signal_s4_permille))
                return false;
        } else if (strcmp(argv[i], "--signal-q-permille") == 0) {
            if (!need_value(argc, argv, &i, &value) ||
                !parse_u32(value, 0, BRIDGE_SIGNAL_SCALE,
                           &opts->signal_q_permille))
                return false;
        } else {
            enum map_role role;

            for (role = MAP_CONTROL; role < MAP_ROLE_COUNT; role++) {
                if (strcmp(argv[i], map_specs[role].id_option) == 0)
                    break;
            }
            if (role == MAP_ROLE_COUNT || opts->map_ids[role] != 0 ||
                !need_value(argc, argv, &i, &value) ||
                !parse_u32(value, 1, UINT32_MAX, &parsed32))
                return false;
            opts->map_ids[role] = parsed32;
        }
    }

    commands = (unsigned int)opts->status + (unsigned int)opts->publish
             + (unsigned int)opts->clear + (unsigned int)opts->opt_in
             + (unsigned int)opts->pin_maps + (unsigned int)opts->stream
             + (unsigned int)opts->signal_publish +
             (unsigned int)(opts->policy_entry || opts->policy_commit ||
                            opts->policy_abort);
    if (commands != 1 ||
        (opts->policy_abort && (opts->policy_entry || opts->policy_commit)))
        return false;
    if ((opts->publish && (!opts->action_set || !opts->target_set)) ||
        (opts->opt_in && !opts->target_set) ||
        (opts->signal_publish && opts->signal_sequence == 0) ||
        (opts->require_signal && !opts->publish))
        return false;
    if (opts->action == ORCHESTRA_ACTION_SLEEP && opts->not_before_ns == 0) {
        uint64_t now;
        if (!monotonic_ns(&now) || !checked_add_u64(now, UINT64_C(20000000),
                                                    &opts->not_before_ns))
            return false;
    }
    if (opts->action == ORCHESTRA_ACTION_THROTTLE) {
        if (opts->throttle_period_ns == 0)
            opts->throttle_period_ns = UINT64_C(10000000);
        if (opts->throttle_budget_ns == 0)
            opts->throttle_budget_ns = UINT64_C(2000000);
    }
    if (opts->policy_entry && !opts->policy_state_set)
        return false;
    return true;
}

#ifndef ORCHESTRA_BRIDGE_UNIT_TEST
int main(int argc, char **argv)
{
    struct options opts;

    if (!parse_options(argc, argv, &opts)) {
        usage(argv[0]);
        return EXIT_ARGS;
    }
    /* The bridge is the privileged map writer.  The shell control plane also
     * enforces this boundary, but direct invocation must not depend on that
     * wrapper or on bpffs pin permissions being configured perfectly. */
    if (geteuid() != 0) {
        fprintf(stderr, "orchestra_bridge must run as root\n");
        return EXIT_PERM;
    }
    if (opts.status)
        return status_command(&opts);
    if (opts.stream)
        return stream_command();
    if (opts.publish)
        return publish_directive(&opts, NULL);
    if (opts.policy_entry || opts.policy_commit || opts.policy_abort)
        return policy_command(&opts);
    if (opts.signal_publish)
        return publish_signal(&opts);
    if (opts.clear)
        return clear_directives(&opts);
    if (opts.opt_in)
        return opt_in_command(opts.target_tid);
    if (opts.pin_maps)
        return pin_maps_command(&opts);
    return EXIT_ARGS;
}
#endif
