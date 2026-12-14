/* SPDX-License-Identifier: GPL-3.0 */

/*
 * _DEFAULT_SOURCE keeps MAP_ANONYMOUS visible on glibc/uClibc/Bionic, and
 * _DARWIN_C_SOURCE keeps MAP_ANON visible on macOS when _POSIX_C_SOURCE is
 * set. Both stay scoped to this platform translation unit only.
 */
/* NOLINTBEGIN(bugprone-reserved-identifier, readability-identifier-naming) */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE 1
#endif
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE 1
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE 1
#endif
#define _POSIX_C_SOURCE 200809L
/* NOLINTEND(bugprone-reserved-identifier, readability-identifier-naming) */

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <fcntl.h>
#include <pthread.h>
#include <semaphore.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#if defined(__APPLE__)
#include <Availability.h>
#include <sys/mount.h>
#else
#include <sys/statfs.h>
#endif

#include "pal/compiler.h"
#include "pal/pal.h"
#include "pal/pal_ipc.h"
#include "pal/pal_io.h"
#include "pal/pal_numa.h"
#include "pal/pal_os.h"
#include "pal_internal.h"

bool pal_is_tty(bool use_stderr)
{
    const int fd = use_stderr ? STDERR_FILENO : STDOUT_FILENO;

    return isatty(fd) != 0;
}

size_t pal_page_size(void)
{
    const long page = sysconf(_SC_PAGESIZE);

    if (page <= 0) {
        return 4096u;
    }
    return (size_t)page;
}

void pal_sleep_ms(uint32_t milliseconds)
{
    struct timespec request = {0, 0};

    if (milliseconds == 0u) {
        return;
    }

    request.tv_sec = (time_t)(milliseconds / 1000u);
    request.tv_nsec = (long)((milliseconds % 1000u) * 1000000u);

    /* Restart after a signal so a requested pause is not cut short. */
    while (nanosleep(&request, &request) != 0) {
        if (errno != EINTR) {
            break;
        }
    }
}

const char *pal_arch_name(void)
{
#if defined(__x86_64__)
    return "x86_64";
#elif defined(__i386__)
    return "i386";
#elif defined(__aarch64__)
#if defined(__APPLE__)
    return "arm64";
#else
    return "aarch64";
#endif
#elif defined(__riscv) && (__riscv_xlen == 64)
    return "riscv64";
#elif defined(__arm__)
#if defined(__ARM_PCS_VFP)
    return "armhf";
#else
    return "armv7";
#endif
#else
    return "unknown";
#endif
}

#if !defined(__linux__) && !defined(__APPLE__)
bool pal_is_virtualized(void)
{
    return false;
}

uint64_t pal_l1i_cache_bytes_hint(int32_t cpu_id)
{
    (void)cpu_id;
    return 0u;
}
#endif

uint64_t pal_safe_max_mem_bytes(uint64_t user_limit_mb)
{
    const uint64_t mib = UINT64_C(1024) * UINT64_C(1024);
    const uint64_t total = pal_total_ram_bytes();
    const uint64_t cap = total / 4u;
    uint64_t requested = 0u;

    if (user_limit_mb == 0u) {
        return cap;
    }
    if (user_limit_mb > (UINT64_MAX / mib)) {
        return cap;
    }

    requested = user_limit_mb * mib;
    if (cap == 0u) {
        return requested;
    }
    return (requested < cap) ? requested : cap;
}

void *pal_mem_data(const pal_mem_t *mem)
{
    if (mem == NULL) {
        return NULL;
    }
    return mem->base;
}

size_t pal_mem_size(const pal_mem_t *mem)
{
    if (mem == NULL) {
        return 0u;
    }
    return mem->size;
}

bool pal_mem_is_thp(const pal_mem_t *mem)
{
    return (mem != NULL) && mem->thp_active;
}

void pal_mem_free(pal_mem_t *mem)
{
    if (mem == NULL) {
        return;
    }

    if (mem->mapped_size > 0u) {
        if (munmap(mem->base, mem->mapped_size) != 0) {
            /* Nothing safe to do while tearing down; the OS owns the mapping. */
        }
    } else {
        free(mem->base);
    }
    free(mem);
}

/*
 * Apply the requested pin and QoS from inside the new thread. Both calls are
 * best-effort: a cpuset denial must not prevent the thread from running, and
 * macOS silently ignores the pin because it has no hard-affinity API. No
 * pthread_cancel() is used anywhere: Bionic does not provide it.
 */
static void *pal_thread_trampoline(void *opaque)
{
    pal_thread_t *thread = opaque;

    if (thread == NULL) {
        return NULL;
    }

    if (thread->pin_cpu >= 0) {
        thread->pin_status = pal_pin_cpu(thread->pin_cpu);
    }
    if (thread->qos_perf) {
        (void)pal_set_qos(true);
    }
    if (thread->fn != NULL) {
        thread->fn(thread->arg);
    }
    return NULL;
}

pal_thread_t *pal_thread_spawn(pal_thread_fn_t fn, void *arg, int32_t pin_cpu, bool qos_perf)
{
    pal_thread_t *thread = NULL;
    int rc = 0;

    if (fn == NULL) {
        return NULL;
    }

    thread = calloc(1u, sizeof(*thread));
    if (thread == NULL) {
        return NULL;
    }

    thread->fn = fn;
    thread->arg = arg;
    thread->pin_cpu = pin_cpu;
    thread->pin_status = (pin_cpu >= 0) ? LB_STATUS_ERROR : LB_STATUS_OK;
    thread->qos_perf = qos_perf;

    rc = pthread_create(&thread->handle, NULL, pal_thread_trampoline, thread);
    if (rc != 0) {
        free(thread);
        return NULL;
    }
    return thread;
}

lb_status_t pal_thread_join_ex(pal_thread_t *t, lb_status_t *pin_status)
{
    int rc = 0;

    if (t == NULL) {
        return LB_STATUS_INVALID_ARG;
    }

    rc = pthread_join(t->handle, NULL);
    if (rc != 0) {
        return LB_STATUS_ERROR;
    }

    if (pin_status != NULL) {
        *pin_status = t->pin_status;
    }
    free(t);
    return LB_STATUS_OK;
}

lb_status_t pal_thread_join(pal_thread_t *t)
{
    return pal_thread_join_ex(t, NULL);
}

/* --------------------------------------------------------------- IPC probes */

#define PAL_IPC_WARMUP_OPS 1000u
#define PAL_IPC_SHM_RING_BYTES (128u * 1024u)
#define PAL_IPC_SHM_PAD_BYTES 128u
#define PAL_IPC_MSG_ALIGN 4096u

#define PAL_IO_FILE_MAX_BYTES (16u * 1024u * 1024u)
#define PAL_IO_FILE_MIN_BYTES (256u * 1024u)
#define PAL_IO_FILL_CHUNK_BYTES 65536u
#define PAL_IO_FSYNC_HARD_LIMIT_NS UINT64_C(1500000000)

#if defined(__APPLE__)
#define PAL_IPC_MAP_ANON MAP_ANON
#else
#define PAL_IPC_MAP_ANON MAP_ANONYMOUS
#endif

#ifndef TMPFS_MAGIC
#define TMPFS_MAGIC 0x01021994
#endif
#ifndef RAMFS_MAGIC
#define RAMFS_MAGIC 0x858458f6
#endif
#ifndef EXT4_SUPER_MAGIC
#define EXT4_SUPER_MAGIC 0xef53
#endif
#ifndef BTRFS_SUPER_MAGIC
#define BTRFS_SUPER_MAGIC 0x9123683e
#endif
#ifndef XFS_SUPER_MAGIC
#define XFS_SUPER_MAGIC 0x58465342
#endif
#ifndef F2FS_SUPER_MAGIC
#define F2FS_SUPER_MAGIC 0xf2f52010
#endif
#ifndef OVERLAYFS_MAGIC
#define OVERLAYFS_MAGIC 0x794c7630
#endif

static volatile uint64_t g_pal_ipc_sink = 0u;

PAL_NOINLINE void pal_ipc_touch_buffer(const uint8_t *buf, size_t len)
{
    uint64_t sum = 0u;
    size_t i = 0u;

    for (i = 0u; i < len; i += 64u) {
        sum += (uint64_t)buf[i];
    }
    g_pal_ipc_sink += sum;
}

static lb_status_t pal_ipc_measure_mutex(uint32_t iterations, pal_ipc_sync_entry_t *entry)
{
    pthread_mutex_t mutex;
    uint64_t start = 0u;
    uint64_t end = 0u;
    uint32_t i = 0u;

    if (pthread_mutex_init(&mutex, NULL) != 0) {
        return LB_STATUS_ERROR;
    }
    for (i = 0u; i < PAL_IPC_WARMUP_OPS; i++) {
        if (pthread_mutex_lock(&mutex) != 0 || pthread_mutex_unlock(&mutex) != 0) {
            (void)pthread_mutex_destroy(&mutex);
            return LB_STATUS_ERROR;
        }
    }

    start = pal_now_ns();
    for (i = 0u; i < iterations; i++) {
        if (pthread_mutex_lock(&mutex) != 0) {
            break;
        }
        PAL_BARRIER();
        if (pthread_mutex_unlock(&mutex) != 0) {
            break;
        }
        PAL_BARRIER();
    }
    end = pal_now_ns();
    (void)pthread_mutex_destroy(&mutex);

    if (i == 0u) {
        return LB_STATUS_ERROR;
    }
    entry->elapsed_ns = (end >= start) ? (end - start) : 0u;
    entry->ops = (uint64_t)i;
    entry->ns_per_op = (double)entry->elapsed_ns / (double)entry->ops;
    entry->supported = true;
    return LB_STATUS_OK;
}

static lb_status_t pal_ipc_measure_cas(uint32_t iterations, pal_ipc_sync_entry_t *entry)
{
    uint32_t word = 0u;
    uint32_t expected = 0u;
    uint64_t start = 0u;
    uint64_t end = 0u;
    uint32_t i = 0u;

    for (i = 0u; i < PAL_IPC_WARMUP_OPS; i++) {
        if (pal_atomic_cas_u32(&word, expected, expected ^ 1u)) {
            expected ^= 1u;
        }
        PAL_BARRIER();
    }

    start = pal_now_ns();
    for (i = 0u; i < iterations; i++) {
        if (!pal_atomic_cas_u32(&word, expected, expected ^ 1u)) {
            break;
        }
        expected ^= 1u;
        PAL_BARRIER();
    }
    end = pal_now_ns();
    PAL_KEEP_INT(word);

    if (i == 0u) {
        return LB_STATUS_ERROR;
    }
    entry->elapsed_ns = (end >= start) ? (end - start) : 0u;
    entry->ops = (uint64_t)i;
    entry->ns_per_op = (double)entry->elapsed_ns / (double)entry->ops;
    entry->supported = true;
    return LB_STATUS_OK;
}

#if !defined(__APPLE__)
static bool pal_ipc_sem_wait_intr(sem_t *sem)
{
    int rc = 0;

    do {
        rc = sem_wait(sem);
    } while (rc != 0 && errno == EINTR);
    return rc == 0;
}

lb_status_t pal_platform_ipc_sem_uncontended(uint32_t iterations, uint64_t *elapsed_ns,
                                             uint64_t *ops)
{
    sem_t sem;
    uint64_t start = 0u;
    uint64_t end = 0u;
    uint32_t i = 0u;

    if (sem_init(&sem, 0, 1u) != 0) {
        return LB_STATUS_ERROR;
    }
    for (i = 0u; i < PAL_IPC_WARMUP_OPS; i++) {
        if (!pal_ipc_sem_wait_intr(&sem)) {
            (void)sem_destroy(&sem);
            return LB_STATUS_ERROR;
        }
        (void)sem_post(&sem);
    }

    start = pal_now_ns();
    for (i = 0u; i < iterations; i++) {
        if (!pal_ipc_sem_wait_intr(&sem)) {
            break;
        }
        (void)sem_post(&sem);
        PAL_BARRIER();
    }
    end = pal_now_ns();
    (void)sem_destroy(&sem);

    if (i == 0u) {
        return LB_STATUS_ERROR;
    }
    *elapsed_ns = (end >= start) ? (end - start) : 0u;
    *ops = (uint64_t)i;
    return LB_STATUS_OK;
}

typedef struct pal_ipc_sem_ctx_t {
    sem_t ab;
    sem_t ba;
    uint32_t rounds;
    uint32_t ready;
    uint32_t stop;
} pal_ipc_sem_ctx_t;

