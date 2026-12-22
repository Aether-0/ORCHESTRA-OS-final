# Scheduler implementation

[orchestra_sched.bpf.c](orchestra_sched.bpf.c) is the only composition point
for the scheduler object. The two older BPF entry filenames include it.
The checker follows these includes in order. Private stages share one BPF
translation unit so map references, inlining rules and callback registration
stay local to the object.

| Stage | Source | Check before changing |
| --- | --- | --- |
| Storage | [state](state.bpf.h), [catalogue](../include/orchestra_maps.def) | Internal scratch stays private. Public map order and shapes are shared with the loader. |
| Admission | [admission](admission.bpf.h) | Exact task lifetime, coherent control and fresh signal |
| Weighted service | [Fair adapter](fair.bpf.h), [shared rules](../include/orchestra_fair.h) | Separate task storage, virtual time, wake credit and guard limits in opt-in builds |
| Observation | [runtime](runtime.bpf.h) | Remember newer generations and fall back on invalid predictions |
| Decision | [policy](policy.bpf.h), [decision](decision.bpf.h) | Revalidate policy and directive generations before applying controller limits |
| Outcomes | [telemetry](telemetry.bpf.h) | Distinguish policy, dispatch, fallback and execution |
| Queues | [dispatch](dispatch.bpf.h), [deferred](deferred.bpf.h) | Respect affinity, deadlines, budget renewal and bounded timer work |
| Lifetime | [lifecycle](lifecycle.bpf.h), [execution](execution.bpf.h) | Initialize before attach, account actual service and retire task state |

Use [the target-matched build procedure](../../../docs/installation/INSTALL.md)
on a dedicated research host. The deterministic callback tests use stubs for
the clock, map access, locks and execution recorder. They cannot establish
verifier acceptance or runtime safety on a target kernel.
