/* SPDX-License-Identifier: GPL-3.0 */

/* NOLINTBEGIN(bugprone-reserved-identifier, readability-identifier-naming) */
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE 1
#endif
#define _POSIX_C_SOURCE 200809L
/* NOLINTEND(bugprone-reserved-identifier, readability-identifier-naming) */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <dirent.h>
#include <pthread.h>
#include <signal.h>
#include <unistd.h>

#include "pal/compiler.h"
#include "pal/pal.h"
#include "pal/pal_io.h"
#include "pal/pal_ipc.h"
#include "pal/pal_numa.h"
#include "pal/pal_os.h"
#include "../test_common.h"

#define PAL_TEST_THREAD_VALUE 0x5a5a5a5au

typedef struct pal_test_thread_arg_t {
    uint32_t value;
    uint32_t seen;
} pal_test_thread_arg_t;

typedef struct pal_test_pin_arg_t {
    lb_status_t status;
} pal_test_pin_arg_t;

static int g_checks = 0;
static int g_failures = 0;

PAL_NO_VECTORIZE PAL_NOINLINE static uint32_t pal_test_scalar_sum(const uint32_t *values,
                                                                  size_t count)
{
    uint32_t sum = 0u;
    size_t i = 0u;

    PAL_NO_VECTORIZE_LOOP
    for (i = 0u; i < count; i++) {
        sum += values[i];
    }
    return sum;
}

static void check_true(bool condition, const char *name)
{
    test_check_to(stderr, &g_checks, &g_failures, condition, name);
}

static void test_now_ns(void)
{
    uint64_t previous = pal_now_ns();
    bool monotonic = true;
    int i = 0;

    check_true(previous != 0u, "pal_now_ns returns a nonzero value");
    for (i = 0; i < 1000; i++) {
        const uint64_t now = pal_now_ns();
        if (now < previous) {
            monotonic = false;
        }
        previous = now;
    }
    check_true(monotonic, "pal_now_ns is monotonic");
}

static void test_page_size(void)
{
    const size_t page = pal_page_size();

    check_true(page >= 4096u, "pal_page_size is at least 4096 bytes");
    check_true((page & (page - 1u)) == 0u, "pal_page_size is a power of two");
}

static void test_total_ram(void)
{
    const uint64_t total = pal_total_ram_bytes();

    check_true(total > 0u, "pal_total_ram_bytes reports physical RAM");
    check_true(total >= (UINT64_C(1024) * UINT64_C(1024)), "pal_total_ram_bytes is at least 1 MiB");
}

static void test_safe_max_mem(void)
{
    const uint64_t total = pal_total_ram_bytes();
    const uint64_t cap = total / 4u;
    const uint64_t automatic = pal_safe_max_mem_bytes(0u);
    const uint64_t one_mib = pal_safe_max_mem_bytes(1u);
    const uint64_t huge = pal_safe_max_mem_bytes(UINT64_MAX);

    if (cap > 0u) {
        check_true(automatic == cap, "automatic budget equals 25% of RAM");
        check_true(one_mib <= (UINT64_C(1024) * UINT64_C(1024)),
                   "explicit 1 MiB budget is honored");
        check_true(one_mib <= cap, "explicit budget is clipped to the 25% cap");
        check_true(huge <= cap, "overflowing limit is clipped to the 25% cap");
    }
}

static void test_mem_invalid(void)
{
    check_true(pal_mem_alloc(0u, 0u) == NULL, "pal_mem_alloc(0) returns NULL");
    check_true(pal_mem_data(NULL) == NULL, "pal_mem_data(NULL) returns NULL");
    check_true(pal_mem_size(NULL) == 0u, "pal_mem_size(NULL) returns zero");
    pal_mem_free(NULL);
}

static void test_mem_alloc_ok(uint32_t flags, const char *name)
{
    const size_t size = 8192u;
    pal_mem_t *mem = pal_mem_alloc(size, flags);
    unsigned char *data = NULL;

    check_true(mem != NULL, name);
    if (mem == NULL) {
        return;
    }

    data = pal_mem_data(mem);
    check_true(data != NULL, "pal_mem_data returns storage");
    check_true(pal_mem_size(mem) == size, "pal_mem_size matches the request");
    if (data != NULL) {
        data[0] = (unsigned char)0x5au;
        data[size - 1u] = (unsigned char)0xa5u;
        check_true(data[0] == (unsigned char)0x5au && data[size - 1u] == (unsigned char)0xa5u,
                   "arena storage is writable");
    }
    pal_mem_free(mem);
}

static void test_mem_odd_size(void)
{
    const size_t size = 12345u;
    pal_mem_t *mem = pal_mem_alloc(size, 0u);

    check_true(mem != NULL, "pal_mem_alloc accepts an unaligned size");
    if (mem != NULL) {
        check_true(pal_mem_size(mem) == size, "pal_mem_size preserves the requested size");
        pal_mem_free(mem);
    }
}

