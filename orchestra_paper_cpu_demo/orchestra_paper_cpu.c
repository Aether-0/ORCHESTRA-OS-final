/* SPDX-License-Identifier: MIT */
/*
 * ORCHESTRA-OS paper-aligned real-CPU userspace research prototype.
 *
 * Implemented paper mechanisms:
 *   - predictive shared signal bus backed by read-only mmap in workers
 *   - HMAC-SHA256 integrity, monotonic sequence validation, key epochs
 *   - per-process Adaptive Response Function with tabular Q-learning
 *   - RUN/SLEEP/MIGRATE/THROTTLE/YIELD actions on real Linux processes
 *   - hard-real-time bypass path (attempts SCHED_FIFO; requires privilege)
 *   - corrected S1/S2/conditioned-S3/burst-sensitive-S4 coordination index
 *     with geometric-mean aggregation
 *   - reward/directive consistency, aligned state buckets, epsilon annealing
 *   - anti-synchronization perceptual jitter sized from calibration noise
 *   - difference-reward credit assignment
 *   - multi-actuator, slower-timescale controller and Q-table consensus
 *   - instrumented observed-state reactive reference mode
 *
 * This is not a kernel scheduling class. Linux CFS/EEVDF still performs final
 * dispatch. The program runs real processes and actions on real CPU cores.
 */

/* Compatibility entry for historical direct builds and white-box tests.
 * The production Makefile links these same modules independently. */
#include "../userspace/runtime/clock.c"
#include "../userspace/runtime/integrity.c"
#include "../userspace/runtime/wire.c"
#include "../userspace/runtime/model_math.c"
#include "../userspace/runtime/prediction.c"
#include "../userspace/runtime/shared.c"
#include "../userspace/runtime/publication.c"
#include "../userspace/runtime/policy.c"
#include "../userspace/runtime/actions.c"
#include "../userspace/runtime/workers.c"
#include "../userspace/runtime/metrics.c"
#include "../userspace/runtime/controller.c"
#include "../userspace/runtime/bridge_client.c"
#include "../userspace/runtime/report.c"
#include "../userspace/runtime/experiment.c"
#include "../userspace/runtime/cli.c"
