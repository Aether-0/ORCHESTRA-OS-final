/* SPDX-License-Identifier: GPL-2.0 */
/*
 * ORCHESTRA-OS kernel-resident adaptive scheduler, bridge ABI v2 + kernel ABI v8.
 *
 * Target API: Linux 7.0 sched_ext (dsq_insert / dsq_move). Wrappers below were
 * reviewed against v6.13+ kfunc rename: insert replaces dispatch, move
 * replaces dispatch_from_dsq. A compile-only token rename is still not a port.
 *
 * Safety model:
 *   - full switch avoids fair-class-over-ext starvation from partial mode;
 *   - every absent, unstable, stale or invalid directive dispatches as RUN;
 *   - directives are coherent BPF_F_LOCK snapshots keyed by exact task
 *     lifetime identity (TGID, TID, start_boottime);
 *   - SLEEP and exhausted THROTTLE budgets enter a deadline-ordered DSQ which
 *     is drained by a bounded timer callback;
 *   - baseline YIELD enters the global queue tail, fair YIELD uses a bounded key offset;
 *   - MIGRATE is accepted only for a currently online, affinity-allowed CPU;
 *   - task/outcome records carry identity, generation, action and CPUs.
 */
#include <scx/common.bpf.h>
/* 0 = baseline, 1 = fair-only, 2 = fair with adaptive actions. */
#ifndef ORCHESTRA_FAIR
#define ORCHESTRA_FAIR 0
#endif
#if ORCHESTRA_FAIR < 0 || ORCHESTRA_FAIR > 2
#error "Unknown ORCHESTRA service mode"
#endif
#include "../include/orchestra_bridge_abi_v2.h"
#include "../include/orchestra_task_accounting.h"

/*
 * tools/sched_ext/include/scx/enums.autogen.bpf.h replaces DSQ/kick/enq
 * constants with zeroed volatile ksyms filled only by SCX_OPS_LOAD(). This
 * loader uses generic libbpf, so restore the running kernel's vmlinux enum
 * values or enqueue hits DSQ 0x0 and the scheduler aborts.
 */
#undef SCX_DSQ_GLOBAL
#undef SCX_DSQ_LOCAL
#undef SCX_DSQ_LOCAL_ON
#undef SCX_DSQ_FLAG_BUILTIN
#undef SCX_KICK_IDLE
#undef SCX_ENQ_HEAD
#undef SCX_ENQ_WAKEUP
#undef SCX_TASK_QUEUED

char _license[] SEC("license") = "GPL";

#if ORCHESTRA_SCX_API_VERSION != 70012u
#error "Review DSQ insertion/struct_ops semantics before changing the sched_ext API target"
#endif

#define ORCHESTRA_U64_MAX (~(uint64_t)0)
#define ORCHESTRA_NOINLINE __attribute__((noinline))
#define orchestra_dsq_insert(p, dsq, slice, flags) \
    scx_bpf_dsq_insert((p), (dsq), (slice), (flags))
#define orchestra_dsq_insert_vtime(p, dsq, slice, vtime, flags) \
    scx_bpf_dsq_insert_vtime((p), (dsq), (slice), (vtime), (flags))
#define orchestra_dsq_move_from_dsq(it, p, dsq, flags) \
    scx_bpf_dsq_move((it), (p), (dsq), (flags))

/* Keep the kernel declarations and both userspace validators in sync. */
#define ORCHESTRA_MAP(role, symbol, abi, option, kind, key_t_, value_t_, capacity) \
    struct { \
        __uint(type, kind); \
        __uint(max_entries, capacity); \
        __type(key, key_t_); \
        __type(value, value_t_); \
    } symbol SEC(".maps");
#include "../include/orchestra_maps.def"
#undef ORCHESTRA_MAP
#define orch_ctrl_tel_v10 orch_ctrl_tel

#include "../include/orchestra_coordination.h"
#include "../include/orchestra_controller.h"

/* BPF stages are composed in dependency order into a single object.
 * Fair builds also provide three private maps outside the pin catalogue. */
#include "state.bpf.h"
#include "admission.bpf.h"
#include "fair.bpf.h"
#include "runtime.bpf.h"
#include "policy.bpf.h"
#include "decision.bpf.h"
#include "telemetry.bpf.h"
#include "dispatch.bpf.h"
#include "deferred.bpf.h"
#include "lifecycle.bpf.h"