static void test_thp(void)
{
    const lb_thp_mode_t mode = pal_thp_mode();
    const size_t size = 4u * 1024u * 1024u;
    pal_mem_t *mem = NULL;
    pal_mem_t *plain = NULL;

    check_true(mode == LB_THP_UNSUPPORTED || mode == LB_THP_ALWAYS || mode == LB_THP_MADVISE ||
                   mode == LB_THP_NEVER,
               "pal_thp_mode returns a valid policy");
    check_true(!pal_mem_is_thp(NULL), "pal_mem_is_thp(NULL) is false");

    mem = pal_mem_alloc(size, PAL_MEM_THP);
    check_true(mem != NULL, "pal_mem_alloc(THP) returns a 4 MiB arena");
    if (mem != NULL) {
        unsigned char *data = pal_mem_data(mem);

        check_true(data != NULL, "THP arena exposes storage");
        if (data != NULL) {
            data[0] = (unsigned char)0x5au;
            data[size - 1u] = (unsigned char)0xa5u;
            check_true(data[0] == (unsigned char)0x5au && data[size - 1u] == (unsigned char)0xa5u,
                       "THP arena storage is writable end to end");
        }
        if (mode == LB_THP_NEVER || mode == LB_THP_UNSUPPORTED) {
            check_true(!pal_mem_is_thp(mem), "THP arena is not huge-page backed when disabled");
        }
        if (pal_mem_is_thp(mem)) {
            check_true(mode == LB_THP_ALWAYS || mode == LB_THP_MADVISE,
                       "pal_mem_is_thp agrees with the active THP policy");
        }
        pal_mem_free(mem);
    }

    plain = pal_mem_alloc(size, PAL_MEM_NO_THP);
    check_true(plain != NULL, "pal_mem_alloc(NO_THP) returns a 4 MiB arena");
    if (plain != NULL) {
        check_true(!pal_mem_is_thp(plain), "NO_THP arena is not huge-page backed");
        pal_mem_free(plain);
    }
}

static void test_arch_name(void)
{
    const char *arch = pal_arch_name();

    check_true(arch != NULL, "pal_arch_name returns non-NULL");
    check_true(arch != NULL && arch[0] != '\0', "pal_arch_name returns a non-empty string");
}

static void pal_test_pin_thread(void *arg)
{
    pal_test_pin_arg_t *ctx = arg;

    if (ctx != NULL) {
        ctx->status = pal_pin_cpu(0);
    }
}

static void test_cpu_and_pinning(void)
{
    const uint32_t count = pal_cpu_count();
    pal_test_pin_arg_t pin = {LB_STATUS_ERROR};
    pal_thread_t *thread = NULL;
    lb_status_t status = LB_STATUS_ERROR;

    check_true(count >= 1u, "pal_cpu_count is at least 1");

    thread = pal_thread_spawn(pal_test_pin_thread, &pin, -1, false);
    check_true(thread != NULL, "pal_thread_spawn returns a handle for CPU pinning");
    if (thread != NULL) {
        check_true(pal_thread_join(thread) == LB_STATUS_OK, "CPU pinning thread joins");
        check_true(pin.status == LB_STATUS_OK || pin.status == LB_STATUS_UNSUPPORTED,
                   "pal_pin_cpu(0) succeeds or reports unsupported");
        if (pin.status == LB_STATUS_UNSUPPORTED) {
            printf("SKIP: CPU pinning is not permitted on this host\n");
        }
    }

    status = pal_pin_cpu(-1);
    check_true(status == LB_STATUS_INVALID_ARG || status == LB_STATUS_UNSUPPORTED,
               "pal_pin_cpu(-1) is rejected");
}

static void test_cpu_list(void)
{
    int32_t cpus[64] = {0};
    int32_t single[2] = {-1, -1};
    size_t count = 123u;
    size_t i = 0u;
    bool ascending = true;
    bool nonnegative = true;

    check_true(pal_cpu_list(NULL, 64u, &count) == LB_STATUS_INVALID_ARG,
               "pal_cpu_list rejects NULL cpus");
    check_true(count == 0u, "pal_cpu_list zeroes out_count when cpus is NULL");

    count = 123u;
    check_true(pal_cpu_list(cpus, 0u, &count) == LB_STATUS_INVALID_ARG,
               "pal_cpu_list rejects zero capacity");
    check_true(count == 0u, "pal_cpu_list zeroes out_count when capacity is zero");

    check_true(pal_cpu_list(cpus, 64u, NULL) == LB_STATUS_INVALID_ARG,
               "pal_cpu_list rejects NULL out_count");

    count = 0u;
    check_true(pal_cpu_list(cpus, 64u, &count) == LB_STATUS_OK, "pal_cpu_list reports CPUs");
    check_true(count >= 1u && count <= 64u, "pal_cpu_list returns a bounded CPU count");
    for (i = 0u; i < count; i++) {
        if (cpus[i] < 0) {
            nonnegative = false;
        }
        if (i > 0u && cpus[i] <= cpus[i - 1u]) {
            ascending = false;
        }
    }
    check_true(nonnegative, "pal_cpu_list reports non-negative CPU IDs");
    check_true(ascending, "pal_cpu_list reports CPU IDs in strictly ascending order");

    count = 0u;
    check_true(pal_cpu_list(single, 1u, &count) == LB_STATUS_OK,
               "pal_cpu_list accepts a single-slot buffer");
    check_true(count == 1u, "pal_cpu_list honors a one-CPU capacity");
    check_true(single[0] >= 0, "pal_cpu_list fills the single CPU slot");
    check_true(single[1] == -1, "pal_cpu_list writes only within capacity");
}

static void test_qos(void)
{
    const lb_status_t high = pal_set_qos(true);
    const lb_status_t low = pal_set_qos(false);

    check_true(high == LB_STATUS_OK || high == LB_STATUS_UNSUPPORTED,
               "pal_set_qos(true) succeeds or reports unsupported");
    check_true(low == LB_STATUS_OK || low == LB_STATUS_UNSUPPORTED,
               "pal_set_qos(false) succeeds or reports unsupported");
}

