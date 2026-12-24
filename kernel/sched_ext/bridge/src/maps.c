/* SPDX-License-Identifier: GPL-2.0 */
/* Raw BPF calls, exact pin validation, writer lock and fd ownership. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <inttypes.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#include "maps.h"

static int bpf_call(enum bpf_cmd cmd, union bpf_attr *attr)
{
    return (int)syscall(__NR_bpf, cmd, attr, sizeof(*attr));
}

static int bpf_obj_get_raw(const char *path)
{
    union bpf_attr attr;

    memset(&attr, 0, sizeof(attr));
    attr.pathname = (uint64_t)(uintptr_t)path;
    return bpf_call(BPF_OBJ_GET, &attr);
}

static int bpf_map_fd_by_id(uint32_t id)
{
    union bpf_attr attr;

    memset(&attr, 0, sizeof(attr));
    attr.map_id = id;
    return bpf_call(BPF_MAP_GET_FD_BY_ID, &attr);
}

static int bpf_obj_pin_raw(int fd, const char *path)
{
    union bpf_attr attr;

    memset(&attr, 0, sizeof(attr));
    attr.pathname = (uint64_t)(uintptr_t)path;
    attr.bpf_fd = (uint32_t)fd;
    return bpf_call(BPF_OBJ_PIN, &attr);
}

static int bpf_info_raw(int fd, struct bpf_map_info *info)
{
    union bpf_attr attr;
    uint32_t len = sizeof(*info);

    memset(info, 0, sizeof(*info));
    memset(&attr, 0, sizeof(attr));
    attr.info.bpf_fd = (uint32_t)fd;
    attr.info.info_len = len;
    attr.info.info = (uint64_t)(uintptr_t)info;
    return bpf_call(BPF_OBJ_GET_INFO_BY_FD, &attr);
}

int bpf_lookup_raw(int fd, const void *key, void *value, uint64_t flags)
{
    union bpf_attr attr;

    memset(&attr, 0, sizeof(attr));
    attr.map_fd = (uint32_t)fd;
    attr.key = (uint64_t)(uintptr_t)key;
    attr.value = (uint64_t)(uintptr_t)value;
    attr.flags = flags;
    return bpf_call(BPF_MAP_LOOKUP_ELEM, &attr);
}

int bpf_update_raw(int fd, const void *key, const void *value,
                   uint64_t flags)
{
    union bpf_attr attr;

    memset(&attr, 0, sizeof(attr));
    attr.map_fd = (uint32_t)fd;
    attr.key = (uint64_t)(uintptr_t)key;
    attr.value = (uint64_t)(uintptr_t)value;
    attr.flags = flags;
    return bpf_call(BPF_MAP_UPDATE_ELEM, &attr);
}

int bpf_delete_raw(int fd, const void *key)
{
    union bpf_attr attr;

    memset(&attr, 0, sizeof(attr));
    attr.map_fd = (uint32_t)fd;
    attr.key = (uint64_t)(uintptr_t)key;
    return bpf_call(BPF_MAP_DELETE_ELEM, &attr);
}

int bpf_next_key_raw(int fd, const void *key, void *next_key)
{
    union bpf_attr attr;

    memset(&attr, 0, sizeof(attr));
    attr.map_fd = (uint32_t)fd;
    attr.key = (uint64_t)(uintptr_t)key;
    attr.next_key = (uint64_t)(uintptr_t)next_key;
    return bpf_call(BPF_MAP_GET_NEXT_KEY, &attr);
}

static void map_set_init(struct map_set *maps)
{
    size_t i;

    for (i = 0; i < MAP_ROLE_COUNT; i++)
        maps->fd[i] = -1;
}

void map_set_close(struct map_set *maps)
{
    size_t i;

    for (i = 0; i < MAP_ROLE_COUNT; i++) {
        if (maps->fd[i] >= 0) {
            close(maps->fd[i]);
            maps->fd[i] = -1;
        }
    }
}

static bool map_matches(int fd, const struct map_spec *spec,
                        struct bpf_map_info *out)
{
    struct bpf_map_info info;

    if (bpf_info_raw(fd, &info) != 0)
        return false;
    if (!orchestra_map_info_matches(&info, spec))
        return false;
    if (out)
        *out = info;
    return true;
}

static int open_checked(enum map_role role)
{
    int fd = bpf_obj_get_raw(map_specs[role].path);

    if (fd < 0)
        return -1;
    if (!map_matches(fd, &map_specs[role], NULL)) {
        close(fd);
        errno = EPROTO;
        return -1;
    }
    return fd;
}

/* On error, close only the descriptors acquired by this group. The caller
 * may still need the base set to report the availability of optional ABIs. */
