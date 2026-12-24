/* SPDX-License-Identifier: GPL-2.0 */
/* Load ORCHESTRA with every runtime map pinned before struct_ops attach. */
#define _GNU_SOURCE
#include <bpf/bpf.h>
#include <bpf/libbpf.h>
#include <errno.h>
#include <linux/bpf.h>
#include <limits.h>
#include <poll.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "orchestra_map_schema.h"

#ifndef ORCHESTRA_FAIR
#define ORCHESTRA_FAIR 0
#endif
#if ORCHESTRA_FAIR < 0 || ORCHESTRA_FAIR > 2
#error "Unknown ORCHESTRA service mode"
#endif

#define PIN_DIR BRIDGE_PIN_DIR
#define LINK_PATH PIN_DIR "/orchestra_sched"
#define SCHED_EXT_STATE_PATH "/sys/kernel/sched_ext/state"
#define SCHED_EXT_OPS_PATH "/sys/kernel/sched_ext/root/ops"
#define ORCHESTRA_OPS_NAME "orchestra_scx_v8"
#define ORCHESTRA_LEGACY_OPS_NAME "orchestra_scx_stage7"
#define ORCHESTRA_OPS_MAP_NAME "orchestra_sched"

static int ensure_pin_dir(void)
{
    struct stat state;

    if (mkdir(PIN_DIR, 0700) != 0 && errno != EEXIST)
        return -errno;
    if (lstat(PIN_DIR, &state) != 0)
        return -errno;
    if (!S_ISDIR(state.st_mode) || state.st_uid != geteuid() ||
        (state.st_mode & (S_IWGRP | S_IWOTH)) != 0)
        return -EPERM;
    return 0;
}

static bool read_sysfs_line(const char *path, char *buffer, size_t size)
{
    FILE *file;

    if (size == 0)
        return false;
    file = fopen(path, "re");
    if (!file)
        return false;
    if (!fgets(buffer, (int)size, file)) {
        fclose(file);
        return false;
    }
    if (fclose(file) != 0)
        return false;
    buffer[strcspn(buffer, "\r\n")] = '\0';
    return true;
}

static bool scheduler_owned(void)
{
    char state[32];
    char ops[64];

    if (!read_sysfs_line(SCHED_EXT_STATE_PATH, state, sizeof(state)) ||
        !read_sysfs_line(SCHED_EXT_OPS_PATH, ops, sizeof(ops)))
        return false;
    return strcmp(state, "enabled") == 0 &&
           (strcmp(ops, ORCHESTRA_OPS_NAME) == 0 ||
            strcmp(ops, ORCHESTRA_LEGACY_OPS_NAME) == 0);
}

static bool scheduler_disabled(void)
{
    char state[32];

    return read_sysfs_line(SCHED_EXT_STATE_PATH, state, sizeof(state)) &&
           strcmp(state, "disabled") == 0;
}

static bool path_has_dot_component(const char *path)
{
    const char *cursor = path;

    if (!cursor)
        return false;
    while (*cursor) {
        const char *start;
        size_t length;

        while (*cursor == '/')
            cursor++;
        if (!*cursor)
            break;
        start = cursor;
        while (*cursor && *cursor != '/')
            cursor++;
        length = (size_t)(cursor - start);
        if ((length == 1 && start[0] == '.') ||
            (length == 2 && start[0] == '.' && start[1] == '.'))
            return true;
    }
    return false;
}

static bool root_safe_directory_chain(const char *path)
{
    struct stat directory;
    char current[PATH_MAX];

    if (!path || path[0] != '/' || strlen(path) >= sizeof(current) ||
        path_has_dot_component(path))
        return false;
    if (snprintf(current, sizeof(current), "%s", path) < 0)
        return false;
    for (;;) {
        if (lstat(current, &directory) != 0 || !S_ISDIR(directory.st_mode) ||
            directory.st_uid != 0)
            return false;
        if ((directory.st_mode & (S_IWGRP | S_IWOTH)) != 0 &&
            (directory.st_mode & S_ISVTX) == 0)
            return false;
        if (strcmp(current, "/") == 0)
            return true;
        {
            char *slash = strrchr(current, '/');

            if (!slash)
                return false;
            if (slash == current)
                slash[1] = '\0';
            else
                *slash = '\0';
        }
    }
}

