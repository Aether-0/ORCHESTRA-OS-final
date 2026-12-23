/* SPDX-License-Identifier: GPL-2.0 */
#ifndef ORCHESTRA_FAIR_BPF_H
#define ORCHESTRA_FAIR_BPF_H
#if ORCHESTRA_FAIR

#include "../include/orchestra_fair.h"

/* The clock name also identifies the variant to the loader before load.
 * These private maps are never added to the v2/v8/v10 pin catalogue. */
#if ORCHESTRA_FAIR == 1
#define orch_fair_clock orch_fair_base
#else
#define orch_fair_clock orch_fair_adapt
#endif

struct orch_clock_value {
    ORCHESTRA_MAP_LOCK lock;
    uint64_t vtime;
};

struct orch_fair_stats {
    uint64_t queued;
    uint64_t releases;
    uint64_t late_ns;
    uint64_t policy_ns;
    uint64_t capped;
    uint64_t degraded;
    uint64_t interrupted;
    uint64_t wait[ORCH_FAIR_BUCKETS];
};

struct {
    __uint(type, BPF_MAP_TYPE_TASK_STORAGE);
    __uint(map_flags, BPF_F_NO_PREALLOC);
    __type(key, int);
    __type(value, struct orch_service);
} orch_fair_task SEC(".maps");

struct {
    __uint(type, BPF_MAP_TYPE_ARRAY);
    __uint(max_entries, 1);
    __type(key, uint32_t);
    __type(value, struct orch_clock_value);
} orch_fair_clock SEC(".maps");

struct {
    __uint(type, BPF_MAP_TYPE_PERCPU_ARRAY);
    __uint(max_entries, 1);
    __type(key, uint32_t);
    __type(value, struct orch_fair_stats);
} orch_fair_cpu SEC(".maps");

static __always_inline struct orch_fair_stats *fair_stats(void)
{
    uint32_t key = 0;
    return bpf_map_lookup_elem(&orch_fair_cpu, &key);
}

static __always_inline void fair_error(void)
{
    struct orch_fair_stats *stats = fair_stats();
    if (stats)
        tel_inc(&stats->degraded);
    scx_bpf_error("ORCHESTRA lost fair service accounting");
}

static __always_inline uint64_t fair_clock(uint64_t key, int advance)
{
    uint32_t zero = 0;
    struct orch_clock_value *clock = bpf_map_lookup_elem(&orch_fair_clock, &zero);
    uint64_t value;
    if (!clock) {
        fair_error();
        return 0;
    }
    bpf_spin_lock(&clock->lock);
    if (advance && orch_before(clock->vtime, key))
        clock->vtime = key;
    value = clock->vtime;
    bpf_spin_unlock(&clock->lock);
    return value;
}

static __always_inline struct orch_service *fair_state(struct task_struct *p)
{
    return bpf_task_storage_get(&orch_fair_task, p, NULL, 0);
}

s32 BPF_STRUCT_OPS_SLEEPABLE(orchestra_fair_init_task, struct task_struct *p,
                              struct scx_init_task_args *args)
{
    (void)args;
    if (!bpf_task_storage_get(&orch_fair_task, p, NULL,
                              BPF_LOCAL_STORAGE_GET_F_CREATE))
        return -ENOMEM;
    return 0;
}

void BPF_STRUCT_OPS(orchestra_fair_weight, struct task_struct *p, u32 weight)
{
    struct orch_service *s = fair_state(p);
    if (!s || !orch_reweight(s, p->se.sum_exec_runtime, weight, p->policy))
        fair_error();
}

static __always_inline uint32_t fair_pending(void)
{
    int32_t nr = scx_bpf_dsq_nr_queued(ORCH_FAIR_DSQ);
    return nr > 0 ? (uint32_t)nr : 0;
}

static __always_inline void fair_prepare(struct task_struct *p, uint64_t flags)
{
    struct orch_service *s = fair_state(p);
    struct orch_fair_stats *stats = fair_stats();
    if (!s) {
        fair_error();
        return;
    }
    if (s->queued && stats)
        tel_inc(&stats->interrupted);
    orch_place(s, fair_clock(0, 0), bpf_ktime_get_ns(), p->policy,
               (flags & SCX_ENQ_WAKEUP) != 0);
    if (stats)
        tel_inc(&stats->queued);
}

static __always_inline void fair_insert(struct task_struct *p, uint64_t flags,
                                        uint64_t cap, int yield_turn)
{
    struct orch_service *s = fair_state(p);
    uint64_t key, slice;
    if (!s) {
        /* Emergency progress only. fair_prepare already requested an exit. */
        orchestra_dsq_insert(p, SCX_DSQ_GLOBAL, BRIDGE_SLICE_MIN_NS, 0);
        return;
    }
    key = s->vtime;
    slice = orch_slice(cap, fair_pending(), key, fair_clock(0, 0),
                       p->policy, ORCHESTRA_FAIR == 2);
    if (yield_turn)
        key += BRIDGE_SLICE_MIN_NS;
    orchestra_dsq_insert_vtime(p, ORCH_FAIR_DSQ, slice, key,
                               flags & ~((uint64_t)SCX_ENQ_HEAD));
}