static void pal_test_thread_main(void *arg)
{
    pal_test_thread_arg_t *ctx = arg;

    if (ctx != NULL) {
        ctx->value = PAL_TEST_THREAD_VALUE;
        ctx->seen = 1u;
    }
}

static void test_thread_lifecycle(void)
{
    pal_test_thread_arg_t ctx = {0u, 0u};
    pal_thread_t *thread = pal_thread_spawn(pal_test_thread_main, &ctx, -1, false);

    check_true(thread != NULL, "pal_thread_spawn returns a handle");
    if (thread != NULL) {
        check_true(pal_thread_join(thread) == LB_STATUS_OK, "pal_thread_join completes");
        check_true(ctx.seen != 0u, "spawned thread runs its entry point");
        check_true(ctx.value == PAL_TEST_THREAD_VALUE, "spawned thread receives its argument");
    }

    check_true(pal_thread_join(NULL) == LB_STATUS_INVALID_ARG, "pal_thread_join rejects NULL");
    check_true(pal_thread_spawn(NULL, NULL, -1, false) == NULL,
               "pal_thread_spawn rejects a NULL entry point");
}

static void test_thread_pinned(void)
{
    pal_test_thread_arg_t ctx = {0u, 0u};
    pal_thread_t *thread = pal_thread_spawn(pal_test_thread_main, &ctx, 0, true);

    check_true(thread != NULL, "pinned pal_thread_spawn returns a handle");
    if (thread != NULL) {
        check_true(pal_thread_join(thread) == LB_STATUS_OK, "pinned pal_thread_join completes");
        check_true(ctx.seen != 0u, "pinned thread runs its entry point");
    }
}

static void test_thread_pin_status(void)
{
    pal_test_thread_arg_t ctx = {0u, 0u};
    lb_status_t pin_status = LB_STATUS_OK;
    pal_thread_t *thread = pal_thread_spawn(pal_test_thread_main, &ctx, INT32_MAX, false);

    check_true(thread != NULL, "pal_thread_spawn accepts an impossible pin request");
    if (thread == NULL) {
        return;
    }
    check_true(pal_thread_join_ex(thread, &pin_status) == LB_STATUS_OK,
               "pal_thread_join_ex completes");
    check_true(ctx.seen != 0u, "thread with a rejected pin still runs");
    check_true(pin_status != LB_STATUS_OK, "pal_thread_join_ex reports a rejected pin");
}

static void test_atomics(void)
{
    uint32_t value = 0u;
    uint64_t counter = 0u;

    pal_atomic_store_u32(&value, 7u);
    check_true(pal_atomic_load_u32(&value) == 7u, "atomic u32 store/load round-trip");

    check_true(pal_atomic_cas_u32(&value, 7u, 9u), "atomic u32 CAS succeeds on a match");
    check_true(pal_atomic_load_u32(&value) == 9u, "atomic u32 CAS commits the new value");
    check_true(!pal_atomic_cas_u32(&value, 7u, 11u), "atomic u32 CAS fails on a mismatch");

    check_true(pal_atomic_fetch_add_u64(&counter, 5u) == 0u,
               "atomic u64 fetch_add returns the old value");
    check_true(counter == 5u, "atomic u64 fetch_add updates the counter");
    pal_atomic_fence_seq();

    pal_atomic_store_u32_relaxed(&value, 13u);
    check_true(pal_atomic_load_u32_relaxed(&value) == 13u,
               "relaxed atomic u32 store/load round-trip");
    check_true(pal_atomic_cas_u32_relaxed(&value, 13u, 17u),
               "relaxed atomic u32 CAS succeeds on a match");
    check_true(pal_atomic_load_u32_relaxed(&value) == 17u,
               "relaxed atomic u32 CAS commits the new value");

    pal_atomic_store_u32_release(&value, 19u);
    check_true(pal_atomic_load_u32_acquire(&value) == 19u,
               "acquire/release atomic u32 store/load round-trip");
}

