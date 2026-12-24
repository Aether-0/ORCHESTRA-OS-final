/* SPDX-License-Identifier: GPL-2.0 */
#include "mock_fair_scx.h"
#include "../../kernel/sched_ext/bpf/orchestra_sched.bpf.c"

static struct task_struct proc = {
    .tgid = 1, .pid = 2, .start_boottime = 3,
    .scx.weight = 100, .cpus_ptr = &online,
};

static void init(void)
{
#define ORCHESTRA_MAP(role, sym, abi, option, kind, key_t_, value_t_, capacity) \
    static value_t_ data_##sym; sym.value = &data_##sym;
#include "../../kernel/sched_ext/include/orchestra_maps.def"
#undef ORCHESTRA_MAP
    static struct orchestra_decision_work work;
    static struct directive_snapshot timer_snapshot;
    orch_dec_work.value = &work;
    orch_defer_snap.value = &timer_snapshot;
    assert(strstr(orchestra_sched_ops, "orchestra_sched_dispatch"));
#if ORCHESTRA_FAIR
    static struct orch_clock_value clock_data;
    static struct orch_fair_stats cpu_stats;
    static struct orch_service storage;
    orch_fair_clock.value = &clock_data;
    orch_fair_cpu.value = &cpu_stats;
    proc.storage = &storage;
    assert(strstr(orchestra_sched_ops, "orchestra_fair_weight"));
    assert(strstr(orchestra_sched_ops, "orchestra_fair_init_task"));
    no_storage = true;
    assert(orchestra_fair_init_task(&proc, NULL) == -ENOMEM);
    no_storage = false;
    assert(orchestra_fair_init_task(&proc, NULL) == 0);
    orchestra_fair_weight(&proc, proc.scx.weight);
#else
    assert(!strstr(orchestra_sched_ops, "orchestra_fair_weight"));
#endif
    assert(orchestra_sched_init() == 0);
    assert(created == (ORCHESTRA_FAIR == 2 ? 2 : 1));
    assert(((orch_control.value->capability_flags & BRIDGE_REQUIRED_CAPS) ==
            BRIDGE_REQUIRED_CAPS) == (ORCHESTRA_FAIR != 1));
    assert(timers == (ORCHESTRA_FAIR == 1 ? 0 : 1));
}

static void run_for(u64 elapsed)
{
    orchestra_sched_running(&proc);
    now_ns += elapsed;
    proc.se.sum_exec_runtime += elapsed;
    orchestra_sched_stopping(&proc, true);
    assert(!held);
}

