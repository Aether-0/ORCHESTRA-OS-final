/* SPDX-License-Identifier: GPL-2.0 */
#ifndef ORCHESTRA_BRIDGE_PUBLICATION_H
#define ORCHESTRA_BRIDGE_PUBLICATION_H

#include "types.h"

int publish_directive(const struct options *opts,
                      uint64_t *published_generation);
int publish_signal(const struct options *opts);
int clear_directives(const struct options *opts);

#endif