static bool open_map_range(struct map_set *maps, enum map_role first,
                           enum map_role last)
{
    for (enum map_role role = first; role <= last; role++) {
        maps->fd[role] = open_checked(role);
        if (maps->fd[role] < 0) {
            int saved_errno = errno;
            for (enum map_role cleanup = first; cleanup < role; cleanup++) {
                close(maps->fd[cleanup]);
                maps->fd[cleanup] = -1;
            }
            errno = saved_errno;
            return false;
        }
    }
    return true;
}

bool open_runtime_maps(struct map_set *maps, bool all)
{
    map_set_init(maps);
    return open_map_range(maps, MAP_CONTROL, all ? MAP_SIGNAL : MAP_IDENTITY);
}

bool open_v8_maps(struct map_set *maps)
{
    return open_map_range(maps, MAP_RUNTIME_V8, MAP_TEL_V8);
}

bool open_v10_maps(struct map_set *maps)
{
    return open_map_range(maps, MAP_COORD_V10, MAP_TASK_COORD_V10);
}

bool read_control(int fd, struct bridge_control *control)
{
    uint32_t key = 0;

    memset(control, 0, sizeof(*control));
    return bpf_lookup_raw(fd, &key, control, BPF_F_LOCK) == 0;
}

bool write_control(int fd, const struct bridge_control *control)
{
    uint32_t key = 0;

    return bpf_update_raw(fd, &key, control, BPF_EXIST | BPF_F_LOCK) == 0;
}

static bool read_text_file(const char *path, char *buf, size_t size)
{
    FILE *file;

    if (size == 0)
        return false;
    file = fopen(path, "re");
    if (!file)
        return false;
    if (!fgets(buf, (int)size, file)) {
        fclose(file);
        return false;
    }
    if (fclose(file) != 0)
        return false;
    buf[strcspn(buf, "\r\n")] = '\0';
    return true;
}

bool scheduler_loaded(void)
{
    char state[32];
    char ops[64];

    return read_text_file("/sys/kernel/sched_ext/state", state, sizeof(state)) &&
           strcmp(state, "enabled") == 0 &&
           read_text_file("/sys/kernel/sched_ext/root/ops", ops, sizeof(ops)) &&
           (strcmp(ops, BRIDGE_OPS_NAME) == 0 ||
            strcmp(ops, BRIDGE_LEGACY_OPS_NAME) == 0);
}

/* Keep references to the original sysfs objects for a prepared stream.
 * Read fresh contents at offset zero on every check. A detached object,
 * a missing file or a short read must not use the last observed state. */
void scheduler_files_close(struct scheduler_files *files)
{
    if (files->state >= 0) close(files->state);
    if (files->ops >= 0) close(files->ops);
    files->state = files->ops = -1;
}

static bool owner_field(int fd, char *out, size_t size)
{
    ssize_t n;
    do {
        n = pread(fd, out, size, 0);
    } while (n < 0 && errno == EINTR);
    if (n <= 1 || (size_t)n >= size || out[n - 1] != '\n' ||
        memchr(out, '\0', (size_t)n))
        return false;
    out[n - 1] = '\0';
    return true;
}

bool scheduler_current(const struct scheduler_files *files)
{
    char state[32], ops[64];
    if (!files)
        return scheduler_loaded();
    return owner_field(files->state, state, sizeof(state)) &&
           !strcmp(state, "enabled") &&
           owner_field(files->ops, ops, sizeof(ops)) &&
           (!strcmp(ops, BRIDGE_OPS_NAME) || !strcmp(ops, BRIDGE_LEGACY_OPS_NAME));
}

