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
#include "pal/pal_numa.h"
#include "passport.h"
#include "stats.h"
#include "tty.h"
#include "types.h"

#define NUMA_NODE_BYTES 64u
#define NUMA_NODE_PAD (NUMA_NODE_BYTES - sizeof(lb_chase_node_t))

#define NUMA_DIST_MAX_BYTES (UINT64_C(32) * UINT64_C(1024) * UINT64_C(1024))
#define NUMA_DIST_FAST_BYTES (UINT64_C(16) * UINT64_C(1024) * UINT64_C(1024))
#define NUMA_DIST_MIN_NODES 1024u
#define NUMA_DIST_ACCESSES UINT64_C(524288)
#define NUMA_DIST_FAST_ACCESSES UINT64_C(131072)
#define NUMA_DIST_WARMUP UINT64_C(32768)
#define NUMA_DIST_FAST_WARMUP UINT64_C(8192)
#define NUMA_DIST_REPEATS 3u
#define NUMA_DIST_FAST_REPEATS 2u

#define NUMA_BW_MAX_BYTES (UINT64_C(128) * UINT64_C(1024) * UINT64_C(1024))
#define NUMA_BW_FAST_BYTES (UINT64_C(64) * UINT64_C(1024) * UINT64_C(1024))
#define NUMA_BW_MIN_SLICE_BYTES 4096u
#define NUMA_BW_REPEATS 3u
#define NUMA_BW_FAST_REPEATS 2u
/*
 * Same oversubscription hazard as dram bw: a loaded host can take longer than
 * 5 s to bring every worker through its warm-up. Sleep while waiting so the
 * main thread does not compete with the workers for CPU time.
 */
#define NUMA_BW_READY_TIMEOUT_NS UINT64_C(30000000000)

typedef struct numa_chase_node_t {
    lb_chase_node_t head;
    /* Structural padding: fixes the node stride at one cache line. */
    uint8_t pad[NUMA_NODE_PAD]; /* cppcheck-suppress unusedStructMember */
} numa_chase_node_t;

typedef struct numa_dist_ctx_t {
    const lb_chase_node_t *start;
    uint64_t accesses;
    uint64_t warmup;
    size_t repeats;
    double p10_ns;
} numa_dist_ctx_t;

typedef struct numa_bw_shared_t {
    uint32_t ready;
    uint32_t go;
} numa_bw_shared_t;

typedef struct numa_bw_ctx_t {
    uint64_t *dst;
    const uint64_t *src;
    size_t words;
    uint64_t seed;
    bool is_write;
    uint64_t end_ns;
    numa_bw_shared_t *shared;
} numa_bw_ctx_t;

static volatile uint64_t g_numa_sink = 0u;

static size_t numa_collect_active(const pal_numa_topo_t *topo, const pal_numa_node_t **active)
{
    size_t count = 0u;
    size_t i = 0u;

    for (i = 0u; i < topo->node_count && i < (size_t)PAL_NUMA_MAX_NODES; i++) {
        if (topo->nodes[i].cpu_count > 0u && topo->nodes[i].rep_cpu >= 0) {
            active[count] = &topo->nodes[i];
            count++;
        }
    }
    return count;
}

bool numa_dist_summarize(const uint64_t *matrix, size_t count, double *local_med_out,
                         double *remote_med_out)
{
    double local_vals[PAL_NUMA_MAX_NODES] = {0.0};
    double remote_vals[PAL_NUMA_MAX_NODES * PAL_NUMA_MAX_NODES] = {0.0};
    size_t local_count = 0u;
    size_t remote_count = 0u;
    size_t i = 0u;

    if (local_med_out != NULL) {
        *local_med_out = 0.0;
    }
    if (remote_med_out != NULL) {
        *remote_med_out = 0.0;
    }
    if (matrix == NULL || count < 2u || count > (size_t)PAL_NUMA_MAX_NODES) {
        return false;
    }

    for (i = 0u; i < count; i++) {
        size_t j = 0u;

        for (j = 0u; j < count; j++) {
            const uint64_t value = matrix[i * count + j];

            if (value == 0u) {
                continue;
            }
            if (i == j) {
                local_vals[local_count] = (double)value;
                local_count++;
            } else {
                remote_vals[remote_count] = (double)value;
                remote_count++;
            }
        }
    }
    if (local_count == 0u || remote_count == 0u) {
        return false;
    }

    if (local_med_out != NULL) {
        *local_med_out = stats_percentile(local_vals, local_count, 50.0);
    }
    if (remote_med_out != NULL) {
        *remote_med_out = stats_percentile(remote_vals, remote_count, 50.0);
    }
    return true;
}

