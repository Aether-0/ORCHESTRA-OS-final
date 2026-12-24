/* SPDX-License-Identifier: GPL-2.0 */
/* Serialize directive and signal publication with readback. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <sched.h>
#include <stdio.h>
#include <unistd.h>

#include "publication.h"
#include "maps.h"
#include "tasks.h"
#include "validation.h"

static uint32_t prune_expired_directives(int directive_fd, uint64_t epoch,
                                         uint64_t now)
{
    struct orchestra_task_identity key, next;
    bool have_key = false;
    uint32_t removed = 0;
    uint32_t scanned = 0;

    /* Deletion restarts hash iteration, so no entry is skipped. */
    while (scanned++ < BRIDGE_MAX_TASKS &&
           bpf_next_key_raw(directive_fd, have_key ? &key : NULL, &next) == 0) {
        struct bridge_directive directive;

        memset(&directive, 0, sizeof(directive));
        if (bpf_lookup_raw(directive_fd, &next, &directive, BPF_F_LOCK) != 0) {
            key = next;
            have_key = true;
            continue;
        }
        if (directive.abi_version == ORCHESTRA_ABI_VERSION &&
            directive.value_size == sizeof(directive) &&
            directive.scheduler_epoch == epoch && directive.expiry_ns > now) {
            key = next;
            have_key = true;
        } else if (bpf_delete_raw(directive_fd, &next) == 0) {
            removed++;
            have_key = false;
        } else {
            key = next;
            have_key = true;
        }
    }
    return removed;
}

static bool same_policy_context(const struct bridge_control *control,
                                const struct bridge_signal_frame *frame)
{
    return control->controller_state == frame->controller_state &&
           control->policy_mode == frame->policy_mode &&
           control->policy_generation == frame->policy_generation;
}

static void bind_signal_context(const struct options *opts,
                                struct bridge_control *control,
                                struct bridge_signal_frame *frame)
{
    /* A session carries the next controller state on the first record.
     * Install it while publication is invalidated, before the new frame
     * becomes visible. Standalone publishers keep the current context. */
    if (opts->cursor) {
        control->controller_state = opts->controller_state;
        control->policy_mode = opts->policy_mode;
        control->policy_generation = opts->policy_generation;
    }
    frame->controller_state = control->controller_state;
    frame->policy_mode = control->policy_mode;
    frame->policy_generation = control->policy_generation;
}

