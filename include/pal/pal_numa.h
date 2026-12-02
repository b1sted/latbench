/* SPDX-License-Identifier: GPL-3.0 */
#ifndef PAL_PAL_NUMA_H
#define PAL_PAL_NUMA_H

/*
 * Portable NUMA topology and memory-binding interface. This header is strict
 * ISO C99 and must never include OS-specific headers.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "pal/pal.h"
#include "types.h"

#define PAL_NUMA_MAX_NODES 16u
#define PAL_NUMA_MAX_CPUS_PER_NODE 64u

typedef struct pal_numa_node_t {
    int32_t node_id;
    int32_t rep_cpu;
    int32_t cpus[PAL_NUMA_MAX_CPUS_PER_NODE];
    size_t cpu_count;
} pal_numa_node_t;

typedef struct pal_numa_topo_t {
    pal_numa_node_t nodes[PAL_NUMA_MAX_NODES];
    size_t node_count;
    size_t active_nodes;
} pal_numa_topo_t;

/*
 * Discover online NUMA nodes and intersect their CPUs with pal_cpu_list().
 * Returns LB_STATUS_UNSUPPORTED on platforms without NUMA support.
 */
lb_status_t pal_numa_topology(pal_numa_topo_t *out);

/*
 * Allocate a page-aligned arena of at least size bytes and bind its virtual
 * range to node_id via MPOL_BIND before pages are touched. Returns
 * LB_STATUS_UNSUPPORTED when memory binding is denied (for example by seccomp
 * or QEMU) or NUMA is unavailable.
 */
lb_status_t pal_numa_alloc_on_node(size_t size, int32_t node_id, uint32_t flags, pal_mem_t **out);

/*
 * Set or reset the calling thread's default NUMA allocation policy
 * (MPOL_BIND / MPOL_DEFAULT). Returns LB_STATUS_UNSUPPORTED when unavailable
 * or denied.
 */
lb_status_t pal_numa_set_membind(int32_t node_id);
lb_status_t pal_numa_reset_membind(void);

/*
 * Query the NUMA node on which the calling thread is currently executing.
 */
lb_status_t pal_numa_current_node(int32_t *node_out);

#endif /* PAL_PAL_NUMA_H */