static void numa_dist_worker(void *arg)
{
    numa_dist_ctx_t *ctx = arg;
    double samples[NUMA_DIST_REPEATS] = {0.0};
    size_t r = 0u;

    if (ctx == NULL || ctx->start == NULL || ctx->repeats == 0u) {
        return;
    }

    (void)lb_bench_chase_hops(ctx->start, ctx->warmup);
    for (r = 0u; r < ctx->repeats && r < (size_t)NUMA_DIST_REPEATS; r++) {
        samples[r] = lb_bench_chase_sample(ctx->start, ctx->accesses);
    }
    ctx->p10_ns = stats_percentile(samples, ctx->repeats, STATS_NOISE_PERCENTILE);
}

static lb_status_t numa_dist_skip(const lb_cfg_t *cfg, const char *reason, uint32_t active_nodes)
{
    lb_passport_mutable()->numa_nodes = active_nodes;
    tty_header(cfg, "numa dist: skipped (%s)", reason);
    tty_csv_row(cfg, "numa,dist,status,skipped");
    tty_json_printf(cfg, "{\"module\":\"numa\",\"subtest\":\"dist\",\"status\":\"skipped\","
                         "\"reason\":");
    tty_json_string(cfg, reason);
    tty_json_printf(cfg, "}\n");
    return LB_STATUS_OK;
}