bool scheduler_files_open(struct scheduler_files *files)
{
    files->state = open("/sys/kernel/sched_ext/state", O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    files->ops = open("/sys/kernel/sched_ext/root/ops", O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (files->state >= 0 && files->ops >= 0 && scheduler_current(files))
        return true;
    scheduler_files_close(files);
    return false;
}

static int acquire_lock_file(const char *path, int flags)
{
    int fd = open(path,
                  O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
    struct stat state;

    if (fd < 0)
        return -1;
    if (fstat(fd, &state) != 0 || !S_ISREG(state.st_mode) ||
        state.st_uid != geteuid() || (state.st_mode & 077u) != 0) {
        close(fd);
        errno = EPERM;
        return -1;
    }
    if (flock(fd, flags) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

int acquire_writer_lock(void)
{
    return acquire_lock_file(BRIDGE_LOCK_PATH, LOCK_EX);
}

int acquire_stream_lock(void)
{
    /* Do not hold the per-transaction writer lock while waiting on stdin. */
    return acquire_lock_file(BRIDGE_LOCK_PATH ".stream", LOCK_EX | LOCK_NB);
}

static int pin_one(enum map_role role, uint32_t id, bool *created)
{
    struct bpf_map_info wanted, existing;
    int fd = bpf_map_fd_by_id(id);
    int old_fd;

    *created = false;
    if (fd < 0)
        return -1;
    if (!map_matches(fd, &map_specs[role], &wanted)) {
        close(fd);
        errno = EPROTO;
        return -1;
    }
    old_fd = bpf_obj_get_raw(map_specs[role].path);
    if (old_fd >= 0) {
        bool same = bpf_info_raw(old_fd, &existing) == 0 && existing.id == wanted.id;
        close(old_fd);
        close(fd);
        if (!same)
            errno = EEXIST;
        return same ? 0 : -1;
    }
    if (bpf_obj_pin_raw(fd, map_specs[role].path) != 0) {
        close(fd);
        return -1;
    }
    *created = true;
    close(fd);
    return 0;
}

int pin_maps_command(const struct options *opts)
{
    enum map_role role;
    bool created[MAP_ROLE_COUNT] = {false};
    struct stat directory;
    struct bpf_map_info timer_info;
    uint32_t object_btf_id = 0;
    int timer_fd;

    if (!scheduler_loaded())
        return EXIT_NO_SCHED;
    /* A BPF timer is cancelled when its map loses all userspace references.
     * Pinning it after a generic loader exits cannot resurrect that timer.
     * Require a loader (or equivalent) to have pinned this exact map before
     * struct_ops attach; orchestra_loader implements the required order. */
    timer_fd = bpf_obj_get_raw(map_specs[MAP_DEFER_TIMER].path);
    if (timer_fd < 0 ||
        !map_matches(timer_fd, &map_specs[MAP_DEFER_TIMER], &timer_info) ||
        timer_info.id != opts->map_ids[MAP_DEFER_TIMER]) {
        if (timer_fd >= 0)
            close(timer_fd);
        fprintf(stderr, "deferred timer map was not pinned before attach; use orchestra_loader\n");
        return EXIT_POLICY;
    }
    close(timer_fd);
    if (mkdir(BRIDGE_PIN_DIR, 0700) != 0 && errno != EEXIST)
        return EXIT_PERM;
    if (lstat(BRIDGE_PIN_DIR, &directory) != 0 ||
        !S_ISDIR(directory.st_mode) || directory.st_uid != geteuid() ||
        (directory.st_mode & (S_IWGRP | S_IWOTH)) != 0) {
        fprintf(stderr, "unsafe bridge pin directory ownership or mode\n");
        return EXIT_PERM;
    }
    for (role = MAP_CONTROL; role < MAP_ROLE_COUNT; role++) {
        struct bpf_map_info info;
        int fd;

        if (opts->map_ids[role] == 0) {
            fprintf(stderr, "every exact map ID is required; no global discovery is performed\n");
            return EXIT_ARGS;
        }
        fd = bpf_map_fd_by_id(opts->map_ids[role]);
        if (fd < 0 || !map_matches(fd, &map_specs[role], &info)) {
            if (fd >= 0) close(fd);
            return EXIT_SCHEMA;
        }
        close(fd);
        if (info.btf_id == 0 || (object_btf_id != 0 && info.btf_id != object_btf_id)) {
            fprintf(stderr, "map IDs do not share one BTF object identity\n");
            return EXIT_SCHEMA;
        }
        object_btf_id = info.btf_id;
    }
    for (role = MAP_CONTROL; role < MAP_ROLE_COUNT; role++) {
        if (pin_one(role, opts->map_ids[role], &created[role]) != 0) {
            int saved_errno = errno;
            fprintf(stderr, "cannot pin role %s ID %" PRIu32 ": %s\n",
                    map_specs[role].name, opts->map_ids[role],
                    strerror(saved_errno));
            for (enum map_role cleanup = MAP_CONTROL; cleanup < role; cleanup++) {
                if (created[cleanup] && unlink(map_specs[cleanup].path) != 0)
                    fprintf(stderr, "warning: cannot remove partial pin %s: %s\n",
                            map_specs[cleanup].path, strerror(errno));
            }
            return saved_errno == EPROTO ? EXIT_SCHEMA : EXIT_MAP_MISSING;
        }
    }
    return EXIT_OK;
}