static void pal_ipc_sem_worker(void *arg)
{
    pal_ipc_sem_ctx_t *ctx = arg;
    uint32_t i = 0u;

    if (ctx == NULL) {
        return;
    }
    pal_atomic_store_u32_release(&ctx->ready, 1u);
    for (i = 0u; i < ctx->rounds; i++) {
        if (!pal_ipc_sem_wait_intr(&ctx->ab)) {
            pal_atomic_store_u32_release(&ctx->stop, 1u);
            (void)sem_post(&ctx->ba);
            break;
        }
        if (pal_atomic_load_u32_acquire(&ctx->stop) != 0u) {
            break;
        }
        if (sem_post(&ctx->ba) != 0) {
            pal_atomic_store_u32_release(&ctx->stop, 1u);
            break;
        }
    }
}

lb_status_t pal_platform_ipc_sem_contended(uint32_t round_trips, uint64_t *elapsed_ns,
                                           uint64_t *handoffs)
{
    pal_ipc_sem_ctx_t ctx = {0};
    pal_thread_t *thread = NULL;
    uint64_t start = 0u;
    uint64_t end = 0u;
    uint32_t completed = 0u;
    uint32_t i = 0u;
    bool ready_ab = false;
    bool ready_ba = false;
    lb_status_t status = LB_STATUS_ERROR;

    if (sem_init(&ctx.ab, 0, 0u) != 0) {
        goto cleanup;
    }
    ready_ab = true;
    if (sem_init(&ctx.ba, 0, 0u) != 0) {
        goto cleanup;
    }
    ready_ba = true;
    ctx.rounds = round_trips;

    thread = pal_thread_spawn(pal_ipc_sem_worker, &ctx, -1, false);
    if (thread == NULL) {
        goto cleanup;
    }
    while (pal_atomic_load_u32_acquire(&ctx.ready) == 0u) {
        /* Wait for the worker to enter its wait/post loop. */
    }

    start = pal_now_ns();
    for (i = 0u; i < round_trips; i++) {
        if (sem_post(&ctx.ab) != 0) {
            break;
        }
        if (!pal_ipc_sem_wait_intr(&ctx.ba)) {
            break;
        }
        if (pal_atomic_load_u32_acquire(&ctx.stop) != 0u) {
            break;
        }
        completed++;
    }
    end = pal_now_ns();

    pal_atomic_store_u32_release(&ctx.stop, 1u);
    (void)sem_post(&ctx.ab);
    (void)sem_post(&ctx.ba);

    if (pal_thread_join(thread) == LB_STATUS_OK) {
        thread = NULL;
    } else {
        goto cleanup;
    }
    if (completed == 0u) {
        goto cleanup;
    }

    *elapsed_ns = (end >= start) ? (end - start) : 0u;
    *handoffs = (uint64_t)completed * 2u;
    status = LB_STATUS_OK;

cleanup:
    if (thread != NULL) {
        pal_atomic_store_u32_release(&ctx.stop, 1u);
        (void)sem_post(&ctx.ab);
        (void)sem_post(&ctx.ba);
        (void)pal_thread_join(thread);
    }
    if (ready_ba) {
        (void)sem_destroy(&ctx.ba);
    }
    if (ready_ab) {
        (void)sem_destroy(&ctx.ab);
    }
    return status;
}
#endif /* !__APPLE__ */

typedef struct pal_ipc_cond_ctx_t {
    pthread_mutex_t mutex[2];
    pthread_cond_t cond[2];
    uint32_t seq[2];
    uint32_t ready;
    uint32_t stop;
} pal_ipc_cond_ctx_t;

static void pal_ipc_cond_worker(void *arg)
{
    pal_ipc_cond_ctx_t *ctx = arg;
    uint32_t seen_ab = 0u;

    if (ctx == NULL) {
        return;
    }
    pal_atomic_store_u32_release(&ctx->ready, 1u);
    for (;;) {
        if (pthread_mutex_lock(&ctx->mutex[0]) != 0) {
            break;
        }
        while (ctx->seq[0] == seen_ab && pal_atomic_load_u32_acquire(&ctx->stop) == 0u) {
            if (pthread_cond_wait(&ctx->cond[0], &ctx->mutex[0]) != 0) {
                pal_atomic_store_u32_release(&ctx->stop, 1u);
                break;
            }
        }
        if (pal_atomic_load_u32_acquire(&ctx->stop) != 0u) {
            (void)pthread_mutex_unlock(&ctx->mutex[0]);
            break;
        }
        seen_ab = ctx->seq[0];
        (void)pthread_mutex_unlock(&ctx->mutex[0]);

        if (pthread_mutex_lock(&ctx->mutex[1]) != 0) {
            pal_atomic_store_u32_release(&ctx->stop, 1u);
            break;
        }
        ctx->seq[1]++;
        (void)pthread_cond_signal(&ctx->cond[1]);
        (void)pthread_mutex_unlock(&ctx->mutex[1]);
    }

    /*
     * If the worker stopped because of an error, wake a main thread that may be
     * parked on the response condition variable.
     */
    if (pal_atomic_load_u32_acquire(&ctx->stop) != 0u) {
        if (pthread_mutex_lock(&ctx->mutex[1]) == 0) {
            (void)pthread_cond_signal(&ctx->cond[1]);
            (void)pthread_mutex_unlock(&ctx->mutex[1]);
        }
    }
}

static lb_status_t pal_ipc_measure_cond(uint32_t round_trips, uint64_t *elapsed_ns,
                                        uint64_t *handoffs)
{
    pal_ipc_cond_ctx_t ctx = {0};
    pal_thread_t *thread = NULL;
    uint64_t start = 0u;
    uint64_t end = 0u;
    uint32_t completed = 0u;
    uint32_t seen_ba = 0u;
    uint32_t i = 0u;
    bool mutex_ready[2] = {false, false};
    bool cond_ready[2] = {false, false};
    lb_status_t status = LB_STATUS_ERROR;

    for (i = 0u; i < 2u; i++) {
        if (pthread_mutex_init(&ctx.mutex[i], NULL) != 0) {
            goto cleanup;
        }
        mutex_ready[i] = true;
        if (pthread_cond_init(&ctx.cond[i], NULL) != 0) {
            goto cleanup;
        }
        cond_ready[i] = true;
    }

    thread = pal_thread_spawn(pal_ipc_cond_worker, &ctx, -1, false);
    if (thread == NULL) {
        goto cleanup;
    }
    while (pal_atomic_load_u32_acquire(&ctx.ready) == 0u) {
        /* Wait for the worker to enter its condition-variable loop. */
    }

    start = pal_now_ns();
    for (i = 0u; i < round_trips; i++) {
        if (pthread_mutex_lock(&ctx.mutex[0]) != 0) {
            break;
        }
        ctx.seq[0]++;
        (void)pthread_cond_signal(&ctx.cond[0]);
        (void)pthread_mutex_unlock(&ctx.mutex[0]);

        if (pthread_mutex_lock(&ctx.mutex[1]) != 0) {
            break;
        }
        while (ctx.seq[1] == seen_ba && pal_atomic_load_u32_acquire(&ctx.stop) == 0u) {
            if (pthread_cond_wait(&ctx.cond[1], &ctx.mutex[1]) != 0) {
                pal_atomic_store_u32_release(&ctx.stop, 1u);
                break;
            }
        }
        if (pal_atomic_load_u32_acquire(&ctx.stop) != 0u) {
            (void)pthread_mutex_unlock(&ctx.mutex[1]);
            break;
        }
        seen_ba = ctx.seq[1];
        (void)pthread_mutex_unlock(&ctx.mutex[1]);
        completed++;
    }
    end = pal_now_ns();

    if (pthread_mutex_lock(&ctx.mutex[0]) == 0) {
        pal_atomic_store_u32_release(&ctx.stop, 1u);
        (void)pthread_cond_signal(&ctx.cond[0]);
        (void)pthread_mutex_unlock(&ctx.mutex[0]);
    }
    if (pthread_mutex_lock(&ctx.mutex[1]) == 0) {
        pal_atomic_store_u32_release(&ctx.stop, 1u);
        (void)pthread_cond_signal(&ctx.cond[1]);
        (void)pthread_mutex_unlock(&ctx.mutex[1]);
    }

    if (pal_thread_join(thread) == LB_STATUS_OK) {
        thread = NULL;
    } else {
        goto cleanup;
    }
    if (completed == 0u) {
        goto cleanup;
    }

    *elapsed_ns = (end >= start) ? (end - start) : 0u;
    *handoffs = (uint64_t)completed * 2u;
    status = LB_STATUS_OK;

cleanup:
    if (thread != NULL) {
        if (pthread_mutex_lock(&ctx.mutex[0]) == 0) {
            pal_atomic_store_u32_release(&ctx.stop, 1u);
            (void)pthread_cond_signal(&ctx.cond[0]);
            (void)pthread_mutex_unlock(&ctx.mutex[0]);
        }
        if (pthread_mutex_lock(&ctx.mutex[1]) == 0) {
            pal_atomic_store_u32_release(&ctx.stop, 1u);
            (void)pthread_cond_signal(&ctx.cond[1]);
            (void)pthread_mutex_unlock(&ctx.mutex[1]);
        }
        (void)pal_thread_join(thread);
    }
    for (i = 0u; i < 2u; i++) {
        if (cond_ready[i]) {
            (void)pthread_cond_destroy(&ctx.cond[i]);
        }
        if (mutex_ready[i]) {
            (void)pthread_mutex_destroy(&ctx.mutex[i]);
        }
    }
    return status;
}

lb_status_t pal_ipc_sync_uncontended(uint32_t iterations, pal_ipc_sync_uncontended_result_t *out)
{
    pal_ipc_sync_entry_t *entries = NULL;
    uint64_t elapsed_ns = 0u;
    uint64_t ops = 0u;
    lb_status_t status = LB_STATUS_OK;

    if (out == NULL || iterations == 0u) {
        return LB_STATUS_INVALID_ARG;
    }
    *out = (pal_ipc_sync_uncontended_result_t){0};
    entries = out->entries;

    if (pal_ipc_measure_mutex(iterations, &entries[LB_IPC_SYNC_MUTEX]) != LB_STATUS_OK) {
        status = LB_STATUS_ERROR;
    }
    if (pal_ipc_measure_cas(iterations, &entries[LB_IPC_SYNC_CAS]) != LB_STATUS_OK) {
        status = LB_STATUS_ERROR;
    }

    if (pal_platform_ipc_sem_uncontended(iterations, &elapsed_ns, &ops) == LB_STATUS_OK &&
        ops > 0u) {
        entries[LB_IPC_SYNC_POSIX_SEM].elapsed_ns = elapsed_ns;
        entries[LB_IPC_SYNC_POSIX_SEM].ops = ops;
        entries[LB_IPC_SYNC_POSIX_SEM].ns_per_op = (double)elapsed_ns / (double)ops;
        entries[LB_IPC_SYNC_POSIX_SEM].supported = true;
    }

    if (pal_platform_ipc_unfair_uncontended(iterations, &elapsed_ns, &ops) == LB_STATUS_OK &&
        ops > 0u) {
        entries[LB_IPC_SYNC_UNFAIR_LOCK].elapsed_ns = elapsed_ns;
        entries[LB_IPC_SYNC_UNFAIR_LOCK].ops = ops;
        entries[LB_IPC_SYNC_UNFAIR_LOCK].ns_per_op = (double)elapsed_ns / (double)ops;
        entries[LB_IPC_SYNC_UNFAIR_LOCK].supported = true;
    }

    return status;
}

lb_status_t pal_ipc_sync_contended(uint32_t round_trips, pal_ipc_sync_contended_result_t *out)
{
    pal_ipc_contended_entry_t *entries = NULL;
    uint64_t elapsed_ns = 0u;
    uint64_t handoffs = 0u;
    lb_status_t status = LB_STATUS_OK;

    if (out == NULL || round_trips == 0u) {
        return LB_STATUS_INVALID_ARG;
    }
    *out = (pal_ipc_sync_contended_result_t){0};
    entries = out->entries;

    if (pal_ipc_measure_cond(round_trips, &elapsed_ns, &handoffs) == LB_STATUS_OK &&
        handoffs > 0u) {
        entries[LB_IPC_CONTENDED_COND].elapsed_ns = elapsed_ns;
        entries[LB_IPC_CONTENDED_COND].handoffs = handoffs;
        entries[LB_IPC_CONTENDED_COND].supported = true;
    } else {
        status = LB_STATUS_ERROR;
    }

    if (pal_platform_ipc_sem_contended(round_trips, &elapsed_ns, &handoffs) == LB_STATUS_OK &&
        handoffs > 0u) {
        entries[LB_IPC_CONTENDED_POSIX_SEM].elapsed_ns = elapsed_ns;
        entries[LB_IPC_CONTENDED_POSIX_SEM].handoffs = handoffs;
        entries[LB_IPC_CONTENDED_POSIX_SEM].supported = true;
    }

    if (pal_platform_ipc_futex_contended(round_trips, &elapsed_ns, &handoffs) == LB_STATUS_OK &&
        handoffs > 0u) {
        entries[LB_IPC_CONTENDED_FUTEX].elapsed_ns = elapsed_ns;
        entries[LB_IPC_CONTENDED_FUTEX].handoffs = handoffs;
        entries[LB_IPC_CONTENDED_FUTEX].supported = true;
    }

    if (pal_platform_ipc_dispatch_contended(round_trips, &elapsed_ns, &handoffs) == LB_STATUS_OK &&
        handoffs > 0u) {
        entries[LB_IPC_CONTENDED_DISPATCH].elapsed_ns = elapsed_ns;
        entries[LB_IPC_CONTENDED_DISPATCH].handoffs = handoffs;
        entries[LB_IPC_CONTENDED_DISPATCH].supported = true;
    }

    return status;
}