static bool safe_root_artifact(const char *path)
{
    struct stat file;
    char parent_path[PATH_MAX];

    if (!path || lstat(path, &file) != 0 || !S_ISREG(file.st_mode) ||
        file.st_uid != 0 || (file.st_mode & (S_IWGRP | S_IWOTH)) != 0)
        return false;
    {
        int written = snprintf(parent_path, sizeof(parent_path), "%s", path);

        if (written < 0 || (size_t)written >= sizeof(parent_path))
            return false;
    }
    {
        char *slash = strrchr(parent_path, '/');

        if (!slash)
            return false;
        if (slash == parent_path)
            slash[1] = '\0';
        else
            *slash = '\0';
    }
    return root_safe_directory_chain(parent_path);
}

static bool pin_path_absent(const char *path)
{
    struct stat state;

    if (lstat(path, &state) == 0)
        return false;
    return errno == ENOENT;
}

static int detach_link_fd(int link_fd)
{
    return bpf_link_detach(link_fd);
}

static bool pinned_map_matches(const struct map_spec *spec)
{
    struct bpf_map_info info;
    __u32 info_len = sizeof(info);
    int fd;
    bool matches;

    {
        struct stat state;

        if (lstat(spec->path, &state) != 0 || S_ISLNK(state.st_mode))
            return false;
    }
    fd = bpf_obj_get(spec->path);
    if (fd < 0)
        return false;
    memset(&info, 0, sizeof(info));
    matches = bpf_map_get_info_by_fd(fd, &info, &info_len) == 0 &&
              orchestra_map_info_matches(&info, spec);
    close(fd);
    return matches;
}

static bool pinned_link_matches(void)
{
    struct bpf_link_info link_info;
    struct bpf_map_info map_info;
    __u32 link_info_len = sizeof(link_info);
    __u32 map_info_len = sizeof(map_info);
    int link_fd;
    int map_fd;
    bool matches = false;

    {
        struct stat state;

        if (lstat(LINK_PATH, &state) != 0 || S_ISLNK(state.st_mode))
            return false;
    }
    link_fd = bpf_obj_get(LINK_PATH);
    if (link_fd < 0)
        return false;
    memset(&link_info, 0, sizeof(link_info));
    if (bpf_link_get_info_by_fd(link_fd, &link_info, &link_info_len) != 0 ||
        link_info.type != BPF_LINK_TYPE_STRUCT_OPS ||
        link_info.struct_ops.map_id == 0) {
        close(link_fd);
        return false;
    }
    map_fd = bpf_map_get_fd_by_id(link_info.struct_ops.map_id);
    if (map_fd >= 0) {
        memset(&map_info, 0, sizeof(map_info));
        matches = bpf_map_get_info_by_fd(map_fd, &map_info, &map_info_len) == 0 &&
                  strncmp((const char *)map_info.name, ORCHESTRA_OPS_MAP_NAME,
                          BPF_OBJ_NAME_LEN) == 0;
        close(map_fd);
    }
    close(link_fd);
    return matches;
}

static bool validate_existing_pins(void)
{
    struct stat directory;

    if (lstat(PIN_DIR, &directory) != 0 || !S_ISDIR(directory.st_mode) ||
        directory.st_uid != geteuid() ||
        (directory.st_mode & (S_IWGRP | S_IWOTH)) != 0 ||
        !pinned_link_matches())
        return false;
    for (size_t i = 0; i < sizeof(map_specs) / sizeof(map_specs[0]); i++) {
        if (!pinned_map_matches(&map_specs[i]))
            return false;
    }
    return true;
}

