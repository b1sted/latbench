/* SPDX-License-Identifier: GPL-3.0 */

#include "bench.h"

#include <inttypes.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "bench_common.h"
#include "defs.h"
#include "pal/compiler.h"
#include "pal/pal.h"
#include "passport.h"
#include "stats.h"
#include "tty.h"
#include "types.h"
#include "util.h"

/* dram bw: sequential read, write, and copy over a working set above L3. */
#define DRAM_BW_MAX_BYTES (UINT64_C(512) * UINT64_C(1024) * UINT64_C(1024))
#define DRAM_BW_MIN_BYTES 4096u
#define DRAM_BW_REPEATS 3u
#define DRAM_BW_MAX_THREADS 64u
/*
 * 64 workers can oversubscribe a small host by 4x or more. The old 5 s
 * deadline occasionally expired under load even though every worker was
 * healthy. Keep the ceiling generous and let the main thread sleep instead of
 * spinning, so it cannot starve the workers it is waiting for.
 */
#define DRAM_BW_READY_TIMEOUT_NS UINT64_C(30000000000)
#define DRAM_BW_PATTERN_READ 0u
#define DRAM_BW_PATTERN_WRITE 1u
#define DRAM_BW_PATTERN_COPY 2u

/*
 * dram row: model a 4 KiB DRAM row buffer as sixteen 256-byte nodes. The row
 * size is a property of the memory controller, not of the OS page size, so it
 * stays at 4 KiB even on 16 KiB-page systems (Apple Silicon). The OS page size
 * only aligns the arena.
 */
#define DRAM_ROW_BYTES 4096u
#define DRAM_ROW_NODES_PER_ROW 16u
#define DRAM_ROW_NODE_BYTES (DRAM_ROW_BYTES / DRAM_ROW_NODES_PER_ROW)
#define DRAM_ROW_NODE_PAD (DRAM_ROW_NODE_BYTES - sizeof(lb_chase_node_t))
#define DRAM_ROW_MAX_BYTES (UINT64_C(256) * UINT64_C(1024) * UINT64_C(1024))
#define DRAM_ROW_MIN_ROWS 2u
#define DRAM_ROW_ACCESSES UINT64_C(1048576)
#define DRAM_ROW_WARMUP UINT64_C(65536)
#define DRAM_ROW_REPEATS 5u

/* Compact auto mode: fewer accesses and repeats; arenas stay above L3. */
#define DRAM_FAST_MAX_BYTES (UINT64_C(256) * UINT64_C(1024) * UINT64_C(1024))
#define DRAM_BW_FAST_REPEATS 2u
#define DRAM_ROW_FAST_ACCESSES UINT64_C(262144)
#define DRAM_ROW_FAST_REPEATS 5u
#define DRAM_ROW_MAX_ACCESSES UINT64_C(1048576)
#define DRAM_LAT_MAX_ACCESSES UINT64_C(1048576)

/* dram lat: randomized pointer chase above L3, with and without huge pages. */
#define DRAM_LAT_NODE_BYTES 64u
#define DRAM_LAT_NODE_PAD (DRAM_LAT_NODE_BYTES - sizeof(lb_chase_node_t))
#define DRAM_LAT_MAX_BYTES (UINT64_C(256) * UINT64_C(1024) * UINT64_C(1024))
#define DRAM_LAT_FAST_MAX_BYTES (UINT64_C(256) * UINT64_C(1024) * UINT64_C(1024))
#define DRAM_LAT_MIN_NODES 1024u
#define DRAM_LAT_ACCESSES UINT64_C(1048576)
#define DRAM_LAT_FAST_ACCESSES UINT64_C(262144)
#define DRAM_LAT_WARMUP UINT64_C(65536)
#define DRAM_LAT_FAST_WARMUP UINT64_C(16384)
#define DRAM_LAT_REPEATS 3u
#define DRAM_LAT_FAST_REPEATS 2u
#define DRAM_LAT_THP_MIN_BYTES ((size_t)2u * 1024u * 1024u)

typedef struct dram_lat_node_t {
    lb_chase_node_t head;
    /* Structural padding: fixes the node stride at one cache line. */
    uint8_t pad[DRAM_LAT_NODE_PAD]; /* cppcheck-suppress unusedStructMember */
} dram_lat_node_t;

typedef struct dram_node_t {
    lb_chase_node_t head;
    /* Structural padding: fixes the node stride at 256 bytes. */
    uint8_t pad[DRAM_ROW_NODE_PAD]; /* cppcheck-suppress unusedStructMember */
} dram_node_t;

/* Main/worker start and stop gates for one multi-threaded bandwidth sample. */
typedef struct dram_bw_shared_t {
    uint32_t ready;
    uint32_t go;
} dram_bw_shared_t;

/* One worker's slice of the arena for read, write, or copy. */
typedef struct dram_bw_ctx_t {
    uint64_t *dst;
    const uint64_t *src;
    size_t words;
    uint64_t seed;
    uint32_t pattern;
    uint64_t end_ns;
    dram_bw_shared_t *shared;
} dram_bw_ctx_t;

/*
 * Volatile result sink. Every timed loop publishes its checksum here so the
 * optimizer cannot discard the dependent loads or the dirty stores.
 */
static volatile uint64_t g_dram_sink = 0u;

static double dram_gib_per_s(uint64_t bytes, uint64_t elapsed_ns)
{
    if (elapsed_ns == 0u) {
        return 0.0;
    }
    return ((double)bytes * 1.0e9) / ((double)elapsed_ns * 1073741824.0);
}

static double dram_best(const double *samples, size_t count)
{
    double best = 0.0;
    size_t i = 0u;

    for (i = 0u; i < count; i++) {
        if (samples[i] > best) {
            best = samples[i];
        }
    }
    return best;
}

/* ---------------------------------------------------------------- dram bw */

static PAL_NOINLINE uint64_t dram_bw_read(const uint64_t *data, size_t words)
{
    uint64_t a0 = 0u;
    uint64_t a1 = 0u;
    uint64_t a2 = 0u;
    uint64_t a3 = 0u;
    uint64_t a4 = 0u;
    uint64_t a5 = 0u;
    uint64_t a6 = 0u;
    uint64_t a7 = 0u;
    size_t i = 0u;

    for (i = 0u; (i + 8u) <= words; i += 8u) {
        a0 += data[i];
        a1 += data[i + 1u];
        a2 += data[i + 2u];
        a3 += data[i + 3u];
        a4 += data[i + 4u];
        a5 += data[i + 5u];
        a6 += data[i + 6u];
        a7 += data[i + 7u];
    }
    for (; i < words; i++) {
        a0 += data[i];
    }

    a0 += a1 + a2 + a3 + a4 + a5 + a6 + a7;
    PAL_KEEP_INT(a0);
    PAL_BARRIER();
    g_dram_sink = a0;
    return a0;
}