static __always_inline int fair_reserve(struct task_struct *p, uint64_t until,
                                        uint64_t cap)
{
    struct orch_service *s = fair_state(p);
    if (s && orch_reserve_defer(s, bpf_ktime_get_ns(), until, cap))
        return 1;
    struct orch_fair_stats *stats = fair_stats();
    if (stats)
        tel_inc(&stats->capped);
    return 0;
}

/* No writes to the task from timer context. The kernel checks the source
 * DSQ and iterator sequence under its locks before accepting the key. */
static __always_inline int fair_release(struct bpf_iter_scx_dsq *it,
                                        struct task_struct *p, int current,
                                        uint64_t until, uint64_t now)
{
    struct orch_service *s = fair_state(p);
    struct orch_fair_stats *stats = fair_stats();
    uint64_t clock, key, cap, slice, start;
    if (!s) {
        fair_error();
        return 0;
    }
    clock = fair_clock(0, 0);
    key = orch_wake_floor(s->vtime, clock, p->policy);
    cap = current ? s->release_cap : BRIDGE_SLICE_RUN_NS;
    start = s->queued_at;
    slice = orch_slice(cap, fair_pending(), key, clock, p->policy,
                       ORCHESTRA_FAIR == 2);
    scx_bpf_dsq_move_set_slice(it, slice);
    scx_bpf_dsq_move_set_vtime(it, key);
    if (!scx_bpf_dsq_move_vtime(it, p, ORCH_FAIR_DSQ, 0))
        return 0;
    if (stats) {
        uint64_t end = current ? until : now;
        tel_inc(&stats->releases);
        if (end > start)
            __sync_fetch_and_add(&stats->policy_ns, end - start);
        if (current && now > until)
            __sync_fetch_and_add(&stats->late_ns, now - until);
    }
    return 1;
}

static __always_inline void fair_running(struct task_struct *p, uint64_t now)
{
    struct orch_service *s = fair_state(p);
    struct orch_fair_stats *stats = fair_stats();
    if (!s) {
        fair_error();
        return;
    }
    if (!s->initialized) {
        /* A property transition may reach running without an enqueue. */
        orch_place(s, fair_clock(0, 0), now, p->policy, 0);
        s->queued = 0;
    }
    if (s->defer_until) {
        /* Timer moved the deadline key back to a service key. Only the
         * running task commits that key, and only in the forward direction. */
        uint64_t key = p->scx.dsq_vtime;
        if (orch_before(s->vtime, key) && !orch_before(fair_clock(0, 0), key))
            s->vtime = key;
    } else if (s->queued && stats && now >= s->queued_at) {
        uint32_t i = orch_wait_bucket(now - s->queued_at);
        if (i < ORCH_FAIR_BUCKETS)
            tel_inc(&stats->wait[i]);
    }
    fair_clock(s->vtime, 1);
    if (!orch_reweight(s, p->se.sum_exec_runtime, p->scx.weight, p->policy))
        fair_error();
    orch_start(s, p->se.sum_exec_runtime);
}

/* Dispatch runs before stopping and re-enqueue. With only two runnable
 * tasks, blindly consuming the only queued peer gives each one a turn
 * regardless of weight. Account completed service before comparing keys.
 * A stale head can only shorten or extend a turn by a bounded slice. */
/* A nice +19 task competes at roughly 1:68 against nice 0. Keep
 * continuation bounded, but do not force a 1:9 share. A peer with
 * less virtual service always wins regardless of this limit. */
#define ORCH_FAIR_MAX_EXTENSIONS 64u
#define ORCH_FAIR_SCAN_LIMIT 32u
static __always_inline int fair_continue(struct task_struct *prev, s32 cpu)
{
    struct orch_service *s;
    struct task_struct *head;
    uint64_t key = 0;
    int found = 0;
    uint32_t scanned = 0;

    if (!(prev->scx.flags & SCX_TASK_QUEUED) || prev->scx.slice)
        return 0;
    s = fair_state(prev);
    if (!s || !s->running || s->extensions >= ORCH_FAIR_MAX_EXTENSIONS ||
        s->last_exec == prev->se.sum_exec_runtime)
        return 0;
    if (!orch_charge(s, prev->se.sum_exec_runtime)) {
        fair_error();
        return 0;
    }
    bpf_rcu_read_lock();
    bpf_for_each(scx_dsq, head, ORCH_FAIR_DSQ, 0) {
        /* One global DSQ can have many independent affinity domains.
         * Compare with the first runnable peer for this dispatch CPU.
         * On scan exhaustion let the kernel pick work normally. */
        if (++scanned > ORCH_FAIR_SCAN_LIMIT)
            break;
        if (!bpf_cpumask_test_cpu((uint32_t)cpu, head->cpus_ptr))
            continue;
        key = head->scx.dsq_vtime;
        found = 1;
        break;
    }
    bpf_rcu_read_unlock();
    if (!found || !orch_before(s->vtime, key))
        return 0;
    s->extensions++;
    prev->scx.slice = orch_slice(BRIDGE_SLICE_RUN_NS, fair_pending(),
                                 s->vtime, fair_clock(s->vtime, 1),
                                 prev->policy, ORCHESTRA_FAIR == 2);
    return 1;
}

static __always_inline void fair_stopping(struct task_struct *p)
{
    struct orch_service *s = fair_state(p);
    if (!s || !orch_stop(s, p->se.sum_exec_runtime))
        fair_error();
}

#endif
#endif
