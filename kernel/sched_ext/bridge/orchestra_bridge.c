/* SPDX-License-Identifier: GPL-2.0 */
/*
 * ORCHESTRA-OS privileged sched_ext bridge, ABI v2.
 *
 * The bridge uses raw bpf(2) operations so its safety checks do not depend on
 * a particular libbpf helper version.  Writers serialize with flock(2), map
 * values are published/read with BPF_F_LOCK, and map IDs are pinned only when
 * the operator supplies every exact ID.  There is no global prefix scan.
 */
/* Single-file entry for existing direct builds and white-box tests.
 * Production builds link the same modules as separate translation units. */
#include "src/validation.c"
#include "src/maps.c"
#include "src/tasks.c"
#include "src/policy.c"
#include "src/publication.c"
#include "src/status.c"
#include "src/stream.c"
#include "src/cli.c"
