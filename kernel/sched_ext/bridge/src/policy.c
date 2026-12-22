/* SPDX-License-Identifier: GPL-2.0 */
/* Stage, verify, commit or abort one generation of the policy bank. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <unistd.h>

#include "policy.h"
#include "maps.h"
#include "validation.h"

static void record_v8_policy_transition(int fd, bool rollback)
{
    struct orchestra_telemetry_v8 telemetry;
    uint32_t key = 0;

    if (bpf_lookup_raw(fd, &key, &telemetry, BPF_F_LOCK) != 0)
        return;
    if (rollback)
        telemetry.policy_rollback_count++;
    else
        telemetry.policy_commit_count++;
    (void)bpf_update_raw(fd, &key, &telemetry, BPF_EXIST | BPF_F_LOCK);
}
/* Relabel a retained policy bank before publishing it under a new generation.
 * Policy entries live in a fixed-size ARRAY map, so this bounded pass keeps
 * rollback atomic from the scheduler's point of view: the bank is inactive
 * until the metadata flip, and no previously issued generation is reused. */
static bool refresh_policy_bank_generation(int fd, uint32_t bank,
                                           uint64_t generation)
{
    uint32_t state;

    if (fd < 0 || bank >= ORCHESTRA_KERNEL_POLICY_BANK_COUNT ||
        generation == 0)
        return false;
    for (state = 0; state < ORCHESTRA_KERNEL_MAX_POLICY_STATES; state++) {
        struct orchestra_policy_entry_v8 entry;
        struct orchestra_policy_entry_v8 verify;
        uint32_t key = bank * ORCHESTRA_KERNEL_MAX_POLICY_STATES + state;

        memset(&entry, 0, sizeof(entry));
        if (bpf_lookup_raw(fd, &key, &entry, BPF_F_LOCK) != 0)
            return false;
        if (entry.value_size == 0 && entry.magic == 0)
            continue;
        if (entry.magic != ORCHESTRA_ABI_MAGIC ||
            entry.abi_version != ORCHESTRA_KERNEL_ABI_VERSION ||
            entry.value_size != sizeof(entry) ||
            entry.policy_schema_version != ORCHESTRA_KERNEL_POLICY_SCHEMA_VERSION ||
            entry.state_index != state ||
            entry.action >= ORCHESTRA_ACTION_COUNT ||
            entry.controller_state >= ORCHESTRA_CTRL_COUNT ||
            (entry.flags & ORCHESTRA_POLICY_V8_F_VALID) == 0 ||
            (entry.capability_mask & (1u << entry.action)) == 0 ||
            entry.policy_generation == 0)
            return false;
        entry.policy_generation = generation;
        if (bpf_update_raw(fd, &key, &entry, BPF_EXIST | BPF_F_LOCK) != 0)
            return false;
        memset(&verify, 0, sizeof(verify));
        if (bpf_lookup_raw(fd, &key, &verify, BPF_F_LOCK) != 0 ||
            verify.policy_generation != generation ||
            verify.state_index != state)
            return false;
    }
    return true;
}

static bool restore_inactive_policy_bank(int fd, uint32_t active_bank)
{
    uint32_t state;
    uint32_t inactive_bank;

    if (fd < 0 || active_bank >= ORCHESTRA_KERNEL_POLICY_BANK_COUNT)
        return false;
    inactive_bank = active_bank ^ 1u;
    for (state = 0; state < ORCHESTRA_KERNEL_MAX_POLICY_STATES; state++) {
        struct orchestra_policy_entry_v8 entry;
        uint32_t active_key = active_bank * ORCHESTRA_KERNEL_MAX_POLICY_STATES + state;
        uint32_t inactive_key = inactive_bank * ORCHESTRA_KERNEL_MAX_POLICY_STATES + state;

        memset(&entry, 0, sizeof(entry));
        if (bpf_lookup_raw(fd, &active_key, &entry, BPF_F_LOCK) != 0 ||
            bpf_update_raw(fd, &inactive_key, &entry,
                           BPF_EXIST | BPF_F_LOCK) != 0)
            return false;
    }
    return true;
}