static void ordinary(void)
{
    struct bridge_task_state *state = orch_task_state.value;
    struct bridge_task_telemetry *tel = orch_task_tel.value;
    struct bridge_directive *directive = orch_directives.value;
    orch_task_state.value = NULL;
    orch_task_tel.value = NULL;
    orch_directives.value = NULL;
    depth = 31;
    orchestra_sched_enqueue(&proc, SCX_ENQ_WAKEUP | SCX_ENQ_HEAD);
    assert(calls == 1);
    orchestra_sched_dispatch(0, NULL);
    now_ns += 1000;
#if ORCHESTRA_FAIR
    assert(pulled == ORCH_FAIR_DSQ && last_dsq == pulled);
    assert(last_slice == (ORCHESTRA_FAIR == 2 ? ORCH_FAIR_MIN_NS : BRIDGE_SLICE_RUN_NS));
    assert(!(last_flags & SCX_ENQ_HEAD));
    struct orch_service *s = fair_state(&proc);
    orchestra_sched_running(&proc);
    proc.se.sum_exec_runtime += 20000;
    now_ns += 25000;
    proc.scx.weight = 200;
    orchestra_fair_weight(&proc, proc.scx.weight);
    proc.se.sum_exec_runtime += 40000;
    now_ns += 60000;
    orchestra_sched_stopping(&proc, true);
    orchestra_sched_stopping(&proc, true);
    assert(s->vtime == 40000 && orch_fair_cpu.value->wait[0] == 1);
    assert(s->weight == 200 && !s->running);
    proc.scx.weight = 100;
    orchestra_fair_weight(&proc, proc.scx.weight);
    /* A new lifetime never inherits debt from a reused numeric PID. */
    struct orch_service fresh = {0};
    struct task_struct child = proc;
    child.storage = &fresh;
    child.start_boottime++;
    orch_fair_clock.value->vtime = 10000000;
    orchestra_sched_enqueue(&child, 0);
    assert(fresh.vtime == 10000000 && s->vtime == 40000);
    orchestra_sched_enqueue(&proc, SCX_ENQ_WAKEUP);
    assert(s->vtime == 9000000 && proc.scx.dsq_vtime == 9000000);
    run_for(1000);
    assert(s->vtime == 9001000);

    /* One waiting peer does not force equal CPU time. Charge each
     * interval exactly once, including when the keys become equal. */
    proc.scx.flags = SCX_TASK_QUEUED;
    orchestra_sched_running(&proc);
    fair_head = &child;
    child.scx.dsq_vtime = s->vtime + 2000000;
    pulled = 0;
    proc.se.sum_exec_runtime += 1000000;
    orchestra_sched_dispatch(0, &proc);
    assert(!pulled && proc.scx.slice && s->extensions == 1);
    proc.scx.slice = 0;
    proc.se.sum_exec_runtime += 1000000;
    orchestra_sched_dispatch(0, &proc);
    assert(pulled == ORCH_FAIR_DSQ && !proc.scx.slice);
    orchestra_sched_stopping(&proc, true);
    assert(s->vtime == child.scx.dsq_vtime);
    orchestra_sched_running(&proc);
    child.scx.dsq_vtime += 10000000;
    proc.se.sum_exec_runtime += 50000;
    orch_directives.value = directive;
    pulled = 0;
    orchestra_sched_dispatch(0, &proc);
    assert(pulled == ORCH_FAIR_DSQ && !proc.scx.slice);
    orch_directives.value = NULL;
    struct cpumask elsewhere = { .bits = 2 };
    child.cpus_ptr = &elsewhere;
    pulled = 0;
    orchestra_sched_dispatch(0, &proc);
    assert(pulled == ORCH_FAIR_DSQ && !proc.scx.slice);
    child.cpus_ptr = &online;
    s->extensions = 8;
    proc.se.sum_exec_runtime += 50000;
    pulled = 0;
    orchestra_sched_dispatch(0, &proc);
    assert(!pulled && proc.scx.slice && s->extensions == 9);
    proc.scx.slice = 0;
    proc.se.sum_exec_runtime += 50000;
    s->extensions = ORCH_FAIR_MAX_EXTENSIONS;
    pulled = 0;
    orchestra_sched_dispatch(0, &proc);
    assert(pulled == ORCH_FAIR_DSQ && !proc.scx.slice);
    orchestra_sched_stopping(&proc, true);
    fair_head = NULL;
    proc.scx.flags = 0;
#else
    assert(!pulled && last_dsq == SCX_DSQ_GLOBAL);
    assert(last_slice == BRIDGE_SLICE_RUN_NS);
    run_for(15000);
#endif
    orch_task_state.value = state;
    orch_task_tel.value = tel;
    orch_directives.value = directive;
    depth = 1;
}

#if ORCHESTRA_FAIR == 2
/* Inject the already-validated decision, then run the actual dispatch,
 * deadline revalidation, move, accounting and telemetry implementations. */
static void issue(u32 action, u64 delay)
{
    struct bridge_control *ctl = orch_control.value;
    struct bridge_directive *dir = orch_directives.value;
    ctl->publisher_heartbeat_ns = now_ns;
    ctl->publisher_lease_ns = BRIDGE_LEASE_MAX_NS;
    ctl->last_generation++;
    *dir = (struct bridge_directive){
        .abi_version = ORCHESTRA_ABI_VERSION,
        .value_size = sizeof(*dir),
        .identity = task_identity(&proc),
        .generation = ctl->last_generation, .scheduler_epoch = ctl->scheduler_epoch,
        .policy_mode = ctl->policy_mode, .action = action, .target_cpu = 1,
        .slice_ns = BRIDGE_SLICE_RUN_NS, .not_before_ns = now_ns + delay,
        .throttle_period_ns = 4000000, .throttle_budget_ns = 200000,
        .expiry_ns = now_ns + 50000000,
    };
    struct directive_snapshot snap = {0};
    u32 reason = 0;
    assert(load_directive(&proc, &snap, &reason));
    int prior = calls;
    fair_prepare(&proc, 0);
    orchestra_execute_action(&proc, 0, &snap, 1, 0, 1, 1, 1,
                             0, ORCHESTRA_DECISION_SOURCE_BRIDGE);
    assert(calls == prior + 1 && !held);
    if (last_dsq == BRIDGE_DEFERRED_DSQ)
        deferred = &proc;
    else
        assert(last_dsq == ORCH_FAIR_DSQ);
}

