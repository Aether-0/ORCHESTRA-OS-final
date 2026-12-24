// SPDX-License-Identifier: MIT
// Guest-only transport regression. Uses the bridge installed in the guest.
#define _GNU_SOURCE
#include <assert.h>
#include <stdio.h>
#include <stdint.h>
#include <time.h>
#include <unistd.h>
#include <sys/wait.h>
#include "orchestra_bridge_abi_v2.h"

int main(void)
{
    int tx[2], rx[2], status;
    assert(!pipe(tx) && !pipe(rx));
    pid_t pid = fork();
    assert(pid >= 0);
    if (!pid) {
        assert(dup2(tx[0], 0) == 0 && dup2(rx[1], 1) == 1);
        close(tx[0]); close(tx[1]); close(rx[0]); close(rx[1]);
        execl("/bin/orchestra_bridge", "orchestra_bridge", "--stream", (char *)0);
        _exit(1);
    }
    close(tx[0]); close(rx[1]);
    struct bridge_stream_request r = {
        .magic = BRIDGE_STREAM_MAGIC, .abi_version = ORCHESTRA_ABI_VERSION,
        .value_size = sizeof(r), .action = ORCHESTRA_ACTION_SLEEP,
        .target_tid = (uint32_t)getpid(), .target_cpu = ORCHESTRA_CPU_ANY,
        .controller_state = ORCHESTRA_CTRL_NORMAL, .policy_mode = ORCHESTRA_POLICY_EVALUATE,
        .expiry_duration_ns = 500000000, .signal_max_age_ns = 500000000,
        .stream_flags = BRIDGE_STREAM_F_PUBLISH_SIGNAL | BRIDGE_STREAM_F_REQUIRE_SIGNAL,
        .signal_tier = 1, .signal_directive = ORCHESTRA_ACTION_RUN,
        .signal_state_schema_version = 2
    };
    struct bridge_stream_response response;
    /* Synchronize with the legacy stream before starting a deadline.
     * The zero sequence must be rejected without publishing anything.
     * This also separates executable startup from the elapsed-SLEEP case. */
    assert(write(tx[1], &r, sizeof(r)) == sizeof(r));
    assert(read(rx[0], &response, sizeof(response)) == sizeof(response));
    assert(response.magic == r.magic && response.abi_version == r.abi_version);
    assert(response.value_size == sizeof(response) && response.sequence == 0);
    assert(response.status == 1 && !response.generation);
    puts("PASS invalid startup record rejected without publication");
    struct timespec now;
    for (unsigned i = 1; i <= 3; ++i) {
        assert(!clock_gettime(CLOCK_MONOTONIC, &now));
        uint64_t ns = (uint64_t)now.tv_sec * 1000000000ULL + (uint64_t)now.tv_nsec;
        r.sequence = r.signal_sequence = i;
        if (i == 1) r.not_before_ns = ns - 1000000;
        if (i == 2) r.not_before_ns = ns - 750000000;
        if (i == 3) { r.action = ORCHESTRA_ACTION_RUN; r.not_before_ns = 0; }
        assert(write(tx[1], &r, sizeof(r)) == sizeof(r));
        assert(read(rx[0], &response, sizeof(response)) == sizeof(response));
        printf("record %u status %d generation %llu\n", i,response.status,(unsigned long long)response.generation);
        assert(response.magic == r.magic && response.abi_version == r.abi_version);
        assert(response.value_size == sizeof(response) && response.sequence == i);
        if (i == 1) assert(response.status == BRIDGE_STREAM_SLEEP_ELAPSED && response.generation == 1);
        if (i == 2) assert(response.status == 7 && !response.generation);
        if (i == 3) assert(!response.status && response.generation == 2);
    }
    close(tx[1]); close(rx[0]);
    assert(waitpid(pid, &status, 0) == pid && status == 0);
    puts("PASS short delay handled, stale request rejected, next record accepted");
}
