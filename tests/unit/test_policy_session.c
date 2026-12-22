/* SPDX-License-Identifier: MIT */
/* Link against the policy API without the main program or worker loops. */
#include "policy.h"

#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static void test_session_gates(void)
{
    policy_session_t session = {0};
    signal_bus_t bus = {0};

    atomic_init(&bus.policy_mode, POLICY_MODE_TRAIN);
    update_policy_gates(&bus, &session, CONTROL_STATE_NORMAL, true, true);
    assert(session.generation == 1 && session.train_count == 1);
    assert(atomic_load(&bus.policy_exploration_enabled));

    atomic_store(&bus.policy_mode, POLICY_MODE_ADAPT);
    update_policy_gates(&bus, &session, CONTROL_STATE_NORMAL, true, true);
    assert(session.generation == 2 && session.adapt_count == 1);
    assert(!atomic_load(&bus.policy_exploration_enabled));
    update_policy_gates(&bus, &session, CONTROL_STATE_DEGRADED, true, true);
    assert(!session.update_applied && session.generation == 2);
    assert(session.suppression_reason == POLICY_SUPPRESS_STATE);

    update_policy_gates(&bus, &session, CONTROL_STATE_NORMAL, false, true);
    assert(session.suppression_reason == POLICY_SUPPRESS_FRAME_INVALID);
    atomic_store(&bus.policy_mode, POLICY_MODE_EVALUATE);
    update_policy_gates(&bus, &session, CONTROL_STATE_NORMAL, true, true);
    assert(session.suppression_reason == POLICY_SUPPRESS_MODE);
    assert(session.generation == 2 && !atomic_load(&bus.policy_update_allowed));

    atomic_store(&bus.policy_mode, POLICY_MODE_TRAIN);
    session.generation = UINT64_MAX;
    update_policy_gates(&bus, &session, CONTROL_STATE_NORMAL, true, true);
    assert(session.generation == UINT64_MAX && session.train_count == 1);
    assert(!session.update_applied && !atomic_load(&bus.policy_update_allowed));
    session.generation = 5;
    session.train_count = UINT64_MAX;
    update_policy_gates(&bus, &session, CONTROL_STATE_NORMAL, true, true);
    assert(session.generation == 5 && session.train_count == UINT64_MAX);
}

static void test_checkpoints(const char *path)
{
    worker_block_t workers = { .worker_count = 2 };
    policy_session_t saved = { .generation = 5, .train_count = 3, .adapt_count = 2 };
    policy_session_t loaded = {0};
    uint8_t bytes[POLICY_MAX_FILE_SIZE];
    uint64_t prefix = 0;

    assert(restore_policy(path, &workers, &loaded) == POLICY_LOAD_MISSING);
    workers.worker[0].qtable[0] = 1.0;
    workers.worker[1].qtable[0] = 3.0;
    assert(save_policy(path, &workers, &saved) == POLICY_SAVE_OK);

    /* An invalid save must preserve the last usable file. */
    workers.worker[0].qtable[0] = NAN;
    assert(save_policy(path, &workers, &saved) == POLICY_SAVE_VALIDATION_FAILED);
    assert(restore_policy(path, &workers, &loaded) == POLICY_LOAD_OK);
    assert(loaded.generation == 5 && loaded.train_count == 3 && loaded.adapt_count == 2);
    assert(workers.worker[0].qtable[0] == 2.0 && workers.worker[1].qtable[0] == 2.0);

    FILE *file = fopen(path, "rb");
    assert(file && fread(bytes, 1, sizeof(bytes), file) == sizeof(bytes));
    assert(fclose(file) == 0);
    for (size_t i = 0; i < 8; ++i)
        prefix = (prefix << 8) | bytes[sizeof(bytes) - 32 + i];
    assert(loaded.digest_prefix == prefix);

    bytes[sizeof(bytes) - 1] ^= 1;
    file = fopen(path, "wb");
    assert(file && fwrite(bytes, 1, sizeof(bytes), file) == sizeof(bytes));
    assert(fclose(file) == 0);
    loaded.generation = 9;
    workers.worker[1].qtable[0] = 7.0;
    assert(restore_policy(path, &workers, &loaded) == POLICY_LOAD_DIGEST);
    assert(loaded.generation == 9 && loaded.digest_prefix == prefix);
    assert(workers.worker[1].qtable[0] == 7.0);

    file = fopen(path, "ab");
    assert(file && fputc(0, file) == 0);
    assert(fclose(file) == 0);
    assert(restore_policy(path, &workers, &loaded) == POLICY_LOAD_OVERSIZED);
    assert(unlink(path) == 0);
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    test_session_gates();
    test_checkpoints(argv[1]);
    puts("PASS isolated policy gates, checkpoints and digest reporting");
    return 0;
}
