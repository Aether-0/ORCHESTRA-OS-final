/* SPDX-License-Identifier: GPL-2.0 */
/* Host-only kernel surface. Map values are single-record fixtures. */
#ifndef MOCK_FAIR_SCX_H
#define MOCK_FAIR_SCX_H
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <time.h>
#undef UINT64_C
#define __BPF__ 1
typedef uint32_t __u32, u32;
typedef int32_t __s32, s32;
typedef uint64_t __u64, u64;
struct bpf_spin_lock { unsigned value; };
struct bpf_timer { u64 words[2]; };
struct bpf_iter_scx_dsq { u64 slice, key; };
struct scx_init_task_args { bool fork; };
struct scx_exit_info { int kind; };
struct cpumask { unsigned bits; };
struct task_struct {
    int assigned_cpu;
    u32 pid, tgid, policy;
    u64 start_boottime;
    struct { u64 dsq_vtime, slice; u32 weight, flags; } scx;
    struct { u64 sum_exec_runtime; } se;
    struct cpumask *cpus_ptr;
    void *storage;
};
enum { SCX_TASK_QUEUED = 1, SCX_DSQ_GLOBAL = 1, SCX_DSQ_LOCAL = 2, SCX_DSQ_LOCAL_ON = 1024,
       SCX_ENQ_HEAD = 8, SCX_ENQ_WAKEUP = 16, SCX_KICK_IDLE = 32,
       SCX_EXIT_UNREG = 64, SCX_EXIT_SYSRQ = 67, SCX_EXIT_ERROR = 1024,
       SCX_EXIT_ERROR_BPF, SCX_EXIT_ERROR_STALL, BPF_LOCAL_STORAGE_GET_F_CREATE };
#define SEC(name)
#define __uint(name, val) int name
#define __type(name, val) val *name
#define BPF_STRUCT_OPS(name, ...) name(__VA_ARGS__)
#define BPF_STRUCT_OPS_SLEEPABLE(name, ...) name(__VA_ARGS__)
#define MOCK_OPS_IMPL(name, ...) static const char *const name = #__VA_ARGS__
#define SCX_OPS_DEFINE(name, ...) MOCK_OPS_IMPL(name, __VA_ARGS__)
static struct bpf_spin_lock *held;
static struct cpumask online = { .bits = 3 };
static struct bpf_iter_scx_dsq iter;
static struct task_struct *deferred, *fair_head;
static u64 now_ns = 1, last_dsq, last_slice, last_flags, pulled;
static int calls, failures, kicked = -1, timers, created, depth, cpu;
static bool move_ok = true, rcu, no_storage;
static void bpf_spin_lock(struct bpf_spin_lock *p) { assert(!held); held = p; }
static void bpf_spin_unlock(struct bpf_spin_lock *p) { assert(held == p); held = NULL; }
static void bpf_rcu_read_lock(void) { assert(!rcu); rcu = true; }
static void bpf_rcu_read_unlock(void) { assert(rcu); rcu = false; }
static u64 bpf_ktime_get_ns(void) { assert(!held); return now_ns; }
static int bpf_get_smp_processor_id(void) { return cpu; }
static int bpf_get_numa_node_id(void) { return 0; }
static int scx_bpf_task_cpu(const struct task_struct *p) { return p->assigned_cpu; }
static int scx_bpf_nr_cpu_ids(void) { return 2; }
static const struct cpumask *scx_bpf_get_online_cpumask(void) { return &online; }
static void scx_bpf_put_cpumask(const struct cpumask *mask) { assert(mask == &online); }
static bool bpf_cpumask_test_cpu(u32 n, const struct cpumask *mask)
{
    return n < 2 && (mask->bits & (1u << n)) != 0;
}
#define bpf_map_lookup_elem(m, k) (assert(!held), (void)(k), (m)->value)
#define bpf_map_delete_elem(m, k) do { (void)(k); (m)->value = NULL; } while (0)
#define bpf_map_update_elem(m, k, v, flags) \
    ((void)(k), (m)->value ? (memcpy((m)->value, (v), sizeof(*(m)->value)), 0) : -1)
#define bpf_task_storage_get(m, p, v, f) (no_storage ? NULL : (p)->storage)
#define bpf_for_each(kind, p, dsq, flags) for ((p) = (dsq) == BRIDGE_DEFERRED_DSQ ? deferred : fair_head; (p); (p) = NULL)
#define BPF_FOR_EACH_ITER (&iter)
#define scx_bpf_error(...) do { failures++; } while (0)
#define scx_bpf_select_cpu_dfl(p, prev, flags, idle) ((void)(p), (void)(flags), (void)(idle), (prev))
#define bpf_timer_init(timer, map, clock_id) ((void)(timer), 0)
#define bpf_timer_set_callback(timer, cb) ((void)(cb), 0)
static u64 next_timer_ns;
#define bpf_timer_start(timer, deadline, flags) ((void)(timer), next_timer_ns = (deadline), ++timers, 0)
static int scx_bpf_create_dsq(u64 id, int node)
{
    assert(id > SCX_DSQ_LOCAL_ON && node == -1);
    created++;
    return 0;
}
static int scx_bpf_pick_any_cpu(struct cpumask *m, u64 flags)
{
    (void)flags;
    return (m->bits & 1u) ? 0 : 1;
}
static void scx_bpf_kick_cpu(s32 target, u64 flags)
{
    assert(!held && flags == SCX_KICK_IDLE);
    kicked = target;
}
static void scx_bpf_dsq_insert(struct task_struct *p, u64 dsq, u64 slice, u64 flags)
{
    assert(!held && p && slice > 0);
    calls++;
    last_dsq = dsq;
    last_slice = slice;
    last_flags = flags;
}
static void scx_bpf_dsq_insert_vtime(struct task_struct *p, u64 dsq, u64 slice,
                                     u64 key, u64 flags)
{
    scx_bpf_dsq_insert(p, dsq, slice, flags);
    p->scx.dsq_vtime = key;
}
static bool scx_bpf_dsq_move(struct bpf_iter_scx_dsq *it, struct task_struct *p,
                              u64 dsq, u64 flags)
{
    assert(!held && rcu && it == &iter && p == deferred && !flags);
    if (!move_ok)
        return false;
    last_dsq = dsq;
    deferred = NULL;
    return true;
}
static void scx_bpf_dsq_move_set_slice(struct bpf_iter_scx_dsq *it, u64 v) { it->slice = v; }
static void scx_bpf_dsq_move_set_vtime(struct bpf_iter_scx_dsq *it, u64 v) { it->key = v; }
static bool scx_bpf_dsq_move_vtime(struct bpf_iter_scx_dsq *it, struct task_struct *p,
                                    u64 dsq, u64 flags)
{
    if (!scx_bpf_dsq_move(it, p, dsq, flags))
        return false;
    last_slice = it->slice;
    p->scx.dsq_vtime = it->key;
    return true;
}
static int deferred_error;
#define scx_bpf_dsq_nr_queued(id) mock_depth((id), BRIDGE_DEFERRED_DSQ)
static int mock_depth(u64 id, u64 deferred_dsq)
{
    if (id == deferred_dsq)
        return deferred_error ? -1 : !!deferred;
    assert(ORCHESTRA_FAIR ? id > 1024 : id == SCX_DSQ_GLOBAL);
    return depth;
}
static bool scx_bpf_dsq_move_to_local(u64 id) { assert(!held); pulled = id; return true; }
#endif
