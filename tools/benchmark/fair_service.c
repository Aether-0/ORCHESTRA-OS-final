/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Deterministic, single-CPU reference experiments, including a purely
 * offline group hierarchy. The charge, weight, slice and wake rules are
 * the same C functions used by the experimental sched_ext object.
 */
#include "../../kernel/sched_ext/include/orchestra_fair.h"
#include <inttypes.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>

#define NODES 16u
#define STEPS 60000u

struct entity {
    struct orch_service service;
    uint32_t parent;
    int group;
    uint64_t cpu_ns;
    uint64_t clock;
    uint64_t ticket;
    uint64_t last_end;
    uint64_t max_wait;
};

struct model {
    struct entity node[NODES];
    uint32_t count;
    uint32_t leaves;
    uint64_t now;
    uint64_t sequence;
};

static void check(int ok)
{
    if (!ok) {
        fputs("fair model invariant failed\n", stderr);
        exit(2);
    }
}

static uint32_t add(struct model *m, uint32_t parent, int group, uint32_t weight)
{
    check(parent <= m->count && m->count < NODES - 1u);
    check(parent == 0 || m->node[parent].group);
    uint32_t id = ++m->count;
    struct entity *n = &m->node[id];
    n->group = group;
    n->parent = parent;
    n->ticket = ++m->sequence;
    if (!group)
        m->leaves++;
    orch_place(&n->service, m->node[parent].clock, m->now, 0, 0);
    check(orch_reweight(&n->service, 0, weight, 0));
    return id;
}

/* A group is a single competitor at its parent regardless of thread count.
 * Empty subtrees cannot win an allocation. Parents always precede children. */
static uint32_t choose(const struct model *m)
{
    unsigned int active[NODES] = {0};
    for (uint32_t i = m->count; i; --i) {
        const struct entity *n = &m->node[i];
        if (!n->group)
            active[i] = 1;
        active[n->parent] |= active[i];
    }
    uint32_t parent = 0;
    for (uint32_t level = 0; level < NODES; ++level) {
        uint32_t best = 0;
        for (uint32_t i = 1; i <= m->count; ++i) {
            const struct entity *n = &m->node[i], *b = &m->node[best];
            if (!active[i] || n->parent != parent)
                continue;
            if (!best || orch_before(n->service.vtime, b->service.vtime) ||
                (n->service.vtime == b->service.vtime && n->ticket < b->ticket))
                best = i;
        }
        check(best != 0);
        if (!m->node[best].group)
            return best;
        parent = best;
    }
    exit(2);
}

static void move_leaf(struct model *m, uint32_t leaf, uint32_t to)
{
    struct entity *n = &m->node[leaf];
    check(!n->group && m->node[to].group && to < leaf);
    /* Translate the signed lag between sibling clock domains. */
    n->service.vtime += m->node[to].clock - m->node[n->parent].clock;
    n->parent = to;
    n->ticket = ++m->sequence;
}

static void step(struct model *m, int adaptive)
{
    uint32_t leaf = choose(m);
    struct entity *task = &m->node[leaf];
    uint64_t wait = m->now - task->last_end;
    if (task->max_wait < wait)
        task->max_wait = wait;
    uint64_t slice = orch_slice(BRIDGE_SLICE_RUN_NS, m->leaves - 1u,
                                task->service.vtime, m->node[task->parent].clock,
                                0, adaptive);
    /* One task voluntarily gives up three quarters of its requested slice. */
    uint64_t used = leaf == m->count ? slice / 4u : slice;
    check(used > 0 && used <= slice);
    m->now += used;
    task->last_end = m->now;
    for (uint32_t i = leaf; i; i = m->node[i].parent) {
        struct entity *n = &m->node[i];
        uint64_t *clock = &m->node[n->parent].clock;
        if (orch_before(*clock, n->service.vtime))
            *clock = n->service.vtime;
        orch_start(&n->service, n->cpu_ns);
        n->cpu_ns += used;
        check(orch_stop(&n->service, n->cpu_ns));
        n->ticket = ++m->sequence;
    }
}