lb_status_t numa_dist_run(const lb_cfg_t *cfg)
{
    pal_numa_topo_t topo = {0};
    const pal_numa_node_t *active[PAL_NUMA_MAX_NODES] = {NULL};
    pal_mem_t *arenas[PAL_NUMA_MAX_NODES] = {NULL};
    int32_t node_ids[PAL_NUMA_MAX_NODES] = {0};
    uint64_t matrix[PAL_NUMA_MAX_NODES * PAL_NUMA_MAX_NODES] = {0u};
    size_t *order = NULL;
    size_t active_count = 0u;
    size_t page_size = 0u;
    size_t per_node_cap = 0u;
    size_t arena_bytes = 0u;
    size_t node_count = 0u;
    uint64_t accesses = 0u;
    uint64_t warmup = 0u;
    size_t repeats = 0u;
    uint64_t baseline = 0u;
    double local_med = 0.0;
    double remote_med = 0.0;
    bool pin_warned = false;
    size_t i = 0u;
    lb_status_t status = LB_STATUS_OK;

    if (cfg == NULL) {
        return LB_STATUS_INVALID_ARG;
    }
    if (!lb_bench_require_page_size(&page_size)) {
        return LB_STATUS_UNSUPPORTED;
    }
    if (!pal_pin_supported()) {
        return numa_dist_skip(cfg, "CPU affinity is unsupported", 1u);
    }

    status = pal_numa_topology(&topo);
    if (status == LB_STATUS_UNSUPPORTED) {
        return numa_dist_skip(cfg, "NUMA is unsupported on this host", 1u);
    }
    if (status != LB_STATUS_OK) {
        return status;
    }

    active_count = numa_collect_active(&topo, active);
    if (active_count < 2u) {
        return numa_dist_skip(cfg, "need at least 2 active NUMA nodes", (uint32_t)active_count);
    }

    accesses = cfg->fast ? NUMA_DIST_FAST_ACCESSES : NUMA_DIST_ACCESSES;
    warmup = cfg->fast ? NUMA_DIST_FAST_WARMUP : NUMA_DIST_WARMUP;
    repeats = cfg->fast ? NUMA_DIST_FAST_REPEATS : NUMA_DIST_REPEATS;

    per_node_cap = lb_bench_arena_cap(
        cfg, (cfg->fast ? NUMA_DIST_FAST_BYTES : NUMA_DIST_MAX_BYTES) * (uint64_t)active_count,
        true);
    arena_bytes = per_node_cap / active_count;
    arena_bytes = (arena_bytes / page_size) * page_size;
    node_count = arena_bytes / NUMA_NODE_BYTES;
    if (node_count < NUMA_DIST_MIN_NODES) {
        tty_err("memory budget is too small for numa dist");
        return LB_STATUS_NOMEM;
    }
    arena_bytes = node_count * NUMA_NODE_BYTES;
    if (accesses < (uint64_t)node_count) {
        accesses = (uint64_t)node_count;
    }

    order = malloc(node_count * sizeof(*order));
    if (order == NULL) {
        return LB_STATUS_NOMEM;
    }

    for (i = 0u; i < active_count; i++) {
        node_ids[i] = active[i]->node_id;
        status = pal_numa_alloc_on_node(arena_bytes, active[i]->node_id, lb_bench_arena_flags(cfg),
                                        &arenas[i]);
        if (status == LB_STATUS_UNSUPPORTED) {
            status = numa_dist_skip(cfg, "NUMA memory binding is unsupported or denied",
                                    (uint32_t)active_count);
            goto cleanup;
        }
        if (status != LB_STATUS_OK || arenas[i] == NULL) {
            tty_err("numa dist: cannot allocate a %zu-byte arena on node %" PRId32, arena_bytes,
                    active[i]->node_id);
            status = (status != LB_STATUS_OK) ? status : LB_STATUS_NOMEM;
            goto cleanup;
        }
        status = lb_bench_link_strided(pal_mem_data(arenas[i]), node_count,
                                       sizeof(numa_chase_node_t), order,
                                       UINT64_C(0x9e3779b97f4a7c15) ^ (uint64_t)active[i]->node_id);
        if (status != LB_STATUS_OK) {
            goto cleanup;
        }
    }

    {
        char human[LB_NAME_MAX] = {0};

        (void)tty_format_bytes((uint64_t)arena_bytes, human, sizeof(human));
        tty_section(cfg, "NUMA latency");
        tty_kv(cfg, "Nodes", "%zu active", active_count);
        tty_kv(cfg, "Arena per node", "%s (%zu nodes)", human, node_count);
        tty_kv(cfg, "Accesses / repeats", "%" PRIu64 " / %zu", accesses, repeats);
        if (arena_bytes < (size_t)(UINT64_C(16) * UINT64_C(1024) * UINT64_C(1024))) {
            tty_warn("numa dist: per-node arena (%s) may fit in L3 cache", human);
        }
    }

    baseline = stats_canary_baseline(LB_BENCH_CANARY_MS);

    for (i = 0u; i < active_count; i++) {
        size_t j = 0u;

        for (j = 0u; j < active_count; j++) {
            const numa_chase_node_t *const nodes = pal_mem_data(arenas[j]);
            numa_dist_ctx_t ctx = {0};
            pal_thread_t *thread = NULL;
            lb_status_t pin_status = LB_STATUS_OK;

            ctx.start = &nodes[0].head;
            ctx.accesses = accesses;
            ctx.warmup = warmup;
            ctx.repeats = repeats;

            thread = pal_thread_spawn(numa_dist_worker, &ctx, active[i]->rep_cpu, true);
            if (thread == NULL) {
                tty_err("numa dist: cannot spawn worker thread for node %" PRId32,
                        active[i]->node_id);
                status = LB_STATUS_ERROR;
                goto cleanup;
            }
            if (pal_thread_join_ex(thread, &pin_status) != LB_STATUS_OK) {
                status = LB_STATUS_ERROR;
                goto cleanup;
            }
            if (pin_status != LB_STATUS_OK && !pin_warned) {
                tty_warn("CPU pinning was not applied to every NUMA worker");
                pin_warned = true;
            }
            if (!(ctx.p10_ns > 0.0)) {
                tty_err("numa dist: worker produced no valid samples");
                status = LB_STATUS_ERROR;
                goto cleanup;
            }
            matrix[i * active_count + j] = (uint64_t)(ctx.p10_ns + 0.5);
        }
    }

    tty_blank(cfg);
    status =
        tty_print_matrix_full(cfg, "Node-to-node latency (ns)", node_ids, matrix, active_count);
    if (status != LB_STATUS_OK) {
        goto cleanup;
    }

    if (numa_dist_summarize(matrix, active_count, &local_med, &remote_med)) {
        lb_passport_mutable()->numa_nodes = (uint32_t)active_count;
        lb_passport_mutable()->numa_local_ns = local_med;
        lb_passport_mutable()->numa_remote_ns = remote_med;

        tty_blank(cfg);
        tty_kv(cfg, "Local median", "%.1f ns", local_med);
        tty_kv(cfg, "Remote median", "%.1f ns (%.2fx)", remote_med,
               (local_med > 0.0) ? (remote_med / local_med) : 0.0);
    }

    tty_blank(cfg);
    lb_bench_canary_finish(cfg, baseline, true);
    status = LB_STATUS_OK;

cleanup:
    for (i = 0u; i < (size_t)PAL_NUMA_MAX_NODES; i++) {
        pal_mem_free(arenas[i]);
    }
    free(order);
    return status;
}