static PAL_NOINLINE uint64_t dram_bw_write(uint64_t *data, size_t words, uint64_t seed)
{
    uint64_t value = seed;
    size_t i = 0u;

    for (i = 0u; i < words; i++) {
        data[i] = value;
        value += UINT64_C(0x9e3779b97f4a7c15);
    }

    PAL_KEEP_INT(value);
    PAL_BARRIER();
    g_dram_sink = value;
    return value;
}

static PAL_NOINLINE uint64_t dram_bw_copy(uint64_t *dst, const uint64_t *src, size_t words)
{
    uint64_t acc = 0u;
    size_t i = 0u;

    for (i = 0u; i < words; i++) {
        const uint64_t value = src[i];

        dst[i] = value;
        acc ^= value;
    }

    PAL_KEEP_INT(acc);
    PAL_BARRIER();
    g_dram_sink = acc;
    return acc;
}

static double dram_bw_read_sample(const uint64_t *data, size_t words)
{
    const uint64_t bytes = (uint64_t)words * (uint64_t)sizeof(uint64_t);
    const uint64_t begin = pal_now_ns();
    const uint64_t sink = dram_bw_read(data, words);
    uint64_t end = pal_now_ns();

    g_dram_sink = sink;
    if (end <= begin) {
        end = begin + 1u;
    }
    return dram_gib_per_s(bytes, end - begin);
}

static double dram_bw_write_sample(uint64_t *data, size_t words)
{
    const uint64_t bytes = (uint64_t)words * (uint64_t)sizeof(uint64_t);
    const uint64_t begin = pal_now_ns();
    const uint64_t sink = dram_bw_write(data, words, UINT64_C(0x517cc1b727220a95));
    uint64_t end = pal_now_ns();

    g_dram_sink = sink;
    if (end <= begin) {
        end = begin + 1u;
    }
    return dram_gib_per_s(bytes, end - begin);
}

static double dram_bw_copy_sample(uint64_t *dst, const uint64_t *src, size_t words)
{
    const uint64_t bytes = (uint64_t)words * (uint64_t)sizeof(uint64_t);
    const uint64_t begin = pal_now_ns();
    const uint64_t sink = dram_bw_copy(dst, src, words);
    uint64_t end = pal_now_ns();

    g_dram_sink = sink;
    if (end <= begin) {
        end = begin + 1u;
    }
    return dram_gib_per_s(bytes, end - begin);
}

static void dram_bw_worker_pass(const dram_bw_ctx_t *ctx)
{
    switch (ctx->pattern) {
    case DRAM_BW_PATTERN_READ:
        (void)dram_bw_read(ctx->src, ctx->words);
        break;
    case DRAM_BW_PATTERN_WRITE:
        (void)dram_bw_write(ctx->dst, ctx->words, ctx->seed);
        break;
    default:
        (void)dram_bw_copy(ctx->dst, ctx->src, ctx->words);
        break;
    }
}

static void dram_bw_worker(void *arg)
{
    dram_bw_ctx_t *ctx = arg;
    dram_bw_shared_t *shared = ctx->shared;

    /* One idle pass warms this slice's L1/L2/TLB before the timed region. */
    dram_bw_worker_pass(ctx);
    (void)pal_atomic_fetch_add_u32(&shared->ready, 1u);
    while (pal_atomic_load_u32_relaxed(&shared->go) == 0u) {
        /* Wait for the main thread to open the start gate. */
    }

    dram_bw_worker_pass(ctx);
    ctx->end_ns = pal_now_ns();
}

static void dram_bw_setup_ctxs(dram_bw_ctx_t *ctxs, uint32_t mt_threads, uint32_t pattern,
                               uint64_t *base, const uint64_t *copy_src, size_t slice_words)
{
    uint32_t t = 0u;

    for (t = 0u; t < mt_threads; t++) {
        const uint64_t seed = UINT64_C(0x517cc1b727220a95) ^ (uint64_t)t;

        ctxs[t].dst = NULL;
        ctxs[t].src = NULL;
        ctxs[t].words = slice_words;
        ctxs[t].seed = seed;
        ctxs[t].pattern = pattern;
        ctxs[t].end_ns = 0u;
        ctxs[t].shared = NULL;

        if (pattern == DRAM_BW_PATTERN_READ) {
            ctxs[t].src = base + ((size_t)t * slice_words);
        } else if (pattern == DRAM_BW_PATTERN_WRITE) {
            ctxs[t].dst = base + ((size_t)t * slice_words);
        } else {
            ctxs[t].dst = base + ((size_t)t * slice_words);
            ctxs[t].src = copy_src + ((size_t)t * slice_words);
        }
    }
}

/*
 * Run one multi-threaded bandwidth sample. Workers warm their slice and then
 * block on the start gate. Joining immediately lets the main thread sleep in
 * the kernel instead of competing for a core under tight cpusets (taskset).
 */
static lb_status_t dram_bw_mt_measure(dram_bw_ctx_t *ctxs, pal_thread_t **threads,
                                      uint32_t mt_threads, size_t slice_words, const int32_t *cpus,
                                      size_t avail_cpus, bool pin_workers, double *gibs)
{
    dram_bw_shared_t shared = {0};
    const uint64_t bytes = (uint64_t)slice_words * (uint64_t)mt_threads * sizeof(uint64_t);
    uint64_t begin = 0u;
    uint64_t end = 0u;
    uint32_t spawned = 0u;
    uint32_t t = 0u;
    lb_status_t status = LB_STATUS_OK;

    for (t = 0u; t < mt_threads; t++) {
        const int32_t pin_cpu = pin_workers ? cpus[(size_t)t % avail_cpus] : (int32_t)-1;

        /* cppcheck-suppress autoVariables */
        ctxs[t].shared = &shared;
        threads[t] = pal_thread_spawn(dram_bw_worker, &ctxs[t], pin_cpu, !pin_workers);
        if (threads[t] == NULL) {
            status = LB_STATUS_ERROR;
            goto release;
        }
        spawned++;
    }

    {
        const uint64_t deadline = pal_now_ns() + DRAM_BW_READY_TIMEOUT_NS;

        while (pal_atomic_load_u32(&shared.ready) < mt_threads) {
            if (pal_now_ns() >= deadline) {
                tty_err("dram bw: worker threads did not become ready");
                status = LB_STATUS_ERROR;
                goto release;
            }
            pal_sleep_ms(1u);
        }
    }

    begin = pal_now_ns();
    pal_atomic_store_u32(&shared.go, 1u);
    for (t = 0u; t < spawned; t++) {
        if (pal_thread_join(threads[t]) != LB_STATUS_OK) {
            status = LB_STATUS_ERROR;
        }
        threads[t] = NULL;
        if (ctxs[t].end_ns > end) {
            end = ctxs[t].end_ns;
        }
    }
    if (end <= begin) {
        end = begin + 1u;
    }
    *gibs = dram_gib_per_s(bytes, end - begin);

release:
    if (status != LB_STATUS_OK) {
        /* Unblock any worker still spinning on the start gate before join. */
        pal_atomic_store_u32(&shared.go, 1u);
    }
    for (t = 0u; t < spawned; t++) {
        if (threads[t] != NULL) {
            (void)pal_thread_join(threads[t]);
            threads[t] = NULL;
        }
    }
    return status;
}