static int cases;
static void window(const char *label, struct model *m, int adaptive,
                   const double expected[], uint32_t count)
{
    uint64_t prior[NODES], start = m->now, total = 0;
    double sum = 0, squares = 0, worst = 0;
    uint32_t slot = 0;
    check(m->leaves == count);
    for (uint32_t i = 1; i <= m->count; ++i) {
        prior[i] = m->node[i].cpu_ns;
        m->node[i].max_wait = 0;
        m->node[i].last_end = start;
    }
    for (uint32_t i = 0; i < STEPS; ++i)
        step(m, adaptive);
    const uint64_t ns = m->now - start;
    printf("%s\n    {\"case\":\"%s\",\"adaptive\":%s,\"elapsed_ns\":%" PRIu64
           ",\"tasks\":[", cases++ ? "," : "", label, adaptive ? "true" : "false", ns);
    for (uint32_t i = 1; i <= m->count; ++i) {
        const struct entity *n = &m->node[i];
        if (n->group)
            continue;
        uint64_t served = n->cpu_ns - prior[i];
        uint64_t tail = m->now - n->last_end;
        uint64_t gap = tail > n->max_wait ? tail : n->max_wait;
        check(slot < count && expected[slot] > 0 && served > 0);
        double share = (double)served / (double)ns;
        double normalized = share / expected[slot];
        double error = fabs(normalized - 1.0);
        if (worst < error)
            worst = error;
        sum += normalized;
        squares += normalized * normalized;
        total += served;
        printf("%s{\"id\":%u,\"service_ns\":%" PRIu64 ",\"target\":%.9f,"
               "\"share\":%.9f,\"max_gap_ns\":%" PRIu64 "}",
               slot ? "," : "", i, served, expected[slot], share, gap);
        slot++;
    }
    double jain = sum * sum / ((double)slot * squares);
    printf("],\"normalized_jain\":%.10f,\"max_relative_error\":%.9f}", jain, worst);
    check(slot == count && total == ns && jain >= 0.98 && worst <= 0.10);
}

int main(void)
{
    printf("{\"kind\":\"deterministic-single-cpu-model\",\"kernel_run\":false,"
           "\"dispatches_per_case\":%u,\"cases\":[", STEPS);
    for (int adaptive = 0; adaptive <= 1; ++adaptive) {
        struct model m = {0};
        uint32_t a = add(&m, 0, 0, 100);
        uint32_t b = add(&m, 0, 0, 100);
        uint32_t c = add(&m, 0, 0, 100);
        window("equal", &m, adaptive, (double[]){1./3, 1./3, 1./3}, 3);
        check(orch_reweight(&m.node[b].service, m.node[b].cpu_ns, 200, 0));
        check(orch_reweight(&m.node[c].service, m.node[c].cpu_ns, 400, 0));
        window("weighted", &m, adaptive, (double[]){1./7, 2./7, 4./7}, 3);
        check(orch_reweight(&m.node[a].service, m.node[a].cpu_ns, 400, 0));
        check(orch_reweight(&m.node[c].service, m.node[c].cpu_ns, 100, 0));
        window("reweighted", &m, adaptive, (double[]){4./7, 2./7, 1./7}, 3);
    }
    struct model h = {0};
    uint32_t left = add(&h, 0, 1, 100);
    uint32_t right = add(&h, 0, 1, 300);
    uint32_t small = add(&h, right, 1, 100);
    uint32_t big = add(&h, right, 1, 200);
    add(&h, left, 0, 100);
    add(&h, small, 0, 100);
    add(&h, big, 0, 100);
    uint32_t mover = add(&h, big, 0, 100);
    window("nested_groups_model", &h, 1, (double[]){.25, .25, .25, .25}, 4);
    move_leaf(&h, mover, left);
    window("after_group_move_model", &h, 1, (double[]){.125, .25, .5, .125}, 4);
    move_leaf(&h, mover - 1, small);
    window("empty_subtree_model", &h, 1, (double[]){.125, .375, .375, .125}, 4);
    puts("\n  ]\n}");
    return 0;
}
