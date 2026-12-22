/* SPDX-License-Identifier: GPL-2.0 */
/* Combine procfs and map identities before admitting a task. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <ctype.h>
#include <inttypes.h>
#include <errno.h>
#include <limits.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#include "tasks.h"
#include "maps.h"
#include "validation.h"

struct task_proc_info {
    uint32_t tgid;
    uint64_t start_ticks;
};
/* Correctly parses field 22 after the final ')' which terminates comm. */
static bool parse_proc_stat_start(const char *line, uint64_t *start_ticks)
{
    const char *right;
    char copy[4096];
    char *save = NULL;
    char *token;
    size_t copy_len;
    unsigned int field = 3;

    if (!line || !start_ticks)
        return false;
    right = strrchr(line, ')');
    if (!right || right[1] != ' ')
        return false;
    copy_len = strlen(right + 2);
    if (copy_len >= sizeof(copy))
        return false;
    memcpy(copy, right + 2, copy_len + 1u);
    for (token = strtok_r(copy, " ", &save); token;
         token = strtok_r(NULL, " ", &save), field++) {
        if (field == 22)
            return parse_u64(token, 1, UINT64_MAX, start_ticks);
    }
    return false;
}

static bool get_task_proc_info(uint32_t tid, struct task_proc_info *info)
{
    char path[64];
    char line[4096];
    FILE *file;
    uint32_t tgid = 0;

    if (snprintf(path, sizeof(path), "/proc/%" PRIu32 "/stat", tid) < 0)
        return false;
    file = fopen(path, "re");
    if (!file)
        return false;
    if (!fgets(line, sizeof(line), file) || !parse_proc_stat_start(line, &info->start_ticks)) {
        fclose(file);
        return false;
    }
    if (fclose(file) != 0)
        return false;

    if (snprintf(path, sizeof(path), "/proc/%" PRIu32 "/status", tid) < 0)
        return false;
    file = fopen(path, "re");
    if (!file)
        return false;
    while (fgets(line, sizeof(line), file)) {
        if (strncmp(line, "Tgid:", 5) == 0) {
            char *text = line + 5;
            char *end;
            unsigned long value;

            errno = 0;
            value = strtoul(text, &end, 10);
            while (*end && isspace((unsigned char)*end))
                end++;
            if (errno == 0 && value > 0 && value <= UINT32_MAX && *end == '\0')
                tgid = (uint32_t)value;
            break;
        }
    }
    if (fclose(file) != 0 || tgid == 0)
        return false;
    info->tgid = tgid;
    return true;
}

static bool proc_info_equal(const struct task_proc_info *a,
                            const struct task_proc_info *b)
{
    return a->tgid == b->tgid && a->start_ticks == b->start_ticks;
}

static bool start_ns_matches_proc_ticks(uint64_t start_ns,
                                        uint64_t proc_ticks)
{
    long clock_ticks = sysconf(_SC_CLK_TCK);
    uint64_t hz;
    uint64_t seconds;
    uint64_t remainder;
    uint64_t converted;

    if (start_ns == 0 || clock_ticks <= 0)
        return false;
    hz = (uint64_t)clock_ticks;
    seconds = start_ns / UINT64_C(1000000000);
    remainder = start_ns % UINT64_C(1000000000);
    if (seconds > UINT64_MAX / hz || remainder > UINT64_MAX / hz)
        return false;
    converted = seconds * hz +
        (remainder * hz) / UINT64_C(1000000000);
    return converted == proc_ticks;
}

bool resolve_identity(const struct map_set *maps, uint32_t tid,
                      uint64_t scheduler_epoch,
                      struct orchestra_task_identity *identity)
{
    struct task_proc_info before, after;
    struct orchestra_pid_key key;
    struct bridge_identity_record record;

    if (!get_task_proc_info(tid, &before))
        return false;
    key.tgid = before.tgid;
    key.tid = tid;
    memset(&record, 0, sizeof(record));
    if (bpf_lookup_raw(maps->fd[MAP_IDENTITY], &key, &record, 0) != 0 ||
        record.start_boottime_ns == 0 || record.scheduler_epoch != scheduler_epoch ||
        !start_ns_matches_proc_ticks(record.start_boottime_ns,
                                    before.start_ticks))
        return false;
    if (!get_task_proc_info(tid, &after) || !proc_info_equal(&before, &after))
        return false;
    identity->tgid = before.tgid;
    identity->tid = tid;
    identity->start_boottime_ns = record.start_boottime_ns;
    return true;
}

bool cpu_allowed_for_task(uint32_t tid, uint32_t cpu)
{
    cpu_set_t allowed;

    if (cpu >= CPU_SETSIZE)
        return false;
    CPU_ZERO(&allowed);
    return sched_getaffinity((pid_t)tid, sizeof(allowed), &allowed) == 0 &&
           CPU_ISSET_S(cpu, sizeof(allowed), &allowed);
}

bool scheduling_policy_is_rt(int policy)
{
    return policy == SCHED_FIFO || policy == SCHED_RR ||
           policy == SCHED_DEADLINE;
}

int opt_in_command(uint32_t tid)
{
    struct map_set maps;
    struct bridge_control control;
    struct orchestra_task_identity identity;
    int result = EXIT_TASK;

    if (!open_runtime_maps(&maps, false))
        return EXIT_MAP_MISSING;
    if (read_control(maps.fd[MAP_CONTROL], &control) && valid_control(&control) &&
        resolve_identity(&maps, tid, control.scheduler_epoch, &identity)) {
        printf("admitted exact TID identity=%" PRIu32 ":%" PRIu32 ":%" PRIu64
               "; full-switch mode does not change its Linux policy\n",
               identity.tgid, identity.tid, identity.start_boottime_ns);
        result = EXIT_OK;
    }
    map_set_close(&maps);
    return result;
}