static uint32_t dram_bw_choose_threads(const lb_cfg_t *cfg, size_t copy_bytes)
{
    const uint64_t max_by_slice = (uint64_t)copy_bytes / (uint64_t)DRAM_BW_MIN_BYTES;
    uint32_t chosen = 0u;

    if (cfg->threads == 1u) {
        return 1u;
    }
    if (cfg->threads == 0u) {
        if (pal_cpu_count() < 2u || cfg->cpu_id >= 0) {
            return 1u;
        }
        chosen = pal_cpu_count();
    } else {
        chosen = cfg->threads;
    }

    if (chosen > DRAM_BW_MAX_THREADS) {
        chosen = DRAM_BW_MAX_THREADS;
    }
    if (max_by_slice == 0u) {
        chosen = 1u;
    } else if ((uint64_t)chosen > max_by_slice) {
        chosen = (uint32_t)max_by_slice;
    }
    if (chosen == 0u) {
        chosen = 1u;
    }
    if (cfg->threads > 1u && chosen < cfg->threads) {
        tty_warn("dram bw: reducing threads from %" PRIu32 " to %" PRIu32
                 " to keep a >= %u-byte slice",
                 cfg->threads, chosen, DRAM_BW_MIN_BYTES);
    }
    return chosen;
}

static void dram_bw_run_single(const lb_cfg_t *cfg, uint64_t *data, size_t words,
                               uint64_t *copy_dst, const uint64_t *copy_src, size_t copy_words,
                               size_t repeats, double *read_gibs, double *write_gibs,
                               double *copy_gibs)
{
    double read_samples[DRAM_BW_REPEATS] = {0.0};
    double write_samples[DRAM_BW_REPEATS] = {0.0};
    double copy_samples[DRAM_BW_REPEATS] = {0.0};
    size_t repeat = 0u;

    /* Warm the pages, the TLB entries, and the prefetchers before timing. */
    (void)dram_bw_read(data, words);
    (void)dram_bw_write(data, words, UINT64_C(0x517cc1b727220a95));
    (void)dram_bw_copy(copy_dst, copy_src, copy_words);

    for (repeat = 0u; repeat < repeats; repeat++) {
        read_samples[repeat] = dram_bw_read_sample(data, words);
    }
    lb_bench_cool(cfg);
    for (repeat = 0u; repeat < repeats; repeat++) {
        write_samples[repeat] = dram_bw_write_sample(data, words);
    }
    lb_bench_cool(cfg);
    for (repeat = 0u; repeat < repeats; repeat++) {
        copy_samples[repeat] = dram_bw_copy_sample(copy_dst, copy_src, copy_words);
    }
    lb_bench_cool(cfg);

    *read_gibs = dram_best(read_samples, repeats);
    *write_gibs = dram_best(write_samples, repeats);
    *copy_gibs = dram_best(copy_samples, repeats);
}

static lb_status_t dram_bw_run_multi(const lb_cfg_t *cfg, uint32_t mt_threads, uint64_t *data,
                                     uint64_t *copy_dst, const uint64_t *copy_src,
                                     size_t mt_slice_words, size_t mt_copy_slice_words,
                                     const int32_t *cpus, size_t avail_cpus, bool pin_workers,
                                     size_t repeats, double *mt_read_gibs, double *mt_write_gibs,
                                     double *mt_copy_gibs)
{
    dram_bw_ctx_t ctxs[DRAM_BW_MAX_THREADS] = {{0}};
    pal_thread_t *threads[DRAM_BW_MAX_THREADS] = {NULL};
    double mt_read_samples[DRAM_BW_REPEATS] = {0.0};
    double mt_write_samples[DRAM_BW_REPEATS] = {0.0};
    double mt_copy_samples[DRAM_BW_REPEATS] = {0.0};
    size_t repeat = 0u;

    for (repeat = 0u; repeat < repeats; repeat++) {
        dram_bw_setup_ctxs(ctxs, mt_threads, DRAM_BW_PATTERN_READ, data, NULL, mt_slice_words);
        const lb_status_t status =
            dram_bw_mt_measure(ctxs, threads, mt_threads, mt_slice_words, cpus, avail_cpus,
                               pin_workers, &mt_read_samples[repeat]);
        if (status != LB_STATUS_OK) {
            return status;
        }
    }
    lb_bench_cool(cfg);
    for (repeat = 0u; repeat < repeats; repeat++) {
        dram_bw_setup_ctxs(ctxs, mt_threads, DRAM_BW_PATTERN_WRITE, data, NULL, mt_slice_words);
        const lb_status_t status =
            dram_bw_mt_measure(ctxs, threads, mt_threads, mt_slice_words, cpus, avail_cpus,
                               pin_workers, &mt_write_samples[repeat]);
        if (status != LB_STATUS_OK) {
            return status;
        }
    }
    lb_bench_cool(cfg);
    for (repeat = 0u; repeat < repeats; repeat++) {
        dram_bw_setup_ctxs(ctxs, mt_threads, DRAM_BW_PATTERN_COPY, copy_dst, copy_src,
                           mt_copy_slice_words);
        const lb_status_t status =
            dram_bw_mt_measure(ctxs, threads, mt_threads, mt_copy_slice_words, cpus, avail_cpus,
                               pin_workers, &mt_copy_samples[repeat]);
        if (status != LB_STATUS_OK) {
            return status;
        }
    }
    lb_bench_cool(cfg);

    *mt_read_gibs = dram_best(mt_read_samples, repeats);
    *mt_write_gibs = dram_best(mt_write_samples, repeats);
    *mt_copy_gibs = dram_best(mt_copy_samples, repeats);
    return LB_STATUS_OK;
}