static bool map_schema_matches(const struct bpf_map *map,
                               const struct map_spec *spec)
{
    return strcmp(bpf_map__name(map), spec->name) == 0 &&
           bpf_map__type(map) == spec->type &&
           bpf_map__key_size(map) == spec->key_size &&
           bpf_map__value_size(map) == spec->value_size &&
           bpf_map__max_entries(map) == spec->max_entries;
}

static int cleanup_pins(void)
{
    int err = 0;

    if (unlink(LINK_PATH) != 0 && errno != ENOENT)
        err = -errno;
    for (size_t i = 0; i < sizeof(map_specs) / sizeof(map_specs[0]); i++) {
        if (unlink(map_specs[i].path) != 0 && errno != ENOENT && err == 0)
            err = -errno;
    }
    if (rmdir(PIN_DIR) != 0 && errno != ENOENT && err == 0)
        err = -errno;
    return err;
}

static void unlink_created(size_t count)
{
    while (count > 0) {
        count--;
        if (unlink(map_specs[count].path) != 0 && errno != ENOENT)
            fprintf(stderr, "warning: cannot remove %s: %s\n",
                    map_specs[count].path, strerror(errno));
    }
}

/* A fair object cannot be loaded by the ordinary loader or by the other
 * experimental variant. Check before bpf_object__load or any map pin. */
static bool service_matches(const struct bpf_object *obj)
{
    bool base = bpf_object__find_map_by_name(obj, "orch_fair_base") != NULL;
    bool adapt = bpf_object__find_map_by_name(obj, "orch_fair_adapt") != NULL;
    bool task = bpf_object__find_map_by_name(obj, "orch_fair_task") != NULL;
    bool stats = bpf_object__find_map_by_name(obj, "orch_fair_cpu") != NULL;
    return base == (ORCHESTRA_FAIR == 1) && adapt == (ORCHESTRA_FAIR == 2) &&
           task == (ORCHESTRA_FAIR != 0) && stats == (ORCHESTRA_FAIR != 0);
}

/* A live trial keeps the only link reference in this process. The
 * controlling shell owns the write end. Close, unexpected data and a
 * hard time limit all end the trial. Never pin a trial link. */
static int await_trial_end(void)
{
    struct pollfd control = { .fd = STDIN_FILENO, .events = POLLIN };
    if (!scheduler_owned())
        return -EPROTO;
    if (puts("TRIAL READY") == EOF || fflush(stdout) != 0)
        return -EIO;
    int rc = poll(&control, 1, 45000);
    if (rc < 0)
        return -errno;
    if (!rc)
        return -ETIMEDOUT;
    return control.revents == POLLHUP ? 0 : -ECANCELED;
}

static int finish_trial(struct bpf_link *link, const struct stat *pins,
                        size_t count, int outcome)
{
    int err = bpf_link__destroy(link);
    for (unsigned int i = 0; i < 200 && !scheduler_disabled(); ++i)
        usleep(10000);
    if (!scheduler_disabled() || !pin_path_absent(LINK_PATH))
        return -EBUSY;
    /* Only remove the exact pins created before this attachment. */
    for (size_t i = 0; i < count; ++i) {
        struct stat st;
        if (lstat(map_specs[i].path, &st) ||
            !S_ISREG(st.st_mode) || st.st_dev != pins[i].st_dev ||
            st.st_ino != pins[i].st_ino)
            return -ESTALE;
    }
    unlink_created(count);
    if (rmdir(PIN_DIR))
        return -errno;
    if (err)
        return err;
    puts("TRIAL DETACHED");
    return outcome;
}