/* ----------------------------------------------------------------- numa bw */

static PAL_NOINLINE uint64_t numa_bw_read(const uint64_t *data, size_t words)
{
    uint64_t a0 = 0u;
    uint64_t a1 = 0u;
    uint64_t a2 = 0u;
    uint64_t a3 = 0u;
    size_t i = 0u;

    for (i = 0u; (i + 4u) <= words; i += 4u) {
        a0 += data[i];
        a1 += data[i + 1u];
        a2 += data[i + 2u];
        a3 += data[i + 3u];
    }
    for (; i < words; i++) {
        a0 += data[i];
    }

    a0 += a1 + a2 + a3;
    PAL_KEEP_INT(a0);
    PAL_BARRIER();
    g_numa_sink = a0;
    return a0;
}

static PAL_NOINLINE uint64_t numa_bw_write(uint64_t *data, size_t words, uint64_t seed)
{
    uint64_t value = seed;
    size_t i = 0u;

    for (i = 0u; i < words; i++) {
        data[i] = value;
        value += UINT64_C(0x9e3779b97f4a7c15);
    }

    PAL_KEEP_INT(value);
    PAL_BARRIER();
    g_numa_sink = value;
    return value;
}

static void numa_bw_worker(void *arg)
{
    numa_bw_ctx_t *ctx = arg;
    numa_bw_shared_t *shared = ctx->shared;

    if (ctx->is_write) {
        (void)numa_bw_write(ctx->dst, ctx->words, ctx->seed);
    } else {
        (void)numa_bw_read(ctx->src, ctx->words);
    }
    (void)pal_atomic_fetch_add_u32(&shared->ready, 1u);
    while (pal_atomic_load_u32_relaxed(&shared->go) == 0u) {
        /* Wait for the main thread to open the gate. */
    }
    if (ctx->is_write) {
        (void)numa_bw_write(ctx->dst, ctx->words, ctx->seed);
    } else {
        (void)numa_bw_read(ctx->src, ctx->words);
    }
    ctx->end_ns = pal_now_ns();
}

/* cppcheck-suppress constParameterCallback */
static void numa_bw_touch_worker(void *arg)
{
    const pal_mem_t *arena = arg;
    uint64_t *words = pal_mem_data(arena);
    const size_t word_count = pal_mem_size(arena) / sizeof(uint64_t);

    (void)numa_bw_write(words, word_count, UINT64_C(0x517cc1b727220a95));
}

static double numa_bw_gib_per_s(uint64_t bytes, uint64_t elapsed_ns)
{
    if (elapsed_ns == 0u) {
        return 0.0;
    }
    return ((double)bytes * 1.0e9) / ((double)elapsed_ns * 1073741824.0);
}