static void dram_bw_report_and_quality(const lb_cfg_t *cfg, size_t arena_bytes, bool mt_enabled,
                                       uint32_t mt_threads, double read_gibs, double write_gibs,
                                       double copy_gibs, double mt_read_gibs, double mt_write_gibs,
                                       double mt_copy_gibs, uint64_t baseline)
{
    double drift = 0.0;

    /* Keep the passport on the single-threaded figures for v0.1.0 compatibility. */
    lb_passport_mutable()->dram_read_gibs = read_gibs;
    lb_passport_mutable()->dram_write_gibs = write_gibs;

    tty_header(cfg, "  %-8s %12.2f", "read", read_gibs);
    tty_header(cfg, "  %-8s %12.2f", "write", write_gibs);
    tty_header(cfg, "  %-8s %12.2f", "copy", copy_gibs);
    tty_csv_row(cfg, "dram,bw,read,%.2f", read_gibs);
    tty_csv_row(cfg, "dram,bw,write,%.2f", write_gibs);
    tty_csv_row(cfg, "dram,bw,copy,%.2f", copy_gibs);
    if (mt_enabled) {
        tty_header(cfg, "  %-8s %12.2f", "mt read", mt_read_gibs);
        tty_header(cfg, "  %-8s %12.2f", "mt write", mt_write_gibs);
        tty_header(cfg, "  %-8s %12.2f", "mt copy", mt_copy_gibs);
        tty_csv_row(cfg, "dram,bw,mt_read,%.2f", mt_read_gibs);
        tty_csv_row(cfg, "dram,bw,mt_write,%.2f", mt_write_gibs);
        tty_csv_row(cfg, "dram,bw,mt_copy,%.2f", mt_copy_gibs);
    }

    tty_json_printf(cfg,
                    "{\"module\":\"dram\",\"subtest\":\"bw\",\"read_gibs\":%.2f,"
                    "\"write_gibs\":%.2f,\"copy_gibs\":%.2f,\"mt_threads\":%" PRIu32
                    ",\"mt_read_gibs\":%.2f,\"mt_write_gibs\":%.2f,\"mt_copy_gibs\":%.2f}\n",
                    tty_json_finite(read_gibs), tty_json_finite(write_gibs),
                    tty_json_finite(copy_gibs), mt_enabled ? mt_threads : 1u,
                    tty_json_finite(mt_read_gibs), tty_json_finite(mt_write_gibs),
                    tty_json_finite(mt_copy_gibs));

    tty_blank(cfg);
    drift = lb_bench_canary_finish_drift(cfg, baseline, true);
    if (lb_bench_check_above_llc(cfg, arena_bytes, 2u, &lb_passport_mutable()->quality.dram_bw)) {
        lb_passport_set_quality(&lb_passport_mutable()->quality.dram_bw,
                                (drift < -10.0) ? LB_QUALITY_NOISY : LB_QUALITY_OK,
                                (drift < -10.0) ? "dvfs_drift" : "measured");
    }
}

lb_status_t dram_bw_run(const lb_cfg_t *cfg)
{
    pal_mem_t *arena = NULL;
    uint64_t *data = NULL;
    uint64_t *copy_src = NULL;
    uint64_t *copy_dst = NULL;
    size_t page_size = 0u;
    size_t arena_bytes = 0u;
    size_t copy_bytes = 0u;
    size_t words = 0u;
    size_t copy_words = 0u;
    double read_gibs = 0.0;
    double write_gibs = 0.0;
    double copy_gibs = 0.0;
    uint32_t mt_threads = 1u;
    bool mt_enabled = false;
    bool pin_workers = false;
    size_t avail_cpus = 0u;
    int32_t cpus[DRAM_BW_MAX_THREADS] = {0};
    size_t mt_slice_words = 0u;
    size_t mt_copy_slice_words = 0u;
    double mt_read_gibs = 0.0;
    double mt_write_gibs = 0.0;
    double mt_copy_gibs = 0.0;
    uint32_t dram_scale = LB_BENCH_DEFAULT_DRAM_SCALE;
    size_t repeats = 0u;
    uint64_t baseline = 0u;
    lb_status_t status = LB_STATUS_NOMEM;

    if (cfg == NULL) {
        return LB_STATUS_INVALID_ARG;
    }
    repeats = cfg->fast ? DRAM_BW_FAST_REPEATS : DRAM_BW_REPEATS;
    if (cfg->dram_scale > 0u) {
        dram_scale = cfg->dram_scale;
    }
    if (!lb_bench_require_page_size(&page_size)) {
        return LB_STATUS_UNSUPPORTED;
    }

    lb_bench_apply_runtime(cfg);

    arena_bytes = lb_bench_working_set_bytes(
        cfg, cfg->fast ? DRAM_FAST_MAX_BYTES : DRAM_BW_MAX_BYTES, dram_scale, false);
    arena_bytes = (arena_bytes / page_size) * page_size;
    if (arena_bytes < DRAM_BW_MIN_BYTES) {
        tty_err("memory budget is too small for dram bw");
        return LB_STATUS_NOMEM;
    }
    /*
     * Read and write use the whole budget-sized arena. Copy needs two
     * non-overlapping regions, so it uses the two halves of the same arena:
     * peak memory stays at arena_bytes and never exceeds the safe budget.
     * Splitting the allocation up front used to halve read/write throughput
     * measurements and leave them below large L3/SLC caches.
     */
    copy_bytes = ((arena_bytes / 2u) / page_size) * page_size;
    if (copy_bytes < DRAM_BW_MIN_BYTES) {
        tty_err("memory budget is too small for dram bw");
        return LB_STATUS_NOMEM;
    }
    words = arena_bytes / sizeof(uint64_t);
    copy_words = copy_bytes / sizeof(uint64_t);
    lb_passport_mutable()->measurement.dram_bw_arena_bytes = (uint64_t)arena_bytes;

    mt_threads = dram_bw_choose_threads(cfg, copy_bytes);
    mt_enabled = mt_threads >= 2u;
    if (mt_enabled) {
        const size_t min_slice_words = (size_t)DRAM_BW_MIN_BYTES / sizeof(uint64_t);

        mt_slice_words = words / (size_t)mt_threads;
        mt_slice_words = (mt_slice_words / 8u) * 8u;
        mt_copy_slice_words = copy_words / (size_t)mt_threads;
        mt_copy_slice_words = (mt_copy_slice_words / 8u) * 8u;
        if (mt_slice_words < min_slice_words || mt_copy_slice_words < min_slice_words) {
            mt_enabled = false;
        }
    }
    if (mt_enabled) {
        if (pal_cpu_list(cpus, DRAM_BW_MAX_THREADS, &avail_cpus) != LB_STATUS_OK) {
            avail_cpus = 0u;
        }
        pin_workers = pal_pin_supported() && avail_cpus > 0u;
    }

    arena = pal_mem_alloc(arena_bytes, lb_bench_arena_flags(cfg));
    if (arena == NULL) {
        tty_err("cannot allocate a %zu-byte dram bw buffer", arena_bytes);
        goto cleanup;
    }
    data = pal_mem_data(arena);
    if (data == NULL) {
        goto cleanup;
    }
    copy_src = data;
    copy_dst = data + copy_words;

    {
        char human[LB_NAME_MAX] = {0};

        (void)tty_format_bytes((uint64_t)arena_bytes, human, sizeof(human));
        tty_section(cfg, "DRAM bandwidth");
        tty_kv(cfg, "Buffer", "%s (copy uses two halves)", human);
        tty_kv(cfg, "Repeats", "%zu", repeats);
        if (mt_enabled) {
            tty_kv(cfg, "MT threads", "%" PRIu32, mt_threads);
        }
    }
    tty_blank(cfg);
    tty_header(cfg, "  %-8s %12s", "Pattern", "GiB/s");
    tty_csv_row(cfg, "dram,bw,pattern,gib_per_s");

    baseline = stats_canary_baseline(LB_BENCH_CANARY_MS);

    dram_bw_run_single(cfg, data, words, copy_dst, copy_src, copy_words, repeats, &read_gibs,
                       &write_gibs, &copy_gibs);

    if (mt_enabled) {
        status = dram_bw_run_multi(cfg, mt_threads, data, copy_dst, copy_src, mt_slice_words,
                                   mt_copy_slice_words, cpus, avail_cpus, pin_workers, repeats,
                                   &mt_read_gibs, &mt_write_gibs, &mt_copy_gibs);
        if (status != LB_STATUS_OK) {
            goto cleanup;
        }
    }

    dram_bw_report_and_quality(cfg, arena_bytes, mt_enabled, mt_threads, read_gibs, write_gibs,
                               copy_gibs, mt_read_gibs, mt_write_gibs, mt_copy_gibs, baseline);
    status = LB_STATUS_OK;

cleanup:
    pal_mem_free(arena);
    return status;
}