/* -------------------------------------------------------- message transport */

static bool pal_ipc_write_full(int fd, const void *buf, size_t len)
{
    const uint8_t *bytes = buf;
    size_t done = 0u;

    while (done < len) {
        ssize_t count = write(fd, bytes + done, len - done);

        if (count < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        if (count == 0) {
            return false;
        }
        done += (size_t)count;
    }
    return true;
}

static bool pal_ipc_read_full(int fd, void *buf, size_t len)
{
    uint8_t *bytes = buf;
    size_t done = 0u;

    while (done < len) {
        ssize_t count = read(fd, bytes + done, len - done);

        if (count < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        if (count == 0) {
            return false;
        }
        done += (size_t)count;
    }
    return true;
}

typedef struct pal_ipc_msg_ctx_t {
    int request_fd;
    int response_fd;
    uint8_t *buf;
    size_t bytes;
    uint32_t rounds;
    uint32_t ready;
    uint32_t stop;
    uint32_t error;
    uint32_t worker_closed;
} pal_ipc_msg_ctx_t;

static void pal_ipc_msg_worker(void *arg)
{
    pal_ipc_msg_ctx_t *ctx = arg;
    uint32_t i = 0u;

    if (ctx == NULL) {
        return;
    }
    pal_atomic_store_u32_release(&ctx->ready, 1u);
    for (i = 0u; i < ctx->rounds; i++) {
        if (pal_atomic_load_u32_acquire(&ctx->stop) != 0u) {
            break;
        }
        if (!pal_ipc_read_full(ctx->request_fd, ctx->buf, ctx->bytes)) {
            ctx->error = 1u;
            break;
        }
        pal_ipc_touch_buffer(ctx->buf, ctx->bytes);
        if (!pal_ipc_write_full(ctx->response_fd, ctx->buf, ctx->bytes)) {
            ctx->error = 1u;
            break;
        }
    }

    /*
     * File descriptors are process-wide, so a worker exit alone does not wake a
     * main thread blocked on the opposite end. Close the two ends this thread
     * owns on error and let the main thread skip its duplicate close.
     */
    if (ctx->error != 0u) {
        pal_atomic_store_u32_release(&ctx->stop, 1u);
        if (ctx->request_fd >= 0) {
            (void)close(ctx->request_fd);
            ctx->request_fd = -1;
        }
        if (ctx->response_fd >= 0) {
            (void)close(ctx->response_fd);
            ctx->response_fd = -1;
        }
        pal_atomic_store_u32_release(&ctx->worker_closed, 1u);
    }
}

static lb_status_t pal_ipc_msg_run(uint32_t round_trips, size_t bytes, int request_read,
                                   int request_write, int response_read, int response_write,
                                   uint64_t *elapsed_ns, uint64_t *messages)
{
    pal_ipc_msg_ctx_t ctx = {0};
    pal_thread_t *thread = NULL;
    uint8_t *buf = NULL;
    uint64_t start = 0u;
    uint64_t end = 0u;
    uint32_t completed = 0u;
    uint32_t i = 0u;
    bool failed = false;
    lb_status_t status = LB_STATUS_ERROR;

    buf = malloc(bytes);
    if (buf == NULL) {
        status = LB_STATUS_NOMEM;
        goto cleanup;
    }
    memset(buf, 0x5a, bytes);

    ctx.request_fd = request_read;
    ctx.response_fd = response_write;
    ctx.buf = buf;
    ctx.bytes = bytes;
    ctx.rounds = round_trips;

    thread = pal_thread_spawn(pal_ipc_msg_worker, &ctx, -1, false);
    if (thread == NULL) {
        goto cleanup;
    }
    while (pal_atomic_load_u32_acquire(&ctx.ready) == 0u) {
        /* Wait for the worker to enter its read/write loop. */
    }

    start = pal_now_ns();
    for (i = 0u; i < round_trips; i++) {
        if (!pal_ipc_write_full(request_write, buf, bytes)) {
            failed = true;
            break;
        }
        if (!pal_ipc_read_full(response_read, buf, bytes)) {
            failed = true;
            break;
        }
        completed++;
    }
    end = pal_now_ns();

    if (failed || completed < round_trips) {
        pal_atomic_store_u32_release(&ctx.stop, 1u);
        if (request_write >= 0) {
            (void)close(request_write);
            request_write = -1;
        }
        if (response_read >= 0) {
            (void)close(response_read);
            response_read = -1;
        }
    }

    if (pal_thread_join(thread) == LB_STATUS_OK) {
        thread = NULL;
    } else {
        goto cleanup;
    }
    if (completed == 0u) {
        goto cleanup;
    }

    *elapsed_ns = (end >= start) ? (end - start) : 0u;
    *messages = (uint64_t)completed * 2u;
    status = LB_STATUS_OK;

cleanup:
    if (thread != NULL) {
        pal_atomic_store_u32_release(&ctx.stop, 1u);
        if (request_write >= 0) {
            (void)close(request_write);
            request_write = -1;
        }
        if (response_read >= 0) {
            (void)close(response_read);
            response_read = -1;
        }
        (void)pal_thread_join(thread);
    }
    if (request_write >= 0) {
        (void)close(request_write);
    }
    if (response_read >= 0) {
        (void)close(response_read);
    }
    if (pal_atomic_load_u32_acquire(&ctx.worker_closed) == 0u) {
        if (request_read >= 0) {
            (void)close(request_read);
        }
        if (response_write >= 0) {
            (void)close(response_write);
        }
    }
    free(buf);
    return status;
}

static bool pal_ipc_msg_make_pair(bool use_socketpair, int pair[2])
{
    if (use_socketpair) {
        return socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0;
    }
    return pipe(pair) == 0;
}

static lb_status_t pal_ipc_msg_pair(bool use_socketpair, uint32_t round_trips, size_t bytes,
                                    uint64_t *elapsed_ns, uint64_t *messages)
{
    int request[2] = {-1, -1};
    int response[2] = {-1, -1};
    lb_status_t status = LB_STATUS_ERROR;

    if (!pal_ipc_msg_make_pair(use_socketpair, request)) {
        goto cleanup;
    }
    if (!pal_ipc_msg_make_pair(use_socketpair, response)) {
        goto cleanup;
    }
    status = pal_ipc_msg_run(round_trips, bytes, request[0], request[1], response[0], response[1],
                             elapsed_ns, messages);
    return status;

cleanup:
    if (request[0] >= 0) {
        (void)close(request[0]);
    }
    if (request[1] >= 0) {
        (void)close(request[1]);
    }
    if (response[0] >= 0) {
        (void)close(response[0]);
    }
    if (response[1] >= 0) {
        (void)close(response[1]);
    }
    return status;
}

typedef struct pal_ipc_ring_t {
    uint32_t head;
    /* cppcheck-suppress unusedStructMember */
    uint8_t head_pad[PAL_IPC_SHM_PAD_BYTES - sizeof(uint32_t)];
    uint32_t tail;
    /* cppcheck-suppress unusedStructMember */
    uint8_t tail_pad[PAL_IPC_SHM_PAD_BYTES - sizeof(uint32_t)];
    uint8_t data[PAL_IPC_SHM_RING_BYTES];
} pal_ipc_ring_t;

typedef struct pal_ipc_shm_t {
    pal_ipc_ring_t ab;
    pal_ipc_ring_t ba;
} pal_ipc_shm_t;

static bool pal_ipc_ring_write(pal_ipc_ring_t *ring, const uint8_t *src, size_t len)
{
    const uint32_t head = pal_atomic_load_u32_acquire(&ring->head);
    const uint32_t tail = pal_atomic_load_u32_acquire(&ring->tail);
    const uint32_t used = head - tail;
    uint32_t offset = 0u;
    size_t first = 0u;

    if (len > (size_t)PAL_IPC_SHM_RING_BYTES ||
        used > (uint32_t)(PAL_IPC_SHM_RING_BYTES - (uint32_t)len)) {
        return false;
    }
    offset = head % (uint32_t)PAL_IPC_SHM_RING_BYTES;
    first = (size_t)PAL_IPC_SHM_RING_BYTES - (size_t)offset;
    if (first > len) {
        first = len;
    }
    memcpy(&ring->data[offset], src, first);
    pal_ipc_touch_buffer(&ring->data[offset], first);
    if (len > first) {
        memcpy(&ring->data[0], src + first, len - first);
        pal_ipc_touch_buffer(&ring->data[0], len - first);
    }
    pal_atomic_store_u32_release(&ring->head, head + (uint32_t)len);
    return true;
}

static bool pal_ipc_ring_read(pal_ipc_ring_t *ring, uint8_t *dst, size_t len)
{
    const uint32_t tail = pal_atomic_load_u32_acquire(&ring->tail);
    const uint32_t head = pal_atomic_load_u32_acquire(&ring->head);
    uint32_t offset = 0u;
    size_t first = 0u;

    if (len > (size_t)PAL_IPC_SHM_RING_BYTES || (uint32_t)(head - tail) < (uint32_t)len) {
        return false;
    }
    offset = tail % (uint32_t)PAL_IPC_SHM_RING_BYTES;
    first = (size_t)PAL_IPC_SHM_RING_BYTES - (size_t)offset;
    if (first > len) {
        first = len;
    }
    memcpy(dst, &ring->data[offset], first);
    pal_ipc_touch_buffer(dst, first);
    if (len > first) {
        memcpy(dst + first, &ring->data[0], len - first);
        pal_ipc_touch_buffer(dst + first, len - first);
    }
    pal_atomic_store_u32_release(&ring->tail, tail + (uint32_t)len);
    return true;
}

typedef struct pal_ipc_shm_ctx_t {
    pal_ipc_shm_t *shm;
    uint8_t *buf;
    size_t bytes;
    uint32_t ready;
    uint32_t stop;
    uint32_t error;
} pal_ipc_shm_ctx_t;

static void pal_ipc_shm_worker(void *arg)
{
    pal_ipc_shm_ctx_t *ctx = arg;

    if (ctx == NULL) {
        return;
    }
    pal_atomic_store_u32_release(&ctx->ready, 1u);
    for (;;) {
        if (pal_atomic_load_u32_acquire(&ctx->stop) != 0u) {
            break;
        }
        if (pal_ipc_ring_read(&ctx->shm->ab, ctx->buf, ctx->bytes)) {
            if (!pal_ipc_ring_write(&ctx->shm->ba, ctx->buf, ctx->bytes)) {
                ctx->error = 1u;
                pal_atomic_store_u32_release(&ctx->stop, 1u);
                break;
            }
        } else {
            PAL_BARRIER();
        }
    }
}

static lb_status_t pal_ipc_msg_shm(uint32_t round_trips, size_t bytes, uint64_t *elapsed_ns,
                                   uint64_t *messages)
{
    const size_t mapping_size = sizeof(pal_ipc_shm_t);
    const size_t page = pal_page_size();
    pal_ipc_shm_t *shm = MAP_FAILED;
    pal_ipc_shm_ctx_t ctx = {0};
    pal_thread_t *thread = NULL;
    uint8_t *main_buf = NULL;
    uint8_t *worker_buf = NULL;
    uint64_t start = 0u;
    uint64_t end = 0u;
    uint32_t completed = 0u;
    uint32_t i = 0u;
    size_t prefault = 0u;
    bool failed = false;
    lb_status_t status = LB_STATUS_ERROR;

    shm = mmap(NULL, mapping_size, PROT_READ | PROT_WRITE, MAP_SHARED | PAL_IPC_MAP_ANON, -1, 0);
    if (shm == MAP_FAILED) {
        goto cleanup;
    }
    if (page > 0u) {
        for (prefault = 0u; prefault < mapping_size; prefault += page) {
            ((volatile uint8_t *)shm)[prefault] = 0u;
        }
    }

    main_buf = malloc(bytes);
    worker_buf = malloc(bytes);
    if (main_buf == NULL || worker_buf == NULL) {
        status = LB_STATUS_NOMEM;
        goto cleanup;
    }
    memset(main_buf, 0xa5, bytes);
    memset(worker_buf, 0u, bytes);

    ctx.shm = shm;
    ctx.buf = worker_buf;
    ctx.bytes = bytes;

    thread = pal_thread_spawn(pal_ipc_shm_worker, &ctx, -1, false);
    if (thread == NULL) {
        goto cleanup;
    }
    while (pal_atomic_load_u32_acquire(&ctx.ready) == 0u) {
        /* Wait for the worker to enter its ring loop. */
    }

    start = pal_now_ns();
    for (i = 0u; i < round_trips; i++) {
        if (!pal_ipc_ring_write(&shm->ab, main_buf, bytes)) {
            break;
        }
        for (;;) {
            if (pal_ipc_ring_read(&shm->ba, main_buf, bytes)) {
                completed++;
                break;
            }
            if (pal_atomic_load_u32_acquire(&ctx.stop) != 0u) {
                failed = true;
                break;
            }
            PAL_BARRIER();
        }
        if (failed) {
            break;
        }
    }
    end = pal_now_ns();

    pal_atomic_store_u32_release(&ctx.stop, 1u);
    if (pal_thread_join(thread) == LB_STATUS_OK) {
        thread = NULL;
    } else {
        goto cleanup;
    }
    if (completed == 0u || ctx.error != 0u) {
        goto cleanup;
    }

    *elapsed_ns = (end >= start) ? (end - start) : 0u;
    *messages = (uint64_t)completed * 2u;
    status = LB_STATUS_OK;

cleanup:
    if (thread != NULL) {
        pal_atomic_store_u32_release(&ctx.stop, 1u);
        (void)pal_thread_join(thread);
    }
    free(worker_buf);
    free(main_buf);
    if (shm != MAP_FAILED) {
        (void)munmap(shm, mapping_size);
    }
    return status;
}

static uint32_t pal_ipc_available_cpus(void)
{
    int32_t cpus[8] = {0};
    size_t count = 0u;

    if (pal_cpu_list(cpus, sizeof(cpus) / sizeof(cpus[0]), &count) != LB_STATUS_OK) {
        return 1u;
    }
    return (uint32_t)count;
}

static size_t pal_ipc_msg_size_bytes(uint32_t size_index)
{
    switch (size_index) {
    case (uint32_t)LB_IPC_MSG_SIZE_1B:
        return 1u;
    case (uint32_t)LB_IPC_MSG_SIZE_4K:
        return 4096u;
    case (uint32_t)LB_IPC_MSG_SIZE_64K:
        return 65536u;
    default:
        return 0u;
    }
}

lb_status_t pal_ipc_msg(uint32_t round_trips, pal_ipc_msg_result_t *out)
{
    struct sigaction ignore = {0};
    struct sigaction previous = {0};
    const uint32_t available_cpus = pal_ipc_available_cpus();
    uint32_t channel;
    uint32_t size_index;
    bool any_ok = false;
    bool sigpipe_installed = false;
    lb_status_t result_status = LB_STATUS_ERROR;

    if (out == NULL || round_trips == 0u) {
        return LB_STATUS_INVALID_ARG;
    }
    *out = (pal_ipc_msg_result_t){0};
    out->shm_skipped = available_cpus < 2u;

    /*
     * A failed peer must surface as EPIPE, not as a process-killing SIGPIPE.
     * The previous disposition is restored on every exit path.
     */
    ignore.sa_handler = SIG_IGN;
    if (sigemptyset(&ignore.sa_mask) != 0) {
        return LB_STATUS_ERROR;
    }
    ignore.sa_flags = 0;
    if (sigaction(SIGPIPE, &ignore, &previous) != 0) {
        return LB_STATUS_ERROR;
    }
    sigpipe_installed = true;

    for (channel = 0u; channel < (uint32_t)LB_IPC_MSG_CHANNEL_COUNT; channel++) {
        for (size_index = 0u; size_index < (uint32_t)LB_IPC_MSG_SIZE_COUNT; size_index++) {
            pal_ipc_msg_entry_t *entry = &out->entries[channel][size_index];
            uint64_t elapsed_ns = 0u;
            uint64_t messages = 0u;
            lb_status_t status = LB_STATUS_UNSUPPORTED;

            entry->bytes = (uint64_t)pal_ipc_msg_size_bytes(size_index);
            if (channel == (uint32_t)LB_IPC_MSG_CHANNEL_PIPE) {
                status = pal_ipc_msg_pair(false, round_trips, (size_t)entry->bytes, &elapsed_ns,
                                          &messages);
            } else if (channel == (uint32_t)LB_IPC_MSG_CHANNEL_SOCKETPAIR) {
                status = pal_ipc_msg_pair(true, round_trips, (size_t)entry->bytes, &elapsed_ns,
                                          &messages);
            } else if (channel == (uint32_t)LB_IPC_MSG_CHANNEL_SHM) {
                if (!out->shm_skipped) {
                    status =
                        pal_ipc_msg_shm(round_trips, (size_t)entry->bytes, &elapsed_ns, &messages);
                }
            } else if (channel == (uint32_t)LB_IPC_MSG_CHANNEL_EVENTFD_SHM) {
                status = pal_platform_ipc_eventfd_msg(round_trips, (size_t)entry->bytes,
                                                      &elapsed_ns, &messages);
            }

            if (status == LB_STATUS_OK && messages > 0u) {
                entry->elapsed_ns = elapsed_ns;
                entry->messages = messages;
                entry->supported = true;
                any_ok = true;
            }
        }
    }
    result_status = any_ok ? LB_STATUS_OK : LB_STATUS_ERROR;

    if (sigpipe_installed) {
        (void)sigaction(SIGPIPE, &previous, NULL);
    }
    return result_status;
}

/* --------------------------------------------------------------- I/O probes */

static uint64_t pal_io_xorshift64(uint64_t *state)
{
    uint64_t value = *state;

    value ^= value >> 12u;
    value ^= value << 25u;
    value ^= value >> 27u;
    *state = value;
    return value * UINT64_C(2685821657736338717);
}

static void pal_io_seed(uint64_t *state, const void *base)
{
    *state = pal_now_ns() ^ (uint64_t)(uintptr_t)base ^ (uint64_t)(unsigned long)getpid() ^
             UINT64_C(0x9e3779b97f4a7c15);
    if (*state == 0u) {
        *state = UINT64_C(0x9e3779b97f4a7c15);
    }
}

static void pal_io_fill_nonzero(uint8_t *buf, size_t len, uint64_t *state)
{
    size_t i = 0u;

    while ((len - i) >= sizeof(uint64_t)) {
        uint64_t value = pal_io_xorshift64(state) | UINT64_C(0x0101010101010101);

        memcpy(buf + i, &value, sizeof(value));
        i += sizeof(uint64_t);
    }
    if (i < len) {
        uint64_t value = pal_io_xorshift64(state) | UINT64_C(0x0101010101010101);

        while (i < len) {
            buf[i] = (uint8_t)(value & 0xffu);
            value >>= 8u;
            i++;
        }
    }
}

static bool pal_io_path_join(char *dst, size_t cap, const char *dir, const char *leaf)
{
    const int written = snprintf(dst, cap, "%s/%s", dir, leaf);

    return written >= 0 && (size_t)written < cap;
}

static bool pal_io_make_name(char *dst, size_t cap, const char *dir)
{
    static uint32_t sequence = 0u;
    const uint32_t id = pal_atomic_fetch_add_u32(&sequence, 1u);
    char leaf[64] = {0};
    const int written =
        snprintf(leaf, sizeof(leaf), ".latbench-io-%ld-%u.tmp", (long)getpid(), (unsigned)id);

    if (written < 0 || (size_t)written >= sizeof(leaf)) {
        return false;
    }
    return pal_io_path_join(dst, cap, dir, leaf);
}

static int pal_io_open_temp(const char *dir, char *path, size_t cap)
{
    uint32_t attempt = 0u;

    for (attempt = 0u; attempt < 16u; attempt++) {
        int fd = -1;

        if (!pal_io_make_name(path, cap, dir)) {
            return -1;
        }
        fd = open(path, O_CREAT | O_EXCL | O_RDWR, (mode_t)0600);
        if (fd >= 0) {
            return fd;
        }
        if (errno != EEXIST) {
            return -1;
        }
    }
    return -1;
}

static bool pal_io_pwrite_all(int fd, const void *buf, size_t len, off_t offset)
{
    const uint8_t *bytes = buf;
    size_t done = 0u;

    while (done < len) {
        ssize_t count = pwrite(fd, bytes + done, len - done, offset + (off_t)done);

        if (count < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        if (count == 0) {
            return false;
        }
        done += (size_t)count;
    }
    return true;
}

static bool pal_io_pread_all(int fd, void *buf, size_t len, off_t offset)
{
    uint8_t *bytes = buf;
    size_t done = 0u;

    while (done < len) {
        ssize_t count = pread(fd, bytes + done, len - done, offset + (off_t)done);

        if (count < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        if (count == 0) {
            return false;
        }
        done += (size_t)count;
    }
    return true;
}

static bool pal_io_fill_file(int fd, uint64_t file_bytes, uint8_t *buf, size_t buf_size,
                             uint64_t *state)
{
    uint64_t offset = 0u;

    while (offset < file_bytes) {
        size_t chunk = buf_size;

        if ((uint64_t)chunk > (file_bytes - offset)) {
            chunk = (size_t)(file_bytes - offset);
        }
        pal_io_fill_nonzero(buf, chunk, state);
        if (!pal_io_pwrite_all(fd, buf, chunk, (off_t)offset)) {
            return false;
        }
        offset += (uint64_t)chunk;
    }
    return true;
}

static bool pal_io_warmup(int fd, uint64_t file_bytes, uint8_t *buf, size_t buf_size)
{
    uint64_t offset = 0u;

    while (offset < file_bytes) {
        size_t chunk = buf_size;

        if ((uint64_t)chunk > (file_bytes - offset)) {
            chunk = (size_t)(file_bytes - offset);
        }
        if (!pal_io_pread_all(fd, buf, chunk, (off_t)offset)) {
            return false;
        }
        offset += (uint64_t)chunk;
    }
    return true;
}

static uint64_t pal_io_random_offset(uint64_t *state, uint64_t file_bytes)
{
    const uint64_t slots = file_bytes / (uint64_t)PAL_IPC_MSG_ALIGN;

    if (slots == 0u) {
        return 0u;
    }
    return (pal_io_xorshift64(state) % slots) * (uint64_t)PAL_IPC_MSG_ALIGN;
}

static lb_status_t pal_io_dir_error(bool explicit_dir)
{
    return explicit_dir ? LB_STATUS_IO : LB_STATUS_UNSUPPORTED;
}

/*
 * Keep the probe file within RLIMIT_FSIZE. Writing past the limit raises
 * SIGXFSZ (which is fatal by default), so the probes either shrink the file or
 * report an error before touching it.
 */
static bool pal_io_clamp_to_fsize(uint64_t *file_bytes)
{
    uint64_t limit_bytes = UINT64_MAX;

#if defined(RLIMIT_FSIZE)
    {
        struct rlimit limit = {0};

        if (getrlimit(RLIMIT_FSIZE, &limit) == 0 && limit.rlim_cur != RLIM_INFINITY) {
            limit_bytes = (uint64_t)limit.rlim_cur;
        }
    }
#endif
    if (limit_bytes < *file_bytes) {
        *file_bytes = limit_bytes;
    }
    return *file_bytes >= (uint64_t)PAL_IPC_MSG_ALIGN;
}

static bool pal_io_ignore_xfsz(struct sigaction *old_action)
{
#if defined(SIGXFSZ)
    struct sigaction action;

    memset(&action, 0, sizeof(action));
    action.sa_handler = SIG_IGN;
    (void)sigemptyset(&action.sa_mask);
    if (sigaction(SIGXFSZ, &action, old_action) != 0) {
        return false;
    }
    return true;
#else
    (void)old_action;
    return false;
#endif
}

static void pal_io_restore_xfsz(const struct sigaction *old_action, bool installed)
{
#if defined(SIGXFSZ)
    if (installed) {
        (void)sigaction(SIGXFSZ, old_action, NULL);
    }
#else
    (void)old_action;
    (void)installed;
#endif
}

#if defined(__linux__)
typedef struct pal_io_fs_magic_t {
    uint64_t magic;
    const char *name;
    bool is_tmpfs;
} pal_io_fs_magic_t;

static const pal_io_fs_magic_t PAL_IO_FS_MAGICS[] = {
    {UINT64_C(0xef53), "ext4", false},          {UINT64_C(0x9123683e), "btrfs", false},
    {UINT64_C(0x58465342), "xfs", false},       {UINT64_C(0xf2f52010), "f2fs", false},
    {UINT64_C(0x794c7630), "overlayfs", false}, {UINT64_C(0x24051905), "ubifs", false},
    {UINT64_C(0x2fc12fc1), "zfs", false},       {UINT64_C(0xca451a4e), "bcachefs", false},
    {UINT64_C(0x4d44), "vfat", false},          {UINT64_C(0x2011bab0), "exfat", false},
    {UINT64_C(0x7366746e), "ntfs3", false},     {UINT64_C(0x5346544e), "ntfs", false},
    {UINT64_C(0x01021994), "tmpfs", true},      {UINT64_C(0x858458f6), "ramfs", true},
    {UINT64_C(0x65735546), "fuse", false},      {UINT64_C(0x01021997), "9p", false},
    {UINT64_C(0x6969), "nfs", false},           {UINT64_C(0xfe534d42), "smb", false},
    {UINT64_C(0xff534d42), "cifs", false},
};
#endif

static void pal_io_describe_fs(const char *path, pal_io_dir_info_t *out)
{
#if defined(__linux__)
    struct statfs sfs = {0};

    if (statfs(path, &sfs) != 0) {
        (void)snprintf(out->fs_name, sizeof(out->fs_name), "unknown");
        return;
    }

    /*
     * Mask to 32 bits before comparing: on 32-bit ARM, magic values with the
     * high bit set are sign-extended to 0xffffffff........ when converted to
     * uint64_t and would never match the table entries.
     */
    {
        const uint64_t fs_magic = (uint64_t)sfs.f_type & UINT64_C(0xffffffff);
        size_t i = 0u;

        for (i = 0u; i < sizeof(PAL_IO_FS_MAGICS) / sizeof(PAL_IO_FS_MAGICS[0]); i++) {
            if (PAL_IO_FS_MAGICS[i].magic == fs_magic) {
                (void)snprintf(out->fs_name, sizeof(out->fs_name), "%s", PAL_IO_FS_MAGICS[i].name);
                out->is_tmpfs = PAL_IO_FS_MAGICS[i].is_tmpfs;
                return;
            }
        }
        (void)snprintf(out->fs_name, sizeof(out->fs_name), "type_%lx", (unsigned long)fs_magic);
    }
#elif defined(__APPLE__)
    struct statfs sfs = {0};

    if (statfs(path, &sfs) != 0) {
        (void)snprintf(out->fs_name, sizeof(out->fs_name), "unknown");
        return;
    }
    (void)snprintf(out->fs_name, sizeof(out->fs_name), "%s", sfs.f_fstypename);
    out->is_tmpfs = strcmp(sfs.f_fstypename, "tmpfs") == 0;
#else
    (void)path;
    (void)snprintf(out->fs_name, sizeof(out->fs_name), "unknown");
#endif
}

lb_status_t pal_io_probe_dir(const char *dir_opt, pal_io_dir_info_t *out)
{
    const bool explicit_dir = dir_opt != NULL;
    const char *dir = NULL;
    struct statvfs vfs = {0};
    uint64_t block_size = 0u;
    uint64_t free_bytes = 0u;
    uint64_t file_bytes = 0u;
    int written = 0;

    if (out == NULL) {
        return LB_STATUS_INVALID_ARG;
    }
    *out = (pal_io_dir_info_t){0};
    out->explicit_dir = explicit_dir;

    if (explicit_dir) {
        if (dir_opt[0] == '\0') {
            return LB_STATUS_INVALID_ARG;
        }
        dir = dir_opt;
    } else {
        const char *tmpdir = getenv("TMPDIR");

        dir = (tmpdir != NULL && tmpdir[0] != '\0') ? tmpdir : "/tmp";
    }

    written = snprintf(out->path, sizeof(out->path), "%s", dir);
    if (written < 0 || (size_t)written >= sizeof(out->path)) {
        return pal_io_dir_error(explicit_dir);
    }

    if (statvfs(out->path, &vfs) != 0) {
        return pal_io_dir_error(explicit_dir);
    }
    block_size = (vfs.f_frsize != 0u) ? (uint64_t)vfs.f_frsize : (uint64_t)vfs.f_bsize;
    if (block_size == 0u) {
        return pal_io_dir_error(explicit_dir);
    }
    if ((uint64_t)vfs.f_bavail > (UINT64_MAX / block_size)) {
        free_bytes = UINT64_MAX;
    } else {
        free_bytes = (uint64_t)vfs.f_bavail * block_size;
    }
    out->free_bytes = free_bytes;

    file_bytes = free_bytes / 10u;
    if (file_bytes > (uint64_t)PAL_IO_FILE_MAX_BYTES) {
        file_bytes = (uint64_t)PAL_IO_FILE_MAX_BYTES;
    }
    if (file_bytes < (uint64_t)PAL_IO_FILE_MIN_BYTES) {
        file_bytes = (uint64_t)PAL_IO_FILE_MIN_BYTES;
    }
    if (!pal_io_clamp_to_fsize(&file_bytes) || file_bytes < (uint64_t)PAL_IO_FILE_MIN_BYTES) {
        return pal_io_dir_error(explicit_dir);
    }
    out->file_bytes = file_bytes;

    pal_io_describe_fs(out->path, out);

    {
        char path[PAL_IO_PATH_MAX] = {0};
        const int fd = pal_io_open_temp(out->path, path, sizeof(path));

        if (fd >= 0) {
            out->can_create = true;
            (void)close(fd);
            (void)unlink(path);
        }
    }

    if (!out->can_create || free_bytes < (uint64_t)PAL_IO_FILE_MIN_BYTES) {
        return pal_io_dir_error(explicit_dir);
    }
    return LB_STATUS_OK;
}

static lb_status_t pal_io_run_direct_pass(const char *path, int cached_fd, uint32_t samples,
                                          uint64_t file_bytes, uint8_t *read_buf, uint64_t *state,
                                          uint64_t *direct_samples_ns, int *direct_fd,
                                          bool *direct_supported)
{
    uint32_t i = 0u;

#if defined(__linux__)
    (void)cached_fd;
    *direct_fd = open(path, O_RDONLY | O_DIRECT);
    if (*direct_fd < 0) {
        if (errno == EINVAL || errno == EOPNOTSUPP || errno == ENOTSUP) {
            *direct_supported = false;
            return LB_STATUS_OK;
        }
        return LB_STATUS_IO;
    }
    *direct_supported = true;
#elif defined(__APPLE__)
    (void)path;
    *direct_fd = cached_fd;
    *direct_supported = true;
#else
    (void)path;
    (void)cached_fd;
    *direct_fd = -1;
    *direct_supported = false;
#endif

    if (!*direct_supported) {
        return LB_STATUS_OK;
    }

    for (i = 0u; i < samples; i++) {
        const uint64_t offset = pal_io_random_offset(state, file_bytes);
        const uint64_t start = pal_now_ns();
        const ssize_t count = pread(*direct_fd, read_buf, PAL_IPC_MSG_ALIGN, (off_t)offset);
        const uint64_t end = pal_now_ns();

        if (count != (ssize_t)PAL_IPC_MSG_ALIGN) {
            if (count < 0 && (errno == EINVAL || errno == EOPNOTSUPP || errno == ENOTSUP)) {
                *direct_supported = false;
                return LB_STATUS_OK;
            }
            return LB_STATUS_IO;
        }
        direct_samples_ns[i] = (end >= start) ? (end - start) : 0u;
        PAL_BARRIER();
    }
    return LB_STATUS_OK;
}

static lb_status_t pal_io_run_cached_pass(int fd, uint32_t samples, uint64_t file_bytes,
                                          uint8_t *fill_buf, uint8_t *read_buf, uint64_t *state,
                                          uint64_t *cached_samples_ns)
{
    uint32_t i = 0u;

    if (!pal_io_warmup(fd, file_bytes, fill_buf, PAL_IO_FILL_CHUNK_BYTES)) {
        return LB_STATUS_IO;
    }
    for (i = 0u; i < samples; i++) {
        const uint64_t offset = pal_io_random_offset(state, file_bytes);
        const uint64_t start = pal_now_ns();
        const ssize_t count = pread(fd, read_buf, PAL_IPC_MSG_ALIGN, (off_t)offset);
        const uint64_t end = pal_now_ns();

        if (count != (ssize_t)PAL_IPC_MSG_ALIGN) {
            return LB_STATUS_IO;
        }
        cached_samples_ns[i] = (end >= start) ? (end - start) : 0u;
        PAL_BARRIER();
    }
    return LB_STATUS_OK;
}

lb_status_t pal_io_read_probe(const char *dir_opt, uint32_t samples, uint64_t *direct_samples_ns,
                              uint64_t *cached_samples_ns, size_t capacity,
                              pal_io_read_result_t *out)
{
    pal_io_dir_info_t info = {0};
    pal_io_read_result_t result = {0};
    char path[PAL_IO_PATH_MAX] = {0};
    uint8_t *fill_buf = NULL;
    uint8_t *read_buf = NULL;
    uint64_t file_bytes = 0u;
    uint64_t state = 0u;
    int fd = -1;
    int direct_fd = -1;
    bool direct_supported = false;
    bool xfsz_saved = false;
    struct sigaction old_xfsz = {0};
    lb_status_t status = LB_STATUS_ERROR;

    if (out == NULL || direct_samples_ns == NULL || cached_samples_ns == NULL || samples == 0u ||
        capacity < (size_t)samples) {
        return LB_STATUS_INVALID_ARG;
    }
    *out = (pal_io_read_result_t){0};

    status = pal_io_probe_dir(dir_opt, &info);
    if (status != LB_STATUS_OK) {
        return status;
    }

    file_bytes = info.file_bytes;
    if (!pal_io_clamp_to_fsize(&file_bytes)) {
        return LB_STATUS_IO;
    }
    file_bytes = (file_bytes / (uint64_t)PAL_IPC_MSG_ALIGN) * (uint64_t)PAL_IPC_MSG_ALIGN;
    if (file_bytes < (uint64_t)PAL_IPC_MSG_ALIGN) {
        return LB_STATUS_IO;
    }

    fill_buf = malloc(PAL_IO_FILL_CHUNK_BYTES);
    if (fill_buf == NULL) {
        status = LB_STATUS_NOMEM;
        goto cleanup;
    }
    if (posix_memalign((void **)&read_buf, PAL_IPC_MSG_ALIGN, PAL_IPC_MSG_ALIGN) != 0) {
        read_buf = NULL;
        status = LB_STATUS_NOMEM;
        goto cleanup;
    }

    fd = pal_io_open_temp(info.path, path, sizeof(path));
    if (fd < 0) {
        status = LB_STATUS_IO;
        goto cleanup;
    }
    xfsz_saved = pal_io_ignore_xfsz(&old_xfsz);
#if defined(__APPLE__)
    (void)fcntl(fd, F_NOCACHE, 1);
#endif

    pal_io_seed(&state, read_buf);
    if (!pal_io_fill_file(fd, file_bytes, fill_buf, PAL_IO_FILL_CHUNK_BYTES, &state)) {
        status = LB_STATUS_IO;
        goto cleanup;
    }
    if (fsync(fd) != 0) {
        status = LB_STATUS_IO;
        goto cleanup;
    }
#if defined(__linux__)
    (void)posix_fadvise(fd, 0, 0, POSIX_FADV_DONTNEED);
#endif

    status = pal_io_run_direct_pass(path, fd, samples, file_bytes, read_buf, &state,
                                    direct_samples_ns, &direct_fd, &direct_supported);
    if (status != LB_STATUS_OK) {
        goto cleanup;
    }
    if (direct_supported) {
        result.direct_count = (size_t)samples;
    }

#if defined(__APPLE__)
    if (direct_fd == fd) {
        (void)fcntl(fd, F_NOCACHE, 0);
        direct_fd = -1;
    }
#else
    if (direct_fd >= 0) {
        (void)close(direct_fd);
        direct_fd = -1;
    }
#endif

    status = pal_io_run_cached_pass(fd, samples, file_bytes, fill_buf, read_buf, &state,
                                    cached_samples_ns);
    if (status != LB_STATUS_OK) {
        goto cleanup;
    }

    result.file_bytes = file_bytes;
    result.cached_count = (size_t)samples;
    result.direct_supported = direct_supported;
    *out = result;
    status = LB_STATUS_OK;

cleanup:
    pal_io_restore_xfsz(&old_xfsz, xfsz_saved);
    if (direct_fd >= 0 && direct_fd != fd) {
        (void)close(direct_fd);
    }
    if (fd >= 0) {
        (void)close(fd);
        (void)unlink(path);
    }
    free(read_buf);
    free(fill_buf);
    return status;
}

static int pal_io_datasync(int fd)
{
#if defined(__APPLE__)
    return fcntl(fd, F_FULLFSYNC);
#else
    return fdatasync(fd);
#endif
}

lb_status_t pal_io_fsync_probe(const char *dir_opt, uint32_t batch_ms, uint32_t min_samples,
                               uint64_t *fsync_samples_ns, uint64_t *datasync_samples_ns,
                               uint64_t *pwrite_samples_ns, size_t pwrite_capacity, size_t capacity,
                               pal_io_fsync_result_t *out)
{
    pal_io_dir_info_t info = {0};
    pal_io_fsync_result_t result = {0};
    char path[PAL_IO_PATH_MAX] = {0};
    uint8_t *fill_buf = NULL;
    uint8_t *write_buf = NULL;
    uint64_t file_bytes = 0u;
    uint64_t state = 0u;
    uint64_t target_ns = 0u;
    uint64_t start = 0u;
    uint64_t deadline = 0u;
    uint32_t needed = 0u;
    uint32_t fsync_count = 0u;
    uint32_t datasync_count = 0u;
    uint32_t pwrite_count = 0u;
    int fd = -1;
    bool datasync_enabled = true;
    bool xfsz_saved = false;
    struct sigaction old_xfsz = {0};
    lb_status_t status = LB_STATUS_ERROR;

    if (out == NULL || fsync_samples_ns == NULL || datasync_samples_ns == NULL ||
        pwrite_samples_ns == NULL) {
        return LB_STATUS_INVALID_ARG;
    }
    *out = (pal_io_fsync_result_t){0};

    needed = min_samples;
    if (needed < 8u) {
        needed = 8u;
    }
    if (capacity < (size_t)needed || pwrite_capacity < (size_t)needed) {
        return LB_STATUS_INVALID_ARG;
    }

    status = pal_io_probe_dir(dir_opt, &info);
    if (status != LB_STATUS_OK) {
        return status;
    }

    file_bytes = info.file_bytes;
    if (file_bytes > (uint64_t)(1024u * 1024u)) {
        file_bytes = (uint64_t)(1024u * 1024u);
    }
    if (!pal_io_clamp_to_fsize(&file_bytes)) {
        return LB_STATUS_IO;
    }
    file_bytes = (file_bytes / (uint64_t)PAL_IPC_MSG_ALIGN) * (uint64_t)PAL_IPC_MSG_ALIGN;
    if (file_bytes < (uint64_t)PAL_IPC_MSG_ALIGN) {
        return LB_STATUS_IO;
    }

    fill_buf = malloc(PAL_IO_FILL_CHUNK_BYTES);
    write_buf = malloc(PAL_IPC_MSG_ALIGN);
    if (fill_buf == NULL || write_buf == NULL) {
        status = LB_STATUS_NOMEM;
        goto cleanup;
    }

    fd = pal_io_open_temp(info.path, path, sizeof(path));
    if (fd < 0) {
        status = LB_STATUS_IO;
        goto cleanup;
    }
    xfsz_saved = pal_io_ignore_xfsz(&old_xfsz);

    pal_io_seed(&state, write_buf);
    if (!pal_io_fill_file(fd, file_bytes, fill_buf, PAL_IO_FILL_CHUNK_BYTES, &state)) {
        status = LB_STATUS_IO;
        goto cleanup;
    }
    if (fsync(fd) != 0) {
        status = LB_STATUS_IO;
        goto cleanup;
    }

    target_ns = (uint64_t)batch_ms * UINT64_C(1000000);
    start = pal_now_ns();
    deadline = start + PAL_IO_FSYNC_HARD_LIMIT_NS;

    for (;;) {
        const uint64_t now = pal_now_ns();
        const uint64_t elapsed = (now >= start) ? (now - start) : 0u;
        const bool need_fsync = (fsync_count < needed) || (elapsed < target_ns);
        const bool need_datasync =
            datasync_enabled && ((datasync_count < needed) || (elapsed < target_ns));

        if (now >= deadline) {
            break;
        }
        if (!need_fsync && !need_datasync) {
            break;
        }
        if ((size_t)fsync_count >= capacity &&
            (!datasync_enabled || (size_t)datasync_count >= capacity)) {
            break;
        }

        if (need_fsync && (size_t)fsync_count < capacity) {
            uint64_t write_begin = 0u;
            uint64_t write_end = 0u;
            uint64_t begin = 0u;
            uint64_t end = 0u;

            pal_io_fill_nonzero(write_buf, PAL_IPC_MSG_ALIGN, &state);
            write_begin = pal_now_ns();
            if (!pal_io_pwrite_all(fd, write_buf, PAL_IPC_MSG_ALIGN, (off_t)0)) {
                status = LB_STATUS_IO;
                goto cleanup;
            }
            write_end = pal_now_ns();
            if ((size_t)pwrite_count < pwrite_capacity) {
                pwrite_samples_ns[pwrite_count] =
                    (write_end >= write_begin) ? (write_end - write_begin) : 0u;
                pwrite_count++;
            }
            begin = pal_now_ns();
            if (fsync(fd) != 0) {
                status = LB_STATUS_IO;
                goto cleanup;
            }
            end = pal_now_ns();
            fsync_samples_ns[fsync_count] = (end >= begin) ? (end - begin) : 0u;
            fsync_count++;
        }

        if (need_datasync && datasync_enabled && (size_t)datasync_count < capacity) {
            uint64_t write_begin = 0u;
            uint64_t write_end = 0u;
            uint64_t begin = 0u;
            uint64_t end = 0u;
            int rc = 0;

            pal_io_fill_nonzero(write_buf, PAL_IPC_MSG_ALIGN, &state);
            write_begin = pal_now_ns();
            if (!pal_io_pwrite_all(fd, write_buf, PAL_IPC_MSG_ALIGN, (off_t)0)) {
                status = LB_STATUS_IO;
                goto cleanup;
            }
            write_end = pal_now_ns();
            if ((size_t)pwrite_count < pwrite_capacity) {
                pwrite_samples_ns[pwrite_count] =
                    (write_end >= write_begin) ? (write_end - write_begin) : 0u;
                pwrite_count++;
            }
            begin = pal_now_ns();
            rc = pal_io_datasync(fd);
            end = pal_now_ns();
            if (rc != 0) {
                if (errno == EINVAL || errno == ENOSYS || errno == ENOTSUP || errno == EOPNOTSUPP) {
                    datasync_enabled = false;
                } else {
                    status = LB_STATUS_IO;
                    goto cleanup;
                }
            } else {
                datasync_samples_ns[datasync_count] = (end >= begin) ? (end - begin) : 0u;
                datasync_count++;
            }
        }
    }

    if (fsync_count == 0u) {
        status = LB_STATUS_IO;
        goto cleanup;
    }

    result.file_bytes = file_bytes;
    result.fsync_count = (size_t)fsync_count;
    result.datasync_count = (size_t)datasync_count;
    result.pwrite_count = (size_t)pwrite_count;
    result.datasync_supported = datasync_enabled && datasync_count > 0u;
    *out = result;
    status = LB_STATUS_OK;

cleanup:
    pal_io_restore_xfsz(&old_xfsz, xfsz_saved);
    if (fd >= 0) {
        (void)close(fd);
        (void)unlink(path);
    }
    free(write_buf);
    free(fill_buf);
    return status;
}

/* ------------------------------------------------------ operating-system probes */

#define PAL_OS_SYSCALL_WARMUP 1000u
#define PAL_OS_SD_MAX_THREADS 7u
#define PAL_OS_SD_READY_TIMEOUT_NS UINT64_C(1000000000)

#if defined(__APPLE__)
#define PAL_OS_MAP_ANON MAP_ANON
#else
#define PAL_OS_MAP_ANON MAP_ANONYMOUS
#endif

static volatile sig_atomic_t g_pal_os_sig_count = 0;

static void pal_os_sig_handler(int signo)
{
    (void)signo;
    g_pal_os_sig_count++;
}

lb_status_t pal_os_syscall_probe(uint32_t calls, pal_os_syscall_result_t *out)
{
    int fd = -1;
    uint8_t byte = 0x5au;
    uint64_t last = 0u;
    uint64_t start = 0u;
    uint64_t end = 0u;
    uint32_t i = 0u;
    lb_status_t status = LB_STATUS_ERROR;

    if (out == NULL || calls == 0u) {
        return LB_STATUS_INVALID_ARG;
    }
    out->timer_ns = 0u;
    out->syscall_ns = 0u;
    out->calls = 0u;

    fd = open("/dev/null", O_WRONLY);
    if (fd < 0) {
        goto cleanup;
    }

    for (i = 0u; i < PAL_OS_SYSCALL_WARMUP; i++) {
        last = pal_now_ns();
        if (write(fd, &byte, 1u) != 1) {
            goto cleanup;
        }
    }
    PAL_KEEP_INT(last);

    start = pal_now_ns();
    for (i = 0u; i < calls; i++) {
        last = pal_now_ns();
        PAL_BARRIER();
    }
    end = pal_now_ns();
    PAL_KEEP_INT(last);
    out->timer_ns = (end >= start) ? (end - start) : 0u;

    start = pal_now_ns();
    for (i = 0u; i < calls; i++) {
        if (write(fd, &byte, 1u) != 1) {
            goto cleanup;
        }
    }
    end = pal_now_ns();
    out->syscall_ns = (end >= start) ? (end - start) : 0u;
    out->calls = (uint64_t)calls;
    status = LB_STATUS_OK;

cleanup:
    if (fd >= 0) {
        close(fd);
    }
    return status;
}

typedef struct pal_os_pipe_ctx_t {
    int request_fd;
    int response_fd;
    uint32_t rounds;
    uint32_t completed;
} pal_os_pipe_ctx_t;

static void pal_os_pipe_worker(pal_os_pipe_ctx_t *ctx)
{
    uint8_t token = 0u;
    uint32_t i = 0u;

    if (ctx == NULL) {
        return;
    }

    for (i = 0u; i < ctx->rounds; i++) {
        ssize_t count = read(ctx->request_fd, &token, 1u);

        if (count != 1) {
            break;
        }
        token = (uint8_t)(token + 1u);
        count = write(ctx->response_fd, &token, 1u);
        if (count != 1) {
            break;
        }
        ctx->completed++;
    }
}

static void pal_os_pipe_thread_main(void *arg)
{
    pal_os_pipe_worker(arg);
}

lb_status_t pal_os_ctx_thread(uint32_t round_trips, pal_os_ctx_result_t *out)
{
    int request[2] = {-1, -1};
    int response[2] = {-1, -1};
    pal_os_pipe_ctx_t ctx = {0};
    pal_thread_t *thread = NULL;
    uint8_t token = 0u;
    uint64_t start = 0u;
    uint64_t end = 0u;
    uint32_t i = 0u;
    uint32_t completed = 0u;
    lb_status_t status = LB_STATUS_ERROR;

    if (out == NULL || round_trips == 0u) {
        return LB_STATUS_INVALID_ARG;
    }
    out->elapsed_ns = 0u;
    out->switches = 0u;

    if (pipe(request) != 0) {
        goto cleanup;
    }
    if (pipe(response) != 0) {
        goto cleanup;
    }

    ctx.request_fd = request[0];
    ctx.response_fd = response[1];
    ctx.rounds = round_trips;
    ctx.completed = 0u;

    thread = pal_thread_spawn(pal_os_pipe_thread_main, &ctx, -1, false);
    if (thread == NULL) {
        goto cleanup;
    }

    start = pal_now_ns();
    for (i = 0u; i < round_trips; i++) {
        if (write(request[1], &token, 1u) != 1) {
            break;
        }
        if (read(response[0], &token, 1u) != 1) {
            break;
        }
        completed++;
    }
    end = pal_now_ns();

    close(request[1]);
    request[1] = -1;
    if (pal_thread_join(thread) == LB_STATUS_OK) {
        thread = NULL;
    } else {
        goto cleanup;
    }

    if (completed == 0u) {
        goto cleanup;
    }
    out->elapsed_ns = (end >= start) ? (end - start) : 0u;
    out->switches = (uint64_t)completed * 2u;
    status = LB_STATUS_OK;

cleanup:
    if (request[1] >= 0) {
        close(request[1]);
        request[1] = -1;
    }
    if (thread != NULL) {
        (void)pal_thread_join(thread);
    }
    if (request[0] >= 0) {
        close(request[0]);
    }
    if (response[0] >= 0) {
        close(response[0]);
    }
    if (response[1] >= 0) {
        close(response[1]);
    }
    return status;
}

lb_status_t pal_os_ctx_proc(uint32_t round_trips, pal_os_ctx_result_t *out)
{
    int request[2] = {-1, -1};
    int response[2] = {-1, -1};
    pid_t pid = -1;
    uint8_t token = 0u;
    uint64_t start = 0u;
    uint64_t end = 0u;
    uint32_t i = 0u;
    uint32_t completed = 0u;
    int wait_status = 0;
    lb_status_t status = LB_STATUS_ERROR;

    if (out == NULL || round_trips == 0u) {
        return LB_STATUS_INVALID_ARG;
    }
    out->elapsed_ns = 0u;
    out->switches = 0u;

    if (pipe(request) != 0) {
        goto cleanup;
    }
    if (pipe(response) != 0) {
        goto cleanup;
    }

    pid = fork();
    if (pid < 0) {
        goto cleanup;
    }
    if (pid == 0) {
        pal_os_pipe_ctx_t child_ctx = {0};

        close(request[1]);
        close(response[0]);
        child_ctx.request_fd = request[0];
        child_ctx.response_fd = response[1];
        child_ctx.rounds = round_trips;
        pal_os_pipe_worker(&child_ctx);
        _exit(0);
    }

    close(request[0]);
    request[0] = -1;
    close(response[1]);
    response[1] = -1;

    start = pal_now_ns();
    for (i = 0u; i < round_trips; i++) {
        if (write(request[1], &token, 1u) != 1) {
            break;
        }
        if (read(response[0], &token, 1u) != 1) {
            break;
        }
        completed++;
    }
    end = pal_now_ns();

    close(request[1]);
    request[1] = -1;

    while (waitpid(pid, &wait_status, 0) < 0) {
        if (errno != EINTR) {
            goto cleanup;
        }
    }
    pid = -1;

    if (!WIFEXITED(wait_status) || WEXITSTATUS(wait_status) != 0) {
        goto cleanup;
    }
    if (completed == 0u) {
        goto cleanup;
    }

    out->elapsed_ns = (end >= start) ? (end - start) : 0u;
    out->switches = (uint64_t)completed * 2u;
    status = LB_STATUS_OK;

cleanup:
    if (request[1] >= 0) {
        close(request[1]);
        request[1] = -1;
    }
    if (pid > 0) {
        int child_status = 0;

        while (waitpid(pid, &child_status, 0) < 0) {
            if (errno != EINTR) {
                break;
            }
        }
    }
    if (request[0] >= 0) {
        close(request[0]);
    }
    if (response[0] >= 0) {
        close(response[0]);
    }
    if (response[1] >= 0) {
        close(response[1]);
    }
    return status;
}

typedef struct pal_os_wakeup_ctx_t {
    pthread_mutex_t mutex;
    pthread_cond_t cond;
    uint32_t rounds;
    uint32_t completed;
    uint32_t ready;
    uint32_t turn;
    uint32_t stop;
} pal_os_wakeup_ctx_t;

static void pal_os_wakeup_main(void *arg)
{
    pal_os_wakeup_ctx_t *ctx = arg;
    uint32_t i = 0u;

    if (ctx == NULL) {
        return;
    }
    if (pthread_mutex_lock(&ctx->mutex) != 0) {
        return;
    }

    ctx->ready = 1u;
    (void)pthread_cond_signal(&ctx->cond);

    for (i = 0u; i < ctx->rounds; i++) {
        while (ctx->turn != 1u && ctx->stop == 0u) {
            if (pthread_cond_wait(&ctx->cond, &ctx->mutex) != 0) {
                ctx->stop = 1u;
                break;
            }
        }
        if (ctx->stop != 0u) {
            break;
        }
        ctx->turn = 0u;
        ctx->completed++;
        (void)pthread_cond_signal(&ctx->cond);
    }

    (void)pthread_mutex_unlock(&ctx->mutex);
}

lb_status_t pal_os_wakeup(uint32_t round_trips, pal_os_wakeup_result_t *out)
{
    pal_os_wakeup_ctx_t ctx = {0};
    pal_thread_t *thread = NULL;
    bool mutex_ready = false;
    bool cond_ready = false;
    uint64_t start = 0u;
    uint64_t end = 0u;
    uint32_t i = 0u;
    uint32_t completed = 0u;
    lb_status_t status = LB_STATUS_ERROR;

    if (out == NULL || round_trips == 0u) {
        return LB_STATUS_INVALID_ARG;
    }
    out->elapsed_ns = 0u;
    out->wakeups = 0u;

    ctx.rounds = round_trips;
    if (pthread_mutex_init(&ctx.mutex, NULL) != 0) {
        goto cleanup;
    }
    mutex_ready = true;
    if (pthread_cond_init(&ctx.cond, NULL) != 0) {
        goto cleanup;
    }
    cond_ready = true;

    thread = pal_thread_spawn(pal_os_wakeup_main, &ctx, -1, false);
    if (thread == NULL) {
        goto cleanup;
    }

    if (pthread_mutex_lock(&ctx.mutex) != 0) {
        goto cleanup;
    }
    while (ctx.ready == 0u && ctx.stop == 0u) {
        if (pthread_cond_wait(&ctx.cond, &ctx.mutex) != 0) {
            ctx.stop = 1u;
            break;
        }
    }

    start = pal_now_ns();
    for (i = 0u; i < round_trips; i++) {
        ctx.turn = 1u;
        (void)pthread_cond_signal(&ctx.cond);
        while (ctx.turn != 0u && ctx.stop == 0u) {
            if (pthread_cond_wait(&ctx.cond, &ctx.mutex) != 0) {
                ctx.stop = 1u;
                break;
            }
        }
        if (ctx.stop != 0u || ctx.turn != 0u) {
            break;
        }
        completed++;
    }
    end = pal_now_ns();

    ctx.stop = 1u;
    (void)pthread_cond_signal(&ctx.cond);
    (void)pthread_mutex_unlock(&ctx.mutex);

    if (pal_thread_join(thread) == LB_STATUS_OK) {
        thread = NULL;
    } else {
        goto cleanup;
    }

    if (completed == 0u) {
        goto cleanup;
    }
    out->elapsed_ns = (end >= start) ? (end - start) : 0u;
    out->wakeups = (uint64_t)completed * 2u;
    status = LB_STATUS_OK;

cleanup:
    if (thread != NULL) {
        if (pthread_mutex_lock(&ctx.mutex) == 0) {
            ctx.stop = 1u;
            (void)pthread_cond_signal(&ctx.cond);
            (void)pthread_mutex_unlock(&ctx.mutex);
        }
        (void)pal_thread_join(thread);
    }
    if (cond_ready) {
        (void)pthread_cond_destroy(&ctx.cond);
    }
    if (mutex_ready) {
        (void)pthread_mutex_destroy(&ctx.mutex);
    }
    return status;
}

typedef struct pal_os_sd_ctx_t {
    const volatile uint8_t *page;
    uint32_t *stop;
    uint32_t *ready;
    uint32_t index;
    uint64_t sink;
} pal_os_sd_ctx_t;

static void pal_os_sd_worker(void *arg)
{
    pal_os_sd_ctx_t *ctx = arg;
    uint64_t sum = 0u;

    if (ctx == NULL) {
        return;
    }

    pal_atomic_store_u32(&ctx->ready[ctx->index], 1u);
    while (pal_atomic_load_u32_relaxed(ctx->stop) == 0u) {
        sum += (uint64_t)ctx->page[1];
    }
    ctx->sink = sum;
}

static bool pal_os_sd_flip_loop(uint8_t *page, volatile uint8_t *vpage, size_t page_size,
                                uint32_t iterations, uint64_t *elapsed_ns, uint64_t *ops)
{
    uint32_t i = 0u;
    uint32_t completed = 0u;
    uint64_t start = 0u;
    uint64_t end = 0u;

    start = pal_now_ns();
    for (i = 0u; i < iterations; i++) {
        if (mprotect(page, page_size, PROT_READ) != 0) {
            break;
        }
        (void)vpage[0];
        if (mprotect(page, page_size, PROT_READ | PROT_WRITE) != 0) {
            break;
        }
        vpage[0] = (uint8_t)(vpage[0] + 1u);
        completed++;
    }
    end = pal_now_ns();

    if (completed == 0u) {
        return false;
    }
    *elapsed_ns = (end >= start) ? (end - start) : 0u;
    *ops = (uint64_t)completed * 2u;
    return true;
}

lb_status_t pal_os_shootdown(uint32_t iterations, pal_os_shootdown_result_t *out)
{
    const size_t page_size = pal_page_size();
    const uint32_t cpu_count = pal_cpu_count();
    void *mapping = MAP_FAILED;
    size_t mapping_size = 0u;
    uint8_t *page = NULL;
    volatile uint8_t *vpage = NULL;
    uint32_t stop = 0u;
    uint32_t ready[PAL_OS_SD_MAX_THREADS] = {0};
    pal_os_sd_ctx_t contexts[PAL_OS_SD_MAX_THREADS] = {0};
    pal_thread_t *threads[PAL_OS_SD_MAX_THREADS] = {0};
    uint32_t background = 0u;
    uint32_t i = 0u;
    uint64_t deadline = 0u;
    lb_status_t status = LB_STATUS_ERROR;

    if (out == NULL || iterations == 0u) {
        return LB_STATUS_INVALID_ARG;
    }
    out->single_ns = 0u;
    out->single_ops = 0u;
    out->multi_ns = 0u;
    out->multi_ops = 0u;
    out->background_threads = 0u;
    out->multi_skipped = false;

    if (page_size < 2u || (page_size & (page_size - 1u)) != 0u || page_size > (SIZE_MAX / 2u)) {
        return LB_STATUS_ERROR;
    }

    /*
     * mprotect() only accepts whole pages. Allocate the probe page with mmap()
     * directly instead of pal_mem_alloc(), whose malloc() fallback could place
     * it inside a heap arena and make mprotect() revoke access to unrelated
     * allocations that share the page.
     */
    mapping_size = page_size * 2u;
    mapping =
        mmap(NULL, mapping_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | PAL_OS_MAP_ANON, -1, 0);
    if (mapping == MAP_FAILED) {
        goto cleanup;
    }
    page = (uint8_t *)(((uintptr_t)mapping + (uintptr_t)page_size - 1u) &
                       ~((uintptr_t)page_size - 1u));
    vpage = page;
    vpage[0] = 0x5au;
    vpage[1] = 0xa5u;

    if (!pal_os_sd_flip_loop(page, vpage, page_size, iterations, &out->single_ns,
                             &out->single_ops)) {
        goto cleanup;
    }

    if (cpu_count < 2u) {
        out->multi_skipped = true;
        status = LB_STATUS_OK;
        goto cleanup;
    }

    background = cpu_count - 1u;
    if (background > PAL_OS_SD_MAX_THREADS) {
        background = PAL_OS_SD_MAX_THREADS;
    }
    out->background_threads = background;

    for (i = 0u; i < background; i++) {
        contexts[i].page = vpage;
        contexts[i].stop = &stop;
        contexts[i].ready = ready;
        contexts[i].index = i;
        contexts[i].sink = 0u;
        threads[i] = pal_thread_spawn(pal_os_sd_worker, &contexts[i], -1, false);
        if (threads[i] == NULL) {
            goto cleanup;
        }
    }

    deadline = pal_now_ns() + PAL_OS_SD_READY_TIMEOUT_NS;
    for (i = 0u; i < background; i++) {
        while (pal_atomic_load_u32(&ready[i]) == 0u && pal_now_ns() < deadline) {
            /* Wait for the worker to enter its page-access loop. */
        }
        if (pal_atomic_load_u32(&ready[i]) == 0u) {
            goto cleanup;
        }
    }

    if (!pal_os_sd_flip_loop(page, vpage, page_size, iterations, &out->multi_ns, &out->multi_ops)) {
        goto cleanup;
    }
    status = LB_STATUS_OK;

cleanup:
    pal_atomic_store_u32(&stop, 1u);
    for (i = 0u; i < PAL_OS_SD_MAX_THREADS; i++) {
        if (threads[i] != NULL) {
            (void)pal_thread_join(threads[i]);
            threads[i] = NULL;
        }
    }
    if (mapping != MAP_FAILED) {
        (void)munmap(mapping, mapping_size);
    }
    return status;
}

lb_status_t pal_os_fork_once(uint32_t forks, pal_os_fork_result_t *out)
{
    uint64_t start = 0u;
    uint64_t end = 0u;
    uint32_t i = 0u;
    uint32_t completed = 0u;
    lb_status_t status = LB_STATUS_ERROR;

    if (out == NULL || forks == 0u) {
        return LB_STATUS_INVALID_ARG;
    }
    out->elapsed_ns = 0u;
    out->forks = 0u;

    start = pal_now_ns();
    for (i = 0u; i < forks; i++) {
        const pid_t pid = fork();
        int wait_status = 0;

        if (pid < 0) {
            goto cleanup;
        }
        if (pid == 0) {
            _exit(0);
        }
        while (waitpid(pid, &wait_status, 0) < 0) {
            if (errno != EINTR) {
                goto cleanup;
            }
        }
        if (!WIFEXITED(wait_status) || WEXITSTATUS(wait_status) != 0) {
            goto cleanup;
        }
        completed++;
    }
    end = pal_now_ns();

    out->elapsed_ns = (end >= start) ? (end - start) : 0u;
    out->forks = (uint64_t)completed;
    status = LB_STATUS_OK;

cleanup:
    return status;
}

lb_status_t pal_os_sig_roundtrip(uint32_t signals, pal_os_sig_result_t *out)
{
    struct sigaction action = {0};
    struct sigaction previous = {0};
    sigset_t sigusr1 = {0};
    sigset_t previous_mask = {0};
    uint64_t start = 0u;
    uint64_t end = 0u;
    uint32_t i = 0u;
    uint32_t completed = 0u;
    bool installed = false;
    bool mask_saved = false;
    lb_status_t status = LB_STATUS_ERROR;

    if (out == NULL || signals == 0u) {
        return LB_STATUS_INVALID_ARG;
    }
    out->elapsed_ns = 0u;
    out->signals = 0u;

    action.sa_handler = pal_os_sig_handler;
    if (sigemptyset(&action.sa_mask) != 0) {
        goto cleanup;
    }
    action.sa_flags = 0;
    if (sigaction(SIGUSR1, &action, &previous) != 0) {
        goto cleanup;
    }
    installed = true;
    g_pal_os_sig_count = 0;

    /*
     * A caller may have blocked SIGUSR1 for its own purposes. Unblock it for
     * the duration of the probe so pthread_kill() actually delivers, then put
     * the original mask back on every exit path.
     */
    if (sigemptyset(&sigusr1) != 0 || sigaddset(&sigusr1, SIGUSR1) != 0) {
        goto cleanup;
    }
    if (pthread_sigmask(SIG_UNBLOCK, &sigusr1, &previous_mask) != 0) {
        goto cleanup;
    }
    mask_saved = true;

    start = pal_now_ns();
    for (i = 0u; i < signals; i++) {
        if (pthread_kill(pthread_self(), SIGUSR1) != 0) {
            break;
        }
        completed++;
    }
    end = pal_now_ns();

    if (pthread_sigmask(SIG_SETMASK, &previous_mask, NULL) != 0) {
        goto cleanup;
    }
    mask_saved = false;

    if (sigaction(SIGUSR1, &previous, NULL) != 0) {
        goto cleanup;
    }
    installed = false;

    if (completed == 0u || g_pal_os_sig_count == 0) {
        goto cleanup;
    }
    out->elapsed_ns = (end >= start) ? (end - start) : 0u;
    out->signals = (uint64_t)completed;
    status = LB_STATUS_OK;

cleanup:
    if (mask_saved) {
        (void)pthread_sigmask(SIG_SETMASK, &previous_mask, NULL);
    }
    if (installed) {
        (void)sigaction(SIGUSR1, &previous, NULL);
    }
    return status;
}

lb_status_t pal_os_sleep_us(uint32_t target_us, uint32_t samples, uint64_t *samples_ns,
                            size_t capacity, size_t *out_count)
{
    uint32_t i = 0u;

    if (target_us == 0u || samples == 0u || samples_ns == NULL || out_count == NULL ||
        capacity < (size_t)samples) {
        return LB_STATUS_INVALID_ARG;
    }
    *out_count = 0u;

    for (i = 0u; i < samples; i++) {
        struct timespec request = {0, 0};
        struct timespec remaining = {0, 0};
        const uint64_t start = pal_now_ns();
        uint64_t end = 0u;

        request.tv_sec = (time_t)(target_us / 1000000u);
        request.tv_nsec = (long)((target_us % 1000000u) * 1000u);
        while (nanosleep(&request, &remaining) != 0) {
            if (errno != EINTR) {
                return LB_STATUS_ERROR;
            }
            request = remaining;
        }
        end = pal_now_ns();
        samples_ns[i] = (end >= start) ? (end - start) : 0u;
        (*out_count)++;
    }
    return LB_STATUS_OK;
}

#if !defined(__linux__)
/* The stub never writes through samples_ns; the signature must match Linux. */
/* cppcheck-suppress constParameterPointer */
lb_status_t pal_os_swap_probe(size_t max_pages, uint64_t *samples_ns, size_t capacity,
                              size_t *out_count, pal_os_swap_result_t *out)
{
    if (out_count != NULL) {
        *out_count = 0u;
    }
    if (out != NULL) {
        *out = (pal_os_swap_result_t){0};
    }
    if (max_pages == 0u || samples_ns == NULL || out_count == NULL || out == NULL ||
        capacity < max_pages) {
        return LB_STATUS_INVALID_ARG;
    }
    return LB_STATUS_UNSUPPORTED;
}

lb_status_t pal_numa_topology(pal_numa_topo_t *out)
{
    if (out == NULL) {
        return LB_STATUS_INVALID_ARG;
    }
    *out = (pal_numa_topo_t){0};
    return LB_STATUS_UNSUPPORTED;
}

lb_status_t pal_numa_alloc_on_node(size_t size, int32_t node_id, uint32_t flags, pal_mem_t **out)
{
    if (out != NULL) {
        *out = NULL;
    }
    if (out == NULL || size == 0u || node_id < 0) {
        return LB_STATUS_INVALID_ARG;
    }
    (void)flags;
    return LB_STATUS_UNSUPPORTED;
}

lb_status_t pal_numa_set_membind(int32_t node_id)
{
    if (node_id < 0) {
        return LB_STATUS_INVALID_ARG;
    }
    return LB_STATUS_UNSUPPORTED;
}

lb_status_t pal_numa_reset_membind(void)
{
    return LB_STATUS_UNSUPPORTED;
}

lb_status_t pal_numa_current_node(int32_t *node_out)
{
    if (node_out != NULL) {
        *node_out = -1;
    }
    if (node_out == NULL) {
        return LB_STATUS_INVALID_ARG;
    }
    return LB_STATUS_UNSUPPORTED;
}
#endif /* !__linux__ */

/*
 * Platform-neutral fallbacks. Linux and macOS provide their own
 * implementations; this block keeps a plain POSIX target buildable.
 */
#if !defined(__linux__) && !defined(__APPLE__)

uint64_t pal_now_ns(void)
{
    struct timespec ts = {0, 0};

    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0u;
    }
    return (uint64_t)ts.tv_sec * UINT64_C(1000000000) + (uint64_t)ts.tv_nsec;
}

uint64_t pal_total_ram_bytes(void)
{
#if defined(_SC_PHYS_PAGES) && defined(_SC_PAGESIZE)
    const long pages = sysconf(_SC_PHYS_PAGES);
    const long page = sysconf(_SC_PAGESIZE);
    uint64_t count = 0u;
    uint64_t bytes_per_page = 0u;

    if (pages <= 0 || page <= 0) {
        return 0u;
    }

    count = (uint64_t)pages;
    bytes_per_page = (uint64_t)page;
    if (count > (UINT64_MAX / bytes_per_page)) {
        return UINT64_MAX;
    }
    return count * bytes_per_page;
#else
    return 0u;
#endif
}

uint32_t pal_cpu_count(void)
{
    long count = -1;

#if defined(_SC_NPROCESSORS_ONLN)
    count = sysconf(_SC_NPROCESSORS_ONLN);
#endif
    if (count <= 0) {
        return 1u;
    }
    if ((uint64_t)count > (uint64_t)UINT32_MAX) {
        return UINT32_MAX;
    }
    return (uint32_t)count;
}

lb_status_t pal_cpu_list(int32_t *cpus, size_t capacity, size_t *out_count)
{
    size_t count = 0u;
    size_t i = 0u;

    if (out_count != NULL) {
        *out_count = 0u;
    }
    if (cpus == NULL || capacity == 0u || out_count == NULL) {
        return LB_STATUS_INVALID_ARG;
    }

    count = (size_t)pal_cpu_count();
    if (count > capacity) {
        count = capacity;
    }
    for (i = 0u; i < count; i++) {
        cpus[i] = (int32_t)i;
    }
    *out_count = count;
    return LB_STATUS_OK;
}

lb_thp_mode_t pal_thp_mode(void)
{
    return LB_THP_UNSUPPORTED;
}

lb_status_t pal_pin_cpu(int32_t cpu_id)
{
    (void)cpu_id;
    return LB_STATUS_UNSUPPORTED;
}

lb_status_t pal_set_qos(bool high_perf)
{
    (void)high_perf;
    return LB_STATUS_UNSUPPORTED;
}

bool pal_pin_supported(void)
{
    return false;
}

bool pal_ilp_scaling_expected(void)
{
    return true;
}

pal_mem_t *pal_mem_alloc(size_t size, uint32_t flags)
{
    pal_mem_t *mem = NULL;
    void *base = NULL;

    if (size == 0u) {
        return NULL;
    }
    (void)flags;

    mem = malloc(sizeof(*mem));
    if (mem == NULL) {
        goto cleanup;
    }

    base = malloc(size);
    if (base == NULL) {
        goto cleanup;
    }

    mem->base = base;
    mem->mapped_size = 0u;
    mem->size = size;
    mem->thp_active = false;
    return mem;

cleanup:
    free(base);
    free(mem);
    return NULL;
}

lb_status_t pal_platform_ipc_unfair_uncontended(uint32_t iterations, uint64_t *elapsed_ns,
                                                uint64_t *ops)
{
    (void)iterations;
    if (elapsed_ns != NULL) {
        *elapsed_ns = 0u;
    }
    if (ops != NULL) {
        *ops = 0u;
    }
    return LB_STATUS_UNSUPPORTED;
}

lb_status_t pal_platform_ipc_futex_contended(uint32_t round_trips, uint64_t *elapsed_ns,
                                             uint64_t *handoffs)
{
    (void)round_trips;
    if (elapsed_ns != NULL) {
        *elapsed_ns = 0u;
    }
    if (handoffs != NULL) {
        *handoffs = 0u;
    }
    return LB_STATUS_UNSUPPORTED;
}

lb_status_t pal_platform_ipc_dispatch_contended(uint32_t round_trips, uint64_t *elapsed_ns,
                                                uint64_t *handoffs)
{
    (void)round_trips;
    if (elapsed_ns != NULL) {
        *elapsed_ns = 0u;
    }
    if (handoffs != NULL) {
        *handoffs = 0u;
    }
    return LB_STATUS_UNSUPPORTED;
}

lb_status_t pal_platform_ipc_eventfd_msg(uint32_t round_trips, size_t bytes, uint64_t *elapsed_ns,
                                         uint64_t *messages)
{
    (void)round_trips;
    (void)bytes;
    if (elapsed_ns != NULL) {
        *elapsed_ns = 0u;
    }
    if (messages != NULL) {
        *messages = 0u;
    }
    return LB_STATUS_UNSUPPORTED;
}

#endif /* !__linux__ && !__APPLE__ */

void pal_hostname(char *out, size_t capacity)
{
    if (out == NULL || capacity == 0u) {
        return;
    }
    if (gethostname(out, capacity) != 0) {
        (void)snprintf(out, capacity, "unknown");
        return;
    }
    out[capacity - 1u] = '\0';
    if (out[0] == '\0') {
        (void)snprintf(out, capacity, "unknown");
    }
}

/*
 * clock_gettime(CLOCK_REALTIME) arrived in macOS 10.12. Keep the legacy
 * (10.7) deployment target on gettimeofday() without downgrading the modern
 * path on Linux and current macOS.
 */
#if defined(__APPLE__) && defined(__MAC_OS_X_VERSION_MIN_REQUIRED)
#if __MAC_OS_X_VERSION_MIN_REQUIRED < 101200
#define PAL_REALTIME_USE_GETTIMEOFDAY 1
#endif
#endif
#ifndef PAL_REALTIME_USE_GETTIMEOFDAY
#define PAL_REALTIME_USE_GETTIMEOFDAY 0
#endif

static int pal_realtime_seconds(time_t *sec_out)
{
#if PAL_REALTIME_USE_GETTIMEOFDAY
    struct timeval tv = {0, 0};

    if (gettimeofday(&tv, NULL) != 0) {
        return -1;
    }
    *sec_out = tv.tv_sec;
#else
    struct timespec ts = {0, 0};

    if (clock_gettime(CLOCK_REALTIME, &ts) != 0) {
        return -1;
    }
    *sec_out = ts.tv_sec;
#endif
    return 0;
}

void pal_timestamp_utc(char *out, size_t capacity)
{
    struct tm utc_tm = {0};
    time_t sec = 0;

    if (out == NULL || capacity == 0u) {
        return;
    }
    if (pal_realtime_seconds(&sec) != 0) {
        (void)snprintf(out, capacity, "unknown");
        return;
    }
    if (gmtime_r(&sec, &utc_tm) == NULL ||
        strftime(out, capacity, "%Y-%m-%dT%H:%M:%SZ", &utc_tm) == 0u) {
        (void)snprintf(out, capacity, "unknown");
    }
}

void pal_run_id(char *out, size_t capacity)
{
    time_t sec = 0;
    uint64_t mono = pal_now_ns();

    if (out == NULL || capacity == 0u) {
        return;
    }
    (void)pal_realtime_seconds(&sec);
    (void)snprintf(out, capacity, "%lld-%ld-%06lx", (long long)sec, (long)getpid(),
                   (unsigned long)(mono & UINT64_C(0xffffff)));
}

#if !defined(__linux__) && !defined(__APPLE__)
uint64_t pal_l2_cache_bytes_hint(int32_t cpu_id)
{
    (void)cpu_id;
    return 0u;
}

uint64_t pal_l3_cache_bytes_hint(int32_t cpu_id)
{
    (void)cpu_id;
    return 0u;
}
#endif