static void check_actions(void)
{
    struct orch_service *s = fair_state(&proc);
    struct bridge_task_state *state = orch_task_state.value;
    struct orch_fair_stats *stats = orch_fair_cpu.value;
    u64 debt = s->vtime;
    /* CPU of the callback and CPU of the task can disagree both ways. */
    struct decision_snapshot_v8 decision = {0};
    decision.action_capability_mask = decision.capability_flags = ~0u;
    decision.directive.action = ORCHESTRA_ACTION_MIGRATE;
    decision.directive.target_cpu = 1;
    cpu = 1;
    proc.assigned_cpu = 0;
    orchestra_validate_action(&proc, &decision);
    assert(decision.directive.action == ORCHESTRA_ACTION_MIGRATE);
    cpu = 0;
    proc.assigned_cpu = 1;
    orchestra_validate_action(&proc, &decision);
    assert(decision.directive.action == ORCHESTRA_ACTION_RUN);
    assert(decision.migration_outcome == ORCHESTRA_MIGRATE_V8_ALREADY_LOCAL);
    proc.assigned_cpu = 0;

    issue(ORCHESTRA_ACTION_RUN, 0);
    struct orchestra_task_identity id = task_identity(&proc);
    u64 gen = orch_task_tel.value->generation;
    record_dispatched(&id, gen - 1, ORCHESTRA_ACTION_YIELD, -1,
                      ORCHESTRA_MIGRATE_V8_NONE);
    assert(orch_task_tel.value->generation == gen);
    assert(orch_task_tel.value->action == ORCHESTRA_ACTION_RUN);
    run_for(200000);
    assert(orch_task_tel.value->observed &
           bridge_observed_bit(BRIDGE_OBS_EFFECTIVE, ORCHESTRA_ACTION_RUN));
    issue(ORCHESTRA_ACTION_YIELD, 0);
    assert(!(orch_task_tel.value->observed &
             bridge_observed_bit(BRIDGE_OBS_EFFECTIVE, ORCHESTRA_ACTION_RUN)));
    assert(last_slice == BRIDGE_SLICE_MIN_NS && s->vtime == debt + 200000);
    assert(proc.scx.dsq_vtime == s->vtime + BRIDGE_SLICE_MIN_NS);
    run_for(50000);
    issue(ORCHESTRA_ACTION_MIGRATE, 0);
    assert(kicked == 1 && last_dsq == ORCH_FAIR_DSQ && s->vtime == debt + 250000);
    cpu = 1;
    run_for(200000);
    assert(orch_telemetry.value->migrate_running_target_count == 1);
    issue(ORCHESTRA_ACTION_MIGRATE, 0);
    cpu = 0;
    run_for(50000);
    assert(orch_task_tel.value->observed & BRIDGE_OBS_HINT_MISS);
    assert(!(orch_task_tel.value->observed & (BRIDGE_OBS_ERROR |
             bridge_observed_bit(BRIDGE_OBS_EFFECTIVE, ORCHESTRA_ACTION_MIGRATE))));
    online.bits = 1;
    kicked = -1;
    issue(ORCHESTRA_ACTION_MIGRATE, 0);
    assert(kicked == -1 && state->action == ORCHESTRA_ACTION_RUN);
    cpu = 0;
    run_for(100000);
    online.bits = 3;
    debt = s->vtime;
    u64 ticks = orch_telemetry.value->deferred_timer_tick_count;
    deferred_timerfn(NULL, NULL, NULL);
    assert(next_timer_ns == ORCH_DEFER_IDLE_NS);
    assert(orch_telemetry.value->deferred_timer_tick_count == ticks + 1);
    deferred_error = 1;
    deferred_timerfn(NULL, NULL, NULL);
    assert(next_timer_ns == BRIDGE_DEFER_TICK_NS);
    deferred_error = 0;
    issue(ORCHESTRA_ACTION_SLEEP, 3000000);
    deferred_timerfn(NULL, NULL, NULL);
    assert(next_timer_ns == BRIDGE_DEFER_TICK_NS);
    assert(deferred && last_dsq == BRIDGE_DEFERRED_DSQ);
    orchestra_drain_deferred(now_ns + 1000);
    assert(deferred && !rcu && !stats->releases);
    move_ok = false;
    now_ns += 3000100;
    orchestra_drain_deferred(now_ns);
    assert(deferred && state->flags & BRIDGE_TASK_F_DEFERRED);
    assert(!stats->releases && !rcu && s->vtime == debt);
    move_ok = true;
    orchestra_drain_deferred(now_ns);
    assert(!deferred && last_dsq == ORCH_FAIR_DSQ && proc.scx.dsq_vtime == debt);
    assert(stats->policy_ns == 3000000 && stats->late_ns == 100);
    assert(orch_directives.value->action == ORCHESTRA_ACTION_RUN);
    run_for(50000);
    assert(s->vtime == debt + 50000);
    issue(ORCHESTRA_ACTION_THROTTLE, 0);
    assert(last_slice == 200000);
    run_for(170000);
    issue(ORCHESTRA_ACTION_THROTTLE, 0);
    assert(last_slice == 30000);
    run_for(30000);
    issue(ORCHESTRA_ACTION_THROTTLE, 0);
    assert(deferred && state->flags & BRIDGE_TASK_F_THROTTLED);
    now_ns += 3800000;
    orchestra_drain_deferred(now_ns);
    assert(!deferred && last_slice == 200000 && last_dsq == ORCH_FAIR_DSQ);
    run_for(90000);
    assert(state->runtime_used_ns == 90000);
    issue(ORCHESTRA_ACTION_SLEEP, 1000000);
    orch_directives.value->generation++;
    orch_control.value->last_generation++;
    now_ns += 10000;
    orchestra_drain_deferred(now_ns);
    assert(last_dsq == ORCH_FAIR_DSQ && state->action == ORCHESTRA_ACTION_RUN);
    assert(!deferred && stats->releases == 3);
    run_for(100);
    issue(ORCHESTRA_ACTION_SLEEP, ORCH_FAIR_DEFER_NS);
    assert(!deferred && state->action == ORCHESTRA_ACTION_RUN && stats->capped == 1);
    assert(!stats->degraded && !failures);
    run_for(5000000);
    /* Repeat through the registered adaptive entry, including real policy
     * selection, controller adjustments and lease revocation. */
    orch_directives.value->action = ORCHESTRA_ACTION_SLEEP;
    orch_directives.value->not_before_ns = now_ns + 1000000;
    orchestra_sched_enqueue(&proc, 0);
    assert(last_dsq == BRIDGE_DEFERRED_DSQ);
    deferred = &proc;
    orch_control.value->publisher_lease_ns = 0;
    orchestra_drain_deferred(now_ns);
    assert(!deferred && state->action == ORCHESTRA_ACTION_RUN);
    assert(last_dsq == ORCH_FAIR_DSQ);
    run_for(100000);
    no_storage = true;
    orchestra_sched_enqueue(&proc, 0);
    assert(last_dsq == SCX_DSQ_GLOBAL && stats->degraded && failures);
    no_storage = false;
}
#endif

