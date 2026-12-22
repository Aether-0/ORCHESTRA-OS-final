/* SPDX-License-Identifier: GPL-2.0 */
#include "../../kernel/sched_ext/include/orchestra_fair.h"
#include <assert.h>
#include <stdio.h>

static void fractional_charge(void)
{
    struct orch_service s = {0};
    assert(orch_reweight(&s, 0, 10000, 0));
    orch_place(&s, 750, 1000, 0, 0);
    for (uint64_t i = 0; i < 10000; i++) {
        orch_start(&s, i);
        assert(orch_stop(&s, i + 1));
    }
    assert(s.vtime == 850 && !s.remainder);
    orch_start(&s, 10000);
    assert(orch_reweight(&s, 10001, 50, 0));
    assert(s.vtime == 851 && !s.remainder);
    assert(orch_stop(&s, 10004) && s.vtime == 857);
    assert(orch_stop(&s, 20002) && s.vtime == 857);
    orch_start(&s, 50000);
    assert(!orch_stop(&s, 40000) && s.vtime == 857);
    orch_start(&s, 0);
    assert(!orch_stop(&s, UINT64_MAX) && s.vtime == 857);
    assert(orch_reweight(&s, 0, 100, 0));
    s.vtime = UINT64_MAX - 1;
    orch_start(&s, 0);
    assert(orch_stop(&s, 10) && s.vtime == 8);
    assert(orch_before(UINT64_MAX - 1, s.vtime) && !orch_before(s.vtime, UINT64_MAX));
    assert(orch_weight(0, 0) == 1 && orch_weight(UINT32_MAX, 0) == 10000);
    assert(orch_weight(100, ORCH_POLICY_IDLE) == 1);
}

static void service_bounds(void)
{
    struct orch_service s = {0};
    orch_place(&s, 0, 123, 0, 0);
    assert(orch_reweight(&s, 0, 100, 0));
    assert(!orch_reserve_defer(&s, 100, 100, 1));
    assert(!orch_reserve_defer(&s, 100, 99, 1));
    assert(!orch_reserve_defer(&s, 0, ORCH_FAIR_DEFER_NS + 1, 1));
    assert(orch_reserve_defer(&s, 0, ORCH_FAIR_DEFER_NS, 1));
    assert(!orch_reserve_defer(&s, 5, 6, 1));
    orch_place(&s, 5000000, 30000000, 0, 0);
    assert(s.credit == 0 && s.vtime == 4000000);
    orch_start(&s, 0);
    assert(orch_stop(&s, 50000) && s.credit == 200000);
    assert(orch_reserve_defer(&s, 150, 200150, 700));
    assert(!orch_reserve_defer(&s, 100, 101, 1));
    orch_place(&s, 2000, 100000000, 0, 1);
    assert(s.vtime == 4050000); /* waking must never erase debt */
    orch_place(&s, 9000000, 100000001, ORCH_POLICY_BATCH, 1);
    assert(s.vtime == 9000000);
    assert(orch_slice(700, 5, 0, 0, 0, 1) == 700);
    assert(orch_slice(BRIDGE_SLICE_RUN_NS, 0, 0, 0, 0, 1) == BRIDGE_SLICE_RUN_NS);
    assert(orch_slice(BRIDGE_SLICE_RUN_NS, 3, 0, 0, 0, 1) == 3000000);
    assert(orch_slice(BRIDGE_SLICE_RUN_NS, 3, 2000000, 0, 0, 1) == 1500000);
    assert(orch_slice(BRIDGE_SLICE_RUN_NS, UINT32_MAX, 0, 0, 0, 1) == ORCH_FAIR_MIN_NS);
    assert(orch_slice(BRIDGE_SLICE_RUN_NS, 0, 0, 0, ORCH_POLICY_IDLE, 1)
           == BRIDGE_SLICE_MIN_NS);
    assert(orch_wait_bucket(0) == 0 && orch_wait_bucket(32000) == 0);
    assert(orch_wait_bucket(32001) == 1 && orch_wait_bucket(32768000) == 10);
    assert(orch_wait_bucket(UINT64_MAX) == ORCH_FAIR_BUCKETS - 1);
}

/* Compare many overflow-safe segments with direct rational accounting. */
static void sweep(void)
{
    struct orch_service s = {0};
    uint64_t exec = 0;
    uint64_t expected = 0;
    uint32_t seed = 711;
    orch_place(&s, 0, 0, 0, 0);
    for (uint32_t round = 0; round < 20000; ++round) {
        seed = seed * 1664525u + 1013904223u;
        uint32_t w = 1u + (seed % 10000u);
        uint64_t start = exec;
        if (s.weight == w)
            w = w % 10000u + 1u;
        assert(orch_reweight(&s, exec, w, 0));
        assert(s.vtime == expected);
        for (uint32_t j = 1; j <= 5; j++) {
            orch_start(&s, exec);
            exec += (seed >> j) % 200001u;
            assert(orch_stop(&s, exec));
            assert(s.vtime == expected + (exec - start) * 100u / w);
        }
        expected += ((exec - start) * 100u + w - 1u) / w;
    }
}

int main(void)
{
    fractional_charge();
    service_bounds();
    sweep();
    puts("PASS fair service arithmetic, wake and deferral bounds, 100000 charge segments");
    return 0;
}
