/* SPDX-License-Identifier: GPL-3.0 */

/* NOLINTBEGIN(bugprone-reserved-identifier, readability-identifier-naming) */
#define _DARWIN_C_SOURCE 1
/* NOLINTEND(bugprone-reserved-identifier, readability-identifier-naming) */

#include <errno.h>
#include <fcntl.h>
#include <semaphore.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <Availability.h>
#include <dispatch/dispatch.h>
#include <mach/kern_return.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include <sys/mman.h>
#include <sys/sysctl.h>
#include <sys/types.h>

#include "pal/compiler.h"
#include "pal/pal.h"
#include "pal_internal.h"

/*
 * Split post-10.7 APIs on the deployment target. The legacy build targets
 * macOS 10.7, so it must not reference QoS (10.10) or os_unfair_lock (10.12)
 * symbols that do not exist at runtime there.
 */
#if defined(__MAC_OS_X_VERSION_MIN_REQUIRED) && __MAC_OS_X_VERSION_MIN_REQUIRED >= 101000
#define PAL_MACOS_HAVE_QOS 1
#else
#define PAL_MACOS_HAVE_QOS 0
#endif

#if defined(__MAC_OS_X_VERSION_MIN_REQUIRED) && __MAC_OS_X_VERSION_MIN_REQUIRED >= 101200
#define PAL_MACOS_HAVE_UNFAIR_LOCK 1
#else
#define PAL_MACOS_HAVE_UNFAIR_LOCK 0
#endif

#if PAL_MACOS_HAVE_QOS
#include <pthread/qos.h>
#endif

#if PAL_MACOS_HAVE_UNFAIR_LOCK
#include <os/lock.h>
#endif

static mach_timebase_info_data_t g_pal_macos_timebase = {1u, 1u};
static pthread_once_t g_pal_macos_timebase_once = PTHREAD_ONCE_INIT;

static void pal_macos_timebase_init(void)
{
    if (mach_timebase_info(&g_pal_macos_timebase) != KERN_SUCCESS ||
        g_pal_macos_timebase.denom == 0u) {
        g_pal_macos_timebase.numer = 1u;
        g_pal_macos_timebase.denom = 1u;
    }
}

uint64_t pal_now_ns(void)
{
    const uint64_t ticks = mach_absolute_time();
    uint64_t numer = 0u;
    uint64_t denom = 0u;
    uint64_t quotient = 0u;
    uint64_t remainder = 0u;

    /*
     * mach_timebase_info is immutable after the first successful fill, but the
     * lazy initialization must be thread-safe: "topo" and "os shootdown" call
     * pal_now_ns() from several freshly spawned threads at once.
     */
    (void)pthread_once(&g_pal_macos_timebase_once, pal_macos_timebase_init);

    numer = (uint64_t)g_pal_macos_timebase.numer;
    denom = (uint64_t)g_pal_macos_timebase.denom;

    /* Split the conversion to avoid overflowing ticks * numer. */
    quotient = ticks / denom;
    remainder = ticks % denom;
    return quotient * numer + (remainder * numer) / denom;
}

uint64_t pal_total_ram_bytes(void)
{
    uint64_t value = 0u;
    size_t len = sizeof(value);

    if (sysctlbyname("hw.memsize", &value, &len, NULL, 0) != 0) {
        return 0u;
    }
    return value;
}

bool pal_is_virtualized(void)
{
    int32_t present = 0;
    size_t len = sizeof(present);

    if (sysctlbyname("kern.hv_vmm_present", &present, &len, NULL, 0) != 0) {
        return false;
    }
    return present != 0;
}