static void check_sleep_deadline(void)
{
    struct decision_snapshot_v8 d = {0};
    d.source = ORCHESTRA_DECISION_SOURCE_BRIDGE;
    d.directive.action = ORCHESTRA_ACTION_SLEEP;
    d.directive.controller_state = ORCHESTRA_CTRL_NORMAL;
    d.capability_flags = BRIDGE_KERNEL_REQUIRED_CAPS;
    d.action_capability_mask = BRIDGE_KERNEL_REQUIRED_CAPS;
    d.directive.not_before_ns = now_ns + 1000000;
    orchestra_controller_gate(&d);
    assert(d.directive.action == ORCHESTRA_ACTION_SLEEP);
    assert(d.directive.not_before_ns == now_ns + 1000000);
    d.directive.not_before_ns = now_ns + 35000000;
    orchestra_controller_gate(&d);
    assert(d.directive.not_before_ns == now_ns + 20000000);
    d.directive.not_before_ns = now_ns;
    orchestra_controller_gate(&d);
    assert(d.directive.not_before_ns == now_ns);
    orchestra_validate_action(&proc, &d);
    assert(d.directive.action == ORCHESTRA_ACTION_RUN);
    assert(d.fallback_reason == BRIDGE_FALLBACK_BAD_PARAMETERS);
    d.source = ORCHESTRA_DECISION_SOURCE_POLICY;
    d.directive.action = ORCHESTRA_ACTION_SLEEP;
    d.directive.not_before_ns = 0;
    orchestra_controller_gate(&d);
    assert(d.directive.not_before_ns == now_ns + 20000000);
}

int main(void)
{
    init();
    check_sleep_deadline();
    ordinary();
#if ORCHESTRA_FAIR == 2
    check_actions();
#endif
    struct scx_exit_info exit_info = { .kind = SCX_EXIT_UNREG };
    orchestra_sched_exit(&exit_info);
    exit_info.kind = SCX_EXIT_SYSRQ;
    orchestra_sched_exit(&exit_info);
    assert(orch_telemetry.value->scheduler_error_count == 0);
    exit_info.kind = SCX_EXIT_ERROR_BPF;
    orchestra_sched_exit(&exit_info);
    exit_info.kind = SCX_EXIT_ERROR_STALL;
    orchestra_sched_exit(&exit_info);
    assert(orch_telemetry.value->scheduler_error_count == 2);
    assert(!rcu && !held);
    printf("PASS native scheduler callbacks, mock kernel mode %d\n", ORCHESTRA_FAIR);
    return 0;
}