int publish_directive(const struct options *opts,
                      uint64_t *published_generation)
{
    struct map_set maps;
    struct bridge_control control, verify_control;
    struct bridge_directive directive, verify;
    struct orchestra_task_identity identity, identity_after;
    uint64_t now, expiry;
    uint32_t wire_action;
    uint32_t controller_state;
    uint32_t policy_mode;
    uint64_t policy_generation;
    int lock_fd = -1;
    int update_error = 0;
    bool elapsed = false;
    int result = EXIT_PUB_FAIL;

    if (!scheduler_current(opts->session_owner)) {
        fprintf(stderr, "the active scheduler is not %s\n", BRIDGE_OPS_NAME);
        return EXIT_NO_SCHED;
    }
    if (!canonical_to_wire(opts->action, &wire_action))
        return EXIT_ACTION;
    if (opts->session_maps)
        maps = *opts->session_maps;
    else if (!open_runtime_maps(&maps, opts->cursor != NULL)) {
        fprintf(stderr, "missing or ABI-incompatible bridge maps: %s\n", strerror(errno));
        return errno == EPROTO ? EXIT_SCHEMA : EXIT_MAP_MISSING;
    }
    lock_fd = acquire_writer_lock();
    if (lock_fd < 0) {
        fprintf(stderr, "cannot serialize publisher: %s\n", strerror(errno));
        result = EXIT_PERM;
        goto out;
    }
    if (!read_control(maps.fd[MAP_CONTROL], &control) || !valid_control(&control) ||
        (opts->session_maps && opts->session_epoch != control.scheduler_epoch)) {
        fprintf(stderr, "invalid control ABI\n");
        result = EXIT_SCHEMA;
        goto out;
    }
    if (opts->cursor) {
        uint32_t zero = 0;
        struct bridge_signal_frame signal;
        if (control.scheduler_epoch != opts->cursor->epoch ||
            control.last_generation != opts->cursor->generation ||
            bpf_lookup_raw(maps.fd[MAP_SIGNAL], &zero, &signal, BPF_F_LOCK) != 0 ||
            signal.scheduler_epoch != control.scheduler_epoch ||
            signal.sequence != opts->cursor->sequence ||
            !same_policy_context(&control, &signal) ||
            signal.controller_state != opts->controller_state ||
            signal.policy_mode != opts->policy_mode ||
            signal.policy_generation != opts->policy_generation) {
            fprintf(stderr, "publisher changed during stream\n");
            result = EXIT_PUB_FAIL;
            goto out;
        }
    }
    controller_state = opts->controller_set ? opts->controller_state :
        control.controller_state;
    policy_mode = opts->policy_mode_set ? opts->policy_mode :
        control.policy_mode;
    policy_generation = opts->policy_generation_set ?
        opts->policy_generation : control.policy_generation;
    if (!publication_identity(opts, &maps, control.scheduler_epoch,
                              &identity)) {
        fprintf(stderr, "TID %" PRIu32 " has no current kernel identity record\n",
                opts->target_tid);
        result = EXIT_TASK;
        goto out;
    }
    {
        int policy = sched_getscheduler((pid_t)opts->target_tid);

        if (policy < 0) {
            fprintf(stderr, "cannot read scheduling policy for TID %" PRIu32 ": %s\n",
                    opts->target_tid, strerror(errno));
            result = EXIT_TASK;
            goto out;
        }
        if (scheduling_policy_is_rt(policy)) {
            fprintf(stderr,
                    "refusing adaptive directive for RT policy TID %" PRIu32
                    " (policy=%d)\n", opts->target_tid, policy);
            result = EXIT_ACTION;
            goto out;
        }
    }
    if (!monotonic_ns(&now) ||
        !checked_add_u64(now, opts->expiry_duration_ns, &expiry)) {
        fprintf(stderr, "monotonic time overflow\n");
        goto out;
    }
    if (opts->action == ORCHESTRA_ACTION_MIGRATE &&
        (opts->target_cpu == ORCHESTRA_CPU_ANY ||
         !cpu_allowed_for_task(opts->target_tid, opts->target_cpu))) {
        fprintf(stderr, "CPU %" PRIu32 " is not currently allowed for TID %" PRIu32 "\n",
                opts->target_cpu, opts->target_tid);
        result = EXIT_ACTION;
        goto out;
    }
    elapsed = stream_sleep_elapsed(opts, now);
    if (elapsed) {
        /* Supersede the previous directive without extending an elapsed
         * sleep. Keep the usual identity, signal and readback checks. */
        wire_action = ORCHESTRA_ACTION_RUN;
    } else if (opts->action == ORCHESTRA_ACTION_SLEEP &&
               (opts->not_before_ns <= now ||
                opts->not_before_ns - now > BRIDGE_SLEEP_MAX_NS)) {
        fprintf(stderr, "SLEEP not-before must be in the next five seconds\n");
        result = EXIT_ACTION;
        goto out;
    }
    if (opts->action == ORCHESTRA_ACTION_THROTTLE &&
        (opts->throttle_period_ns < BRIDGE_SLICE_MIN_NS ||
         opts->throttle_period_ns > BRIDGE_THROTTLE_MAX_NS ||
         opts->throttle_budget_ns < BRIDGE_SLICE_MIN_NS ||
         opts->throttle_budget_ns >= opts->throttle_period_ns)) {
        fprintf(stderr, "THROTTLE requires 100us <= budget < period <= 1s\n");
        result = EXIT_ACTION;
        goto out;
    }
    if (control.last_generation == UINT64_MAX) {
        fprintf(stderr, "generation exhausted for this scheduler epoch\n");
        result = EXIT_GEN_OVERFLOW;
        goto out;
    }

    memset(&directive, 0, sizeof(directive));
    directive.abi_version = ORCHESTRA_ABI_VERSION;
    directive.value_size = sizeof(directive);
    directive.scheduler_epoch = control.scheduler_epoch;
    directive.generation = control.last_generation + 1;
    directive.identity = identity;
    directive.flags = opts->require_signal ? BRIDGE_DIRECTIVE_F_REQUIRE_SIGNAL : 0;
    directive.action = wire_action;
    directive.target_cpu = opts->target_cpu;
    directive.slice_ns = opts->slice_ns;
    directive.throttle_period_ns = opts->throttle_period_ns;
    directive.throttle_budget_ns = opts->throttle_budget_ns;
    directive.not_before_ns = elapsed ? 0 : opts->not_before_ns;
    if (elapsed) {
        directive.target_cpu = ORCHESTRA_CPU_ANY;
        directive.slice_ns = BRIDGE_SLICE_RUN_NS;
        directive.throttle_period_ns = 0;
        directive.throttle_budget_ns = 0;
    }
    directive.expiry_ns = expiry;
    directive.controller_state = controller_state;
    directive.policy_mode = policy_mode;
    directive.policy_generation = policy_generation;

    if (opts->dry_run) {
        if (!opts->quiet)
            printf("DRY-RUN identity=%" PRIu32 ":%" PRIu32 ":%" PRIu64
                   " action=%s generation=%" PRIu64 "\n",
                   identity.tgid, identity.tid, identity.start_boottime_ns,
                   action_names[opts->action], directive.generation);
        if (published_generation)
            *published_generation = directive.generation;
        result = EXIT_OK;
        goto out;
    }

    /* Reserve a never-reused generation before making the directive visible. */
    control.last_generation = directive.generation;
    control.publisher_heartbeat_ns = now;
    control.publisher_lease_ns = opts->lease_ns;
    control.controller_state = controller_state;
    control.policy_mode = policy_mode;
    control.policy_generation = policy_generation;
    /* Invalidate readers before exposing the new control generation.  The
     * directive is not authoritative until its payload and identity
     * readback have completed. */
    control.publication_status = BRIDGE_PUB_MAP_ERROR;
    if (!write_control(maps.fd[MAP_CONTROL], &control)) {
        fprintf(stderr, "control update failed: %s\n", strerror(errno));
        goto out;
    }
    if (bpf_update_raw(maps.fd[MAP_DIRECTIVE], &identity, &directive,
                       BPF_ANY | BPF_F_LOCK) != 0) {
        update_error = errno;
        if (update_error == ENOSPC &&
            prune_expired_directives(maps.fd[MAP_DIRECTIVE],
                                     control.scheduler_epoch, now) > 0) {
            if (bpf_update_raw(maps.fd[MAP_DIRECTIVE], &identity, &directive,
                               BPF_ANY | BPF_F_LOCK) == 0)
                update_error = 0;
            else
                update_error = errno;
        }
    }
    if (update_error != 0) {
        control.publication_status = update_error == ENOSPC ?
            BRIDGE_PUB_MAP_FULL : BRIDGE_PUB_MAP_ERROR;
        (void)write_control(maps.fd[MAP_CONTROL], &control);
        fprintf(stderr, "directive update failed: %s\n",
                strerror(update_error));
        goto out;
    }
    memset(&verify, 0, sizeof(verify));
    if (bpf_lookup_raw(maps.fd[MAP_DIRECTIVE], &identity, &verify,
                       BPF_F_LOCK) != 0 || !directive_equal(&directive, &verify) ||
        !read_control(maps.fd[MAP_CONTROL], &verify_control) ||
        !valid_control(&verify_control) ||
        verify_control.scheduler_epoch != control.scheduler_epoch ||
        verify_control.last_generation != directive.generation ||
        verify_control.publisher_heartbeat_ns != now ||
        !publication_identity(opts, &maps, control.scheduler_epoch,
                              &identity_after) ||
        memcmp(&identity, &identity_after, sizeof(identity)) != 0) {
        int saved = errno;
        (void)bpf_delete_raw(maps.fd[MAP_DIRECTIVE], &identity);
        control.publication_status = BRIDGE_PUB_READBACK_FAIL;
        (void)write_control(maps.fd[MAP_CONTROL], &control);
        errno = saved;
        fprintf(stderr, "full publication readback or identity revalidation failed\n");
        goto out;
    }
    control.publication_status = BRIDGE_PUB_OK;
    if (!write_control(maps.fd[MAP_CONTROL], &control) ||
        !read_control(maps.fd[MAP_CONTROL], &verify_control) ||
        !valid_control(&verify_control) ||
        verify_control.publication_status != BRIDGE_PUB_OK ||
        verify_control.scheduler_epoch != control.scheduler_epoch ||
        verify_control.last_generation != directive.generation ||
        verify_control.publisher_heartbeat_ns != now) {
        int saved = errno;

        (void)bpf_delete_raw(maps.fd[MAP_DIRECTIVE], &identity);
        control.publication_status = BRIDGE_PUB_READBACK_FAIL;
        (void)write_control(maps.fd[MAP_CONTROL], &control);
        errno = saved;
        fprintf(stderr, "final control publication readback failed\n");
        goto out;
    }
    if (!opts->quiet)
        printf("published generation=%" PRIu64 " identity=%" PRIu32 ":%" PRIu32
               ":%" PRIu64 " action=%s\n",
               directive.generation, identity.tgid, identity.tid,
               identity.start_boottime_ns, action_names[opts->action]);
    if (published_generation)
        *published_generation = directive.generation;
    if (opts->cursor)
        opts->cursor->generation = directive.generation;
    if (opts->ticket)
        *opts->ticket = (struct stream_ticket) { identity, directive.generation,
                                                (uint32_t)opts->action, wire_action };
    result = elapsed ? BRIDGE_STREAM_SLEEP_ELAPSED : EXIT_OK;

out:
    if (lock_fd >= 0)
        close(lock_fd);
    if (!opts->session_maps) map_set_close(&maps);
    return result;
}

