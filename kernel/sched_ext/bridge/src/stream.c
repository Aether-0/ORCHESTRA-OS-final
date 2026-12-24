/* SPDX-License-Identifier: GPL-2.0 */
/* Read bounded binary requests and return one response per request. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>
#include "maps.h"
#include <stdio.h>
#include <unistd.h>
#include <time.h>

#include <sys/stat.h>
#include "tasks.h"
#include "stream.h"
#include "publication.h"
#include "validation.h"

/* The prepared client sends up to eight requests in a single write.
 * Only group complete records already in hand. A short write, a split
 * request or a synchronous single-record caller must never wait for
 * another request to obtain its reply. */
enum { STREAM_BURST = 8 };
struct stream_input {
    unsigned char bytes[STREAM_BURST * sizeof(struct bridge_stream_request)];
    size_t offset, used;
};

static int read_request(int fd, struct stream_input *in,
                        struct bridge_stream_request *request, bool prepared)
{
    size_t size = sizeof(*request);
    if (in->used - in->offset < size) {
        in->used -= in->offset;
        if (in->used)
            memmove(in->bytes, in->bytes + in->offset, in->used);
        in->offset = 0;
        size_t limit = prepared ? sizeof(in->bytes) : size;
        while (in->used < size) {
            ssize_t n = read(fd, in->bytes + in->used, limit - in->used);
            if (n < 0 && errno == EINTR)
                continue;
            if (n <= 0)
                return !n && !in->used ? 0 : -1;
            in->used += (size_t)n;
        }
    }
    memcpy(request, in->bytes + in->offset, size);
    in->offset += size;
    return 1;
}

/* Once a stream is claimed, a malformed request cannot opt back out
 * of fail-stop handling by omitting the session flag. */
static bool stream_must_stop(int stream_fd, uint32_t flags, int status)
{
    return (stream_fd >= 0 || (flags & BRIDGE_STREAM_F_SESSION)) &&
           status != EXIT_OK && status != BRIDGE_STREAM_SLEEP_ELAPSED;
}

static bool write_full(int fd, const void *buffer, size_t size)
{
    const uint8_t *cursor = buffer;
    size_t offset = 0;

    while (offset < size) {
        ssize_t count = write(fd, cursor + offset, size - offset);
        if (count < 0 && errno == EINTR)
            continue;
        if (count <= 0)
            return false;
        offset += (size_t)count;
    }
    return true;
}

/* Sample the preceding ticket just before replacement, or at EOF while
 * worker identities are still alive. An unobserved generation stays zero. */
#define STREAM_WORKER_LIMIT 64u
/* At clean EOF the controller still has live workers, but the last
 * publication can precede its first running callback. Share one budget
 * across the entire final batch, well within the 200 ms shutdown grace.
 * Never sleep in the publication path or manufacture missing evidence. */
#define OBSERVATION_GRACE_NS UINT64_C(40000000)
static bool await_execution(uint64_t start, uint64_t now,
                            const struct stream_ticket *ticket,
                            const struct bridge_task_telemetry *t)
{
    if (!start || now < start || now - start >= OBSERVATION_GRACE_NS ||
        t->generation > ticket->generation)
        return false;
    if (t->generation != ticket->generation)
        return true;
    return !(t->observed & (BRIDGE_OBS_ERROR | BRIDGE_OBS_HINT_MISS |
                            (31u << BRIDGE_OBS_RUNNING)));
}