/* --------------------------------------------------------------- dram row */

static void dram_row_order_same(size_t *order, const size_t *row_order, const size_t *inner,
                                size_t row_count)
{
    size_t pos = 0u;
    size_t row = 0u;

    for (row = 0u; row < row_count; row++) {
        const size_t base = row_order[row] * (size_t)DRAM_ROW_NODES_PER_ROW;

        for (size_t slot = 0u; slot < DRAM_ROW_NODES_PER_ROW; slot++) {
            order[pos] = base + inner[slot];
            pos++;
        }
    }
}

static void dram_row_link_sequence(dram_node_t *nodes, const size_t *order, size_t node_count)
{
    size_t i = 0u;

    for (i = 0u; i < node_count; i++) {
        const size_t next = (i + 1u < node_count) ? (i + 1u) : 0u;

        nodes[order[i]].head.next = &nodes[order[next]].head;
    }
}

/*
 * Classify the same-row versus cross-row delta. A non-positive delta means the
 * probe did not observe row-buffer locality at all; a small positive delta is
 * indistinguishable from normal run-to-run noise. Only a clearly positive
 * delta may be published as a usable row-buffer signal.
 */
void dram_row_delta_quality(double delta_ns, double delta_pct, lb_metric_quality_t *q_out)
{
    if (q_out == NULL) {
        return;
    }
    if (delta_ns <= 0.0) {
        lb_passport_set_quality(q_out, LB_QUALITY_NO_SIGNAL, "non_positive_delta");
    } else if (delta_pct < 5.0) {
        lb_passport_set_quality(q_out, LB_QUALITY_NOISY, "small_delta");
    } else {
        lb_passport_set_quality(q_out, LB_QUALITY_OK, "measured");
    }
}

typedef enum dram_row_pattern_t {
    LB_DRAM_ROW_PATTERN_SAME = 0,
    LB_DRAM_ROW_PATTERN_CROSS = 1
} dram_row_pattern_t;

/*
 * Measure one row pattern in a private arena. Keeping same-row and cross-row
 * on separate mappings removes any chance that the link layout, page colouring,
 * or dirty cache lines left by the first pass bias the second one.
 */
static lb_status_t dram_row_measure_pattern(const lb_cfg_t *cfg, size_t row_count,
                                            size_t node_count, uint64_t accesses, size_t repeats,
                                            dram_row_pattern_t pattern, uint64_t seed,
                                            double *samples)
{
    const size_t arena_bytes = row_count * DRAM_ROW_BYTES;
    pal_mem_t *arena = NULL;
    dram_node_t *nodes = NULL;
    size_t *order = NULL;
    size_t *row_order = NULL;
    size_t inner[DRAM_ROW_NODES_PER_ROW] = {0u};
    size_t repeat = 0u;
    lb_status_t status = LB_STATUS_NOMEM;

    if (samples == NULL) {
        return LB_STATUS_INVALID_ARG;
    }

    arena = pal_mem_alloc(arena_bytes, lb_bench_arena_flags(cfg));
    if (arena == NULL) {
        tty_err("cannot allocate a %zu-byte dram row arena", arena_bytes);
        return LB_STATUS_NOMEM;
    }
    nodes = pal_mem_data(arena);
    if (nodes == NULL) {
        goto cleanup;
    }
    order = malloc(node_count * sizeof(*order));
    if (order == NULL) {
        goto cleanup;
    }

    if (pattern == LB_DRAM_ROW_PATTERN_SAME) {
        row_order = malloc(row_count * sizeof(*row_order));
        if (row_order == NULL) {
            goto cleanup;
        }
        status = util_sattolo_indices(row_order, row_count, seed);
        if (status != LB_STATUS_OK) {
            goto cleanup;
        }
        status = util_sattolo_indices(inner, DRAM_ROW_NODES_PER_ROW,
                                      seed ^ UINT64_C(0x517cc1b727220a95));
        if (status != LB_STATUS_OK) {
            goto cleanup;
        }
        dram_row_order_same(order, row_order, inner, row_count);
        dram_row_link_sequence(nodes, order, node_count);

        (void)lb_bench_chase_hops(&nodes[order[0]].head, DRAM_ROW_WARMUP / 4u);
        for (repeat = 0u; repeat < repeats; repeat++) {
            samples[repeat] = lb_bench_chase_sample(&nodes[order[0]].head, accesses);
        }
    } else {
        status = lb_bench_link_strided(nodes, node_count, sizeof(*nodes), order, seed);
        if (status != LB_STATUS_OK) {
            goto cleanup;
        }

        (void)lb_bench_chase_hops(&nodes[0].head, DRAM_ROW_WARMUP / 4u);
        for (repeat = 0u; repeat < repeats; repeat++) {
            samples[repeat] = lb_bench_chase_sample(&nodes[0].head, accesses);
        }
    }
    lb_bench_cool(cfg);
    status = LB_STATUS_OK;

cleanup:
    free(row_order);
    free(order);
    pal_mem_free(arena);
    return status;
}