uint32_t pal_cpu_count(void)
{
    int32_t count = 0;
    size_t len = sizeof(count);

    if (sysctlbyname("hw.ncpu", &count, &len, NULL, 0) != 0) {
        return 1u;
    }
    if (count <= 0) {
        return 1u;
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
    /* macOS does not expose a stable per-thread hard affinity API. */
    (void)cpu_id;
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

lb_status_t pal_set_qos(bool high_perf)
{
#if PAL_MACOS_HAVE_QOS
    qos_class_t qos = QOS_CLASS_BACKGROUND;
    int rc = 0;

    if (high_perf) {
        qos = QOS_CLASS_USER_INTERACTIVE;
    }

    rc = pthread_set_qos_class_self_np(qos, 0);
    if (rc != 0) {
        return LB_STATUS_UNSUPPORTED;
    }
    return LB_STATUS_OK;
#else
    (void)high_perf;
    return LB_STATUS_UNSUPPORTED;
#endif
}

pal_mem_t *pal_mem_alloc(size_t size, uint32_t flags)
{
    pal_mem_t *mem = NULL;
    void *base = NULL;
    size_t mapped_size = 0u;
    const size_t page = pal_page_size();

    if (size == 0u) {
        return NULL;
    }
    (void)flags;
    if (page == 0u || size > (SIZE_MAX - (page - 1u))) {
        return NULL;
    }
    mapped_size = ((size + page - 1u) / page) * page;

    base = mmap(NULL, mapped_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (base == MAP_FAILED) {
        mapped_size = 0u;
        base = malloc(size);
        if (base == NULL) {
            goto cleanup;
        }
    }

    mem = malloc(sizeof(*mem));
    if (mem == NULL) {
        goto cleanup;
    }

    mem->base = base;
    mem->mapped_size = mapped_size;
    mem->size = size;
    mem->thp_active = false;
    return mem;

cleanup:
    if (mapped_size > 0u) {
        (void)munmap(base, mapped_size);
    } else {
        free(base);
    }
    return NULL;
}

/* --------------------------------------------------------------- IPC probes */

#define PAL_MACOS_SEM_NAME_MAX 32u
#define PAL_MACOS_SEM_RETRIES 64u
#define PAL_MACOS_IPC_WARMUP_OPS 1000u

static sem_t *pal_macos_sem_create(unsigned int value)
{
    static uint32_t sequence = 0u;
    uint32_t attempt = 0u;

    for (attempt = 0u; attempt < PAL_MACOS_SEM_RETRIES; attempt++) {
        const uint32_t id = pal_atomic_fetch_add_u32(&sequence, 1u);
        char name[PAL_MACOS_SEM_NAME_MAX] = {0};
        const int written =
            snprintf(name, sizeof(name), "/lb%x_%u", (unsigned)getpid(), (unsigned)id);
        sem_t *sem = NULL;

        if (written < 0 || (size_t)written >= sizeof(name)) {
            return SEM_FAILED;
        }
        sem = sem_open(name, O_CREAT | O_EXCL, (mode_t)0600, value);
        if (sem != SEM_FAILED) {
            (void)sem_unlink(name);
            return sem;
        }
        if (errno != EEXIST) {
            return SEM_FAILED;
        }
    }
    return SEM_FAILED;
}

static bool pal_macos_sem_wait_intr(sem_t *sem)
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
    sem_t *sem = NULL;
    uint64_t start = 0u;
    uint64_t end = 0u;
    uint32_t i = 0u;

    sem = pal_macos_sem_create(1u);
    if (sem == SEM_FAILED) {
        return LB_STATUS_ERROR;
    }
    for (i = 0u; i < PAL_MACOS_IPC_WARMUP_OPS; i++) {
        if (!pal_macos_sem_wait_intr(sem)) {
            (void)sem_close(sem);
            return LB_STATUS_ERROR;
        }
        (void)sem_post(sem);
    }

    start = pal_now_ns();
    for (i = 0u; i < iterations; i++) {
        if (!pal_macos_sem_wait_intr(sem)) {
            break;
        }
        (void)sem_post(sem);
        PAL_BARRIER();
    }
    end = pal_now_ns();
    (void)sem_close(sem);

    if (i == 0u) {
        return LB_STATUS_ERROR;
    }
    *elapsed_ns = (end >= start) ? (end - start) : 0u;
    *ops = (uint64_t)i;
    return LB_STATUS_OK;
}

typedef struct pal_macos_sem_ctx_t {
    sem_t *ab;
    sem_t *ba;
    uint32_t rounds;
    uint32_t ready;
    uint32_t stop;
} pal_macos_sem_ctx_t;

static void pal_macos_sem_worker(void *arg)
{
    pal_macos_sem_ctx_t *ctx = arg;
    uint32_t i = 0u;

    if (ctx == NULL) {
        return;
    }
    pal_atomic_store_u32_release(&ctx->ready, 1u);
    for (i = 0u; i < ctx->rounds; i++) {
        if (!pal_macos_sem_wait_intr(ctx->ab)) {
            pal_atomic_store_u32_release(&ctx->stop, 1u);
            (void)sem_post(ctx->ba);
            break;
        }
        if (pal_atomic_load_u32_acquire(&ctx->stop) != 0u) {
            break;
        }
        if (sem_post(ctx->ba) != 0) {
            pal_atomic_store_u32_release(&ctx->stop, 1u);
            break;
        }
    }
}

lb_status_t pal_platform_ipc_sem_contended(uint32_t round_trips, uint64_t *elapsed_ns,
                                           uint64_t *handoffs)
{
    pal_macos_sem_ctx_t ctx = {0};
    pal_thread_t *thread = NULL;
    uint64_t start = 0u;
    uint64_t end = 0u;
    uint32_t completed = 0u;
    uint32_t i = 0u;
    lb_status_t status = LB_STATUS_ERROR;

    ctx.ba = SEM_FAILED;
    ctx.ab = pal_macos_sem_create(0u);
    if (ctx.ab == SEM_FAILED) {
        goto cleanup;
    }
    ctx.ba = pal_macos_sem_create(0u);
    if (ctx.ba == SEM_FAILED) {
        goto cleanup;
    }
    ctx.rounds = round_trips;

    thread = pal_thread_spawn(pal_macos_sem_worker, &ctx, -1, false);
    if (thread == NULL) {
        goto cleanup;
    }
    while (pal_atomic_load_u32_acquire(&ctx.ready) == 0u) {
        /* Wait for the worker to enter its wait/post loop. */
    }

    start = pal_now_ns();
    for (i = 0u; i < round_trips; i++) {
        if (sem_post(ctx.ab) != 0) {
            break;
        }
        if (!pal_macos_sem_wait_intr(ctx.ba)) {
            break;
        }
        if (pal_atomic_load_u32_acquire(&ctx.stop) != 0u) {
            break;
        }
        completed++;
    }
    end = pal_now_ns();

    pal_atomic_store_u32_release(&ctx.stop, 1u);
    (void)sem_post(ctx.ab);
    (void)sem_post(ctx.ba);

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
        if (ctx.ab != SEM_FAILED) {
            (void)sem_post(ctx.ab);
        }
        if (ctx.ba != SEM_FAILED) {
            (void)sem_post(ctx.ba);
        }
        (void)pal_thread_join(thread);
    }
    if (ctx.ba != NULL && ctx.ba != SEM_FAILED) {
        (void)sem_close(ctx.ba);
    }
    if (ctx.ab != NULL && ctx.ab != SEM_FAILED) {
        (void)sem_close(ctx.ab);
    }
    return status;
}

lb_status_t pal_platform_ipc_unfair_uncontended(uint32_t iterations, uint64_t *elapsed_ns,
                                                uint64_t *ops)
{
#if PAL_MACOS_HAVE_UNFAIR_LOCK
    os_unfair_lock lock = OS_UNFAIR_LOCK_INIT;
    uint64_t start = 0u;
    uint64_t end = 0u;
    uint32_t i = 0u;

    for (i = 0u; i < PAL_MACOS_IPC_WARMUP_OPS; i++) {
        os_unfair_lock_lock(&lock);
        PAL_BARRIER();
        os_unfair_lock_unlock(&lock);
        PAL_BARRIER();
    }

    start = pal_now_ns();
    for (i = 0u; i < iterations; i++) {
        os_unfair_lock_lock(&lock);
        PAL_BARRIER();
        os_unfair_lock_unlock(&lock);
        PAL_BARRIER();
    }
    end = pal_now_ns();

    if (i == 0u) {
        return LB_STATUS_ERROR;
    }
    *elapsed_ns = (end >= start) ? (end - start) : 0u;
    *ops = (uint64_t)i;
    return LB_STATUS_OK;
#else
    (void)iterations;
    if (elapsed_ns != NULL) {
        *elapsed_ns = 0u;
    }
    if (ops != NULL) {
        *ops = 0u;
    }
    return LB_STATUS_UNSUPPORTED;
#endif
}

typedef struct pal_macos_dispatch_ctx_t {
    dispatch_semaphore_t ab;
    dispatch_semaphore_t ba;
    uint32_t posted[2];
    uint32_t waited[2];
    uint32_t ready;
    uint32_t stop;
} pal_macos_dispatch_ctx_t;

static void pal_macos_dispatch_balance(dispatch_semaphore_t sem, uint32_t posted, uint32_t waited)
{
    if (posted > waited) {
        uint32_t diff = posted - waited;

        while (diff > 0u) {
            (void)dispatch_semaphore_wait(sem, DISPATCH_TIME_FOREVER);
            diff--;
        }
    } else if (waited > posted) {
        uint32_t diff = waited - posted;

        while (diff > 0u) {
            (void)dispatch_semaphore_signal(sem);
            diff--;
        }
    }
}

static void pal_macos_dispatch_worker(void *arg)
{
    pal_macos_dispatch_ctx_t *ctx = arg;

    if (ctx == NULL) {
        return;
    }
    pal_atomic_store_u32_release(&ctx->ready, 1u);
    for (;;) {
        if (pal_atomic_load_u32_acquire(&ctx->stop) != 0u) {
            break;
        }
        if (dispatch_semaphore_wait(ctx->ab, DISPATCH_TIME_FOREVER) != 0) {
            pal_atomic_store_u32_release(&ctx->stop, 1u);
            (void)dispatch_semaphore_signal(ctx->ba);
            (void)pal_atomic_fetch_add_u32(&ctx->posted[1], 1u);
            break;
        }
        (void)pal_atomic_fetch_add_u32(&ctx->waited[0], 1u);
        if (pal_atomic_load_u32_acquire(&ctx->stop) != 0u) {
            break;
        }
        (void)dispatch_semaphore_signal(ctx->ba);
        (void)pal_atomic_fetch_add_u32(&ctx->posted[1], 1u);
    }
}

lb_status_t pal_platform_ipc_dispatch_contended(uint32_t round_trips, uint64_t *elapsed_ns,
                                                uint64_t *handoffs)
{
    pal_macos_dispatch_ctx_t ctx = {0};
    pal_thread_t *thread = NULL;
    uint64_t start = 0u;
    uint64_t end = 0u;
    uint32_t completed = 0u;
    uint32_t i = 0u;
    lb_status_t status = LB_STATUS_ERROR;

    ctx.ab = dispatch_semaphore_create(0);
    if (ctx.ab == NULL) {
        goto cleanup;
    }
    ctx.ba = dispatch_semaphore_create(0);
    if (ctx.ba == NULL) {
        goto cleanup;
    }

    thread = pal_thread_spawn(pal_macos_dispatch_worker, &ctx, -1, false);
    if (thread == NULL) {
        goto cleanup;
    }
    while (pal_atomic_load_u32_acquire(&ctx.ready) == 0u) {
        /* Wait for the worker to enter its semaphore loop. */
    }

    start = pal_now_ns();
    for (i = 0u; i < round_trips; i++) {
        (void)dispatch_semaphore_signal(ctx.ab);
        (void)pal_atomic_fetch_add_u32(&ctx.posted[0], 1u);
        if (dispatch_semaphore_wait(ctx.ba, DISPATCH_TIME_FOREVER) != 0) {
            break;
        }
        (void)pal_atomic_fetch_add_u32(&ctx.waited[1], 1u);
        if (pal_atomic_load_u32_acquire(&ctx.stop) != 0u) {
            break;
        }
        completed++;
    }
    end = pal_now_ns();

    pal_atomic_store_u32_release(&ctx.stop, 1u);
    (void)dispatch_semaphore_signal(ctx.ab);
    (void)pal_atomic_fetch_add_u32(&ctx.posted[0], 1u);
    (void)dispatch_semaphore_signal(ctx.ba);
    (void)pal_atomic_fetch_add_u32(&ctx.posted[1], 1u);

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
        (void)dispatch_semaphore_signal(ctx.ab);
        (void)pal_atomic_fetch_add_u32(&ctx.posted[0], 1u);
        (void)dispatch_semaphore_signal(ctx.ba);
        (void)pal_atomic_fetch_add_u32(&ctx.posted[1], 1u);
        (void)pal_thread_join(thread);
    }
    if (ctx.ba != NULL) {
        pal_macos_dispatch_balance(ctx.ba, ctx.posted[1], ctx.waited[1]);
        dispatch_release(ctx.ba);
    }
    if (ctx.ab != NULL) {
        pal_macos_dispatch_balance(ctx.ab, ctx.posted[0], ctx.waited[0]);
        dispatch_release(ctx.ab);
    }
    return status;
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

static uint64_t pal_macos_sysctl_u64(const char *name)
{
    uint64_t v64 = 0u;
    uint32_t v32 = 0u;
    size_t len = 0u;

    if (sysctlbyname(name, NULL, &len, NULL, 0) != 0) {
        return 0u;
    }
    if (len == sizeof(v64)) {
        if (sysctlbyname(name, &v64, &len, NULL, 0) == 0) {
            return v64;
        }
    } else if (len == sizeof(v32)) {
        if (sysctlbyname(name, &v32, &len, NULL, 0) == 0) {
            return (uint64_t)v32;
        }
    }
    return 0u;
}

uint64_t pal_l1i_cache_bytes_hint(int32_t cpu_id)
{
    (void)cpu_id;
    return pal_macos_sysctl_u64("hw.l1icachesize");
}

uint64_t pal_l2_cache_bytes_hint(int32_t cpu_id)
{
    uint64_t value = pal_macos_sysctl_u64("hw.perflevel0.l2cachesize");

    (void)cpu_id;
    if (value > 0u) {
        return value;
    }
    return pal_macos_sysctl_u64("hw.l2cachesize");
}

uint64_t pal_l3_cache_bytes_hint(int32_t cpu_id)
{
    (void)cpu_id;
    return pal_macos_sysctl_u64("hw.l3cachesize");
}