static void test_ipc(void)
{
    pal_ipc_sync_uncontended_result_t sync = {0};
    pal_ipc_sync_contended_result_t contended = {0};
    pal_ipc_msg_result_t msg = {0};
    int32_t cpus[8] = {0};
    size_t cpu_count = 0u;
    lb_status_t status = LB_STATUS_ERROR;
    bool any_supported = false;
    bool supported_metrics = true;
    bool unsupported_zero = true;
    size_t i = 0u;
    size_t channel = 0u;
    size_t size_index = 0u;

    check_true(pal_ipc_sync_uncontended(0u, &sync) == LB_STATUS_INVALID_ARG,
               "pal_ipc_sync_uncontended rejects zero iterations");
    check_true(pal_ipc_sync_uncontended(8u, NULL) == LB_STATUS_INVALID_ARG,
               "pal_ipc_sync_uncontended rejects NULL output");
    check_true(pal_ipc_sync_contended(0u, &contended) == LB_STATUS_INVALID_ARG,
               "pal_ipc_sync_contended rejects zero round trips");
    check_true(pal_ipc_sync_contended(8u, NULL) == LB_STATUS_INVALID_ARG,
               "pal_ipc_sync_contended rejects NULL output");
    check_true(pal_ipc_msg(0u, &msg) == LB_STATUS_INVALID_ARG,
               "pal_ipc_msg rejects zero round trips");
    check_true(pal_ipc_msg(8u, NULL) == LB_STATUS_INVALID_ARG, "pal_ipc_msg rejects NULL output");

    status = pal_ipc_sync_uncontended(1000u, &sync);
    check_true(status == LB_STATUS_OK, "pal_ipc_sync_uncontended completes a small batch");
    if (status == LB_STATUS_OK) {
        for (i = 0u; i < (size_t)LB_IPC_SYNC_KIND_COUNT; i++) {
            const pal_ipc_sync_entry_t *entry = &sync.entries[i];

            if (entry->supported) {
                any_supported = true;
                if (entry->ops == 0u || entry->elapsed_ns == 0u || entry->ns_per_op <= 0.0) {
                    supported_metrics = false;
                }
            } else if (entry->ops != 0u || entry->elapsed_ns != 0u || entry->ns_per_op != 0.0) {
                unsupported_zero = false;
            }
        }
        check_true(any_supported, "pal_ipc_sync_uncontended supports at least one primitive");
        check_true(supported_metrics, "supported uncontended primitives report nonzero metrics");
        check_true(unsupported_zero, "unsupported uncontended primitives report zero metrics");
        check_true(sync.entries[LB_IPC_SYNC_MUTEX].supported,
                   "pal_ipc_sync_uncontended supports mutexes");
        check_true(sync.entries[LB_IPC_SYNC_CAS].supported,
                   "pal_ipc_sync_uncontended supports CAS");
    }

    status = pal_ipc_sync_contended(8u, &contended);
    check_true(status == LB_STATUS_OK, "pal_ipc_sync_contended completes a small batch");
    if (status == LB_STATUS_OK) {
        any_supported = false;
        supported_metrics = true;
        unsupported_zero = true;
        for (i = 0u; i < (size_t)LB_IPC_CONTENDED_KIND_COUNT; i++) {
            const pal_ipc_contended_entry_t *entry = &contended.entries[i];

            if (entry->supported) {
                any_supported = true;
                if (entry->handoffs == 0u || entry->elapsed_ns == 0u) {
                    supported_metrics = false;
                }
            } else if (entry->handoffs != 0u || entry->elapsed_ns != 0u) {
                unsupported_zero = false;
            }
        }
        check_true(any_supported, "pal_ipc_sync_contended supports at least one primitive");
        check_true(supported_metrics, "supported contended primitives report nonzero metrics");
        check_true(unsupported_zero, "unsupported contended primitives report zero metrics");
        check_true(contended.entries[LB_IPC_CONTENDED_COND].supported,
                   "pal_ipc_sync_contended supports condition variables");
    }

    status = pal_ipc_msg(8u, &msg);
    check_true(status == LB_STATUS_OK, "pal_ipc_msg completes a small batch");
    if (status == LB_STATUS_OK) {
        any_supported = false;
        supported_metrics = true;
        unsupported_zero = true;
        for (channel = 0u; channel < (size_t)LB_IPC_MSG_CHANNEL_COUNT; channel++) {
            for (size_index = 0u; size_index < (size_t)LB_IPC_MSG_SIZE_COUNT; size_index++) {
                const pal_ipc_msg_entry_t *entry = &msg.entries[channel][size_index];

                if (entry->supported) {
                    any_supported = true;
                    if (entry->messages == 0u || entry->elapsed_ns == 0u || entry->bytes == 0u) {
                        supported_metrics = false;
                    }
                } else if (entry->messages != 0u || entry->elapsed_ns != 0u) {
                    unsupported_zero = false;
                }
            }
        }
        check_true(any_supported, "pal_ipc_msg supports at least one transport");
        check_true(supported_metrics, "supported message transports report nonzero metrics");
        check_true(unsupported_zero, "unsupported message transports report zero metrics");
        check_true(pal_cpu_list(cpus, 8u, &cpu_count) == LB_STATUS_OK,
                   "pal_cpu_list provides the IPC CPU count");
        check_true(msg.shm_skipped == (cpu_count < 2u),
                   "pal_ipc_msg shm_skipped matches CPU availability");
        if (msg.shm_skipped) {
            bool shm_supported = false;

            for (size_index = 0u; size_index < (size_t)LB_IPC_MSG_SIZE_COUNT; size_index++) {
                if (msg.entries[LB_IPC_MSG_CHANNEL_SHM][size_index].supported) {
                    shm_supported = true;
                }
            }
            check_true(!shm_supported, "pal_ipc_msg skips shared memory with fewer than two CPUs");
            printf("SKIP: shared-memory message transport needs at least 2 CPUs\n");
        }
    }
}

static bool pal_test_has_io_temp(const char *dir)
{
    DIR *stream = opendir(dir);
    struct dirent *entry = NULL;
    bool found = false;

    if (stream == NULL) {
        return false;
    }
    while ((entry = readdir(stream)) != NULL) {
        if (strncmp(entry->d_name, ".latbench-io-", 13u) == 0) {
            found = true;
            break;
        }
    }
    (void)closedir(stream);
    return found;
}

