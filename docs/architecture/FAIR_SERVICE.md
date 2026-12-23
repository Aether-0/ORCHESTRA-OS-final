# ADR 002 — Weighted service for eligible work

Experimental v2 branch, based on the modular development snapshot of
[a24ce77](https://github.com/Aether-0/ORCHESTRA-OS-final/commit/a24ce777864b5df5d0448722a1c6d6ead105adc8).
Keep the existing version, CLI and pinned schemas. The default build retains
the original queues for reproducibility. The two opt-in builds share one
fair queue. Only the adaptive variant admits policy actions.

## Service contract

An eligible task is runnable, owned by sched_ext, allowed on an available
CPU and outside a valid policy deferral. In a steady, fully contending,
single-CPU test the target share is weight divided by the sum of eligible
weights. Exclude sleep, RT/deadline tasks and forced deferral from that
population. Report policy delay and deadline overrun separately. A migration
request is a placement hint and cannot skip service ordering. Only the actual
running CPU can confirm a migration. No hard real-time response bound follows.

Use a shared priority DSQ for every ordinary task. Charge the delta of
`se.sum_exec_runtime` in units of 100 divided by the weight in force for
that segment. Carry fractional service inside a weight interval. Charge
outstanding service before changing weights. A wake can catch up by at most
one virtual millisecond. Batch tasks get no wake credit. Idle-policy tasks
have weight 1, no wake credit and a short slice. This is an explicit soft
idle share. It does not reproduce the native Linux idle-class semantics.

## Lifetime and synchronization

Allocate kernel task storage in sleepable init_task. A storage failure during
attachment rejects the attach. A missing record during execution triggers
scoped sched_ext error recovery and the emergency enqueue allows progress.
Invalidate any measurement window containing such a failure. Task storage
follows the task through CPU moves and weight changes and is reclaimed by
the kernel on task exit. The adaptive tables remain capacity-limited.
The core owns DSQ removal on property changes and exit. No parallel list
of task pointers or per-CPU ownership table is maintained.

Runqueue-serialized callbacks own task service fields. The deadline timer
reads the saved key and cap under RCU and asks the DSQ iterator to commit
the new priority atomically with the transfer. A failed transfer must not
charge CPU service. Guard the shared clock with a single map spin lock.
Never hold it across a helper or kfunc. Per-CPU counters remain internal.
The initialization, enqueue, dispatch and transfer contracts follow the
[Linux sched_ext documentation](https://docs.kernel.org/7.1/scheduler/sched-ext.html).
The target-specific API review uses Linux v7.0
[callbacks](https://github.com/torvalds/linux/blob/v7.0/kernel/sched/ext_internal.h)
and [queue operations](https://github.com/torvalds/linux/blob/v7.0/kernel/sched/ext.c).
The target build requires the exact running kernel tree and its BTF.

## Reproduce the portable checks

From a clean export on Linux with GCC, GNU Make, the sanitizer runtimes
and Python 3 installed, run the following commands as an ordinary user.

```bash
make test-fair
make fair-report > /tmp/orchestra-fair-report.json
make check
make test
```

The short suite runs [arithmetic tests](../../tests/unit/test_fair_math.c)
and compiles the [actual scheduler entry](../../kernel/sched_ext/bpf/orchestra_sched.bpf.c)
in three configurations against [test doubles](../../tests/unit/mock_fair_scx.h).
The [callback cases](../../tests/unit/test_fair_bpf.c) exercise the shared
queue, unadmitted service, mid-run reweight, missing storage, ID reuse,
all five adaptive actions, a failed transfer, lease expiry and revocation.
The test doubles use single-record maps and synthetic execution counters.
They cannot model verifier pointer types, hardware concurrency or CPU hotplug.

The [reference experiment](../../tools/benchmark/fair_service.c) selects the
minimum virtual time, uses insertion order for ties and charges the actual
modeled duration. Three constantly runnable tasks contend on one modeled
CPU. The final task uses a quarter of the offered slice. The others use it
in full. Each window spans 60,000 selections. Retain accumulated debt across
the weight changes. For each leaf the normalized service is its measured
fraction divided by the target fraction. The gate checks positive service
for every leaf, exact conservation, a normalized Jain index of at least
0.98 and per-leaf relative error at most 10%.

| Single-CPU model | Target shares | Observed shares in both slice modes |
| --- | --- | --- |
| Equal weights | 1 / 1 / 1 | 33.33%, 33.33%, 33.33% |
| Weights 100, 200, 400 | 1 / 2 / 4 | 14.29%, 28.57%, 57.14% |
| Same tasks after reweight | 4 / 2 / 1 | 57.14%, 28.57%, 14.29% |

[Raw modeled service and maximum gaps](../research/fair-service-model.json)
include three further cases with nested groups, a move and an empty subtree.
Each runnable group competes as one entity at its parent. Move an individual
leaf between siblings by translating its lag to the destination clock.
This hierarchy is confined to the reference experiment. Kernel group
weights, bandwidth limits and minimum shares remain unsupported. The
model evaluates slice length at selection time. The BPF adapter samples
queue depth at insertion. Neither test estimates real workload speedup.

## Adaptive guardrails

The [shared rules](../../kernel/sched_ext/include/orchestra_fair.h) use a
5 ms ordinary cap. The experimental adaptive slice targets 12 ms divided
by pending work plus one. Tasks more than 1 virtual ms ahead of the service
clock receive up to half that slice under contention. Clamp the result to
0.5–5 ms before applying any tighter action cap, remaining throttle budget
or 0.1 ms idle slice. YIELD incurs one temporary 0.1 ms key offset.

Each task starts with 20 ms of requested deferral credit. Charge SLEEP and
exhausted THROTTLE before queueing. Restore up to 4 ns of credit per ns of
charged CPU time, capped at the initial balance. A longer request becomes
RUN with a progress-guard event. Generation changes and early cancellation
cannot refund credit. Timer lateness and ordinary runnable queue delay are
outside this requested-delay budget. The constants are prototype parameters.
They provide no wall-clock waiting guarantee.

The [kernel adapter](../../kernel/sched_ext/bpf/fair.bpf.h) keeps private
task storage, one mode-specific clock and a per-CPU stats map. Sum the
per-CPU counters for ordinary queue admissions, interrupted queue samples,
degraded events, guarded deferrals, successful releases, policy time and
timer lateness. Ordinary enqueue-to-running wait uses 12 bins, doubling
from 32 microseconds through 32.768 ms plus overflow. Deferred tasks are
excluded from that histogram. A task re-enqueued before running discards
its previous queue sample. No application latency percentile is inferred.

## Target builds and rollback

On a dedicated matching research host, supply the exact kernel source via
`ORCHESTRA_KERNEL_SRC`. These commands build artifacts only.

```bash
export ORCHESTRA_BUILD_DIR="$(mktemp -d /tmp/orchestra-os-build-XXXXXXXX)"
make kernel-bpf
make kernel-fair
make kernel-fair-adaptive
"$ORCHESTRA_BUILD_DIR/v2-fair/orchestra_loader" --capabilities
"$ORCHESTRA_BUILD_DIR/v2-adaptive/orchestra_loader" --capabilities
```

| Target | Output under the build directory | Contract |
| --- | --- | --- |
| kernel-bpf | root | Baseline FIFO and original policy path |
| kernel-fair | v2-fair | Weighted task service only. The control record rejects adaptive clients. |
| kernel-fair-adaptive | v2-adaptive | Shared fair queue, five actions and bounded slices and deferral |

Loaders built here reject the other two variants before loading an object.
The existing ops name and pinned maps preserve the scoped recovery path.
The capability output describes the selected build. It does not probe
the running kernel. The optional loader flag `--require-cgroup-cpu` on a
load request fails before opening the object because CPU-controller
compatibility is unavailable. Never activate on a system that relies on it.

The [RC2 hardware test](../../live/README.md) builds all three BPF
variants against the included Debian 7.3.4 kernel and exercises live
attachment in QEMU. Before continuing an ordinary task, the dispatch
callback charges completed service and scans up to 32 queue entries for
a peer allowed on this CPU. At most 64 successive extensions are allowed.
Tasks with a bridge directive skip this optimization. The scan limit
and model results do not guarantee fairness under arbitrary affinity
constraints. Dedicated-machine measurements remain open. Review the
[existing limitations](../../LIMITATIONS.md) and [validation plan](../development/MAJOR_UPDATE_PLAN.md).
A storage allocation failure in init_task can reject a fork. Measure memory,
contention, affinity, restricted CPUs, task churn and deadline backlogs.
Check task-storage access from the timer under the target verifier.
The loader polls for disabled state up to 100 times at 10 ms spacing after
detach. This polling budget is distinct from a measured recovery deadline.
Retain proof of ownership and a successful scoped detach before changing
variants. Rebuild the baseline into its own directory to roll back.
