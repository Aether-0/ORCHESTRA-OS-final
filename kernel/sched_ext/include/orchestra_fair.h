/* SPDX-License-Identifier: GPL-2.0 */
/* Shared integer service rules. This header has no kernel or map side effects. */
#ifndef ORCHESTRA_FAIR_H
#define ORCHESTRA_FAIR_H

#include "orchestra_bridge_abi_v2.h"

#define ORCH_FAIR_DSQ            UINT64_C(0x4f52434800000002)
#define ORCH_FAIR_REF            100u
#define ORCH_FAIR_MAX_WEIGHT     10000u
#define ORCH_FAIR_WAKE_NS        UINT64_C(1000000)
#define ORCH_FAIR_TARGET_NS      UINT64_C(12000000)
#define ORCH_FAIR_MIN_NS         UINT64_C(500000)
#define ORCH_FAIR_DEFER_NS       UINT64_C(20000000)
#define ORCH_FAIR_REPAY          4u
#define ORCH_FAIR_BUCKETS        12u
/* Linux sched.h values, kept local to avoid BTF enum/macro collisions. */
#define ORCH_POLICY_BATCH        3u
#define ORCH_POLICY_IDLE         5u

struct orch_service {
    uint64_t vtime;
    uint64_t last_exec;
    uint64_t credit;
    uint64_t queued_at;
    uint64_t defer_until;
    uint64_t release_cap;
    uint32_t weight;
    uint32_t remainder;
    uint32_t initialized;
    uint32_t running;
    uint32_t queued;
    uint32_t extensions;
};

/* Order virtual times like the kernel's time_before64(), including rollover.
 * The distance between live keys must stay below half the counter range. */
static __always_inline int orch_before(uint64_t a, uint64_t b)
{
    return (int)((a - b) >> 63);
}

static __always_inline uint32_t orch_weight(uint32_t weight, uint32_t policy)
{
    if (policy == ORCH_POLICY_IDLE || !weight)
        return 1;
    return weight > ORCH_FAIR_MAX_WEIGHT ? ORCH_FAIR_MAX_WEIGHT : weight;
}

static __always_inline uint64_t orch_wake_floor(uint64_t vtime, uint64_t clock,
                                                uint32_t policy)
{
    uint64_t floor = clock;
    if (policy != ORCH_POLICY_BATCH && policy != ORCH_POLICY_IDLE)
        floor -= ORCH_FAIR_WAKE_NS;
    return orch_before(vtime, floor) ? floor : vtime;
}

static __always_inline void orch_place(struct orch_service *s, uint64_t clock,
                                        uint64_t now, uint32_t policy, int wake)
{
    if (!s->initialized) {
        s->initialized = 1;
        s->vtime = clock;
        s->credit = ORCH_FAIR_DEFER_NS;
    } else if (wake || s->defer_until) {
        s->vtime = orch_wake_floor(s->vtime, clock, policy);
    }
    s->defer_until = 0;
    s->queued_at = now;
    s->queued = 1;
}

/* Debit the requested delay up front. Replacements never refund credit. */
static __always_inline int orch_reserve_defer(struct orch_service *s,
                                              uint64_t now, uint64_t until,
                                              uint64_t cap)
{
    if (until <= now || until - now > s->credit || !cap)
        return 0;
    s->credit -= until - now;
    s->defer_until = until;
    s->release_cap = cap;
    return 1;
}

static __always_inline uint64_t orch_slice(uint64_t cap, uint32_t pending,
                                          uint64_t vtime, uint64_t clock,
                                          uint32_t policy, int adaptive)
{
    uint64_t slice = BRIDGE_SLICE_RUN_NS;
    if (adaptive) {
        uint64_t share = ORCH_FAIR_TARGET_NS / ((uint64_t)pending + 1u);
        if (share < slice)
            slice = share;
        if (pending && orch_before(clock + ORCH_FAIR_WAKE_NS, vtime))
            slice /= 2u;
        if (slice < ORCH_FAIR_MIN_NS)
            slice = ORCH_FAIR_MIN_NS;
    }
    if (policy == ORCH_POLICY_IDLE)
        slice = BRIDGE_SLICE_MIN_NS;
    /* A remaining THROTTLE budget can be smaller than the usual minimum. */
    return cap < slice ? cap : slice;
}

static __always_inline void orch_start(struct orch_service *s, uint64_t exec)
{
    if (!s->running) {
        s->running = 1;
        s->extensions = 0;
        s->last_exec = exec;
    }
    s->queued = 0;
    s->defer_until = 0;
}

/* Return false on impossible counter movement or an unsafe scale input.
 * Arithmetic on virtual keys intentionally wraps, like the priority DSQ. */
static __always_inline int orch_charge(struct orch_service *s, uint64_t exec)
{
    uint64_t delta, scaled;
    uint32_t w = s->weight;
    if (!s->running)
        return 1;
    if (exec < s->last_exec || !w || w > ORCH_FAIR_MAX_WEIGHT)
        return 0;
    delta = exec - s->last_exec;
    if (delta > (UINT64_C(1) << 54))
        return 0;
    scaled = delta * ORCH_FAIR_REF + s->remainder;
    s->vtime += scaled / w;
    s->remainder = (uint32_t)(scaled % w);
    s->last_exec = exec;
    s->credit += delta * ORCH_FAIR_REPAY;
    if (s->credit > ORCH_FAIR_DEFER_NS)
        s->credit = ORCH_FAIR_DEFER_NS;
    return 1;
}

static __always_inline int orch_reweight(struct orch_service *s, uint64_t exec,
                                        uint32_t weight, uint32_t policy)
{
    uint32_t next = orch_weight(weight, policy);
    if (s->weight == next)
        return 1;
    if (!orch_charge(s, exec))
        return 0;
    /* Settle at most one fractional virtual nanosecond at the old weight. */
    if (s->remainder) {
        s->vtime++;
        s->remainder = 0;
    }
    s->weight = next;
    return 1;
}

static __always_inline int orch_stop(struct orch_service *s, uint64_t exec)
{
    int valid = orch_charge(s, exec);
    s->running = 0;
    return valid;
}

static __always_inline uint32_t orch_wait_bucket(uint64_t delay)
{
    /* Upper edges in ns: 32k, 64k, ... 32.768M, then overflow. */
    uint32_t idx = 0;
#ifdef __BPF__
#pragma unroll
#endif
    for (uint32_t i = 0; i < ORCH_FAIR_BUCKETS - 1u; ++i)
        if (delay > (UINT64_C(32000) << i))
            idx++;
    return idx;
}
#endif