int policy_command(const struct options *opts)
{
    struct map_set maps;
    struct bridge_control control, rollback_control, verify_control;
    struct orchestra_policy_meta_v8 meta, previous_meta, verify_meta;
    struct orchestra_policy_entry_v8 entry, verify_entry;
    uint32_t key;
    uint64_t now;
    uint64_t next_generation;
    uint32_t inactive_bank;
    uint32_t zero = 0;
    bool lifecycle_transition;
    bool rollback_request;
    int lock_fd = -1;
    int result = EXIT_PUB_FAIL;

    if (!scheduler_loaded()) {
        fprintf(stderr, "the active scheduler is not %s\n", BRIDGE_OPS_NAME);
        return EXIT_NO_SCHED;
    }
    if (!open_runtime_maps(&maps, true) || !open_v8_maps(&maps)) {
        map_set_close(&maps);
        return errno == EPROTO ? EXIT_SCHEMA : EXIT_MAP_MISSING;
    }
    lock_fd = acquire_writer_lock();
    if (lock_fd < 0) {
        result = EXIT_PERM;
        goto out;
    }
    if (!read_control(maps.fd[MAP_CONTROL], &control) ||
        !valid_control(&control)) {
        result = EXIT_SCHEMA;
        goto out;
    }
    memset(&meta, 0, sizeof(meta));
    if (bpf_lookup_raw(maps.fd[MAP_POLICY_META_V8], &zero, &meta,
                       BPF_F_LOCK) != 0 ||
        !valid_policy_meta_v8(&meta, control.scheduler_epoch)) {
        result = EXIT_SCHEMA;
        goto out;
    }
    previous_meta = meta;
    rollback_control = control;
    if (opts->policy_abort && (opts->policy_entry || opts->policy_commit)) {
        result = EXIT_ARGS;
        goto out;
    }
    if (opts->policy_abort) {
        if (!restore_inactive_policy_bank(maps.fd[MAP_POLICY_ENTRY_V8],
                                          meta.active_bank)) {
            result = EXIT_PUB_FAIL;
            goto out;
        }
        if (!opts->quiet)
            printf("discarded staged policy bank; active bank=%" PRIu32
                   " generation=%" PRIu64 "\n",
                   meta.active_bank, meta.policy_generation);
        result = EXIT_OK;
        goto out;
    }
    lifecycle_transition = opts->policy_mode_set &&
        opts->policy_mode != ORCHESTRA_POLICY_EVALUATE;
    rollback_request = opts->controller_set &&
        opts->controller_state == ORCHESTRA_CTRL_ROLLBACK;
    if (opts->policy_entry && rollback_request) {
        fprintf(stderr, "cannot stage a new policy while requesting rollback\n");
        result = EXIT_ARGS;
        goto out;
    }
    if ((opts->policy_entry || opts->policy_commit) &&
        meta.policy_mode == ORCHESTRA_POLICY_EVALUATE &&
        !lifecycle_transition && !rollback_request) {
        fprintf(stderr,
                "EVALUATE freezes the active policy; explicitly transition "
                "to TRAIN or ADAPT before committing\n");
        result = EXIT_ARGS;
        goto out;
    }
    if (!monotonic_ns(&now)) {
        result = EXIT_PUB_FAIL;
        goto out;
    }
    inactive_bank = meta.active_bank ^ 1u;
    if (!next_policy_generation(meta.policy_generation, &next_generation)) {
        result = EXIT_GEN_OVERFLOW;
        goto out;
    }

    if (opts->policy_entry) {
        if (!opts->policy_state_set || !opts->action_set ||
            opts->policy_state_index >= ORCHESTRA_KERNEL_MAX_POLICY_STATES) {
            result = EXIT_ARGS;
            goto out;
        }
        key = inactive_bank * ORCHESTRA_KERNEL_MAX_POLICY_STATES +
            opts->policy_state_index;
        memset(&entry, 0, sizeof(entry));
        entry.magic = ORCHESTRA_ABI_MAGIC;
        entry.abi_version = ORCHESTRA_KERNEL_ABI_VERSION;
        entry.value_size = sizeof(entry);
        entry.policy_schema_version = ORCHESTRA_KERNEL_POLICY_SCHEMA_VERSION;
        entry.state_index = opts->policy_state_index;
        entry.action = (uint32_t)opts->action;
        entry.flags = ORCHESTRA_POLICY_V8_F_VALID;
        entry.controller_state = opts->controller_state;
        entry.capability_mask = 1u << entry.action;
        entry.target_cpu = opts->target_cpu;
        entry.slice_ns = opts->slice_ns == 0 ? ORCHESTRA_V8_DEFAULT_SLICE_NS :
            opts->slice_ns;
        entry.not_before_ns = opts->not_before_ns;
        entry.throttle_period_ns = opts->throttle_period_ns;
        entry.throttle_budget_ns = opts->throttle_budget_ns;
        entry.policy_generation = next_generation;
        if (bpf_update_raw(maps.fd[MAP_POLICY_ENTRY_V8], &key, &entry,
                            BPF_ANY | BPF_F_LOCK) != 0 ||
            bpf_lookup_raw(maps.fd[MAP_POLICY_ENTRY_V8], &key, &verify_entry,
                           BPF_F_LOCK) != 0 ||
            verify_entry.magic != entry.magic ||
            verify_entry.state_index != entry.state_index ||
            verify_entry.action != entry.action ||
            verify_entry.policy_generation != entry.policy_generation) {
            result = EXIT_PUB_FAIL;
            goto out;
        }
        if (!opts->policy_commit) {
            if (!opts->quiet)
                printf("staged policy bank=%" PRIu32 " state=%" PRIu32
                       " action=%s generation=%" PRIu64 "\n",
                       inactive_bank, entry.state_index,
                       entry.action < ORCHESTRA_ACTION_COUNT ?
                           action_names[entry.action] : "INVALID",
                       entry.policy_generation);
            result = EXIT_OK;
            goto out;
        }
    }

    if (opts->policy_commit) {
        if (rollback_request) {
            if (previous_meta.previous_generation == 0) {
                fprintf(stderr, "no previous policy generation is available for rollback\n");
                result = EXIT_ARGS;
                goto out;
            }
            /* Rollback selects the retained bank, but must not rewind the
             * generation.  Reusing an earlier generation would let delayed
             * directives or readers pass an ABA/replay check.  The retained
             * entries are relabelled while the bank is inactive below. */
            if (!refresh_policy_bank_generation(maps.fd[MAP_POLICY_ENTRY_V8],
                                                inactive_bank, next_generation)) {
                result = EXIT_PUB_FAIL;
                goto out;
            }
        }
        meta.active_bank = inactive_bank;
        meta.previous_generation = previous_meta.policy_generation;
        meta.policy_generation = next_generation;
        meta.policy_mode = opts->policy_mode_set ? opts->policy_mode :
            meta.policy_mode;
        meta.controller_state = opts->controller_set ? opts->controller_state :
            meta.controller_state;
        meta.controller_schema_version =
            ORCHESTRA_KERNEL_CONTROLLER_SCHEMA_VERSION;
        meta.flags = ORCHESTRA_POLICY_META_V8_F_ACTIVE_VALID |
            (1u << (1u + meta.policy_mode));
        if (meta.controller_state == ORCHESTRA_CTRL_ROLLBACK)
            meta.flags |= ORCHESTRA_POLICY_META_V8_F_ROLLBACK;
        if (meta.controller_state == ORCHESTRA_CTRL_RECOVERY)
            meta.flags |= ORCHESTRA_POLICY_META_V8_F_RECOVERY;
        meta.scheduler_epoch = control.scheduler_epoch;
        meta.published_ns = now;
        meta.capability_flags = ORCHESTRA_KERNEL_REQUIRED_CAPS;
        /* Invalidate scheduler readers before flipping the policy bank.  The
         * active metadata and control records become visible together only
         * after the final control publication succeeds. */
        control.publication_status = BRIDGE_PUB_MAP_ERROR;
        if (!write_control(maps.fd[MAP_CONTROL], &control)) {
            result = EXIT_PUB_FAIL;
            goto out;
        }
        if (bpf_update_raw(maps.fd[MAP_POLICY_META_V8], &zero, &meta,
                           BPF_EXIST | BPF_F_LOCK) != 0 ||
            bpf_lookup_raw(maps.fd[MAP_POLICY_META_V8], &zero, &verify_meta,
                           BPF_F_LOCK) != 0 ||
            verify_meta.active_bank != meta.active_bank ||
            verify_meta.policy_generation != meta.policy_generation) {
            result = EXIT_PUB_FAIL;
            goto out;
        }
        control.controller_state = meta.controller_state;
        control.policy_mode = meta.policy_mode;
        control.policy_generation = meta.policy_generation;
        control.publication_status = BRIDGE_PUB_OK;
        if (!write_control(maps.fd[MAP_CONTROL], &control) ||
            !read_control(maps.fd[MAP_CONTROL], &verify_control) ||
            !valid_control(&verify_control) ||
            verify_control.publication_status != BRIDGE_PUB_OK ||
            verify_control.scheduler_epoch != control.scheduler_epoch ||
            verify_control.policy_generation != control.policy_generation ||
            verify_control.controller_state != control.controller_state ||
            verify_control.policy_mode != control.policy_mode) {
            /* The old bank remains the safe active policy if the auxiliary
             * control record cannot be updated after the meta flip. */
            (void)bpf_update_raw(maps.fd[MAP_POLICY_META_V8], &zero,
                                 &previous_meta, BPF_EXIST | BPF_F_LOCK);
            rollback_control.publication_status = BRIDGE_PUB_READBACK_FAIL;
            (void)write_control(maps.fd[MAP_CONTROL], &rollback_control);
            result = EXIT_PUB_FAIL;
            goto out;
        }
        record_v8_policy_transition(maps.fd[MAP_TEL_V8], rollback_request);
        if (!opts->quiet)
            printf("committed policy bank=%" PRIu32 " generation=%" PRIu64
                   " mode=%" PRIu32 " controller=%s\n",
                   meta.active_bank, meta.policy_generation, meta.policy_mode,
                   meta.controller_state < ORCHESTRA_CTRL_COUNT ?
                       controller_names[meta.controller_state] : "INVALID");
        result = EXIT_OK;
    }
out:
    if (lock_fd >= 0)
        close(lock_fd);
    map_set_close(&maps);
    return result;
}