static lb_status_t dram_row_measure_both(const lb_cfg_t *cfg, size_t row_count, size_t node_count,
                                         uint64_t accesses, size_t repeats, uint64_t order_seed,
                                         bool cross_first, double *same_samples,
                                         double *cross_samples)
{
    const dram_row_pattern_t first_pattern =
        cross_first ? LB_DRAM_ROW_PATTERN_CROSS : LB_DRAM_ROW_PATTERN_SAME;
    const dram_row_pattern_t second_pattern =
        cross_first ? LB_DRAM_ROW_PATTERN_SAME : LB_DRAM_ROW_PATTERN_CROSS;
    const uint64_t same_seed = order_seed ^ UINT64_C(0x6a09e667f3bcc909);
    const uint64_t cross_seed = order_seed ^ UINT64_C(0x3c6ef372fe94f82b);
    double *first_samples = cross_first ? cross_samples : same_samples;
    double *second_samples = cross_first ? same_samples : cross_samples;
    lb_status_t status = LB_STATUS_OK;

    status = dram_row_measure_pattern(cfg, row_count, node_count, accesses, repeats, first_pattern,
                                      cross_first ? cross_seed : same_seed, first_samples);
    if (status != LB_STATUS_OK) {
        return status;
    }
    return dram_row_measure_pattern(cfg, row_count, node_count, accesses, repeats, second_pattern,
                                    cross_first ? same_seed : cross_seed, second_samples);
}

static void dram_row_report_and_quality(const lb_cfg_t *cfg, size_t arena_bytes,
                                        const double *same_samples, const double *cross_samples,
                                        size_t repeats, uint64_t baseline)
{
    double same_ns = stats_percentile(same_samples, repeats, STATS_NOISE_PERCENTILE);
    double cross_ns = stats_percentile(cross_samples, repeats, STATS_NOISE_PERCENTILE);
    double delta_ns = cross_ns - same_ns;
    double delta_pct = 0.0;
    double drift = 0.0;

    if (same_ns > 0.0) {
        delta_pct = (delta_ns / same_ns) * 100.0;
    }
    lb_passport_mutable()->row_delta_ns = delta_ns;
    lb_passport_mutable()->row_delta_pct = delta_pct;

    tty_header(cfg, "  %-10s %14.2f", "same-row", same_ns);
    tty_header(cfg, "  %-10s %14.2f", "cross-row", cross_ns);
    tty_header(cfg, "  %-10s %14.2f (%+.1f%%)", "difference", delta_ns, delta_pct);
    tty_csv_row(cfg, "dram,row,same-row,%.2f", same_ns);
    tty_csv_row(cfg, "dram,row,cross-row,%.2f", cross_ns);
    tty_csv_row(cfg, "dram,row,difference,%.2f", delta_ns);

    tty_json_printf(cfg,
                    "{\"module\":\"dram\",\"subtest\":\"row\",\"same_row_ns\":%.2f,"
                    "\"cross_row_ns\":%.2f,\"difference_ns\":%.2f,\"difference_pct\":%.2f}\n",
                    tty_json_finite(same_ns), tty_json_finite(cross_ns), tty_json_finite(delta_ns),
                    tty_json_finite(delta_pct));

    tty_blank(cfg);
    drift = lb_bench_canary_finish_drift(cfg, baseline, true);
    if (lb_bench_check_above_llc(cfg, arena_bytes, 2u, &lb_passport_mutable()->quality.dram_row)) {
        lb_metric_quality_t delta_quality = {0};

        dram_row_delta_quality(delta_ns, delta_pct, &delta_quality);
        if (delta_quality.status == LB_QUALITY_OK && drift < -10.0) {
            lb_passport_set_quality(&lb_passport_mutable()->quality.dram_row, LB_QUALITY_NOISY,
                                    "dvfs_drift");
        } else {
            lb_passport_set_quality(&lb_passport_mutable()->quality.dram_row, delta_quality.status,
                                    delta_quality.reason);
        }
    }
}

