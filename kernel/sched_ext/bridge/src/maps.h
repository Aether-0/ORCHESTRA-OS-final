/* SPDX-License-Identifier: GPL-2.0 */
#ifndef ORCHESTRA_BRIDGE_MAPS_H
#define ORCHESTRA_BRIDGE_MAPS_H

#include "types.h"

int bpf_lookup_raw(int fd, const void *key, void *value, uint64_t flags);
void map_set_close(struct map_set *maps);
bool open_runtime_maps(struct map_set *maps, bool all);
bool read_control(int fd, struct bridge_control *control);
int bpf_update_raw(int fd, const void *key, const void *value,
                   uint64_t flags);
bool open_v8_maps(struct map_set *maps);
bool write_control(int fd, const struct bridge_control *control);
bool scheduler_loaded(void);
bool scheduler_files_open(struct scheduler_files *files);
void scheduler_files_close(struct scheduler_files *files);
bool scheduler_current(const struct scheduler_files *files);
int acquire_writer_lock(void);
int acquire_stream_lock(void);
int bpf_delete_raw(int fd, const void *key);
int bpf_next_key_raw(int fd, const void *key, void *next_key);
bool open_v10_maps(struct map_set *maps);
int pin_maps_command(const struct options *opts);

#endif