static int load_scheduler(const char *object_path, bool trial)
{
    struct bpf_object *object = NULL;
    struct bpf_link *link = NULL;
    struct bpf_map *ops_map = NULL;
    struct bpf_map *map;
    size_t pinned = 0;
    bool link_pinned = false;
    struct stat pins[sizeof(map_specs) / sizeof(map_specs[0])];
    int err;

    if (trial) {
        struct stat control;
        if (fstat(STDIN_FILENO, &control) || !S_ISFIFO(control.st_mode) ||
            !scheduler_disabled())
            return -EINVAL;
    }

    if (geteuid() != 0)
        return -EPERM;
    if (!safe_root_artifact(object_path))
        return -EPERM;
    err = ensure_pin_dir();
    if (err)
        return err;
    if (!pin_path_absent(LINK_PATH))
        return -EEXIST;

    object = bpf_object__open_file(object_path, NULL);
    err = (int)libbpf_get_error(object);
    if (err) {
        object = NULL;
        goto out;
    }
    if (!service_matches(object)) {
        fprintf(stderr, "incompatible scheduler service mode (loader=%d)\n",
                ORCHESTRA_FAIR);
        err = -EPROTO;
        goto out;
    }
#if ORCHESTRA_FAIR
    fprintf(stderr, "experimental service mode %d, full switch, no cgroup CPU controls\n",
            ORCHESTRA_FAIR);
#endif
    for (size_t i = 0; i < sizeof(map_specs) / sizeof(map_specs[0]); i++) {
        map = bpf_object__find_map_by_name(object, map_specs[i].name);
        if (!map || !map_schema_matches(map, &map_specs[i])) {
            fprintf(stderr, "missing or incompatible map %s\n", map_specs[i].name);
            err = -EPROTO;
            goto out;
        }
        if (!pin_path_absent(map_specs[i].path)) {
            err = -EEXIST;
            goto out;
        }
    }
    bpf_object__for_each_map(map, object) {
        if (bpf_map__type(map) == BPF_MAP_TYPE_STRUCT_OPS) {
            if (ops_map) {
                err = -EPROTO;
                goto out;
            }
            ops_map = map;
        }
    }
    if (!ops_map) {
        err = -EPROTO;
        goto out;
    }
    err = bpf_object__load(object);
    if (err)
        goto out;

    /* The timer map must have a userspace pin before attach invokes init(). */
    for (size_t i = 0; i < sizeof(map_specs) / sizeof(map_specs[0]); i++) {
        map = bpf_object__find_map_by_name(object, map_specs[i].name);
        err = bpf_map__pin(map, map_specs[i].path);
        if (err)
            goto out;
        pinned++;
        if (trial && lstat(map_specs[i].path, &pins[i])) {
            err = -errno;
            goto out;
        }
    }
    if (trial) {
        struct pollfd control = { .fd = STDIN_FILENO, .events = POLLIN };
        if (poll(&control, 1, 0) != 0 || !scheduler_disabled()) {
            err = -ECANCELED;
            goto out;
        }
    }

    link = bpf_map__attach_struct_ops(ops_map);
    err = (int)libbpf_get_error(link);
    if (err) {
        link = NULL;
        goto out;
    }
    if (trial) {
        int outcome = await_trial_end();
        err = finish_trial(link, pins, pinned, outcome);
        bpf_object__close(object);
        return err;
    }
    err = bpf_link__pin(link, LINK_PATH);
    if (err)
        goto out;
    link_pinned = true;
    if (!scheduler_owned()) {
        err = -EPROTO;
        goto out;
    }
    printf("loaded %s; maps pinned before attach; link=%s\n",
           object_path, LINK_PATH);
out:
    if (err) {
        if (link_pinned && unlink(LINK_PATH) != 0 && errno != ENOENT)
            fprintf(stderr, "warning: cannot remove %s: %s\n",
                    LINK_PATH, strerror(errno));
        if (link)
            bpf_link__destroy(link);
        unlink_created(pinned);
        if (rmdir(PIN_DIR) != 0 && errno != ENOTEMPTY && errno != ENOENT)
            fprintf(stderr, "warning: cannot remove %s: %s\n",
                    PIN_DIR, strerror(errno));
    } else if (link) {
        bpf_link__destroy(link);
    }
    bpf_object__close(object);
    return err;
}