static void test_io(void)
{
    pal_io_dir_info_t info = {0};
    pal_io_read_result_t read_result = {0};
    pal_io_fsync_result_t fsync_result = {0};
    uint64_t direct_samples[4] = {0u, 0u, 0u, 0u};
    uint64_t cached_samples[4] = {0u, 0u, 0u, 0u};
    uint64_t fsync_samples[8] = {0u};
    uint64_t datasync_samples[8] = {0u};
    uint64_t pwrite_samples[8] = {0u};
    const char *tmp_root = getenv("TMPDIR");
    char dir_template[512] = {0};
    char *dir = NULL;
    bool isolated_dir = false;
    lb_status_t status = LB_STATUS_ERROR;

    if (tmp_root == NULL || tmp_root[0] == '\0') {
        tmp_root = ".";
    }
    (void)snprintf(dir_template, sizeof(dir_template), "%s/latbench-io-XXXXXX", tmp_root);
    dir = mkdtemp(dir_template);
    isolated_dir = (dir != NULL);
    if (dir == NULL) {
        dir = ".";
    }

    check_true(pal_io_probe_dir("/nonexistent/latbench-test-dir", &info) == LB_STATUS_IO,
               "pal_io_probe_dir rejects a nonexistent explicit path");
    check_true(pal_io_probe_dir("", &info) == LB_STATUS_INVALID_ARG,
               "pal_io_probe_dir rejects an empty explicit path");
    check_true(pal_io_probe_dir(NULL, NULL) == LB_STATUS_INVALID_ARG,
               "pal_io_probe_dir rejects NULL output");

    status = pal_io_probe_dir(".", &info);
    if (status != LB_STATUS_OK) {
        status = pal_io_probe_dir("/tmp", &info);
    }
    check_true(status == LB_STATUS_OK, "pal_io_probe_dir accepts a working directory");
    if (status == LB_STATUS_OK) {
        check_true(info.explicit_dir, "pal_io_probe_dir marks an explicit directory");
        check_true(info.path[0] != '\0' && info.fs_name[0] != '\0',
                   "pal_io_probe_dir reports path and filesystem names");
        check_true(info.free_bytes > 0u && info.file_bytes > 0u,
                   "pal_io_probe_dir reports free and probe-file bytes");
        check_true(info.can_create, "pal_io_probe_dir reports a writable directory");
    }

    check_true(pal_io_read_probe(NULL, 0u, direct_samples, cached_samples, 4u, &read_result) ==
                   LB_STATUS_INVALID_ARG,
               "pal_io_read_probe rejects zero samples");
    check_true(pal_io_read_probe(NULL, 4u, NULL, cached_samples, 4u, &read_result) ==
                   LB_STATUS_INVALID_ARG,
               "pal_io_read_probe rejects NULL direct samples");
    check_true(pal_io_read_probe(NULL, 4u, direct_samples, NULL, 4u, &read_result) ==
                   LB_STATUS_INVALID_ARG,
               "pal_io_read_probe rejects NULL cached samples");
    check_true(pal_io_read_probe(NULL, 4u, direct_samples, cached_samples, 3u, &read_result) ==
                   LB_STATUS_INVALID_ARG,
               "pal_io_read_probe rejects a small capacity");
    check_true(pal_io_read_probe(NULL, 4u, direct_samples, cached_samples, 4u, NULL) ==
                   LB_STATUS_INVALID_ARG,
               "pal_io_read_probe rejects NULL output");

    check_true(pal_io_fsync_probe(NULL, 1u, 1u, NULL, datasync_samples, pwrite_samples, 8u, 8u,
                                  &fsync_result) == LB_STATUS_INVALID_ARG,
               "pal_io_fsync_probe rejects NULL fsync samples");
    check_true(pal_io_fsync_probe(NULL, 1u, 1u, fsync_samples, NULL, pwrite_samples, 8u, 8u,
                                  &fsync_result) == LB_STATUS_INVALID_ARG,
               "pal_io_fsync_probe rejects NULL datasync samples");
    check_true(pal_io_fsync_probe(NULL, 1u, 1u, fsync_samples, datasync_samples, NULL, 8u, 8u,
                                  &fsync_result) == LB_STATUS_INVALID_ARG,
               "pal_io_fsync_probe rejects NULL pwrite samples");
    check_true(pal_io_fsync_probe(NULL, 1u, 1u, fsync_samples, datasync_samples, pwrite_samples, 8u,
                                  4u, &fsync_result) == LB_STATUS_INVALID_ARG,
               "pal_io_fsync_probe rejects a small capacity");
    check_true(pal_io_fsync_probe(NULL, 1u, 1u, fsync_samples, datasync_samples, pwrite_samples, 8u,
                                  8u, NULL) == LB_STATUS_INVALID_ARG,
               "pal_io_fsync_probe rejects NULL output");

    status = pal_io_read_probe(dir, 4u, direct_samples, cached_samples, 4u, &read_result);
    check_true(status == LB_STATUS_OK, "pal_io_read_probe completes a small sample batch");
    if (status == LB_STATUS_OK) {
        check_true(read_result.file_bytes > 0u, "pal_io_read_probe reports the probe file size");
        check_true(read_result.cached_count == 4u, "pal_io_read_probe reports every cached sample");
        if (read_result.direct_supported) {
            check_true(read_result.direct_count == 4u,
                       "pal_io_read_probe reports every direct sample");
        } else {
            check_true(read_result.direct_count == 0u,
                       "pal_io_read_probe reports O_DIRECT as unsupported");
            printf("SKIP: O_DIRECT is unavailable on this filesystem\n");
        }
    }
    check_true(!pal_test_has_io_temp(dir), "pal_io_read_probe removes its temporary file");

    status = pal_io_fsync_probe(dir, 1u, 1u, fsync_samples, datasync_samples, pwrite_samples, 8u,
                                8u, &fsync_result);
    check_true(status == LB_STATUS_OK, "pal_io_fsync_probe completes a small sample batch");
    if (status == LB_STATUS_OK) {
        check_true(fsync_result.file_bytes > 0u, "pal_io_fsync_probe reports the probe file size");
        check_true(fsync_result.fsync_count > 0u, "pal_io_fsync_probe reports fsync samples");
        check_true(fsync_result.pwrite_count > 0u, "pal_io_fsync_probe reports pwrite samples");
        if (!fsync_result.datasync_supported) {
            printf("SKIP: fdatasync/F_FULLFSYNC is unsupported on this host\n");
        }
    }
    check_true(!pal_test_has_io_temp(dir), "pal_io_fsync_probe removes its temporary file");

    if (isolated_dir) {
        (void)rmdir(dir);
    }
}