static void report_ticket(const struct map_set *maps,
                          const struct stream_cursor *cursor,
                          const struct stream_ticket *ticket, uint64_t drain_start)
{
    struct bridge_task_telemetry t = {0};
    if (!ticket->generation)
        return;
    for (;;) {
        uint64_t now;
        struct timespec pause = { .tv_nsec = 1000000 };
        if (bpf_lookup_raw(maps->fd[MAP_TASK_TELEMETRY], &ticket->identity,
                           &t, BPF_F_LOCK) != 0) {
            memset(&t, 0, sizeof(t));
            if (errno != ENOENT) break;
        }
        if (!drain_start || !monotonic_ns(&now) ||
            !await_execution(drain_start, now, ticket, &t) ||
            nanosleep(&pause, NULL) != 0)
            break;
    }
    if (t.generation != ticket->generation)
        memset(&t, 0, sizeof(t));
    fprintf(stderr, "OBS %" PRIu64 " %u %" PRIu64 " %" PRIu64
            " %u %u %u %u %u %u %u %u %u %u\n",
            cursor->epoch, ticket->identity.tid, ticket->identity.start_boottime_ns,
            ticket->generation, ticket->requested, t.observed & 31u,
            (t.observed >> 5) & 31u, (t.observed >> 10) & 31u,
            (t.observed >> 15) & 31u, !!(t.observed & BRIDGE_OBS_FALLBACK),
            !!(t.observed & BRIDGE_OBS_ERROR),
            (t.observed & BRIDGE_OBS_REASON_MASK) >> BRIDGE_OBS_REASON_SHIFT,
            ticket->published, !!(t.observed & BRIDGE_OBS_HINT_MISS));
}

/* Only a TID and transport sequence can accompany a preflight record. */
static bool valid_prepare(const struct bridge_stream_request *r)
{
    struct bridge_stream_request expected = {
        .magic = BRIDGE_STREAM_MAGIC, .abi_version = ORCHESTRA_ABI_VERSION,
        .value_size = sizeof(expected), .sequence = r->sequence,
        .stream_flags = BRIDGE_STREAM_F_SESSION | BRIDGE_STREAM_F_PREPARE,
        .target_tid = r->target_tid
    };
    return r->sequence && r->target_tid && !memcmp(&expected, r, sizeof(expected));
}

struct pin_snapshot {
    dev_t dev[MAP_SIGNAL + 1];
    ino_t ino[MAP_SIGNAL + 1];
};

/* Reuse the checked descriptors only while their original pins survive. */
static bool check_pins(struct pin_snapshot *pins, bool capture)
{
    for (int i = MAP_CONTROL; i <= MAP_SIGNAL; i++) {
        struct stat st;
        if (lstat(map_specs[i].path, &st) || !S_ISREG(st.st_mode))
            return false;
        if (capture) {
            pins->dev[i] = st.st_dev;
            pins->ino[i] = st.st_ino;
        } else if (pins->dev[i] != st.st_dev || pins->ino[i] != st.st_ino)
            return false;
    }
    return true;
}

