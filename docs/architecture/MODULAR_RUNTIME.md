# ORCHESTRA-OS implementation guide

This development snapshot starts at
[main a24ce77](https://github.com/Aether-0/ORCHESTRA-OS-final/commit/a24ce777864b5df5d0448722a1c6d6ead105adc8).
The existing version file, paper evidence, five action IDs, policy format,
metrics v7 and bridge v2, kernel v8 and control v10 layouts remain in place.
This work reorganizes implementation and validation. It introduces no release
tag or new performance results.

## Design decisions

The original research program combined configuration, worker lifecycle,
serialization, learning, prediction and output in one 4,528-line source.
The 2,643-line bridge mixed privileged I/O with parsing and policy commits.
The 3,057-line scheduler kept queue operations beside admission and metrics.
Three copies of the pinned-map contract made a single ABI change depend on
manual edits to the BPF object, bridge and loader.

The two userspace programs now link separate translation units. Local headers
expose only functions used across those units. The compatibility files include
the same implementations for historical direct builds. The kernel still builds
one object. The implementation headers separate its responsibilities without
introducing new BPF calls, maps or allocation paths.

```mermaid
flowchart TD
    C[CLI] --> R[Experiment owner]
    R --> S[Predict and publish]
    S --> W[Worker decisions]
    W --> M[Measure outcomes]
    M --> F[Controller and policy]
    F --> S
    M --> CSV[CSV and diagnostics]
    M --> B[Optional bridge stream]
    B --> V[Validate identity and generation]
    V --> K[Kernel decision and dispatch]
    K --> E[Running and stopping]
    E --> T[Kernel telemetry]
    A[Shared map catalogue] -.-> V
    A -.-> K
    A -.-> L[Loader]
```

The default observer path leaves final dispatch to Linux. The bridge client
requires an explicit stream path. Loaded sched_ext operates host-wide and
tasks without an accepted directive use the attached scheduler's RUN queue.
See [limitations](../../LIMITATIONS.md) before planning kernel tests.

## Ownership and extension points

| Change | Start here | Regression coverage |
| --- | --- | --- |
| Worker or controller behavior | [Portable modules](../../userspace/README.md) | Both signal transports, shared memory contention, tamper, teardown and CSV validation |
| Parsing and authorization | [Bridge CLI](../../kernel/sched_ext/bridge/src/cli.c), [validators](../../kernel/sched_ext/bridge/src/validation.c), [task identities](../../kernel/sched_ext/bridge/src/tasks.c) | Parser, lifetime matching, protected classes and malformed records |
| Map I/O or schema | [Map catalogue](../../kernel/sched_ext/include/orchestra_maps.def), [shared validation](../../kernel/sched_ext/include/orchestra_map_schema.h), [map operations](../../kernel/sched_ext/bridge/src/maps.c) | BPF symbol spelling, all 20 options, duplicate IDs, bad names, key/value sizes, capacity and type |
| Publication or rollback | [Publication](../../kernel/sched_ext/bridge/src/publication.c), [policy bank](../../kernel/sched_ext/bridge/src/policy.c), [stream](../../kernel/sched_ext/bridge/src/stream.c) | Fail-closed publication, generation overflow, abort and timeouts |
| Read-only status | [Reporter](../../kernel/sched_ext/bridge/src/status.c) | Exact lifetime filtering and runtime accounting |
| Queueing or service | [BPF stages](../../kernel/sched_ext/bpf/README.md) | Callback accounting, source invariants, native coordination and rollback |

The catalogue defines public symbols, key and value types, capacity and CLI
option for each role. Preserve the contiguous base, v8 and v10 role groups.
The bridge can close a failed optional group without closing earlier groups.
The loader retains its separate pin ownership and cleanup checks.

## Observable changes

- Checkpoint telemetry uses the validated digest prefix. Previously it printed
  the first Q-table value's bit pattern. Historical CSV files stay untouched.
- Checkpoint restore validates a bounded buffer before copying tables to any
  worker. Non-finite tables cannot overwrite a valid checkpoint. An explicitly
  requested save failure returns a nonzero exit status.
- Policy counters are scoped to one run. An exhausted generation or counter
  suppresses the update. Workers still read their gates from shared memory.
- The bridge rejects repeated map ID options and conflicting abort/commit
  commands during parsing. Staging an entry and committing it together remains
  valid.
- The external build stages the portable binary outside the checkout.
  Packaging takes all three executables from that build directory.
  Plain `make` retains the demo binary path for existing experiments.
- The benchmark records hashes of the runtime modules and ABI inputs alongside
  the compatibility entry. A change during a run excludes the affected sample.

## Verification and rollback

Run these commands on Linux with a C compiler, GNU Make, Git and Python 3.10+
from the repository root. The test runners use GCC and the sanitizer runtimes.

```bash
make clean
make
make check
make test
export ORCHESTRA_BUILD_DIR="$(mktemp -d /tmp/orchestra-os-build-XXXXXXXX)"
make product
./scripts/orchestra version
./scripts/orchestra paper-cpu --workers 4 --rt-exempt 0 --calibration 1 \
  --duration 2 --policy-mode evaluate --mode orchestra > "$ORCHESTRA_BUILD_DIR/run.csv"
python3 tests/integration/validate_paper_cpu_csv.py "$ORCHESTRA_BUILD_DIR/run.csv" \
  --mode orchestra --schema orchestra.paper_cpu.metrics/v7 --min-rows 1
```

The loader build requires libbpf development files. The source checks cover
the module graph, compatibility entries, metadata and stage ordering.
[Isolated checkpoint tests](../../tests/unit/test_policy_session.c) link only
the policy, wire and integrity modules.
[Execution tests](../../tests/unit/test_orchestra_execution.c) run the
actual running and stopping callbacks against deterministic substitutes for
kernel services. Integration tests exercise the independently linked runtime.

For comparison, build the original commit in a separate worktree with its own
output directory. Keep both sets of checkpoints and CSV files. Roll back by
returning to the earlier worktree and its matching binaries. No system
installation or scheduler attachment is required for these steps.

## Remaining scheduler work

The baseline retains its global RUN queue, fixed slices and deferred timer.
The [fair service prototype](FAIR_SERVICE.md) now provides two opt-in variants. The [major update plan](../development/MAJOR_UPDATE_PLAN.md) calls
for weighted virtual service, bounded adaptation and cgroup contracts.
Before attributing a benefit to
them, test eligible service independently of time spent deferred by policy.
A matching kernel build, verifier, attach, ownership, per-action effects,
scoped unload and hardware comparisons remain separate gates.