static lb_status_t numa_bw_measure_pair(const pal_numa_node_t *cpu_node, const pal_mem_t *arena,
                                        uint32_t thread_count, bool is_write, double *gibs_out)
{
    numa_bw_ctx_t ctxs[PAL_NUMA_MAX_CPUS_PER_NODE] = {{0}};
    pal_thread_t *threads[PAL_NUMA_MAX_CPUS_PER_NODE] = {NULL};
    numa_bw_shared_t shared = {0};
    uint64_t *base = pal_mem_data(arena);
    const size_t total_words = pal_mem_size(arena) / sizeof(uint64_t);
    size_t slice_words = (total_words / (size_t)thread_count / 4u) * 4u;
    const uint64_t bytes = (uint64_t)slice_words * (uint64_t)thread_count * sizeof(uint64_t);
    uint64_t begin = 0u;
    uint64_t end = 0u;
    uint32_t spawned = 0u;
    uint32_t t = 0u;
    lb_status_t status = LB_STATUS_OK;

    for (t = 0u; t < thread_count; t++) {
        const int32_t pin_cpu = cpu_node->cpus[(size_t)t % cpu_node->cpu_count];

        ctxs[t].dst = is_write ? (base + ((size_t)t * slice_words)) : NULL;
        ctxs[t].src = is_write ? NULL : (base + ((size_t)t * slice_words));
        ctxs[t].words = slice_words;
        ctxs[t].seed = UINT64_C(0x517cc1b727220a95) ^ (uint64_t)t;
        ctxs[t].is_write = is_write;
        ctxs[t].end_ns = 0u;
        /* cppcheck-suppress autoVariables */
        ctxs[t].shared = &shared;
        threads[t] = pal_thread_spawn(numa_bw_worker, &ctxs[t], pin_cpu, true);
        if (threads[t] == NULL) {
            status = LB_STATUS_ERROR;
            goto release;
        }
        spawned++;
    }

    {
        const uint64_t deadline = pal_now_ns() + NUMA_BW_READY_TIMEOUT_NS;

        while (pal_atomic_load_u32(&shared.ready) < thread_count) {
            if (pal_now_ns() >= deadline) {
                tty_err("numa bw: worker threads did not become ready");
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
    *gibs_out = numa_bw_gib_per_s(bytes, end - begin);

release:
    if (status != LB_STATUS_OK) {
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

lb_status_t numa_bw_run(const lb_cfg_t *cfg)
{
    pal_numa_topo_t topo = {0};
    const pal_numa_node_t *active[PAL_NUMA_MAX_NODES] = {NULL};
    pal_mem_t *arenas[PAL_NUMA_MAX_NODES] = {NULL};
    size_t active_count = 0u;
    size_t page_size = 0u;
    size_t per_node_cap = 0u;
    size_t arena_bytes = 0u;
    size_t repeats = 0u;
    uint32_t max_threads = 1u;
    uint64_t baseline = 0u;
    size_t i = 0u;
    lb_status_t status = LB_STATUS_OK;

    if (cfg == NULL) {
        return LB_STATUS_INVALID_ARG;
    }
    if (!lb_bench_require_page_size(&page_size)) {
        return LB_STATUS_UNSUPPORTED;
    }
    if (!pal_pin_supported()) {
        tty_header(cfg, "numa bw: skipped (CPU affinity is unsupported)");
        tty_csv_row(cfg, "numa,bw,status,skipped");
        tty_json_printf(cfg, "{\"module\":\"numa\",\"subtest\":\"bw\",\"status\":\"skipped\"}\n");
        return LB_STATUS_OK;
    }

    status = pal_numa_topology(&topo);
    if (status == LB_STATUS_UNSUPPORTED) {
        tty_header(cfg, "numa bw: skipped (NUMA is unsupported on this host)");
        tty_csv_row(cfg, "numa,bw,status,skipped");
        tty_json_printf(cfg, "{\"module\":\"numa\",\"subtest\":\"bw\",\"status\":\"skipped\"}\n");
        return LB_STATUS_OK;
    }
    if (status != LB_STATUS_OK) {
        return status;
    }

    active_count = numa_collect_active(&topo, active);
    if (active_count < 2u) {
        tty_header(cfg, "numa bw: skipped (need at least 2 active NUMA nodes, found %zu)",
                   active_count);
        tty_csv_row(cfg, "numa,bw,status,skipped");
        tty_json_printf(cfg, "{\"module\":\"numa\",\"subtest\":\"bw\",\"status\":\"skipped\"}\n");
        return LB_STATUS_OK;
    }

    repeats = cfg->fast ? NUMA_BW_FAST_REPEATS : NUMA_BW_REPEATS;
    per_node_cap = lb_bench_arena_cap(
        cfg, (cfg->fast ? NUMA_BW_FAST_BYTES : NUMA_BW_MAX_BYTES) * (uint64_t)active_count, false);
    arena_bytes = per_node_cap / active_count;
    arena_bytes = (arena_bytes / page_size) * page_size;

    for (i = 0u; i < active_count; i++) {
        const uint32_t node_threads =
            (cfg->threads > 0u) ? cfg->threads : (uint32_t)active[i]->cpu_count;

        if (node_threads > max_threads) {
            max_threads = node_threads;
        }
    }
    if (max_threads > PAL_NUMA_MAX_CPUS_PER_NODE) {
        max_threads = PAL_NUMA_MAX_CPUS_PER_NODE;
    }
    if (arena_bytes < ((size_t)max_threads * (size_t)NUMA_BW_MIN_SLICE_BYTES)) {
        tty_err("memory budget is too small for numa bw");
        return LB_STATUS_NOMEM;
    }

    for (i = 0u; i < active_count; i++) {
        pal_thread_t *touch = NULL;

        status = pal_numa_alloc_on_node(arena_bytes, active[i]->node_id, lb_bench_arena_flags(cfg),
                                        &arenas[i]);
        if (status == LB_STATUS_UNSUPPORTED) {
            tty_header(cfg, "numa bw: skipped (NUMA memory binding is unsupported or denied)");
            tty_csv_row(cfg, "numa,bw,status,skipped");
            tty_json_printf(cfg,
                            "{\"module\":\"numa\",\"subtest\":\"bw\",\"status\":\"skipped\"}\n");
            status = LB_STATUS_OK;
            goto cleanup;
        }
        if (status != LB_STATUS_OK || arenas[i] == NULL) {
            tty_err("numa bw: cannot allocate a %zu-byte arena on node %" PRId32, arena_bytes,
                    active[i]->node_id);
            status = (status != LB_STATUS_OK) ? status : LB_STATUS_NOMEM;
            goto cleanup;
        }
        touch = pal_thread_spawn(numa_bw_touch_worker, arenas[i], active[i]->rep_cpu, true);
        if (touch == NULL || pal_thread_join(touch) != LB_STATUS_OK) {
            status = LB_STATUS_ERROR;
            goto cleanup;
        }
    }

    {
        char human[LB_NAME_MAX] = {0};

        (void)tty_format_bytes((uint64_t)arena_bytes, human, sizeof(human));
        tty_section(cfg, "NUMA bandwidth");
        tty_kv(cfg, "Nodes", "%zu active", active_count);
        tty_kv(cfg, "Arena per node", "%s", human);
        tty_kv(cfg, "Repeats", "%zu", repeats);
    }
    tty_blank(cfg);
    tty_header(cfg, "  %-24s %8s %12s %12s", "Path", "Threads", "Read GiB/s", "Write GiB/s");
    tty_csv_row(cfg, "numa,bw,cpu_node,mem_node,threads,read_gibs,write_gibs");
    tty_json_printf(cfg, "{\"module\":\"numa\",\"subtest\":\"bw\",\"paths\":[");

    baseline = stats_canary_baseline(LB_BENCH_CANARY_MS);

    for (i = 0u; i < active_count; i++) {
        uint32_t t_count = (cfg->threads > 0u) ? cfg->threads : (uint32_t)active[i]->cpu_count;
        size_t j = 0u;

        if (t_count > PAL_NUMA_MAX_CPUS_PER_NODE) {
            t_count = PAL_NUMA_MAX_CPUS_PER_NODE;
        }
        for (j = 0u; j < active_count; j++) {
            double best_read = 0.0;
            double best_write = 0.0;
            size_t r = 0u;
            char label[LB_NAME_MAX] = {0};

            for (r = 0u; r < repeats; r++) {
                double val = 0.0;

                status = numa_bw_measure_pair(active[i], arenas[j], t_count, false, &val);
                if (status != LB_STATUS_OK) {
                    goto cleanup;
                }
                if (val > best_read) {
                    best_read = val;
                }
            }
            lb_bench_cool(cfg);
            for (r = 0u; r < repeats; r++) {
                double val = 0.0;

                status = numa_bw_measure_pair(active[i], arenas[j], t_count, true, &val);
                if (status != LB_STATUS_OK) {
                    goto cleanup;
                }
                if (val > best_write) {
                    best_write = val;
                }
            }
            lb_bench_cool(cfg);

            (void)snprintf(label, sizeof(label), "node %" PRId32 " -> node %" PRId32 " (%s)",
                           active[i]->node_id, active[j]->node_id, (i == j) ? "local" : "remote");
            tty_header(cfg, "  %-24s %8" PRIu32 " %12.2f %12.2f", label, t_count, best_read,
                       best_write);
            tty_csv_row(cfg, "numa,bw,%" PRId32 ",%" PRId32 ",%" PRIu32 ",%.2f,%.2f",
                        active[i]->node_id, active[j]->node_id, t_count, best_read, best_write);
            tty_json_printf(cfg,
                            "%s{\"cpu_node\":%" PRId32 ",\"mem_node\":%" PRId32
                            ",\"threads\":%" PRIu32 ",\"read_gibs\":%.2f,\"write_gibs\":%.2f}",
                            (i == 0u && j == 0u) ? "" : ",", active[i]->node_id, active[j]->node_id,
                            t_count, tty_json_finite(best_read), tty_json_finite(best_write));
        }
    }
    tty_json_printf(cfg, "]}\n");

    tty_blank(cfg);
    lb_bench_canary_finish(cfg, baseline, true);
    status = LB_STATUS_OK;

cleanup:
    for (i = 0u; i < (size_t)PAL_NUMA_MAX_NODES; i++) {
        pal_mem_free(arenas[i]);
    }
    return status;
}
