/* SPDX-License-Identifier: GPL-2.0 */
#ifndef ORCHESTRA_MAP_SCHEMA_H
#define ORCHESTRA_MAP_SCHEMA_H

#include <linux/bpf.h>
#include <stdbool.h>
#include <string.h>

#include "orchestra_bridge_abi_v2.h"

#define BRIDGE_PIN_DIR "/sys/fs/bpf/orchestra"

enum map_role {
#define ORCHESTRA_MAP(role, ...) role,
#include "orchestra_maps.def"
#undef ORCHESTRA_MAP
    MAP_ROLE_COUNT
};

struct map_spec {
    const char *name;
    const char *path;
    const char *id_option;
    enum bpf_map_type type;
    uint32_t key_size;
    uint32_t value_size;
    uint32_t max_entries;
};

static const struct map_spec map_specs[MAP_ROLE_COUNT] = {
#define ORCHESTRA_MAP(role, symbol, abi, option, kind, key, value, capacity) \
    [role] = { abi, BRIDGE_PIN_DIR "/" abi, option, kind, \
               sizeof(key), sizeof(value), capacity },
#include "orchestra_maps.def"
#undef ORCHESTRA_MAP
};

/* Both consumers check the same kernel metadata before touching pinned maps.
 * They retain separate fd acquisition, link ownership and cleanup rules. */
static inline bool orchestra_map_info_matches(const struct bpf_map_info *info,
                                               const struct map_spec *spec)
{
    return info && spec &&
           strncmp((const char *)info->name, spec->name, BPF_OBJ_NAME_LEN) == 0 &&
           info->type == (uint32_t)spec->type &&
           info->key_size == spec->key_size &&
           info->value_size == spec->value_size &&
           info->max_entries == spec->max_entries;
}

#endif