static void test_os_syscall(void)
{
    pal_os_syscall_result_t result = {0};

    check_true(pal_os_syscall_probe(64u, &result) == LB_STATUS_OK, "pal_os_syscall_probe succeeds");
    check_true(result.calls == 64u, "pal_os_syscall_probe reports all calls");
    check_true(result.timer_ns > 0u, "pal_os_syscall_probe times pal_now_ns");
    check_true(result.syscall_ns > 0u, "pal_os_syscall_probe times write");
    check_true(pal_os_syscall_probe(0u, &result) == LB_STATUS_INVALID_ARG,
               "pal_os_syscall_probe rejects zero calls");
}

static void test_os_ctx_thread(void)
{
    pal_os_ctx_result_t result = {0};

    check_true(pal_os_ctx_thread(8u, &result) == LB_STATUS_OK,
               "pal_os_ctx_thread completes a pipe ping-pong");
    check_true(result.switches == 16u, "pal_os_ctx_thread counts both handoffs per round trip");
    check_true(result.elapsed_ns > 0u, "pal_os_ctx_thread measures a nonzero duration");
    check_true(pal_os_ctx_thread(0u, &result) == LB_STATUS_INVALID_ARG,
               "pal_os_ctx_thread rejects zero round trips");
}

static void test_os_ctx_proc(void)
{
    pal_os_ctx_result_t result = {0};

    check_true(pal_os_ctx_proc(4u, &result) == LB_STATUS_OK,
               "pal_os_ctx_proc completes a forked pipe ping-pong");
    check_true(result.switches == 8u, "pal_os_ctx_proc counts both handoffs per round trip");
    check_true(result.elapsed_ns > 0u, "pal_os_ctx_proc measures a nonzero duration");
}

static void test_os_wakeup(void)
{
    pal_os_wakeup_result_t result = {0};

    check_true(pal_os_wakeup(8u, &result) == LB_STATUS_OK,
               "pal_os_wakeup completes a scheduler ping-pong");
    check_true(result.wakeups == 16u, "pal_os_wakeup counts both wakeups per round trip");
    check_true(result.elapsed_ns > 0u, "pal_os_wakeup measures a nonzero duration");
}

static void test_os_shootdown(void)
{
    pal_os_shootdown_result_t result = {0};

    check_true(pal_os_shootdown(16u, &result) == LB_STATUS_OK,
               "pal_os_shootdown completes a single-thread run");
    check_true(result.single_ops == 32u, "pal_os_shootdown counts both mprotect calls");
    check_true(result.single_ns > 0u, "pal_os_shootdown measures a nonzero duration");
    if (result.multi_skipped) {
        printf("SKIP: pal_os_shootdown multi-thread needs at least 2 CPUs\n");
    } else {
        check_true(result.background_threads >= 1u, "pal_os_shootdown reports background threads");
        check_true(result.multi_ops == 32u, "pal_os_shootdown multi-thread counts both calls");
    }
}

static void test_os_fork(void)
{
    pal_os_fork_result_t result = {0};

    check_true(pal_os_fork_once(2u, &result) == LB_STATUS_OK,
               "pal_os_fork_once completes a fork batch");
    check_true(result.forks == 2u, "pal_os_fork_once reports every reaped child");
    check_true(result.elapsed_ns > 0u, "pal_os_fork_once measures a nonzero duration");
}

static void test_os_sig(void)
{
    pal_os_sig_result_t result = {0};

    check_true(pal_os_sig_roundtrip(8u, &result) == LB_STATUS_OK,
               "pal_os_sig_roundtrip delivers SIGUSR1 to itself");
    check_true(result.signals == 8u, "pal_os_sig_roundtrip reports every delivery");
    check_true(result.elapsed_ns > 0u, "pal_os_sig_roundtrip measures a nonzero duration");
}

static void test_os_sig_blocked(void)
{
    pal_os_sig_result_t result = {0};
    sigset_t sigusr1 = {0};
    sigset_t previous = {0};

    if (sigemptyset(&sigusr1) != 0 || sigaddset(&sigusr1, SIGUSR1) != 0) {
        check_true(false, "cannot build a SIGUSR1 signal set");
        return;
    }
    if (pthread_sigmask(SIG_BLOCK, &sigusr1, &previous) != 0) {
        printf("SKIP: cannot block SIGUSR1 in the test thread\n");
        return;
    }

    check_true(pal_os_sig_roundtrip(8u, &result) == LB_STATUS_OK,
               "pal_os_sig_roundtrip unblocks SIGUSR1 internally");
    check_true(result.signals == 8u,
               "pal_os_sig_roundtrip delivers while the caller had SIGUSR1 blocked");
    check_true(result.elapsed_ns > 0u, "blocked-caller round trip is still timed");

    check_true(pthread_sigmask(SIG_SETMASK, &previous, NULL) == 0,
               "test restores its original signal mask");
}

