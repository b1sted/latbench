/* SPDX-License-Identifier: GPL-3.0 */
#ifndef PAL_PAL_IPC_H
#define PAL_PAL_IPC_H

/*
 * Inter-process communication and synchronization probes. This header is
 * strict ISO C99 and exposes only flat result structures; every OS-specific
 * primitive stays in src/platform/.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "types.h"

/* Uncontended synchronization primitives, measured in ns/op. */
typedef enum pal_ipc_sync_kind_t {
    LB_IPC_SYNC_MUTEX = 0,
    LB_IPC_SYNC_POSIX_SEM = 1,
    LB_IPC_SYNC_CAS = 2,
    LB_IPC_SYNC_UNFAIR_LOCK = 3,
    LB_IPC_SYNC_KIND_COUNT = 4
} pal_ipc_sync_kind_t;

/* Contended two-thread handoff primitives, measured in us/handoff. */
typedef enum pal_ipc_contended_kind_t {
    LB_IPC_CONTENDED_COND = 0,
    LB_IPC_CONTENDED_POSIX_SEM = 1,
    LB_IPC_CONTENDED_FUTEX = 2,
    LB_IPC_CONTENDED_DISPATCH = 3,
    LB_IPC_CONTENDED_KIND_COUNT = 4
} pal_ipc_contended_kind_t;

/* Message payload sizes exercised by pal_ipc_msg(). */
typedef enum pal_ipc_msg_size_t {
    LB_IPC_MSG_SIZE_1B = 0,
    LB_IPC_MSG_SIZE_4K = 1,
    LB_IPC_MSG_SIZE_64K = 2,
    LB_IPC_MSG_SIZE_COUNT = 3
} pal_ipc_msg_size_t;

/* Message transport channels exercised by pal_ipc_msg(). */
typedef enum pal_ipc_msg_channel_t {
    LB_IPC_MSG_CHANNEL_PIPE = 0,
    LB_IPC_MSG_CHANNEL_SOCKETPAIR = 1,
    LB_IPC_MSG_CHANNEL_SHM = 2,
    LB_IPC_MSG_CHANNEL_EVENTFD_SHM = 3,
    LB_IPC_MSG_CHANNEL_COUNT = 4
} pal_ipc_msg_channel_t;

/* One uncontended primitive result. ops counts lock/unlock pairs. */
typedef struct pal_ipc_sync_entry_t {
    uint64_t elapsed_ns;
    uint64_t ops;
    double ns_per_op;
    bool supported;
} pal_ipc_sync_entry_t;

typedef struct pal_ipc_sync_uncontended_result_t {
    pal_ipc_sync_entry_t entries[LB_IPC_SYNC_KIND_COUNT];
} pal_ipc_sync_uncontended_result_t;

/* One contended primitive result. handoffs counts one-way handoffs. */
typedef struct pal_ipc_contended_entry_t {
    uint64_t elapsed_ns;
    uint64_t handoffs;
    bool supported;
} pal_ipc_contended_entry_t;

typedef struct pal_ipc_sync_contended_result_t {
    pal_ipc_contended_entry_t entries[LB_IPC_CONTENDED_KIND_COUNT];
} pal_ipc_sync_contended_result_t;

/*
 * One message channel/size result. messages counts one-way messages, so a
 * complete ping-pong round contributes two messages and elapsed_ns/messages is
 * the requested RTT/2 latency.
 */
typedef struct pal_ipc_msg_entry_t {
    uint64_t bytes;
    uint64_t messages;
    uint64_t elapsed_ns;
    bool supported;
} pal_ipc_msg_entry_t;

typedef struct pal_ipc_msg_result_t {
    pal_ipc_msg_entry_t entries[LB_IPC_MSG_CHANNEL_COUNT][LB_IPC_MSG_SIZE_COUNT];
    bool shm_skipped;
} pal_ipc_msg_result_t;

/*
 * Measure a batch of lock/unlock (or wait/post, CAS) operations on one thread.
 * Each result entry reports ns_per_op and a supported flag. Primitives missing
 * on the host are reported with supported == false rather than failing the
 * whole probe.
 */
lb_status_t pal_ipc_sync_uncontended(uint32_t iterations, pal_ipc_sync_uncontended_result_t *out);

/*
 * Two-thread wakeup ping-pong over two independent channels per primitive so
 * a thread never consumes its own wakeup. handoffs counts one-way wakeups.
 */
lb_status_t pal_ipc_sync_contended(uint32_t round_trips, pal_ipc_sync_contended_result_t *out);

/*
 * Two-thread message ping-pong for 1 B, 4 KiB, and 64 KiB payloads over pipe,
 * AF_UNIX SOCK_STREAM socketpair, a shared-memory SPSC ring, and (on Linux)
 * eventfd plus shared memory. shm_skipped is true when fewer than two CPUs are
 * available.
 */
lb_status_t pal_ipc_msg(uint32_t round_trips, pal_ipc_msg_result_t *out);

#endif /* PAL_PAL_IPC_H */
