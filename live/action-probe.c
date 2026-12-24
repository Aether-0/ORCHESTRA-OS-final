// SPDX-License-Identifier: MIT
// Synthetic inputs for the disposable two-vCPU guest. No affinity changes.
#define _GNU_SOURCE
#ifdef NDEBUG
#error "The guest probe requires active assertions"
#endif
#include <assert.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include "orchestra_bridge_abi_v2.h"

static void send_request(int tx, int rx, const struct bridge_stream_request *r,
                         uint64_t generation)
{
    struct bridge_stream_response reply;
    assert(write(tx, r, sizeof(*r)) == sizeof(*r));
    assert(read(rx, &reply, sizeof(reply)) == sizeof(reply));
    assert(reply.magic == r->magic && reply.abi_version == r->abi_version);
    assert(reply.value_size == sizeof(reply) && reply.sequence == r->sequence);
    assert(!reply.status && reply.generation == generation);
}

static void report_cpu(int fd)
{
    int cpu = sched_getcpu();
    assert(cpu == 0 || cpu == 1);
    assert(write(fd, &cpu, sizeof(cpu)) == sizeof(cpu));
}

int main(void)
{
    const uint32_t actions[] = { ORCHESTRA_ACTION_MIGRATE, ORCHESTRA_ACTION_YIELD,
        ORCHESTRA_ACTION_THROTTLE, ORCHESTRA_ACTION_SLEEP, ORCHESTRA_ACTION_RUN };
    int tx[2], rx[2], start[2], done[2], status;
    assert(!pipe(tx) && !pipe(rx));
    pid_t bridge = fork();
    assert(bridge >= 0);
    if (!bridge) {
        assert(dup2(tx[0], 0) == 0 && dup2(rx[1], 1) == 1);
        close(tx[0]); close(tx[1]); close(rx[0]); close(rx[1]);
        assert(!setenv("ORCHESTRA_OBSERVE", "1", 1));
        execl("/bin/orchestra_bridge", "orchestra_bridge", "--stream", (char *)0);
        _exit(1);
    }
    close(tx[0]); close(rx[1]);
    assert(!pipe(start) && !pipe(done));
    pid_t worker = fork();
    assert(worker >= 0);
    if (!worker) {
        char token;
        close(tx[1]); close(rx[0]); close(start[1]); close(done[0]);
        report_cpu(done[1]);
        while (read(start[0], &token, 1) == 1)
            report_cpu(done[1]);
        _exit(0);
    }
    close(start[0]); close(done[1]);
    int before;
    assert(read(done[0], &before, sizeof(before)) == sizeof(before));
    struct bridge_stream_request prep = {
        .magic = BRIDGE_STREAM_MAGIC, .abi_version = ORCHESTRA_ABI_VERSION,
        .value_size = sizeof(prep), .sequence = 1, .target_tid = (uint32_t)worker,
        .stream_flags = BRIDGE_STREAM_F_SESSION | BRIDGE_STREAM_F_PREPARE
    };
    send_request(tx[1], rx[0], &prep, 0);
    for (unsigned i = 0; i < sizeof(actions) / sizeof(actions[0]); i++) {
        struct bridge_stream_request r = {
            .magic = BRIDGE_STREAM_MAGIC, .abi_version = ORCHESTRA_ABI_VERSION,
            .value_size = sizeof(r), .sequence = i + 2u, .action = actions[i],
            .target_tid = (uint32_t)worker, .target_cpu = ORCHESTRA_CPU_ANY,
            .controller_state = ORCHESTRA_CTRL_NORMAL, .policy_mode = ORCHESTRA_POLICY_EVALUATE,
            .expiry_duration_ns = 500000000, .signal_max_age_ns = 500000000,
            .stream_flags = BRIDGE_STREAM_F_SESSION | BRIDGE_STREAM_F_PUBLISH_SIGNAL |
                            BRIDGE_STREAM_F_REQUIRE_SIGNAL,
            .signal_sequence = i + 1u, .signal_tier = 1, .signal_directive = actions[i],
            .signal_state_schema_version = 2, .signal_cpu_now_permille = 850,
            .signal_decision_cpu_permille = 850, .signal_cpu_pred_permille = 850,
            .signal_confidence_permille = 950
        };
        if (r.action == ORCHESTRA_ACTION_MIGRATE)
            r.target_cpu = (uint32_t)(1 - before);
        if (r.action == ORCHESTRA_ACTION_THROTTLE) {
            r.throttle_period_ns = 27000000;
            r.throttle_budget_ns = 2000000;
        }
        if (r.action == ORCHESTRA_ACTION_SLEEP) {
            struct timespec now;
            assert(!clock_gettime(CLOCK_MONOTONIC, &now));
            r.not_before_ns = (uint64_t)now.tv_sec * 1000000000u +
                              (uint64_t)now.tv_nsec + 80000000u;
        }
        send_request(tx[1], rx[0], &r, i + 1u);
        assert(write(start[1], "x", 1) == 1);
        int after;
        assert(read(done[0], &after, sizeof(after)) == sizeof(after));
        printf("STEP %u action=%u before=%d target=%d after=%d\n",
               i + 1, actions[i], before, (int)r.target_cpu, after);
        fflush(stdout);
        before = after;
        usleep(125000);
    }
    close(tx[1]); close(rx[0]);
    assert(waitpid(bridge, &status, 0) == bridge && !status);
    close(start[1]); close(done[0]);
    assert(waitpid(worker, &status, 0) == worker && !status);
    puts("Stream completed. Inspect OBS for execution and target evidence.");
}