static void test_os_sleep(void)
{
    uint64_t samples[3] = {0u, 0u, 0u};
    size_t count = 0u;
    size_t i = 0u;
    bool nonzero = true;

    check_true(pal_os_sleep_us(1u, 3u, samples, 3u, &count) == LB_STATUS_OK,
               "pal_os_sleep_us handles a 1 us target");
    check_true(count == 3u, "pal_os_sleep_us reports every sample");
    for (i = 0u; i < count; i++) {
        if (samples[i] == 0u) {
            nonzero = false;
        }
    }
    check_true(nonzero, "pal_os_sleep_us records nonzero elapsed time");

    check_true(pal_os_sleep_us(100u, 2u, samples, 3u, &count) == LB_STATUS_OK,
               "pal_os_sleep_us handles a 100 us target");
    check_true(count == 2u, "pal_os_sleep_us respects the requested sample count");
    check_true(pal_os_sleep_us(1u, 4u, samples, 3u, &count) == LB_STATUS_INVALID_ARG,
               "pal_os_sleep_us rejects a capacity smaller than the sample count");
}

static void test_os_swap(void)
{
    uint64_t samples[64] = {0u};
    pal_os_swap_result_t result = {0};
    size_t count = 99u;
    lb_status_t status = LB_STATUS_ERROR;

    check_true(pal_os_swap_probe(0u, samples, 64u, &count, &result) == LB_STATUS_INVALID_ARG,
               "pal_os_swap_probe rejects zero pages");
    check_true(count == 0u, "pal_os_swap_probe zeroes out_count on invalid args");

    count = 99u;
    check_true(pal_os_swap_probe(64u, NULL, 64u, &count, &result) == LB_STATUS_INVALID_ARG,
               "pal_os_swap_probe rejects NULL samples");

    count = 99u;
    check_true(pal_os_swap_probe(64u, samples, 32u, &count, &result) == LB_STATUS_INVALID_ARG,
               "pal_os_swap_probe rejects capacity below max_pages");

    count = 99u;
    check_true(pal_os_swap_probe(64u, samples, 64u, NULL, &result) == LB_STATUS_INVALID_ARG,
               "pal_os_swap_probe rejects NULL out_count");
    check_true(pal_os_swap_probe(64u, samples, 64u, &count, NULL) == LB_STATUS_INVALID_ARG,
               "pal_os_swap_probe rejects NULL out");

    count = 0u;
    status = pal_os_swap_probe(64u, samples, 64u, &count, &result);
    check_true(status == LB_STATUS_OK || status == LB_STATUS_UNSUPPORTED,
               "pal_os_swap_probe succeeds or reports unsupported");
    if (status == LB_STATUS_OK) {
        bool nonzero = true;
        size_t i = 0u;

        check_true(count > 0u, "pal_os_swap_probe reports at least one page");
        check_true(result.pages == (uint64_t)count, "pal_os_swap_probe pages matches out_count");
        check_true(result.elapsed_ns > 0u, "pal_os_swap_probe measures a nonzero duration");
        for (i = 0u; i < count; i++) {
            if (samples[i] == 0u) {
                nonzero = false;
            }
        }
        check_true(nonzero, "pal_os_swap_probe records per-page samples");
    } else {
        printf("SKIP: swap-in latency probe is unsupported on this host\n");
    }
}

static void test_numa(void)
{
    pal_numa_topo_t topo = {0};
    pal_mem_t *mem = NULL;
    int32_t current_node = -1;
    lb_status_t status = LB_STATUS_ERROR;

    check_true(pal_numa_topology(NULL) == LB_STATUS_INVALID_ARG,
               "pal_numa_topology rejects NULL output");
    status = pal_numa_topology(&topo);
    check_true(status == LB_STATUS_OK || status == LB_STATUS_UNSUPPORTED,
               "pal_numa_topology succeeds or reports unsupported");
    if (status == LB_STATUS_OK) {
        check_true(topo.node_count >= 1u, "pal_numa_topology reports at least 1 node");
        check_true(topo.active_nodes >= 1u, "pal_numa_topology reports at least 1 active node");
        check_true(topo.nodes[0].cpu_count >= 1u, "node 0 exposes at least 1 CPU");
    }

    check_true(pal_numa_alloc_on_node(0u, 0, PAL_MEM_NO_THP, &mem) == LB_STATUS_INVALID_ARG,
               "pal_numa_alloc_on_node rejects zero size");
    check_true(pal_numa_alloc_on_node(4096u, -1, PAL_MEM_NO_THP, &mem) == LB_STATUS_INVALID_ARG,
               "pal_numa_alloc_on_node rejects negative node id");
    check_true(pal_numa_alloc_on_node(4096u, 0, PAL_MEM_NO_THP, NULL) == LB_STATUS_INVALID_ARG,
               "pal_numa_alloc_on_node rejects NULL output");

    status = pal_numa_alloc_on_node(8192u, 0, PAL_MEM_NO_THP, &mem);
    check_true(status == LB_STATUS_OK || status == LB_STATUS_UNSUPPORTED,
               "pal_numa_alloc_on_node(node=0) succeeds or reports unsupported");
    if (status == LB_STATUS_OK && mem != NULL) {
        unsigned char *bytes = pal_mem_data(mem);

        check_true(bytes != NULL && pal_mem_size(mem) == 8192u,
                   "NUMA-bound arena exposes requested size");
        if (bytes != NULL) {
            bytes[0] = (unsigned char)0x5au;
            bytes[8191] = (unsigned char)0xa5u;
        }
        pal_mem_free(mem);
    }

    check_true(pal_numa_set_membind(-1) == LB_STATUS_INVALID_ARG,
               "pal_numa_set_membind rejects negative node id");
    status = pal_numa_set_membind(0);
    check_true(status == LB_STATUS_OK || status == LB_STATUS_UNSUPPORTED,
               "pal_numa_set_membind(0) succeeds or reports unsupported");
    status = pal_numa_reset_membind();
    check_true(status == LB_STATUS_OK || status == LB_STATUS_UNSUPPORTED,
               "pal_numa_reset_membind succeeds or reports unsupported");

    check_true(pal_numa_current_node(NULL) == LB_STATUS_INVALID_ARG,
               "pal_numa_current_node rejects NULL output");
    status = pal_numa_current_node(&current_node);
    check_true(status == LB_STATUS_OK || status == LB_STATUS_UNSUPPORTED,
               "pal_numa_current_node succeeds or reports unsupported");
}