lb_status_t dram_row_run(const lb_cfg_t *cfg)
{
    size_t page_size = 0u;
    size_t arena_bytes = 0u;
    size_t row_count = 0u;
    size_t node_count = 0u;
    double same_samples[DRAM_ROW_REPEATS] = {0.0};
    double cross_samples[DRAM_ROW_REPEATS] = {0.0};
    uint64_t accesses = 0u;
    uint64_t order_seed = 0u;
    size_t repeats = 0u;
    uint64_t baseline = 0u;
    bool cross_first = false;
    lb_status_t status = LB_STATUS_NOMEM;

    if (cfg == NULL) {
        return LB_STATUS_INVALID_ARG;
    }
    accesses = cfg->fast ? DRAM_ROW_FAST_ACCESSES : DRAM_ROW_ACCESSES;
    repeats = DRAM_ROW_REPEATS;
    if (cfg->fast) {
        repeats = DRAM_ROW_FAST_REPEATS;
    }
    if (!lb_bench_require_page_size(&page_size)) {
        return LB_STATUS_UNSUPPORTED;
    }
    if (page_size < (size_t)DRAM_ROW_BYTES) {
        tty_err("dram row requires at least %u-byte pages (found %zu)", DRAM_ROW_BYTES, page_size);
        return LB_STATUS_UNSUPPORTED;
    }

    lb_bench_apply_runtime(cfg);

    /*
     * Fill the whole arena with 4 KiB rows even when the OS page is 16 KiB,
     * and scale to 3x L3 so rounding stays above the 2x L3 validity boundary.
     */
    {
        const uint32_t row_scale = (cfg->dram_scale > 0u) ? cfg->dram_scale : 3u;
        arena_bytes = lb_bench_working_set_bytes(cfg, DRAM_ROW_MAX_BYTES, row_scale, true);
    }
    arena_bytes = (arena_bytes / page_size) * page_size;
    row_count = arena_bytes / DRAM_ROW_BYTES;
    if (row_count < DRAM_ROW_MIN_ROWS) {
        tty_err("memory budget is too small for dram row");
        return LB_STATUS_NOMEM;
    }
    node_count = row_count * (size_t)DRAM_ROW_NODES_PER_ROW;
    arena_bytes = row_count * DRAM_ROW_BYTES;
    lb_passport_mutable()->measurement.dram_row_arena_bytes = (uint64_t)arena_bytes;
    if (!cfg->fast && accesses < (uint64_t)node_count) {
        accesses = (uint64_t)node_count;
        if (accesses > DRAM_ROW_MAX_ACCESSES) {
            accesses = DRAM_ROW_MAX_ACCESSES;
        }
    }

    {
        char human[LB_NAME_MAX] = {0};

        (void)tty_format_bytes((uint64_t)arena_bytes, human, sizeof(human));
        tty_section(cfg, "DRAM row locality");
        tty_kv(cfg, "Arena", "%s (one private arena per pattern)", human);
        tty_kv(cfg, "Rows / nodes", "%zu / %zu", row_count, node_count);
        tty_kv(cfg, "Row / node stride", "%u / %u bytes", DRAM_ROW_BYTES, DRAM_ROW_NODE_BYTES);
        tty_kv(cfg, "Accesses / repeats", "%" PRIu64 " / %zu", accesses, repeats);
        tty_kv(cfg, "THP", cfg->no_thp ? "off" : "on");
    }
    tty_blank(cfg);
    tty_header(cfg, "  %-10s %14s", "Pattern", "ns/access");
    tty_csv_row(cfg, "dram,row,pattern,ns_per_access");

    baseline = stats_canary_baseline(LB_BENCH_CANARY_MS);

    /*
     * Randomise which pattern runs first. A fixed same-then-cross order lets
     * the first pass warm the page tables and prefetchers for the second one,
     * which is a plausible source of the negative deltas seen on ARM64.
     */
    order_seed = pal_now_ns() ^ UINT64_C(0x9e3779b97f4a7c15) ^ (uint64_t)(uintptr_t)cfg;
    cross_first = (order_seed & 1u) != 0u;
    tty_kv(cfg, "Order", "%s first", cross_first ? "cross-row" : "same-row");

    status = dram_row_measure_both(cfg, row_count, node_count, accesses, repeats, order_seed,
                                   cross_first, same_samples, cross_samples);
    if (status != LB_STATUS_OK) {
        goto cleanup;
    }

    dram_row_report_and_quality(cfg, arena_bytes, same_samples, cross_samples, repeats, baseline);
    status = LB_STATUS_OK;

cleanup:
    return status;
}

/* --------------------------------------------------------------- dram lat */

static lb_status_t dram_lat_measure(const pal_mem_t *arena, size_t *order, size_t node_count,
                                    uint64_t accesses, uint64_t warmup, size_t repeats,
                                    uint64_t seed, double *samples)
{
    dram_lat_node_t *nodes = pal_mem_data(arena);
    size_t repeat = 0u;
    size_t cursor = 0u;
    size_t warmup_step = 0u;
    lb_status_t status = LB_STATUS_OK;

    if (nodes == NULL || order == NULL || samples == NULL || node_count == 0u) {
        return LB_STATUS_INVALID_ARG;
    }

    status = lb_bench_link_strided(nodes, node_count, sizeof(*nodes), order, seed);
    if (status != LB_STATUS_OK) {
        return status;
    }

    /*
     * Start every timed pass at a different node so the warm-up cannot leave
     * the first repeat biased by a partially resident tail of the arena.
     */
    warmup_step = (size_t)(warmup % (uint64_t)node_count);
    if (warmup_step == 0u) {
        warmup_step = 1u;
    }
    (void)lb_bench_chase_hops(&nodes[cursor].head, warmup);
    for (repeat = 0u; repeat < repeats; repeat++) {
        cursor = (cursor + warmup_step) % node_count;
        samples[repeat] = lb_bench_chase_sample(&nodes[cursor].head, accesses);
    }
    return LB_STATUS_OK;
}

static lb_status_t dram_lat_run_thp(size_t arena_bytes, size_t *order, size_t node_count,
                                    uint64_t accesses, uint64_t warmup, size_t repeats,
                                    double *thp_ns, bool *thp_ok, const char **thp_note)
{
    double thp_samples[DRAM_LAT_REPEATS] = {0.0};
    pal_mem_t *arena = NULL;
    lb_thp_mode_t thp_mode = LB_THP_UNSUPPORTED;
    lb_status_t status = LB_STATUS_OK;

    *thp_ns = 0.0;
    *thp_ok = false;
    *thp_note = "unsupported";

    /* Pass 1: THP arena, a clean DRAM latency without page walks. */
    thp_mode = pal_thp_mode();
    if (thp_mode == LB_THP_UNSUPPORTED || thp_mode == LB_THP_NEVER) {
        *thp_note = (thp_mode == LB_THP_NEVER) ? "unsupported (sysfs: never)" : "unsupported";
        return LB_STATUS_OK;
    }
    if (arena_bytes < DRAM_LAT_THP_MIN_BYTES) {
        *thp_note = "unsupported (arena < 2 MiB)";
        return LB_STATUS_OK;
    }
    arena = pal_mem_alloc(arena_bytes, PAL_MEM_THP);
    if (arena == NULL) {
        *thp_note = "unsupported";
        return LB_STATUS_OK;
    }
    if (!pal_mem_is_thp(arena)) {
        /* malloc fallback or a rejected madvise: do not fake a THP result. */
        pal_mem_free(arena);
        *thp_note = "unsupported";
        return LB_STATUS_OK;
    }
    status = dram_lat_measure(arena, order, node_count, accesses, warmup, repeats,
                              UINT64_C(0x9e3779b97f4a7c15), thp_samples);
    /* Free before the second pass to avoid doubling peak RAM. */
    pal_mem_free(arena);
    if (status != LB_STATUS_OK) {
        return status;
    }
    *thp_ns = stats_percentile(thp_samples, repeats, STATS_NOISE_PERCENTILE);
    *thp_ok = true;
    return LB_STATUS_OK;
}