/* Translate a fresh controller's local sequence under the writer lock.
 * Every subsequent frame must still follow this same epoch and writer.
 * Explicit CLI and legacy streams keep strict absolute numbering. */
static bool next_stream_signal(const struct stream_cursor *cursor,
                               const struct bridge_signal_frame *existing,
                               const struct bridge_control *control,
                               uint64_t local, uint64_t *next)
{
    if (existing->scheduler_epoch != control->scheduler_epoch ||
        !control->scheduler_epoch || !local)
        return false;
    if (!cursor) {
        *next = local;
        return local > existing->sequence;
    }
    if (cursor->epoch && (cursor->epoch != control->scheduler_epoch ||
                          cursor->sequence != existing->sequence ||
                          cursor->generation != control->last_generation))
        return false;
    uint64_t base = cursor->epoch ? cursor->offset : existing->sequence;
    return checked_add_u64(base, local, next) && *next > existing->sequence;
}

int publish_signal(const struct options *opts)
{
    struct map_set maps;
    struct bridge_control control, previous_control, rollback_control;
    struct bridge_signal_frame frame, existing, verify;
    uint32_t zero = 0;
    uint64_t now, expiry;
    int lock_fd = -1;
    int result = EXIT_PUB_FAIL;

    if (!scheduler_current(opts->session_owner)) {
        fprintf(stderr, "the active scheduler is not %s\n", BRIDGE_OPS_NAME);
        return EXIT_NO_SCHED;
    }
    if (opts->signal_sequence == 0) {
        fprintf(stderr, "signal sequence must be non-zero\n");
        return EXIT_ARGS;
    }
    if (!signal_permille_valid(opts->signal_confidence_permille) ||
        !signal_permille_valid(opts->signal_cpu_now_permille) ||
        !signal_permille_valid(opts->signal_cpu_pred_permille) ||
        !signal_permille_valid(opts->signal_decision_cpu_permille) ||
        !signal_permille_valid(opts->signal_memory_pressure_permille) ||
        !signal_permille_valid(opts->signal_thermal_permille) ||
        !signal_permille_valid(opts->signal_s1_permille) ||
        !signal_permille_valid(opts->signal_s2_permille) ||
        !signal_permille_valid(opts->signal_s3_permille) ||
        !signal_permille_valid(opts->signal_s4_permille) ||
        !signal_permille_valid(opts->signal_q_permille) ||
        opts->signal_directive >= ORCHESTRA_ACTION_COUNT ||
        opts->signal_prediction_used > 1 ||
        opts->signal_state_schema_version == 0) {
        fprintf(stderr, "signal fields are outside the fixed-point ABI bounds\n");
        return EXIT_ARGS;
    }
    if (opts->session_maps)
        maps = *opts->session_maps;
    else if (!open_runtime_maps(&maps, true)) {
        fprintf(stderr, "missing or ABI-incompatible bridge maps: %s\n", strerror(errno));
        return errno == EPROTO ? EXIT_SCHEMA : EXIT_MAP_MISSING;
    }
    lock_fd = acquire_writer_lock();
    if (lock_fd < 0) {
        fprintf(stderr, "cannot serialize signal publisher: %s\n", strerror(errno));
        result = EXIT_PERM;
        goto out;
    }
    if (!read_control(maps.fd[MAP_CONTROL], &control) || !valid_control(&control) ||
        (opts->session_maps && opts->session_epoch != control.scheduler_epoch)) {
        fprintf(stderr, "invalid control ABI\n");
        result = EXIT_SCHEMA;
        goto out;
    }
    previous_control = control;
    memset(&existing, 0, sizeof(existing));
    uint64_t sequence;
    if (bpf_lookup_raw(maps.fd[MAP_SIGNAL], &zero, &existing, BPF_F_LOCK) != 0 ||
        !next_stream_signal(opts->cursor, &existing, &control,
                            opts->signal_sequence, &sequence)) {
        fprintf(stderr, "signal sequence must increase within scheduler epoch\n");
        result = EXIT_GEN_OVERFLOW;
        goto out;
    }
    if (!monotonic_ns(&now) ||
        !checked_add_u64(now, opts->signal_max_age_ns, &expiry) ||
        opts->signal_max_age_ns == 0 ||
        opts->signal_max_age_ns > BRIDGE_SIGNAL_MAX_AGE_NS) {
        fprintf(stderr, "signal max age is outside the bounded freshness window\n");
        result = EXIT_ACTION;
        goto out;
    }

    memset(&frame, 0, sizeof(frame));
    frame.magic = ORCHESTRA_ABI_MAGIC;
    frame.abi_version = ORCHESTRA_ABI_VERSION;
    frame.value_size = sizeof(frame);
    frame.flags = BRIDGE_SIGNAL_F_METRICS_VALID |
        BRIDGE_SIGNAL_F_CONTROLLER_VALID |
        (opts->signal_prediction_used ? BRIDGE_SIGNAL_F_PREDICTION_VALID : 0);
    frame.tier = opts->signal_tier;
    frame.source_id = opts->signal_source_id;
    frame.scheduler_epoch = control.scheduler_epoch;
    frame.sequence = sequence;
    frame.published_ns = now;
    frame.expires_ns = expiry;
    frame.key_epoch = opts->signal_key_epoch;
    frame.directive = opts->signal_directive;
    frame.state_schema_version = opts->signal_state_schema_version;
    frame.prediction_used = opts->signal_prediction_used;
    frame.confidence_permille = opts->signal_confidence_permille;
    frame.cpu_now_permille = opts->signal_cpu_now_permille;
    frame.cpu_pred_permille = opts->signal_cpu_pred_permille;
    frame.decision_cpu_permille = opts->signal_decision_cpu_permille;
    frame.memory_pressure_permille = opts->signal_memory_pressure_permille;
    frame.thermal_permille = opts->signal_thermal_permille;
    frame.s1_permille = opts->signal_s1_permille;
    frame.s2_permille = opts->signal_s2_permille;
    frame.s3_permille = opts->signal_s3_permille;
    frame.s4_permille = opts->signal_s4_permille;
    frame.q_permille = opts->signal_q_permille;
    bind_signal_context(opts, &control, &frame);

    /* Refresh the common lease so a signal-only publication can feed a
     * directive that already exists.  Roll it back if frame publication fails. */
    control.publisher_heartbeat_ns = now;
    control.publisher_lease_ns = opts->lease_ns;
    /* Signal readers must remain fail-closed while the new frame is being
     * written.  In particular, an older valid frame must not be accepted
     * under the refreshed lease during this transaction. */
    control.publication_status = BRIDGE_PUB_MAP_ERROR;
    if (!write_control(maps.fd[MAP_CONTROL], &control)) {
        fprintf(stderr, "control update failed: %s\n", strerror(errno));
        goto out;
    }
    if (bpf_update_raw(maps.fd[MAP_SIGNAL], &zero, &frame,
                       BPF_EXIST | BPF_F_LOCK) != 0) {
        int saved = errno;
        rollback_control = previous_control;
        rollback_control.publication_status = BRIDGE_PUB_MAP_ERROR;
        (void)write_control(maps.fd[MAP_CONTROL], &rollback_control);
        fprintf(stderr, "signal frame update failed: %s\n", strerror(saved));
        goto out;
    }
    memset(&verify, 0, sizeof(verify));
    if (bpf_lookup_raw(maps.fd[MAP_SIGNAL], &zero, &verify, BPF_F_LOCK) != 0 ||
        !signal_equal(&frame, &verify) ||
        !read_control(maps.fd[MAP_CONTROL], &rollback_control) ||
        !valid_control(&rollback_control) ||
        !same_policy_context(&rollback_control, &frame) ||
        rollback_control.scheduler_epoch != control.scheduler_epoch ||
        rollback_control.publisher_heartbeat_ns != now ||
        rollback_control.publisher_lease_ns != opts->lease_ns) {
        rollback_control = previous_control;
        rollback_control.publication_status = BRIDGE_PUB_READBACK_FAIL;
        (void)bpf_delete_raw(maps.fd[MAP_SIGNAL], &zero);
        (void)write_control(maps.fd[MAP_CONTROL], &rollback_control);
        fprintf(stderr, "signal publication readback failed\n");
        goto out;
    }
    control.publication_status = BRIDGE_PUB_OK;
    if (!write_control(maps.fd[MAP_CONTROL], &control) ||
        !read_control(maps.fd[MAP_CONTROL], &rollback_control) ||
        !valid_control(&rollback_control) ||
        rollback_control.publication_status != BRIDGE_PUB_OK ||
        !same_policy_context(&rollback_control, &frame) ||
        rollback_control.scheduler_epoch != control.scheduler_epoch ||
        rollback_control.publisher_heartbeat_ns != now ||
        rollback_control.publisher_lease_ns != opts->lease_ns) {
        int saved = errno;

        (void)bpf_delete_raw(maps.fd[MAP_SIGNAL], &zero);
        control.publication_status = BRIDGE_PUB_READBACK_FAIL;
        (void)write_control(maps.fd[MAP_CONTROL], &control);
        errno = saved;
        fprintf(stderr, "final signal control publication failed\n");
        goto out;
    }
    if (opts->cursor) {
        opts->cursor->offset = frame.sequence - opts->signal_sequence;
        opts->cursor->epoch = control.scheduler_epoch;
        opts->cursor->sequence = frame.sequence;
        opts->cursor->generation = control.last_generation;
    }
    if (!opts->quiet)
        printf("published signal sequence=%" PRIu64 " epoch=%" PRIu64
               " expires_ns=%" PRIu64 " confidence_permille=%" PRIu32 "\n",
               frame.sequence, frame.scheduler_epoch, frame.expires_ns,
               frame.confidence_permille);
    result = EXIT_OK;
out:
    if (lock_fd >= 0)
        close(lock_fd);
    if (!opts->session_maps) map_set_close(&maps);
    return result;
}

