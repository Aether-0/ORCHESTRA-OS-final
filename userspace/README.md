# Portable runtime

The implementation lives in [runtime](runtime/). A normal build links the
C modules independently. The historical demo entry includes the same sources
for existing one-file builds, white-box tests and the publication benchmark.

From the repository root, run a short observer experiment without attaching
a scheduler.

```bash
make
./orchestra_paper_cpu_demo/orchestra_paper_cpu --workers 4 --rt-exempt 0 \
  --mode orchestra --policy-mode evaluate --duration 2 --calibration 1
```

## Where to make a change

| Concern | Source | Responsibility |
| --- | --- | --- |
| Options and lifetime | [cli.c](runtime/cli.c), [experiment.c](runtime/experiment.c) | Parse options, own children and mappings, drive ticks and clean up |
| Shared memory | [types.h](runtime/types.h), [shared.c](runtime/shared.c) | Initialize atomics and take consistent worker snapshots |
| Time and prediction | [clock.c](runtime/clock.c), [prediction.c](runtime/prediction.c) | Handle stop signals, sample Linux and calibrate the predictor |
| Decision model | [model.h](runtime/model.h), [model_math.c](runtime/model_math.c) | Define actions, state buckets, configuration and numeric helpers |
| Signal transport | [publication.c](runtime/publication.c), [wire.c](runtime/wire.c), [integrity.c](runtime/integrity.c) | Serialize, sign, publish, pin and verify frames |
| Worker behavior | [workers.c](runtime/workers.c), [actions.c](runtime/actions.c) | Select a response and measure the Linux operation |
| Policy | [policy.c](runtime/policy.c) | Restore and save checkpoints and publish worker permissions |
| Feedback | [metrics.c](runtime/metrics.c), [controller.c](runtime/controller.c) | Compute S1–S4 and Q, assign rewards, update bounded actuators |
| External interfaces | [report.c](runtime/report.c), [bridge_client.c](runtime/bridge_client.c) | Emit CSV v7 and exchange optional kernel requests |

The parent owns each `policy_session_t`. Workers observe the existing shared
atomic gates. Each run starts with independent counters. A loaded checkpoint
supplies its own generation and counts. The CSV prefix represents the first
eight bytes of that checkpoint's verified payload digest in hexadecimal.
Without an input checkpoint the field contains zeros.

For the kernel interface, tests and migration notes, see the
[implementation guide](../docs/architecture/MODULAR_RUNTIME.md).