int stream_command(void)
{
    struct stream_cursor cursor = {0};
    struct stream_binding bindings[STREAM_WORKER_LIMIT] = {0};
    struct stream_ticket tickets[STREAM_WORKER_LIMIT] = {0};
    struct map_set observation_maps;
    struct pin_snapshot pins = {0};
    struct scheduler_files owner = { .state = -1, .ops = -1 };
    bool prepared = false;
    uint64_t prepared_epoch = 0;
    const char *audit = getenv("ORCHESTRA_OBSERVE");
    bool observe = audit && strcmp(audit, "1") == 0;
    bool observer_open = false;
    int stream_fd = -1;
    int result = EXIT_OK;
    struct bridge_stream_request request;
    int read_status;
    uint64_t last_sequence = 0;

    struct stream_input in = {0};
    struct bridge_stream_response replies[STREAM_BURST];
    size_t pending = 0;

    while ((read_status = read_request(STDIN_FILENO, &in, &request, prepared)) == 1) {
        struct bridge_stream_response response = {
            .magic = BRIDGE_STREAM_MAGIC,
            .abi_version = ORCHESTRA_ABI_VERSION,
            .value_size = sizeof(response),
            .sequence = request.sequence
        };
        struct options opts;
        uint64_t generation = 0;

        memset(&opts, 0, sizeof(opts));
        opts.quiet = true;
        opts.stream = true;
        opts.publish = true;
        opts.action_set = true;
        opts.target_set = true;
        opts.target_cpu = ORCHESTRA_CPU_ANY;
        opts.expiry_duration_ns = DEFAULT_EXPIRY_NS;
        opts.lease_ns = DEFAULT_LEASE_NS;
        opts.controller_state = ORCHESTRA_CTRL_NORMAL;
        opts.policy_mode = ORCHESTRA_POLICY_EVALUATE;
        bool prepare = (request.stream_flags & BRIDGE_STREAM_F_PREPARE) != 0;
        if (prepare ? (!valid_prepare(&request) || cursor.epoch ||
                       request.sequence <= last_sequence) :
            (request.magic != BRIDGE_STREAM_MAGIC ||
            request.abi_version != ORCHESTRA_ABI_VERSION ||
            request.value_size != sizeof(request) ||
            request.sequence == 0 || request.sequence <= last_sequence ||
            request.action >= ORCHESTRA_ACTION_COUNT ||
            (request.stream_flags & ~(BRIDGE_STREAM_F_PUBLISH_SIGNAL |
              BRIDGE_STREAM_F_REQUIRE_SIGNAL | BRIDGE_STREAM_F_SESSION)) ||
            ((request.stream_flags & BRIDGE_STREAM_F_SESSION) &&
             !(request.stream_flags & BRIDGE_STREAM_F_REQUIRE_SIGNAL)) ||
            (stream_fd >= 0 && !(request.stream_flags & BRIDGE_STREAM_F_SESSION)) ||
            request.target_tid == 0 ||
            request.controller_state >= ORCHESTRA_CTRL_COUNT ||
            request.policy_mode >= ORCHESTRA_POLICY_COUNT ||
            request.expiry_duration_ns == 0 ||
            request.expiry_duration_ns > BRIDGE_EXPIRY_MAX_NS ||
            ((request.stream_flags & BRIDGE_STREAM_F_PUBLISH_SIGNAL) != 0 &&
             !stream_signal_fields_valid(&request)))) {
            response.status = EXIT_ARGS;
        } else {
            if (request.stream_flags & BRIDGE_STREAM_F_SESSION) {
                if (stream_fd < 0) {
                    if ((!prepare && !(request.stream_flags & BRIDGE_STREAM_F_PUBLISH_SIGNAL)) ||
                        (stream_fd = acquire_stream_lock()) < 0) {
                        fprintf(stderr, "cannot claim exclusive signal stream\n");
                        result = EXIT_PERM;
                        break;
                    }
                    prepared = prepare;
                    if (prepared && !scheduler_files_open(&owner)) {
                        result = EXIT_NO_SCHED;
                        break;
                    }
                    if (observe || prepared) {
                        observer_open = (!prepared || check_pins(&pins, true)) &&
                            open_runtime_maps(&observation_maps, true);
                        if (!observer_open) {
                            result = EXIT_MAP_MISSING;
                            break;
                        }
                    }
                }
                if (prepared) {
                    if (!check_pins(&pins, false)) {
                        fprintf(stderr, "bridge map pins changed during session\n");
                        result = EXIT_MAP_MISSING;
                        break;
                    }
                    opts.session_owner = &owner;
                    opts.session_maps = &observation_maps;
                    opts.session_epoch = prepared_epoch;
                }
                opts.cursor = &cursor;
                unsigned i;
                for (i = 0; i < STREAM_WORKER_LIMIT; i++)
                    if (!bindings[i].identity.tid || bindings[i].identity.tid == request.target_tid)
                        break;
                if (i == STREAM_WORKER_LIMIT) {
                    result = EXIT_TASK;
                    break;
                }
                opts.binding = &bindings[i];
                if (prepare) {
                    struct bridge_control ctl;
                    struct orchestra_task_identity id;
                    opts.target_tid = request.target_tid;
                    if (!prepared || !scheduler_loaded() || opts.binding->identity.tid ||
                        !read_control(observation_maps.fd[MAP_CONTROL], &ctl) ||
                        !valid_control(&ctl) ||
                        (prepared_epoch && prepared_epoch != ctl.scheduler_epoch) ||
                        !publication_identity(&opts, &observation_maps, ctl.scheduler_epoch, &id)) {
                        result = EXIT_TASK;
                        break;
                    }
                    prepared_epoch = ctl.scheduler_epoch;
                    last_sequence = request.sequence;
                    if (!write_full(STDOUT_FILENO, &response, sizeof(response))) {
                        result = EXIT_PUB_FAIL;
                        break;
                    }
                    continue;
                }
                if (prepared && (!opts.binding->identity.tid ||
                    (!cursor.epoch && !(request.stream_flags & BRIDGE_STREAM_F_PUBLISH_SIGNAL)))) {
                    result = EXIT_TASK;
                    break;
                }
                if (observer_open && observe) {
                    report_ticket(&observation_maps, &cursor, &tickets[i], 0);
                    tickets[i].generation = 0;
                    opts.ticket = &tickets[i];
                }
            }
            last_sequence = request.sequence;
            opts.action = (enum orchestra_action_id)request.action;
            opts.target_tid = request.target_tid;
            opts.target_cpu = request.target_cpu;
            opts.slice_ns = request.slice_ns;
            opts.not_before_ns = request.not_before_ns;
            opts.throttle_period_ns = request.throttle_period_ns;
            opts.throttle_budget_ns = request.throttle_budget_ns;
            opts.expiry_duration_ns = request.expiry_duration_ns;
            opts.controller_state = request.controller_state;
            opts.policy_mode = request.policy_mode;
            opts.policy_generation = request.policy_generation;
            opts.controller_set = true;
            opts.policy_mode_set = true;
            opts.policy_generation_set = true;
            opts.require_signal =
                (request.stream_flags & BRIDGE_STREAM_F_REQUIRE_SIGNAL) != 0;
            if ((request.stream_flags & BRIDGE_STREAM_F_PUBLISH_SIGNAL) != 0) {
                opts.signal_publish = true;
                opts.signal_sequence = request.signal_sequence;
                opts.signal_max_age_ns = request.signal_max_age_ns;
                opts.signal_tier = request.signal_tier;
                opts.signal_source_id = request.signal_source_id;
                opts.signal_key_epoch = request.signal_key_epoch;
                opts.signal_directive = request.signal_directive;
                opts.signal_state_schema_version =
                    request.signal_state_schema_version;
                opts.signal_prediction_used = request.signal_prediction_used;
                opts.signal_confidence_permille =
                    request.signal_confidence_permille;
                opts.signal_cpu_now_permille = request.signal_cpu_now_permille;
                opts.signal_cpu_pred_permille = request.signal_cpu_pred_permille;
                opts.signal_decision_cpu_permille =
                    request.signal_decision_cpu_permille;
                opts.signal_memory_pressure_permille =
                    request.signal_memory_pressure_permille;
                opts.signal_thermal_permille = request.signal_thermal_permille;
                opts.signal_s1_permille = request.signal_s1_permille;
                opts.signal_s2_permille = request.signal_s2_permille;
                opts.signal_s3_permille = request.signal_s3_permille;
                opts.signal_s4_permille = request.signal_s4_permille;
                opts.signal_q_permille = request.signal_q_permille;
                response.status = publish_signal(&opts);
            } else {
                response.status = EXIT_OK;
            }
            if (response.status == EXIT_OK)
                response.status = publish_directive(&opts, &generation);
            response.generation = generation;
        }
        if (prepared && !check_pins(&pins, false)) {
            result = EXIT_MAP_MISSING;
            break;
        }
        /* Keep separate readbacks and ordered statuses. Flush the valid
         * prefix and first error before aborting a pipelined session. */
        bool abort_batch = stream_must_stop(stream_fd, request.stream_flags, response.status);
        replies[pending++] = response;
        if (abort_batch || !prepared || pending == STREAM_BURST ||
            in.used - in.offset < sizeof(request)) {
            if (!write_full(STDOUT_FILENO, replies, pending * sizeof(response))) {
                result = EXIT_PUB_FAIL;
                break;
            }
            pending = 0;
        }
        if (abort_batch) {
            result = EXIT_PUB_FAIL;
            break;
        }
    }
    if (observer_open) {
        uint64_t drain_start = 0;
        if (result == EXIT_OK && read_status == 0)
            (void)monotonic_ns(&drain_start);
        for (unsigned i = 0; i < STREAM_WORKER_LIMIT; i++)
            report_ticket(&observation_maps, &cursor, &tickets[i], drain_start);
        map_set_close(&observation_maps);
    }
    for (unsigned i = 0; i < STREAM_WORKER_LIMIT; i++)
        if (bindings[i].identity.tid && bindings[i].pidfd >= 0)
            close(bindings[i].pidfd);
    scheduler_files_close(&owner);
    if (stream_fd >= 0)
        close(stream_fd);
    return result != EXIT_OK ? result : (read_status == 0 ? EXIT_OK : EXIT_PUB_FAIL);
}
