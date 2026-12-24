/* SPDX-License-Identifier: MIT */
/* Own mappings, children and bridge for one parent experiment. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <inttypes.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include "experiment.h"
#include "bridge_client.h"
#include "clock.h"
#include "controller.h"
#include "integrity.h"
#include "metrics.h"
#include "model_math.h"
#include "policy.h"
#include "prediction.h"
#include "publication.h"
#include "report.h"
#include "shared.h"
#include "workers.h"

int run_experiment(const run_options_t *opts) {
    const int worker_count = opts->worker_count;
    const int rt_exempt = opts->rt_exempt;
    const int duration_sec = opts->duration_sec;
    const int interval_ms = opts->interval_ms;
    const int calibration_sec = opts->calibration_sec;
    const int tamper_every = opts->tamper_every;
    const uint64_t requested_seed = opts->requested_seed;
    const run_mode_t mode = opts->mode;
    const policy_mode_t policy_mode = opts->policy_mode;
    const char *policy_in_path = opts->policy_in_path;
    const char *policy_out_path = opts->policy_out_path;
    const char *kernel_bridge_path = opts->kernel_bridge_path;

    policy_session_t policy = { .load_status = POLICY_LOAD_SKIP };
    /* Optional diagnostic. Defer all formatting and I/O until workers
     * have stopped. Retain the most recent 64 completed samples. */
    struct sample_timing {
        uint64_t seq, wake, publish, decide, bridge, collect, finish;
    } timing[64];
    unsigned kept = 0, head = 0;
    const char *trace = getenv("ORCHESTRA_TIMING");
    const bool profile = trace && strcmp(trace, "1") == 0;
    int status = 1;
    pid_t pids[MAX_WORKERS] = {0};
    int spawned_workers = 0;
    kernel_bridge_session_t kernel_session = {
        .request_fd = -1, .response_fd = -1
    };

    install_stop_handlers();
    fprintf(stderr, "ORCHESTRA-OS paper-aligned real-CPU userspace prototype\n");
    fprintf(stderr, "Collecting %d-second calibration trace...\n", calibration_sec);
    double cal[MAX_CAL_SAMPLES] = {0};
    int cal_n = collect_calibration_trace(cal, calibration_sec);
    if (cal_n < 4) {
        fprintf(stderr, "Calibration failed: /proc/stat unavailable or insufficient samples.\n");
        return 1;
    }
    int calibration_count = (cal_n * 7) / 10;
    if (calibration_count < 4) calibration_count = 4;
    if (calibration_count >= cal_n) calibration_count = cal_n - 1;
    int evaluation_count = cal_n - calibration_count;
    double gain = calibrate_fixed_gain(cal, calibration_count);
    double held_out_mse = evaluate_fixed_gain_held_out(
        cal, calibration_count, cal + calibration_count, evaluation_count, gain);
    double sigma_obs = robust_noise_sigma(cal, cal_n);
    if (!isfinite(held_out_mse)) {
        fprintf(stderr, "Predictor held-out evaluation failed.\n");
        return 1;
    }
    double jitter_floor = JITTER_MULTIPLIER_DEFAULT * sigma_obs;
    if (jitter_floor > 0.20) jitter_floor = 0.20;
    fprintf(stderr, "predictor_model=%u calibration_samples=%d evaluation_samples=%d fixed_gain=%.3f held_out_mse=%.8f sigma_obs=%.5f jitter_floor=%.5f\n",
            PREDICTOR_MODEL_VERSION, calibration_count, evaluation_count, gain,
            held_out_mse, sigma_obs, jitter_floor);

    uint64_t effective_seed = requested_seed;
    if (effective_seed == 0)
        effective_seed = monotonic_ns() ^ ((uint64_t)getpid() << 32);
    if (effective_seed == 0) effective_seed = 1;

    uint8_t master[MASTER_KEY_SIZE];
    if (!random_key(master)) {
        fprintf(stderr, "Cannot obtain cryptographic key from /dev/urandom.\n");
        return 1;
    }

    signal_bus_t *bus = mmap(NULL, sizeof(*bus), PROT_READ | PROT_WRITE,
                             MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    signal_reader_gates_t *gates = mmap(NULL, sizeof(*gates), PROT_READ | PROT_WRITE,
                                        MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    worker_block_t *workers = mmap(NULL, sizeof(*workers), PROT_READ | PROT_WRITE,
                                   MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (bus == MAP_FAILED || gates == MAP_FAILED || workers == MAP_FAILED) {
        perror("mmap");
        if (bus != MAP_FAILED) munmap(bus, sizeof(*bus));
        if (gates != MAP_FAILED) munmap(gates, sizeof(*gates));
        if (workers != MAP_FAILED) munmap(workers, sizeof(*workers));
        explicit_bzero(master, sizeof(master));
        return 1;
    }
    initialize_shared_state(bus, gates, workers, worker_count, rt_exempt);

    atomic_store_explicit(&bus->policy_mode, policy_mode, memory_order_release);

    if (policy_in_path) {
        policy.load_status = restore_policy(policy_in_path, workers, &policy);
        if (policy.load_status != POLICY_LOAD_OK) {
            fprintf(stderr, "Policy load failed: %s\n", policy_load_status_name(policy.load_status));
            goto cleanup;
        }
    }
    update_policy_gates(bus, &policy, CONTROL_STATE_NORMAL, true, false);
    if (!shared_atomics_are_lock_free(bus, gates, workers)) {
        fprintf(stderr, "Required process-shared atomics are not lock-free on this platform.\n");
        goto cleanup;
    }

    /* Establish the selected backend before workers can execute the
     * first decision. Start the bridge after forking to avoid leaked pipes. */
    if (kernel_bridge_path)
        atomic_store_explicit(&bus->kernel_bridge_enabled, 1, memory_order_release);
    for (int i = 0; i < worker_count; ++i) {
        if (spawn_worker(bus, gates, workers, i, master, mode, effective_seed,
                         &pids[i]) != 0) {
            perror("fork");
            goto cleanup;
        }
        spawned_workers++;
    }
    if (!wait_for_workers_ready(workers, 1000)) {
        fprintf(stderr, "Workers did not become ready within 1000 ms.\n");
        goto cleanup;
    }

    if (kernel_bridge_path) {
        if (!kernel_bridge_start(&kernel_session, kernel_bridge_path)) {
            fprintf(stderr, "Cannot start kernel bridge stream %s: %s\n",
                    kernel_bridge_path, strerror(errno));
            goto cleanup;
        }
    }

    /* Prepare identities without publishing or discarding any decisions. */
    if (opts->prepare_bridge &&
        !kernel_bridge_prepare(&kernel_session, workers, pids))
        goto cleanup;

    int admitted_rt_exempt = actual_rt_exempt_count(workers);
    fprintf(stderr, "workers=%d eligible=%d rt-exempt-requested=%d rt-exempt-admitted=%d mode=%s tick=%dms tamper-every=%d seed=%llu signal-schema=%u state-schema=%u policy-mode=%s\n",
            worker_count, worker_count - admitted_rt_exempt, rt_exempt,
            admitted_rt_exempt,
            mode == MODE_ORCHESTRA ? "orchestra" : "baseline", interval_ms, tamper_every,
            (unsigned long long)effective_seed, SIGNAL_SCHEMA_VERSION, STATE_SCHEMA_VERSION,
            policy_mode_name(policy_mode));
    fprintf(stderr, "CSV metrics are written to stdout.\n\n");

    cpu_sample_t prev_cpu_sample, cur_cpu_sample;
    if (!read_cpu_sample(&prev_cpu_sample)) {
        fprintf(stderr, "Cannot read /proc/stat; Linux is required.\n");
        goto cleanup;
    }
    double estimate = cal[cal_n - 1];
    double thermal = 0.20;
    double last_prediction = estimate;
    uint64_t tick = 0;
    uint64_t controller_step = 0;
    uint64_t missed_deadlines = 0;
    burst_tracker_t burst_tracker = {0};
    controller_machine_t machine = {0};
    controller_window_t window = {0};
    oscillation_window_t osc_window = {0};

    machine.state = CONTROL_STATE_NORMAL;
    machine.applied.jitter_sigma = jitter_floor;
    machine.requested.jitter_sigma = jitter_floor;

    uint64_t interval_ns = (uint64_t)(unsigned int)interval_ms * 1000000ull;
    signal_payload_t frame = {
        .magic = SIGNAL_MAGIC,
        .schema_version = SIGNAL_SCHEMA_VERSION,
        .tier = SIGNAL_TIER_CORE_LOCAL,
        .source_id = SIGNAL_SOURCE_LOCAL,
        .sequence = 0,
        .max_age_ns = interval_ns * FRAME_MAX_AGE_MULTIPLIER,
        .key_epoch = 0,
        .directive = ACT_RUN,
        .state_schema_version = STATE_SCHEMA_VERSION,
        .prediction_used = 0,
        .cpu_now = estimate,
        .cpu_pred = estimate,
        .decision_cpu = estimate,
        .memory_pressure = read_memory_pressure(),
        .thermal_proxy = thermal,
        .confidence = 0.95,
        .jitter_sigma = jitter_floor,
        .switch_penalty = 0.0,
        .consensus_blend = 0.0
    };

    print_header();
    if (fflush(stdout) == EOF || ferror(stdout)) {
        fprintf(stderr, "Cannot write CSV header\n");
        goto cleanup;
    }

    uint64_t start_ns = monotonic_ns();
    uint64_t next_publish_ns = start_ns + interval_ns;

    while (!stop_requested() && !atomic_load(&bus->stop)) {
        uint64_t scheduled = next_publish_ns;
        sleep_until_ns(next_publish_ns);
        uint64_t woke = profile ? monotonic_ns() : 0;
        if (stop_requested() || atomic_load(&bus->stop)) break;
        if (!workers_still_running(pids, spawned_workers)) goto cleanup;
        if (!read_cpu_sample(&cur_cpu_sample)) {
            fprintf(stderr, "Cannot read CPU counters during evaluation\n");
            goto cleanup;
        }
        double cpu_now = cpu_usage_between(&prev_cpu_sample, &cur_cpu_sample);
        prev_cpu_sample = cur_cpu_sample;

        double forecast_error = fabs(cpu_now - last_prediction);
        double innovation = cpu_now - estimate;
        estimate = clamp01(estimate + gain * innovation);
        double cpu_pred = estimate; /* fixed-gain, one-step local-level forecast */
        last_prediction = cpu_pred;
        thermal = clamp01(0.95 * thermal + 0.05 * cpu_now);
        double mem = read_memory_pressure();
        double confidence = calibrated_prediction_confidence(
            forecast_error, held_out_mse, sigma_obs);

        if (tick == UINT64_MAX) {
            fprintf(stderr, "Signal sequence exhausted; stopping without publication wrap.\n");
            break;
        }
        uint64_t candidate_sequence = tick + UINT64_C(1);
        frame.sequence = candidate_sequence;
        frame.monotonic_ns = monotonic_ns();
        frame.key_epoch = (uint32_t)(candidate_sequence / KEY_EPOCH_TICKS);
        frame.cpu_now = cpu_now;
        frame.cpu_pred = cpu_pred;
        frame.decision_cpu = decision_cpu_value(mode, cpu_now, cpu_pred, confidence,
                                                &frame.prediction_used);
        frame.memory_pressure = mem;
        frame.thermal_proxy = thermal;
        frame.confidence = mode == MODE_BASELINE ? 1.0 : confidence;
        {
            action_t canonical = directive_from_signal(frame.decision_cpu, mem,
                                                        thermal);
            uint32_t wire_action = ORCHESTRA_ACTION_RUN;
            if (!canonical_action_to_wire(canonical, &wire_action))
                wire_action = ORCHESTRA_ACTION_RUN;
            frame.directive = wire_action;
        }

        signal_payload_t applied = frame;

        bool tamper = tamper_every > 0
                   && (candidate_sequence % (uint64_t)tamper_every == 0u);
        signal_publish_result_t publication = publish_frame(bus, gates, &applied, master,
                                                            tamper);
        if (publication != SIGNAL_PUBLISH_OK) {
            if (publication == SIGNAL_PUBLISH_GENERATION_EXHAUSTED) {
                fprintf(stderr,
                        "Signal publication generation exhausted; entering bounded stop path.\n");
                break;
            }
            uint64_t failed_now = monotonic_ns();
            next_publish_ns += interval_ns;
            while (next_publish_ns <= failed_now) {
                next_publish_ns += interval_ns;
                missed_deadlines++;
            }
            if (duration_sec > 0
                && failed_now - start_ns
                       >= (uint64_t)(unsigned int)duration_sec * UINT64_C(1000000000)) {
                break;
            }
            continue;
        }
        tick = candidate_sequence;
        uint64_t published_ns = monotonic_ns();
        signal_runtime_event(&bus->frame_event);

        /* The nominal timer can already be in the past when the frame
         * is published. Give both backends time relative to this frame.
         * Preserve the absolute cadence below so late ticks are counted. */
        uint64_t expiry_ns = applied.monotonic_ns + applied.max_age_ns;
        uint64_t half_tick = published_ns + interval_ns / 2u;
        uint64_t sample_deadline = published_ns + interval_ns * 9u / 10u;
        if (half_tick > expiry_ns) half_tick = expiry_ns;
        if (sample_deadline > expiry_ns) sample_deadline = expiry_ns;
        if (kernel_session.active) {
            /* A worker can only acknowledge after bridge publication. */
            wait_for_worker_decisions(workers, applied.sequence, half_tick);
        } else {
            sleep_until_ns(half_tick);
            if (!tamper)
                wait_for_worker_sequence(workers, applied.sequence, sample_deadline);
        }

        double metric_forecast_error = mode == MODE_BASELINE ? 0.0 : forecast_error;
        coord_metrics_t metrics = compute_metrics(workers, &applied,
                                                  metric_forecast_error, interval_ms,
                                                  &burst_tracker);

        uint64_t decided = profile ? monotonic_ns() : 0;
        /* Publish the measured fixed-point signal before its per-task
         * directives.  The first stream record carries the signal; all
         * following records require that same current frame, so BPF ownership
         * is fail-closed if the signal is stale or incoherent. */
        if (kernel_session.active
            && !publish_kernel_decisions(&kernel_session, workers, pids,
                                         applied.sequence,
                                         applied.max_age_ns, bus,
                                         &applied, &metrics, policy.generation)) {
            fprintf(stderr, "Kernel bridge stream failed, stopping kernel trial\n");
            goto cleanup;
        }
        uint64_t replied = profile ? monotonic_ns() : 0;
        if (kernel_session.active) {
            /* The first snapshot feeds the controller. Give workers time
             * to acknowledge the reply before collecting this CSV row. */
            /* Collect late acknowledgments within the original freshness
             * bound. The absolute clock below still accounts for lateness. */
            uint64_t reply_deadline = monotonic_ns() + interval_ns / 2u;
            if (reply_deadline > sample_deadline)
                sample_deadline = reply_deadline < expiry_ns ? reply_deadline : expiry_ns;
            wait_for_worker_sequence(workers, applied.sequence, sample_deadline);
            metrics = compute_metrics(workers, &applied, metric_forecast_error,
                                      interval_ms, &burst_tracker);
        }
        uint64_t collected = profile ? monotonic_ns() : 0;
        bool complete_accepted_sample = metrics.current_directive_valid &&
            coordination_sample_complete(workers, &metrics);

        /* Invalid, stale, rejected, or partial frames cannot become a future
         * directive-transition justification or an oscillation history entry. */
        burst_tracker_record(&burst_tracker, &applied, &metrics);
        if (mode == MODE_ORCHESTRA && complete_accepted_sample)
            assign_difference_rewards(workers, &applied);

        signal_payload_t next = applied;
        controller_event_t event = {
            .updated = false,
            .step = controller_step,
            .reason = CONTROL_REASON_NONE
        };

        if (mode == MODE_ORCHESTRA && tick % CONTROLLER_PERIOD_TICKS == 0) {
            bool valid = metric_frame_is_valid_and_fresh(&frame) && complete_accepted_sample;
            if (valid) controller_step++;
            event = controller_machine_update(&next, &metrics, jitter_floor,
                                              controller_step, &machine, &window,
                                              &osc_window, valid);
            if (event.updated && atomic_load_explicit(&bus->policy_consensus_enabled,
                                                      memory_order_relaxed)) {
                event.consensus_applied = consensus_blend_qtables(
                    bus, workers, next.consensus_blend);
            }
            atomic_store_explicit(&bus->controller_state, machine.state, memory_order_release);
            update_policy_gates(bus, &policy, machine.state, valid, event.updated);
        }

        frame.jitter_sigma = next.jitter_sigma;
        frame.switch_penalty = next.switch_penalty;
        frame.consensus_blend = next.consensus_blend;

        uint64_t now = monotonic_ns();
        next_publish_ns += interval_ns;
        while (next_publish_ns <= now) {
            next_publish_ns += interval_ns;
            missed_deadlines++;
        }

        if (!workers_still_running(pids, spawned_workers)) goto cleanup;
        print_row(tick, mode, &applied, &next, &metrics, &event,
                  metric_forecast_error, missed_deadlines, workers, &machine, bus, &policy);
        if (ferror(stdout)) {
            fprintf(stderr, "Cannot write CSV row %llu\n", (unsigned long long)tick);
            goto cleanup;
        }

        now = monotonic_ns();
        if (profile) {
            timing[head] = (struct sample_timing){
                tick, woke > scheduled ? woke - scheduled : 0,
                published_ns - woke, decided - published_ns, replied - decided,
                collected - replied, now - collected
            };
            head = (head + 1u) % 64u;
            if (kept < 64u) kept++;
        }
        if (duration_sec > 0
            && now - start_ns >= (uint64_t)(unsigned int)duration_sec * 1000000000ull)
            break;
    }

    if (tick && fflush(stdout) == 0 && !ferror(stdout)) status = 0;
cleanup:
    /* EOF samples the last per-task generation before ops.disable
     * removes the worker records. Never hide a failed bridge exit. */
    if (kernel_session.active && !kernel_bridge_stop(&kernel_session))
        status = 1;
    if (spawned_workers && !stop_and_reap_workers(bus, pids, spawned_workers))
        status = 1;
    for (unsigned i = 0; i < kept; ++i) {
        const struct sample_timing *s = &timing[(head + 64u - kept + i) % 64u];
        fprintf(stderr, "TIMING seq=%" PRIu64 " wake_us=%" PRIu64 " publish_us=%" PRIu64
                " decide_us=%" PRIu64 " bridge_us=%" PRIu64 " collect_us=%" PRIu64
                " finish_us=%" PRIu64 "\n", s->seq, s->wake / 1000u, s->publish / 1000u,
                s->decide / 1000u, s->bridge / 1000u, s->collect / 1000u, s->finish / 1000u);
    }
    if (status == 0) {
        print_signal_publication_diagnostics(bus, workers);
        if (policy_out_path) {
            policy.save_status = save_policy(policy_out_path, workers, &policy);
            if (policy.save_status != POLICY_SAVE_OK) {
                fprintf(stderr, "Policy save failed: %s\n", policy_save_status_name(policy.save_status));
                status = 1;
            } else {
                fprintf(stderr, "Policy saved: %s\n", policy_out_path);
            }
        }
        fprintf(stderr, "Policy mode=%s load=%s save=%s suppr=%s\n",
                policy_mode_name(policy_mode), policy_load_status_name(policy.load_status),
                policy_save_status_name(policy.save_status),
                policy_suppress_reason_name(policy.suppression_reason));
    }
    munmap(bus, sizeof(*bus));
    munmap(gates, sizeof(*gates));
    munmap(workers, sizeof(*workers));
    explicit_bzero(master, sizeof(master));
    if (status == 0) fprintf(stderr, "Finished.\n");
    return status;
}
