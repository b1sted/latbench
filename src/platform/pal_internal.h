/* SPDX-License-Identifier: GPL-3.0 */
#ifndef PAL_INTERNAL_H
#define PAL_INTERNAL_H

/*
 * Private backing layout shared by the platform allocators and the POSIX
 * accessors. This header is not part of the public include tree.
 */

#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>

#include "pal/pal.h"

struct pal_mem {
    void *base;
    size_t mapped_size;
    size_t size;
    bool thp_active;
};

struct pal_thread {
    pthread_t handle;
    pal_thread_fn_t fn;
    void *arg;
    int32_t pin_cpu;
    lb_status_t pin_status;
    bool qos_perf;
};

/*
 * Platform hooks used by the portable IPC implementation. Linux and macOS
 * provide the primitives they can support; every other POSIX target returns
 * LB_STATUS_UNSUPPORTED from the stubs in pal_posix.c.
 */
lb_status_t pal_platform_ipc_sem_uncontended(uint32_t iterations, uint64_t *elapsed_ns,
                                             uint64_t *ops);
lb_status_t pal_platform_ipc_sem_contended(uint32_t round_trips, uint64_t *elapsed_ns,
                                           uint64_t *handoffs);
lb_status_t pal_platform_ipc_unfair_uncontended(uint32_t iterations, uint64_t *elapsed_ns,
                                                uint64_t *ops);
lb_status_t pal_platform_ipc_futex_contended(uint32_t round_trips, uint64_t *elapsed_ns,
                                             uint64_t *handoffs);
lb_status_t pal_platform_ipc_dispatch_contended(uint32_t round_trips, uint64_t *elapsed_ns,
                                                uint64_t *handoffs);
lb_status_t pal_platform_ipc_eventfd_msg(uint32_t round_trips, size_t bytes, uint64_t *elapsed_ns,
                                         uint64_t *messages);

/*
 * Keep a copied payload observable so an optimizing compiler cannot discard a
 * shared-memory memcpy. Defined with PAL_NOINLINE in pal_posix.c.
 */
void pal_ipc_touch_buffer(const uint8_t *buf, size_t len);

#endif /* PAL_INTERNAL_H */