static int unload_scheduler(void)
{
    bool disabled = false;
    int link_fd = -1;
    int detach_fd = -1;
    int err = 0;

    if (geteuid() != 0)
        return -EPERM;
    /* A prior detach can return before the kernel finishes the transition.
     * On a later invocation, clean up only a complete, schema-validated
     * ORCHESTRA pin set after the kernel explicitly reports disabled.  Never
     * use this recovery path while another sched_ext owner is active. */
    if (scheduler_disabled()) {
        if (!validate_existing_pins())
            return -EPERM;
        return cleanup_pins();
    }
    if (!scheduler_owned() || !validate_existing_pins())
        return -EPERM;
    link_fd = bpf_obj_get(LINK_PATH);
    if (link_fd < 0)
        return -errno;
    {
        struct bpf_link_info link_info;
        __u32 link_info_len = sizeof(link_info);

        memset(&link_info, 0, sizeof(link_info));
        if (bpf_link_get_info_by_fd(link_fd, &link_info,
                                     &link_info_len) != 0) {
            err = -errno;
            close(link_fd);
            return err;
        }
        detach_fd = bpf_link_get_fd_by_id(link_info.id);
        if (detach_fd < 0) {
            err = -errno;
            close(link_fd);
            return err;
        }
    }
    /* Keep both the pinned link and an open reference until the kernel has
     * actually reported sched_ext disabled.  Removing the pin first leaves
     * an unrecoverable active scheduler if the disable transition times out. */
    if (detach_link_fd(detach_fd) != 0) {
        err = -errno;
        close(detach_fd);
        close(link_fd);
        return err;
    }
    for (unsigned int attempt = 0; attempt < 100; attempt++) {
        FILE *state = fopen("/sys/kernel/sched_ext/state", "re");
        char text[32] = {0};

        if (state && fgets(text, sizeof(text), state) &&
            strncmp(text, "disabled", 8) == 0) {
            fclose(state);
            disabled = true;
            break;
        }
        if (state)
            fclose(state);
        usleep(10000);
    }
    if (!disabled) {
        close(detach_fd);
        close(link_fd);
        return -EBUSY;
    }
    close(detach_fd);
    close(link_fd);
    if (!scheduler_disabled())
        return -EPROTO;
    err = cleanup_pins();
    return err;
}

int main(int argc, char **argv)
{
    int err;

    if (argc == 2 && strcmp(argv[1], "--capabilities") == 0) {
        /* Build contract only. Never imply a running kernel or active ops. */
        static const char *const modes[] = { "baseline", "fair", "adaptive" };
        printf("{\"service_mode\":\"%s\",\"full_switch\":true,"
               "\"task_weights\":%s,\"adaptive_actions\":%s,"
               "\"cgroup_weight\":false,\"cgroup_max\":false,"
               "\"cgroup_min\":false,\"live_probe\":false}\n",
               modes[ORCHESTRA_FAIR], ORCHESTRA_FAIR ? "true" : "false",
               ORCHESTRA_FAIR == 1 ? "false" : "true");
        return 0;
    }
    if (argc == 4 && strcmp(argv[1], "--load") == 0 &&
        strcmp(argv[3], "--require-cgroup-cpu") == 0) {
        /* Fail before the pin directory is created or any object is opened. */
        fprintf(stderr, "required cgroup CPU controls are unsupported\n");
        return 1;
    }
    if (argc == 3 && strcmp(argv[1], "--load") == 0)
        err = load_scheduler(argv[2], false);
    else if (argc == 3 && strcmp(argv[1], "--trial") == 0)
        err = load_scheduler(argv[2], true);
    else if (argc == 2 && strcmp(argv[1], "--unload") == 0)
        err = unload_scheduler();
    else {
        fprintf(stderr, "usage: %s --load BPF_OBJECT [--require-cgroup-cpu] | --trial BPF_OBJECT <FIFO | --unload | --capabilities\n", argv[0]);
        return 2;
    }
    if (err) {
        fprintf(stderr, "%s failed: %s\n", argv[1], strerror(-err));
        return 1;
    }
    return 0;
}
