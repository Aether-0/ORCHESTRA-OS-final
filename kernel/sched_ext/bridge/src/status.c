/* SPDX-License-Identifier: GPL-2.0 */
/* Read-only reporting by exact task identity and controller generation. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <unistd.h>

#include "status.h"
#include "maps.h"
#include "tasks.h"
#include "validation.h"

int status_command(const struct options *opts)
{
    struct map_set maps;
    struct bridge_control control;
    struct bridge_telemetry telemetry;
    struct orchestra_task_identity target_identity;
    struct orchestra_task_identity key, next;
    bool have_key = false;
    bool have_v8 = false;
    bool have_v10 = false;
    uint32_t zero = 0;

    printf("scheduler: %s\n", scheduler_loaded() ? BRIDGE_OPS_NAME : "not active");
    if (!open_runtime_maps(&maps, true)) {
        fprintf(stderr, "bridge maps missing or schema-invalid: %s\n", strerror(errno));
        return errno == EPROTO ? EXIT_SCHEMA : EXIT_MAP_MISSING;
    }
    have_v8 = open_v8_maps(&maps);
    have_v10 = open_v10_maps(&maps);
    if (!read_control(maps.fd[MAP_CONTROL], &control) || !valid_control(&control)) {
        map_set_close(&maps);
        return EXIT_SCHEMA;
    }
    if (opts->target_set &&
        !resolve_identity(&maps, opts->target_tid, control.scheduler_epoch,
                          &target_identity)) {
        fprintf(stderr, "TID %" PRIu32 " has no current kernel identity record\n",
                opts->target_tid);
        map_set_close(&maps);
        return EXIT_TASK;
    }
    printf("abi=%u scx_api=%u epoch=%" PRIu64 " generation=%" PRIu64
           " policy_generation=%" PRIu64 " controller=%s lease=%" PRIu64
           "ns\n",
           control.abi_version, control.scx_api_version,
           control.scheduler_epoch, control.last_generation,
           control.policy_generation,
           control.controller_state < ORCHESTRA_CTRL_COUNT ?
               controller_names[control.controller_state] : "INVALID",
           control.publisher_lease_ns);
    {
        struct bridge_signal_frame signal;

        memset(&signal, 0, sizeof(signal));
        if (bpf_lookup_raw(maps.fd[MAP_SIGNAL], &zero, &signal, BPF_F_LOCK) == 0) {
            printf("signal sequence=%" PRIu64 " epoch=%" PRIu64
                   " published_ns=%" PRIu64 " expires_ns=%" PRIu64
                   " tier=%" PRIu32 " source_id=%" PRIu32
                   " key_epoch=%" PRIu32
                   " directive=%s confidence_permille=%" PRIu32
                   " cpu_now_permille=%" PRIu32
                   " cpu_pred_permille=%" PRIu32
                   " decision_cpu_permille=%" PRIu32
                   " memory_pressure_permille=%" PRIu32
                   " thermal_permille=%" PRIu32
                   " s1_permille=%" PRIu32 " s2_permille=%" PRIu32
                   " s3_permille=%" PRIu32 " s4_permille=%" PRIu32
                   " q_permille=%" PRIu32 " controller=%s policy_mode=%" PRIu32
                   " policy_generation=%" PRIu64 " flags=%" PRIu32 "\n",
                   signal.sequence, signal.scheduler_epoch,
                   signal.published_ns, signal.expires_ns, signal.tier,
                   signal.source_id, signal.key_epoch,
                   signal.directive < ORCHESTRA_ACTION_COUNT ?
                       action_names[signal.directive] : "INVALID",
                   signal.confidence_permille, signal.cpu_now_permille,
                   signal.cpu_pred_permille, signal.decision_cpu_permille,
                   signal.memory_pressure_permille, signal.thermal_permille,
                   signal.s1_permille, signal.s2_permille, signal.s3_permille,
                   signal.s4_permille, signal.q_permille,
                   signal.controller_state < ORCHESTRA_CTRL_COUNT ?
                       controller_names[signal.controller_state] : "INVALID",
                   signal.policy_mode, signal.policy_generation, signal.flags);
        } else {
            puts("signal=unpublished");
        }
    }
    if (have_v8) {
        struct orchestra_runtime_state_v8 runtime;
        struct orchestra_policy_meta_v8 meta;

        memset(&runtime, 0, sizeof(runtime));
        if (bpf_lookup_raw(maps.fd[MAP_RUNTIME_V8], &zero, &runtime,
                           BPF_F_LOCK) == 0) {
            printf("runtime_v8 state_index=%" PRIu32 " cpu_now=%" PRIu32
                   " cpu_pred=%" PRIu32 " memory=%" PRIu32
                   " thermal=%" PRIu32 " q=%" PRIu32
                   " s1=%" PRIu32 " s2=%" PRIu32 " s3=%" PRIu32
                   " s4=%" PRIu32 " confidence=%" PRIu32
                   " prediction_generation=%" PRIu64
                   " prediction_fallback=%" PRIu32 " flags=%" PRIu32 "\n",
                   runtime.state_index, runtime.cpu_now_permille,
                   runtime.cpu_pred_permille, runtime.memory_pressure_permille,
                   runtime.thermal_permille, runtime.q_permille,
                   runtime.s1_permille, runtime.s2_permille,
                   runtime.s3_permille, runtime.s4_permille,
                   runtime.prediction_confidence_permille,
                   runtime.prediction_generation,
                   runtime.prediction_fallback_reason, runtime.flags);
        }
        memset(&meta, 0, sizeof(meta));
        if (bpf_lookup_raw(maps.fd[MAP_POLICY_META_V8], &zero, &meta,
                           BPF_F_LOCK) == 0) {
            printf("policy_v8 active_bank=%" PRIu32 " entries=%" PRIu32
                   " generation=%" PRIu64 " previous=%" PRIu64
                   " mode=%" PRIu32 " controller=%s\n",
                   meta.active_bank, meta.entry_count,
                   meta.policy_generation, meta.previous_generation,
                   meta.policy_mode,
                   meta.controller_state < ORCHESTRA_CTRL_COUNT ?
                       controller_names[meta.controller_state] : "INVALID");
        }
    }
    if (have_v10) {
        struct orchestra_runtime_state_v10 runtime;
        struct orchestra_controller_state_v10 controller;
        struct orchestra_controller_telemetry_v10 controller_telemetry;

        memset(&runtime, 0, sizeof(runtime));
        if (bpf_lookup_raw(maps.fd[MAP_RUNTIME_V10], &zero, &runtime,
                           BPF_F_LOCK) == 0) {
            printf("runtime_v10 window=%" PRIu64 " scope=%" PRIu32
                   " domain=%" PRIu32 " eligible=%" PRIu64
                   " executed=%" PRIu64 " s1=%" PRIu32 " s2=%" PRIu32
                   " s3=%" PRIu32 " s4=%" PRIu32 " q=%" PRIu32
                   " deficit_class=%" PRIu32 " primary=%" PRIu32
                   " secondary=%" PRIu32 " severity=%" PRIu32
                   " persistence=%" PRIu32 " controller=%s"
                   " controller_generation=%" PRIu64 " flags=%" PRIu32 "\n",
                   runtime.window_generation, runtime.scope, runtime.domain_id,
                   runtime.eligible_observations, runtime.executed_observations,
                   runtime.s1_permille, runtime.s2_permille,
                   runtime.s3_permille, runtime.s4_permille,
                   runtime.q_permille, runtime.deficit_class,
                   runtime.primary_deficit, runtime.secondary_deficit,
                   runtime.deficit_severity, runtime.deficit_persistence,
                   runtime.controller_state < ORCHESTRA_CTRL_COUNT ?
                       controller_names[runtime.controller_state] : "INVALID",
                   runtime.controller_generation, runtime.flags);
        }
        memset(&controller, 0, sizeof(controller));
        if (bpf_lookup_raw(maps.fd[MAP_CONTROLLER_V10], &zero, &controller,
                           BPF_F_LOCK) == 0) {
            printf("controller_v10 state=%s generation=%" PRIu64
                   " staging_generation=%" PRIu64
                   " previous_good_generation=%" PRIu64
                   " last_q=%" PRIu64 " next_update_ns=%" PRIu64
                   " saturation=%" PRIu64 " rollback=%" PRIu64
                   " recovery=%" PRIu64 " overrides=%" PRIu64
                   " no_op=%" PRIu64 "\n",
                   controller.active_state < ORCHESTRA_CTRL_COUNT ?
                       controller_names[controller.active_state] : "INVALID",
                   controller.active_generation,
                   controller.staging_generation,
                   controller.previous_good_generation,
                   controller.last_q_permille, controller.next_update_ns,
                   controller.saturation_count, controller.rollback_count,
                   controller.recovery_count, controller.override_count,
                   controller.no_op_count);
            printf("controller_actuators jitter=%" PRIu64
                   " switching_penalty=%" PRIu64
                   " consensus_blend=%" PRIu64
                   " migration_threshold=%" PRIu64
                   " yield_threshold=%" PRIu64
                   " throttle_duration_ns=%" PRIu64
                   " sleep_defer_ns=%" PRIu64
                   " prediction_confidence=%" PRIu64
                   " prediction_horizon_ns=%" PRIu64
                   " signal_cadence_ns=%" PRIu64
                   " coordination_threshold=%" PRIu64 "\n",
                   controller.active.actuators[ORCH_ACTUATOR_JITTER].current_value,
                   controller.active.actuators[
                       ORCH_ACTUATOR_SWITCHING_PENALTY].current_value,
                   controller.active.actuators[
                       ORCH_ACTUATOR_CONSENSUS_BLEND].current_value,
                   controller.active.actuators[
                       ORCH_ACTUATOR_MIGRATION_THRESHOLD].current_value,
                   controller.active.actuators[
                       ORCH_ACTUATOR_YIELD_THRESHOLD].current_value,
                   controller.active.actuators[
                       ORCH_ACTUATOR_THROTTLE_DURATION].current_value,
                   controller.active.actuators[
                       ORCH_ACTUATOR_SLEEP_DEFER].current_value,
                   controller.active.actuators[
                       ORCH_ACTUATOR_PREDICTION_CONFIDENCE].current_value,
                   controller.active.actuators[
                       ORCH_ACTUATOR_PREDICTION_HORIZON].current_value,
                   controller.active.actuators[
                       ORCH_ACTUATOR_SIGNAL_CADENCE].current_value,
                   controller.active.actuators[
                       ORCH_ACTUATOR_COORDINATION_THRESHOLD].current_value);
        }
        memset(&controller_telemetry, 0, sizeof(controller_telemetry));
        if (bpf_lookup_raw(maps.fd[MAP_CONTROLLER_TEL_V10], &zero,
                           &controller_telemetry, BPF_F_LOCK) == 0) {
            printf("controller_telemetry updates=%" PRIu64
                   " actuator_updates=%" PRIu64
                   " last_actuator=%" PRIu32
                   " last_direction=%" PRIu32
                   " saturation=%" PRIu64 " rollback=%" PRIu64
                   " recovery=%" PRIu64 " no_op=%" PRIu64 "\n",
                   controller_telemetry.update_count,
                   controller_telemetry.actuator_update_count[0] +
                       controller_telemetry.actuator_update_count[1] +
                       controller_telemetry.actuator_update_count[2] +
                       controller_telemetry.actuator_update_count[3] +
                       controller_telemetry.actuator_update_count[4] +
                       controller_telemetry.actuator_update_count[5] +
                       controller_telemetry.actuator_update_count[6] +
                       controller_telemetry.actuator_update_count[7] +
                       controller_telemetry.actuator_update_count[8] +
                       controller_telemetry.actuator_update_count[9] +
                       controller_telemetry.actuator_update_count[10],
                   controller_telemetry.last_actuator,
                   controller_telemetry.last_update_direction,
                   controller_telemetry.saturation_count,
                   controller_telemetry.rollback_count,
                   controller_telemetry.recovery_count,
                   controller_telemetry.no_op_count);
        }
    }
    while (bpf_next_key_raw(maps.fd[MAP_DIRECTIVE],
                            have_key ? &key : NULL, &next) == 0) {
        struct bridge_directive directive;

        memset(&directive, 0, sizeof(directive));
        if ((!opts->target_set ||
             memcmp(&next, &target_identity, sizeof(next)) == 0) &&
            bpf_lookup_raw(maps.fd[MAP_DIRECTIVE], &next, &directive,
                           BPF_F_LOCK) == 0) {
            printf("directive identity=%" PRIu32 ":%" PRIu32 ":%" PRIu64
                   " generation=%" PRIu64 " action=%s cpu=%" PRIu32
                   " flags=%" PRIu32
                   " slice_ns=%" PRIu64 " not_before_ns=%" PRIu64
                   " throttle_period_ns=%" PRIu64
                   " throttle_budget_ns=%" PRIu64
                   " expiry_ns=%" PRIu64 "\n",
                   next.tgid, next.tid, next.start_boottime_ns,
                   directive.generation,
                   directive.action < ORCHESTRA_ACTION_COUNT ?
                       action_names[directive.action] : "INVALID",
                   directive.target_cpu, directive.flags, directive.slice_ns,
                   directive.not_before_ns, directive.throttle_period_ns,
                   directive.throttle_budget_ns, directive.expiry_ns);
        }
        key = next;
        have_key = true;
    }
    have_key = false;
    while (bpf_next_key_raw(maps.fd[MAP_TASK_STATE],
                            have_key ? &key : NULL, &next) == 0) {
        struct bridge_task_state state;

        memset(&state, 0, sizeof(state));
        if ((!opts->target_set ||
             memcmp(&next, &target_identity, sizeof(next)) == 0) &&
            bpf_lookup_raw(maps.fd[MAP_TASK_STATE], &next, &state,
                           BPF_F_LOCK) == 0) {
            printf("task_state identity=%" PRIu32 ":%" PRIu32 ":%" PRIu64
                   " generation=%" PRIu64 " action=%s"
                   " period_start_ns=%" PRIu64
                   " runtime_used_ns=%" PRIu64
                   " running_since_ns=%" PRIu64
                   " eligible_ns=%" PRIu64
                   " last_enqueue_ns=%" PRIu64
                   " requested_cpu=%" PRIu32
                   " dispatched_cpu=%" PRIu32
                   " flags=%" PRIu32 "\n",
                   next.tgid, next.tid, next.start_boottime_ns,
                   state.generation,
                   state.action < ORCHESTRA_ACTION_COUNT ?
                       action_names[state.action] : "INVALID",
                   state.period_start_ns, state.runtime_used_ns,
                   state.running_since_ns, state.eligible_ns,
                   state.last_enqueue_ns, state.requested_cpu,
                   state.dispatched_cpu, state.flags);
        }
        key = next;
        have_key = true;
    }
    have_key = false;
    while (bpf_next_key_raw(maps.fd[MAP_TASK_TELEMETRY],
                            have_key ? &key : NULL, &next) == 0) {
        struct bridge_task_telemetry task;

        memset(&task, 0, sizeof(task));
        if ((!opts->target_set ||
             memcmp(&next, &target_identity, sizeof(next)) == 0) &&
            bpf_lookup_raw(maps.fd[MAP_TASK_TELEMETRY], &next, &task,
                           BPF_F_LOCK) == 0) {
            printf("task identity=%" PRIu32 ":%" PRIu32 ":%" PRIu64
                   " generation=%" PRIu64 " action=%s requested_cpu=%" PRIu32
                   " dispatched_cpu=%" PRId32 " actual_cpu=%" PRId32
                   " accepted_ns=%" PRIu64 " dispatched_ns=%" PRIu64
                   " running_ns=%" PRIu64 " stopped_ns=%" PRIu64
                   " runtime_ns=%" PRIu64
                   " accepted=%" PRIu32 " dispatched=%" PRIu32
                   " running=%" PRIu32 " effective=%" PRIu32
                   " fallback=%" PRIu32 " errors=%" PRIu32
                   " fallback_reason=%" PRIu32 "\n",
                   next.tgid, next.tid, next.start_boottime_ns,
                   task.generation,
                   task.action < ORCHESTRA_ACTION_COUNT ?
                       action_names[task.action] : "INVALID",
                   task.requested_cpu, task.dispatched_cpu, task.actual_cpu,
                   task.accepted_ns, task.dispatched_ns, task.running_ns,
                   task.stopped_ns, task.runtime_ns,
                   task.accepted_count, task.dispatched_count,
                   task.running_count, task.effective_count,
                   task.fallback_count, task.error_count,
                   task.fallback_reason);
        }
        key = next;
        have_key = true;
    }
    memset(&telemetry, 0, sizeof(telemetry));
    if (bpf_lookup_raw(maps.fd[MAP_TELEMETRY], &zero, &telemetry, 0) == 0) {
        printf("telemetry accepted=%" PRIu64 " dispatched=%" PRIu64
               " running=%" PRIu64 " fallback=%" PRIu64
               " migrate_target=%" PRIu64 " migrate_other=%" PRIu64
               " timer_ticks=%" PRIu64 " deferred_scans=%" PRIu64
               " deferred_future=%" PRIu64 " deferred_release_fail=%" PRIu64
               " deferred_cpu_fail=%" PRIu64
               " enqueue=%" PRIu64 " run_disp=%" PRIu64 " yield_disp=%" PRIu64
               " mig_acc=%" PRIu64 " mig_disp=%" PRIu64
               " throttle_acc=%" PRIu64 " throttle_def=%" PRIu64
               " sleep_acc=%" PRIu64 " sleep_def=%" PRIu64
               " deferred=%" PRIu64 " deferred_rel=%" PRIu64
               " stale_lease=%" PRIu64 " bad_id=%" PRIu64 " expired=%" PRIu64
               " bad_cpu=%" PRIu64 " map_err=%" PRIu64
               " signal_acc=%" PRIu64 " signal_invalid=%" PRIu64
               " signal_stale=%" PRIu64 "\n",
               telemetry.accepted_directive_count,
               telemetry.dispatched_action_count, telemetry.running_count,
               telemetry.fallback_count, telemetry.migrate_running_target_count,
               telemetry.migrate_running_other_count,
               telemetry.deferred_timer_tick_count,
               telemetry.deferred_timer_scanned_count,
               telemetry.deferred_timer_future_count,
               telemetry.deferred_release_failure_count,
               telemetry.deferred_cpu_failure_count,
               telemetry.enqueue_callback_count,
               telemetry.run_dispatched_count,
               telemetry.yield_dispatched_count,
               telemetry.migrate_accepted_count,
               telemetry.migrate_dispatched_count,
               telemetry.throttle_accepted_count,
               telemetry.throttle_deferred_count,
               telemetry.sleep_accepted_count,
               telemetry.sleep_deferred_count,
               telemetry.deferred_count,
               telemetry.deferred_release_count,
               telemetry.stale_lease_count,
               telemetry.invalid_identity_count,
               telemetry.expired_directive_count,
               telemetry.invalid_cpu_count,
               telemetry.map_error_count,
               telemetry.signal_accepted_count,
               telemetry.signal_invalid_count,
               telemetry.signal_stale_count);
    }
    if (have_v8) {
        struct orchestra_telemetry_v8 kernel_telemetry;

        memset(&kernel_telemetry, 0, sizeof(kernel_telemetry));
        if (bpf_lookup_raw(maps.fd[MAP_TEL_V8], &zero, &kernel_telemetry,
                           BPF_F_LOCK) == 0) {
            printf("telemetry_v8 policy_lookup=%" PRIu64
                   " cache_hit=%" PRIu64 " cache_miss=%" PRIu64
                   " generation_mismatch=%" PRIu64
                   " state_gen_change=%" PRIu64
                   " policy_gen_change=%" PRIu64
                   " signal_gen_change=%" PRIu64
                   " invalid_index=%" PRIu64 " invalid_action=%" PRIu64
                   " unsupported=%" PRIu64 " policy_fallback=%" PRIu64
                   " controller_override=%" PRIu64
                   " prediction_fallback=%" PRIu64
                   " policy_commit=%" PRIu64 " policy_rollback=%" PRIu64
                   " task_create=%" PRIu64 " task_update=%" PRIu64 "\n",
                   kernel_telemetry.policy_lookup_count,
                   kernel_telemetry.policy_cache_hit_count,
                   kernel_telemetry.policy_cache_miss_count,
                   kernel_telemetry.policy_generation_mismatch_count,
                   kernel_telemetry.state_generation_change_count,
                   kernel_telemetry.policy_generation_change_count,
                   kernel_telemetry.signal_generation_change_count,
                   kernel_telemetry.invalid_policy_index_count,
                   kernel_telemetry.invalid_policy_action_count,
                   kernel_telemetry.unsupported_action_count,
                   kernel_telemetry.policy_fallback_count,
                   kernel_telemetry.controller_override_count,
                   kernel_telemetry.prediction_fallback_count,
                   kernel_telemetry.policy_commit_count,
                   kernel_telemetry.policy_rollback_count,
                   kernel_telemetry.task_state_create_count,
                   kernel_telemetry.task_state_update_count);
        }
    }
    map_set_close(&maps);
    return EXIT_OK;
}