static void test_run_metadata_and_hints(void)
{
    char host[LB_NAME_MAX] = {0};
    char stamp[LB_NAME_MAX] = {0};
    char run_id[LB_NAME_MAX] = {0};
    uint64_t l1i = 0u;
    uint64_t l2 = 0u;
    uint64_t l3 = 0u;
    bool virtualized = false;

    pal_hostname(host, sizeof(host));
    check_true(host[0] != '\0', "pal_hostname returns a non-empty host name");

    pal_timestamp_utc(stamp, sizeof(stamp));
    check_true(strcmp(stamp, "unknown") == 0 ||
                   (strlen(stamp) == 20u && stamp[4] == '-' && stamp[7] == '-' &&
                    stamp[10] == 'T' && stamp[13] == ':' && stamp[16] == ':' && stamp[19] == 'Z'),
               "pal_timestamp_utc returns an ISO-8601 UTC timestamp");

    pal_run_id(run_id, sizeof(run_id));
    check_true(run_id[0] != '\0' && strchr(run_id, '-') != NULL,
               "pal_run_id returns a non-empty identifier");

    l2 = pal_l2_cache_bytes_hint(-1);
    l3 = pal_l3_cache_bytes_hint(0);
    l1i = pal_l1i_cache_bytes_hint(0);
    virtualized = pal_is_virtualized();
    check_true(l2 == 0u || l2 >= 1024u, "pal_l2_cache_bytes_hint is sane or unavailable");
    check_true(l3 == 0u || l3 >= 1024u, "pal_l3_cache_bytes_hint is sane or unavailable");
    check_true(l1i == 0u || l1i >= 1024u, "pal_l1i_cache_bytes_hint is sane or unavailable");
    check_true(virtualized == pal_is_virtualized(), "pal_is_virtualized is stable within a run");

    /* Zero capacity and NULL buffers must be harmless no-ops. */
    pal_hostname(NULL, 0u);
    pal_timestamp_utc(NULL, 0u);
    pal_run_id(NULL, 0u);
}

static void test_compiler_primitives(void)
{
    const uint32_t values[4] = {1u, 2u, 3u, 4u};
    uint64_t aligned[2] = {UINT64_C(0x1122334455667788), UINT64_C(0x99aabbccddeeff00)};
    const uint64_t *aligned_ptr = (const uint64_t *)PAL_ASSUME_ALIGNED(aligned, 8u);
    uint64_t ticks = pal_now_ns();
    double scale = 1.5;
    uint32_t sum = 0u;

    PAL_BARRIER();
    PAL_KEEP_INT(ticks);
    PAL_KEEP_FP(scale);
    PAL_BLOCK_IFCONV();
    sum = pal_test_scalar_sum(values, 4u);

    check_true(ticks != 0u, "PAL_KEEP_INT preserves a live value");
    check_true(scale > 0.0, "PAL_KEEP_FP preserves a live value");
    check_true(sum == 10u, "scalar sum helper stays correct");
    check_true(aligned_ptr == aligned && aligned_ptr[1] == UINT64_C(0x99aabbccddeeff00),
               "PAL_ASSUME_ALIGNED preserves pointer and values");
    if (pal_fsqrt_supported()) {
        check_true(pal_fsqrt_f64(4.0) == 2.0, "pal_fsqrt_f64 computes square root");
    }
}

int main(void)
{
    test_now_ns();
    test_page_size();
    test_total_ram();
    test_safe_max_mem();
    test_mem_invalid();
    test_mem_alloc_ok(0u, "pal_mem_alloc(flags=0) returns a handle");
    test_mem_alloc_ok(PAL_MEM_NO_THP, "pal_mem_alloc(NO_THP) returns a handle");
    test_mem_alloc_ok(PAL_MEM_THP, "pal_mem_alloc(THP) returns a handle");
    test_mem_odd_size();
    test_thp();
    test_arch_name();
    test_cpu_and_pinning();
    test_cpu_list();
    test_qos();
    test_thread_lifecycle();
    test_thread_pinned();
    test_thread_pin_status();
    test_atomics();
    test_ipc();
    test_io();
    test_os_syscall();
    test_os_ctx_thread();
    test_os_ctx_proc();
    test_os_wakeup();
    test_os_shootdown();
    test_os_fork();
    test_os_sig();
    test_os_sig_blocked();
    test_os_sleep();
    test_os_swap();
    test_numa();
    test_run_metadata_and_hints();
    test_compiler_primitives();

    printf("test_pal: %d checks, %d failures\n", g_checks, g_failures);
    return (g_failures == 0) ? 0 : 1;
}