int clear_directives(const struct options *opts)
{
    struct map_set maps;
    struct bridge_control control;
    struct orchestra_task_identity identity, next;
    int lock_fd;
    int result = EXIT_OK;

    if (!open_runtime_maps(&maps, false))
        return EXIT_MAP_MISSING;
    lock_fd = acquire_writer_lock();
    if (lock_fd < 0) {
        map_set_close(&maps);
        return EXIT_PERM;
    }
    if (!read_control(maps.fd[MAP_CONTROL], &control) || !valid_control(&control)) {
        result = EXIT_SCHEMA;
        goto out;
    }
    if (opts->target_set) {
        if (!resolve_identity(&maps, opts->target_tid, control.scheduler_epoch,
                              &identity) ||
            (bpf_delete_raw(maps.fd[MAP_DIRECTIVE], &identity) != 0 &&
             errno != ENOENT))
            result = EXIT_TASK;
    } else {
        bool have_key = false;

        while (bpf_next_key_raw(maps.fd[MAP_DIRECTIVE],
                                have_key ? &identity : NULL, &next) == 0) {
            if (bpf_delete_raw(maps.fd[MAP_DIRECTIVE], &next) != 0 && errno != ENOENT) {
                result = EXIT_PUB_FAIL;
                break;
            }
            /* Deletion restarts iteration; this cannot skip a hash entry. */
            have_key = false;
        }
    }
    /* Never reset last_generation: clear cannot create an ABA identity. */
    if (result == EXIT_OK)
        puts("cleared; scheduler epoch and generation were preserved");
out:
    close(lock_fd);
    map_set_close(&maps);
    return result;
}
