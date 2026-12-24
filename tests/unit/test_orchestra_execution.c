/* SPDX-License-Identifier: GPL-2.0 */
/* Compile the actual running/stopping callbacks with deterministic events.
 * These mocks exercise the accounting contract without loading a BPF object. */
#include "../../kernel/sched_ext/include/orchestra_task_accounting.h"
#include <assert.h>
#include <stdbool.h>
#include <stdio.h>

#define BPF_STRUCT_OPS(name, ...) name(__VA_ARGS__)
#define ORCHESTRA_U64_MAX UINT64_MAX

struct task_struct { struct orchestra_task_identity id; };
static struct task_struct worker = { .id = { 11, 13, 17 } };
static struct bridge_task_state task;
static struct bridge_task_telemetry counters;
static struct bridge_telemetry totals;
static struct orchestra_task_hot_v8 hot_record;
static struct orchestra_task_diag_v8 diag_record;
static struct orchestra_userspace_map_lock *held;
static uint64_t clock_ns;
static int32_t current_cpu;
static uint32_t recorded_outcome;
static unsigned int recorded;
static bool missing;

static struct orchestra_task_identity task_identity(struct task_struct *p)
{
    return p->id;
}

static void bpf_spin_lock(struct orchestra_userspace_map_lock *lock)
{
    assert(!held);
    held = lock;
}

static void bpf_spin_unlock(struct orchestra_userspace_map_lock *lock)
{
    assert(held == lock);
    held = NULL;
}

static void check_key(const struct orchestra_task_identity *id, int create)
{
    assert(!held && !create);
    assert(id->tgid == 11 && id->tid == 13 && id->start_boottime_ns == 17);
}

#define LOOKUP(type, name, object) \
    static struct type *name(const struct orchestra_task_identity *id, int create) \
    { \
        check_key(id, create); \
        return missing ? NULL : &(object); \
    }
LOOKUP(bridge_task_state, get_task_state, task)
LOOKUP(bridge_task_telemetry, get_task_tel, counters)
LOOKUP(orchestra_task_hot_v8, get_task_hot_v8, hot_record)
LOOKUP(orchestra_task_diag_v8, get_task_diag_v8, diag_record)
#undef LOOKUP

static struct bridge_telemetry *global_tel(void) { assert(!held); return &totals; }
static void tel_inc(uint64_t *value) { assert(!held); (*value)++; }
static uint64_t bpf_ktime_get_ns(void) { assert(!held); return clock_ns; }
static int32_t bpf_get_smp_processor_id(void) { assert(!held); return current_cpu; }

static unsigned votes;
static void orchestra_record_execution_v8(const struct orchestra_task_identity *id,
                                          uint32_t action, int32_t cpu,
                                          uint32_t outcome, int vote)
{
    if (vote) votes++;
    check_key(id, 0);
    assert(cpu == current_cpu && action == task.action);
    recorded_outcome = outcome;
    recorded++;
}

#include "../../kernel/sched_ext/bpf/execution.bpf.h"

static void execute(uint32_t action, uint64_t start, uint64_t stop)
{
    task.action = action;
    counters.action = action;
    counters.observed = bridge_observed_bit(BRIDGE_OBS_DISPATCHED, action);
    clock_ns = start;
    orchestra_sched_running(&worker);
    assert(!held);
    clock_ns = stop;
    orchestra_sched_stopping(&worker, true);
    assert(!held && !(task.flags & BRIDGE_TASK_F_RUNNING));
    assert(!(hot_record.flags & ORCHESTRA_TASK_V8_F_RUNNING));
}

int main(void)
{
    /* Missing admission state or mismatched generations cannot earn credit. */
    missing = true;
    execute(ORCHESTRA_ACTION_RUN, 10, 20);
    missing = false;
    task.generation = 1;
    execute(ORCHESTRA_ACTION_RUN, 20, 35);
    assert(!recorded && !counters.runtime_ns);

    counters.generation = 1;
    execute(ORCHESTRA_ACTION_RUN, 50, 60);
    orchestra_sched_stopping(&worker, false);
    assert(task.runtime_used_ns == 10 && counters.runtime_ns == 10);
    execute(ORCHESTRA_ACTION_YIELD, 90, 93);
    assert(counters.effective_count == 2 && counters.runtime_ns == 13);

    assert(counters.observed & bridge_observed_bit(BRIDGE_OBS_EFFECTIVE, ORCHESTRA_ACTION_YIELD));
    task.requested_cpu = 3;
    current_cpu = 3;
    execute(ORCHESTRA_ACTION_MIGRATE, 100, 110);
    assert(recorded_outcome == ORCHESTRA_MIGRATE_V8_SELECTED);
    current_cpu = 2;
    execute(ORCHESTRA_ACTION_MIGRATE, 120, 125);
    assert(recorded_outcome == ORCHESTRA_MIGRATE_V8_FALLBACK);
    assert(totals.migrate_running_target_count == 1 && totals.migrate_running_other_count == 1);

    task.eligible_ns = 200;
    execute(ORCHESTRA_ACTION_SLEEP, 199, 200);
    assert(counters.error_count == 2);
    assert(counters.observed & BRIDGE_OBS_ERROR);
    execute(ORCHESTRA_ACTION_THROTTLE, 200, 210);
    assert(counters.effective_count == 4);
    assert(recorded == 6 && diag_record.running_count == 6);
    assert(counters.runtime_ns == 39 && task.runtime_used_ns == 39);

    orchestra_sync_task_accounting(&task, 2, ORCHESTRA_ACTION_THROTTLE, 2, 220);
    assert(task.runtime_used_ns == 39);
    counters.generation = 2;
    execute(ORCHESTRA_ACTION_THROTTLE, 230, 225);
    assert(counters.runtime_ns == 39 && task.runtime_used_ns == 39);
    counters.runtime_ns = UINT64_MAX - 1;
    task.runtime_used_ns = UINT64_MAX - 2;
    execute(ORCHESTRA_ACTION_THROTTLE, 240, 245);
    assert(counters.runtime_ns == UINT64_MAX && task.runtime_used_ns == UINT64_MAX);
    /* Acceptance alone cannot prove the requested action was executed. */
    uint64_t count = counters.effective_count, events = recorded;
    counters.observed = bridge_observed_bit(BRIDGE_OBS_ACCEPTED, task.action);
    clock_ns = 260;
    orchestra_sched_running(&worker);
    clock_ns = 265;
    orchestra_sched_stopping(&worker, false);
    assert(counters.effective_count == count && recorded == events);
    assert(counters.observed == bridge_observed_bit(BRIDGE_OBS_ACCEPTED, task.action));
    task.flags |= BRIDGE_TASK_F_STREAM;
    unsigned before = votes;
    task.eligible_ns = 270;
    execute(ORCHESTRA_ACTION_SLEEP, 275, 280);
    assert(votes == before + 1);
    task.action = counters.action = ORCHESTRA_ACTION_RUN;
    counters.observed |= bridge_observed_bit(BRIDGE_OBS_DISPATCHED, task.action);
    clock_ns = 290;
    orchestra_sched_running(&worker);
    assert(votes == before + 1);
    assert(counters.observed & bridge_observed_bit(BRIDGE_OBS_RUNNING, task.action));
    task.flags &= ~BRIDGE_TASK_F_STREAM;
    orchestra_sched_running(&worker);
    assert(votes == before + 2);
    puts("PASS sched_ext running/stopping, five actions, generation and accounting");
    return 0;
}