static void dram_lat_report_and_quality(const lb_cfg_t *cfg, size_t arena_bytes, bool thp_ok,
                                        double thp_ns, const char *thp_note, double no_thp_ns,
                                        uint64_t baseline)
{
    double delta_ns = 0.0;
    double drift = 0.0;

    tty_blank(cfg);
    tty_header(cfg, "  %-16s %14s", "Mode", "ns/access");
    tty_csv_row(cfg, "dram,lat,mode,ns_per_access");
    if (thp_ok) {
        tty_header(cfg, "  %-16s %14.2f", "THP", thp_ns);
        tty_csv_row(cfg, "dram,lat,thp,%.2f", thp_ns);
    } else {
        tty_header(cfg, "  %-16s %14s", "THP", thp_note);
        tty_csv_row(cfg, "dram,lat,thp,unsupported");
    }
    tty_header(cfg, "  %-16s %14.2f", "no-thp", no_thp_ns);
    tty_csv_row(cfg, "dram,lat,no-thp,%.2f", no_thp_ns);
    if (thp_ok) {
        delta_ns = no_thp_ns - thp_ns;
        const double delta_pct = (thp_ns > 0.0) ? ((delta_ns / thp_ns) * 100.0) : 0.0;

        tty_header(cfg, "  %-16s %+14.2f (%+.1f%%)", "page walk delta", delta_ns, delta_pct);
        tty_csv_row(cfg, "dram,lat,walk_delta,%.2f", delta_ns);
    }

    lb_passport_mutable()->ram_ns = thp_ok ? thp_ns : no_thp_ns;

    tty_json_printf(cfg,
                    "{\"module\":\"dram\",\"subtest\":\"lat\",\"thp_supported\":%s,"
                    "\"thp_ns\":%.2f,\"no_thp_ns\":%.2f,\"walk_delta_ns\":%.2f}\n",
                    thp_ok ? "true" : "false", tty_json_finite(thp_ns), tty_json_finite(no_thp_ns),
                    tty_json_finite(delta_ns));

    tty_blank(cfg);
    drift = lb_bench_canary_finish_drift(cfg, baseline, true);
    if (lb_bench_check_above_llc(cfg, arena_bytes, 2u, &lb_passport_mutable()->quality.ram)) {
        lb_passport_set_quality(&lb_passport_mutable()->quality.ram,
                                (drift < -10.0) ? LB_QUALITY_NOISY : LB_QUALITY_OK,
                                (drift < -10.0) ? "dvfs_drift" : "measured");
    }
}

lb_status_t dram_lat_run(const lb_cfg_t *cfg)
{
    pal_mem_t *arena = NULL;
    size_t *order = NULL;
    double no_thp_samples[DRAM_LAT_REPEATS] = {0.0};
    size_t page_size = 0u;
    size_t arena_bytes = 0u;
    size_t node_count = 0u;
    uint64_t accesses = 0u;
    uint64_t effective_accesses = 0u;
    uint64_t warmup = 0u;
    size_t repeats = 0u;
    uint64_t baseline = 0u;
    uint32_t dram_scale = LB_BENCH_DEFAULT_DRAM_SCALE;
    double thp_ns = 0.0;
    double no_thp_ns = 0.0;
    bool thp_ok = false;
    const char *thp_note = "unsupported";
    lb_status_t status = LB_STATUS_NOMEM;

    if (cfg == NULL) {
        return LB_STATUS_INVALID_ARG;
    }
    accesses = cfg->fast ? DRAM_LAT_FAST_ACCESSES : DRAM_LAT_ACCESSES;
    warmup = cfg->fast ? DRAM_LAT_FAST_WARMUP : DRAM_LAT_WARMUP;
    repeats = cfg->fast ? DRAM_LAT_FAST_REPEATS : DRAM_LAT_REPEATS;
    if (cfg->dram_scale > 0u) {
        dram_scale = cfg->dram_scale;
    }
    if (!lb_bench_require_page_size(&page_size)) {
        return LB_STATUS_UNSUPPORTED;
    }

    lb_bench_apply_runtime(cfg);

    arena_bytes = lb_bench_working_set_bytes(
        cfg, cfg->fast ? DRAM_LAT_FAST_MAX_BYTES : DRAM_LAT_MAX_BYTES, dram_scale, true);
    arena_bytes = (arena_bytes / page_size) * page_size;
    node_count = arena_bytes / DRAM_LAT_NODE_BYTES;
    if (node_count < DRAM_LAT_MIN_NODES) {
        tty_err("memory budget is too small for dram lat");
        return LB_STATUS_NOMEM;
    }
    arena_bytes = node_count * DRAM_LAT_NODE_BYTES;
    lb_passport_mutable()->measurement.dram_lat_arena_bytes = (uint64_t)arena_bytes;
    /*
     * Link-init touches every node in the arena; keep timed hops bounded so a
     * multi-GiB working set on a large-L3 host does not stall auto for tens
     * of seconds.
     */
    effective_accesses = accesses;
    if (!cfg->fast && effective_accesses < (uint64_t)node_count &&
        (uint64_t)node_count <= DRAM_LAT_MAX_ACCESSES) {
        effective_accesses = (uint64_t)node_count;
    }

    order = malloc(node_count * sizeof(*order));
    if (order == NULL) {
        return LB_STATUS_NOMEM;
    }

    {
        char human[LB_NAME_MAX] = {0};

        (void)tty_format_bytes((uint64_t)arena_bytes, human, sizeof(human));
        tty_section(cfg, "DRAM latency");
        tty_kv(cfg, "Arena", "%s", human);
        tty_kv(cfg, "Nodes", "%zu", node_count);
        tty_kv(cfg, "Accesses / repeats", "%" PRIu64 " / %zu", effective_accesses, repeats);
    }

    baseline = stats_canary_baseline(LB_BENCH_CANARY_MS);

    status = dram_lat_run_thp(arena_bytes, order, node_count, effective_accesses, warmup, repeats,
                              &thp_ns, &thp_ok, &thp_note);
    if (status != LB_STATUS_OK) {
        goto cleanup;
    }

    /* Pass 2: 4 KiB pages, DRAM latency plus a TLB page-walk penalty. */
    arena = pal_mem_alloc(arena_bytes, PAL_MEM_NO_THP);
    if (arena == NULL) {
        tty_err("cannot allocate a %zu-byte dram lat arena", arena_bytes);
        goto cleanup;
    }
    status = dram_lat_measure(arena, order, node_count, effective_accesses, warmup, repeats,
                              UINT64_C(0xbb67ae8584caa73b), no_thp_samples);
    if (status != LB_STATUS_OK) {
        goto cleanup;
    }
    no_thp_ns = stats_percentile(no_thp_samples, repeats, STATS_NOISE_PERCENTILE);
    pal_mem_free(arena);
    arena = NULL;

    dram_lat_report_and_quality(cfg, arena_bytes, thp_ok, thp_ns, thp_note, no_thp_ns, baseline);
    status = LB_STATUS_OK;

cleanup:
    pal_mem_free(arena);
    free(order);
    return status;
}