s32 BPF_STRUCT_OPS(orchestra_sched_select_cpu, struct task_struct *p,
                   s32 prev_cpu, u64 wake_flags)
{
    struct bridge_telemetry *tel = global_tel();
    bool is_idle = false;
    s32 cpu = scx_bpf_select_cpu_dfl(p, prev_cpu, wake_flags, &is_idle);

    if (tel)
        tel_inc(&tel->select_cpu_count);
    (void)is_idle;
    return cpu;
}

/* Keep dispatch locals off the policy lookup call chain. The verifier
 * charges the sum of all live BPF stack frames, rounded per subprogram. */
#if ORCHESTRA_FAIR != 1
static ORCHESTRA_NOINLINE void orchestra_apply_decision(
    struct task_struct *p, u64 enq_flags, struct decision_snapshot_v8 *decision,
    int valid)
{
    orchestra_execute_action(p, enq_flags, &decision->directive, valid,
                             decision->fallback_reason, 0, 0, -1,
                             decision->state_index, decision->source);
}
#endif

void BPF_STRUCT_OPS(orchestra_sched_enqueue, struct task_struct *p,
                    u64 enq_flags)
{
    struct bridge_telemetry *tel = global_tel();

    if (tel)
        tel_inc(&tel->enqueue_callback_count);
#if ORCHESTRA_FAIR
    fair_prepare(p, enq_flags);
#if ORCHESTRA_FAIR == 1
    dispatch_run(p, enq_flags, 0, -1);
    return;
#endif
#endif
#if ORCHESTRA_FAIR != 1
    uint32_t scratch_key = 0;
    struct orchestra_decision_work *work =
        bpf_map_lookup_elem(&orch_dec_work, &scratch_key);
    if (!work) {
        dispatch_run(p, enq_flags, 0, -1);
        return;
    }
    struct decision_snapshot_v8 *decision = &work->decision;
    int valid = orchestra_decide(p, decision);
    orchestra_apply_decision(p, enq_flags, decision, valid);
#endif
}

void BPF_STRUCT_OPS(orchestra_sched_dispatch, s32 cpu,
                    struct task_struct *prev)
{
    struct orchestra_task_identity id;
    struct runtime_snapshot_v8 *state;
    struct bridge_telemetry *tel = global_tel();
    uint32_t key = 0;

    if (tel)
        tel_inc(&tel->dispatch_callback_count);
    if (prev) {
        id = task_identity(prev);
        if (bpf_map_lookup_elem(&orch_directives, &id)) {
            state = bpf_map_lookup_elem(&orch_runtime_scratch, &key);
            if (state && orchestra_read_runtime_state(prev, state))
                orchestra_flush_observation();
        }
#if ORCHESTRA_FAIR
        /* Never extend a task governed by a bridge directive. */
        else if (fair_continue(prev, cpu)) {
            return;
        }
#endif
    }
#if ORCHESTRA_FAIR
#ifdef ORCHESTRA_DSQ_LOCAL_FLAGS
    scx_bpf_dsq_move_to_local(ORCH_FAIR_DSQ, 0);
#else
    scx_bpf_dsq_move_to_local(ORCH_FAIR_DSQ);
#endif
#else
    /*
     * The core consumes SCX_DSQ_GLOBAL before invoking dispatch().
     * scx_bpf_consume() accepts only user-created non-local DSQs; passing
     * the reserved global ID is a runtime sched_ext error which detaches
     * the scheduler.  Deferred work is promoted by deferred_timerfn(), so
     * there is no custom DSQ for this callback to consume.
     */
#endif
    (void)cpu;
    (void)prev;
}

#include "execution.bpf.h"

#if ORCHESTRA_FAIR
#define ORCH_FAIR_CALLBACKS \
    .init_task = (void *)orchestra_fair_init_task, \
    .set_weight = (void *)orchestra_fair_weight,
#else
#define ORCH_FAIR_CALLBACKS
#endif

SCX_OPS_DEFINE(orchestra_sched_ops,
    ORCH_FAIR_CALLBACKS
    .select_cpu = (void *)orchestra_sched_select_cpu,
    .enqueue = (void *)orchestra_sched_enqueue,
    .dispatch = (void *)orchestra_sched_dispatch,
    .running = (void *)orchestra_sched_running,
    .stopping = (void *)orchestra_sched_stopping,
    .enable = (void *)orchestra_sched_enable,
    .disable = (void *)orchestra_sched_disable,
    .init = (void *)orchestra_sched_init,
    .exit = (void *)orchestra_sched_exit,
    .flags = SCX_OPS_KEEP_BUILTIN_IDLE | SCX_OPS_ENQ_LAST,
    .name = "orchestra_scx_v8",
    .timeout_ms = 30000U);
