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

/* Smallest arena worth measuring in any subtest. */
#define CORE_MIN_ARENA_BYTES 4096u

/* core ilp: dependent multiply-add chains, one per available execution port. */
#define CORE_ILP_ITERATIONS UINT64_C(8000000)
#define CORE_ILP_WARMUP UINT64_C(200000)
#define CORE_ILP_REPEATS 3u
#define CORE_ILP_INT_MUL UINT64_C(3)
#define CORE_ILP_INT_ADD UINT64_C(1)
#define CORE_ILP_FP_MUL 1.00000011920928955078125
#define CORE_ILP_FP_ADD 0.5

/* core mlp: parallel pointer-chase chains over an arena larger than L3. */
#define CORE_MLP_MAX_BYTES (UINT64_C(64) * UINT64_C(1024) * UINT64_C(1024))
#define CORE_MLP_MAX_CHAINS 24u
#define CORE_MLP_NODE_BYTES 64u
#define CORE_MLP_NODE_PAD (CORE_MLP_NODE_BYTES - sizeof(lb_chase_node_t))
#define CORE_MLP_ITERATIONS UINT64_C(262144)
#define CORE_MLP_REPEATS 3u
#define CORE_MLP_GAIN_MIN_PCT 5.0

/* core align: dependent unaligned reads through memcpy. */
#define CORE_ALIGN_ITERATIONS UINT64_C(10000000)
#define CORE_ALIGN_WARMUP UINT64_C(100000)
#define CORE_ALIGN_REPEATS 3u
#define CORE_ALIGN_CASES 9u

/* core stlf: store then dependent load through the store buffer. */
#define CORE_STLF_ITERATIONS UINT64_C(5000000)
#define CORE_STLF_WARMUP UINT64_C(100000)
#define CORE_STLF_REPEATS 3u
#define CORE_STLF_CASES 6u
#define CORE_STLF_STRADDLE_OFFSET 4u
#define CORE_STLF_MIN_BUFFER_BYTES 8192u
#define CORE_STLF_STALL_MIN_NS 0.25

/* Compact auto mode: fewer iterations and repeats; the arena stays above L3. */
#define CORE_FAST_REPEATS 2u
#define CORE_ILP_FAST_ITERATIONS UINT64_C(1000000)
#define CORE_MLP_FAST_ITERATIONS UINT64_C(65536)
#define CORE_ALIGN_FAST_ITERATIONS UINT64_C(1000000)
#define CORE_STLF_FAST_ITERATIONS UINT64_C(1000000)

/* core op: pure dependent latency of L1 load-to-use, imul, idiv, fdiv, fsqrt. */
#define CORE_OP_LOAD_NODES 64u
#define CORE_OP_LOAD_BYTES ((size_t)CORE_OP_LOAD_NODES * (size_t)CORE_MLP_NODE_BYTES)
#define CORE_OP_FAST_LOAD_ITERS UINT64_C(500000)
#define CORE_OP_LOAD_ITERS UINT64_C(4000000)
#define CORE_OP_FAST_SLOW_ITERS UINT64_C(100000)
#define CORE_OP_SLOW_ITERS UINT64_C(500000)
#define CORE_OP_FSQRT_UNROLL 16u
#define CORE_OP_REPEATS 3u

/* core rob: two independent L3/DRAM misses separated by N mixed int/FP fillers. */
#define CORE_ROB_MAX_BYTES (UINT64_C(256) * UINT64_C(1024) * UINT64_C(1024))
#define CORE_ROB_FAST_BYTES (UINT64_C(256) * UINT64_C(1024) * UINT64_C(1024))
#define CORE_ROB_MIN_NODES 256u
#define CORE_ROB_PAIRS UINT64_C(393216)
#define CORE_ROB_FAST_PAIRS UINT64_C(262144)
#define CORE_ROB_REPEATS 5u
#define CORE_ROB_CHUNK_OPS 32u
#define CORE_ROB_POINTS 19u
#define CORE_ROB_OVERHEAD_OPS 12u
#define CORE_ROB_TARGET_FILLER_OPS UINT64_C(64000000)
#define CORE_ROB_MIN_POINT_PAIRS UINT64_C(8192)

typedef uint64_t (*core_ilp_fn_t)(uint64_t iterations);

typedef uint64_t (*core_stlf_fn_t)(uint8_t *buf, size_t page_size, uint64_t iterations,
                                   size_t offset);

typedef struct core_node_t {
    lb_chase_node_t head;
    /* Structural padding: fixes the node stride at one cache line. */
    uint8_t pad[CORE_MLP_NODE_PAD]; /* cppcheck-suppress unusedStructMember */
} core_node_t;

static const size_t CORE_ILP_CHAINS[] = {1u, 2u, 4u, 6u, 8u};
static const size_t CORE_MLP_CHAINS[] = {1u, 2u, 4u, 6u, 8u, 12u, 16u, 24u};

static const char *const CORE_ALIGN_NAMES[CORE_ALIGN_CASES] = {
    "line 0", "line+1", "line+4", "line+8", "line+56", "line+60", "line+63", "line+64", "page-4",
};

static const size_t CORE_ALIGN_OFFSETS[CORE_ALIGN_CASES] = {0u, 1u, 4u, 8u, 56u, 60u, 63u, 64u};

static const char *const CORE_STLF_NAMES[CORE_STLF_CASES] = {
    "8B @ +0", "4B @ +0", "4B @ +1", "1B @ +1", "8B @ +4", "8B @ page",
};

static const size_t CORE_ROB_CHUNKS[CORE_ROB_POINTS] = {
    0u, 1u, 2u, 3u, 4u, 5u, 6u, 7u, 8u, 10u, 12u, 14u, 16u, 18u, 20u, 24u, 32u, 48u, 64u,
};

/*
 * Volatile result sink. Every timed loop publishes its checksum here so the
 * optimizer cannot discard the dependent loads or the dirty stores.
 */
static volatile uint64_t g_core_sink = 0u;

/*
 * Runtime-zero address jitter. The compiler cannot fold `value & mask` to zero
 * because the value is loaded from a volatile object, so each probe keeps a
 * genuine data dependency from the previous load to the next address.
 */
static volatile uint64_t g_core_zero_mask = 0u;

/*
 * Runtime divisors/multipliers loaded from volatile storage before entering
 * timed loops so the compiler cannot replace divisions with reciprocal shifts.
 */
static volatile uint32_t g_core_op_imul = UINT32_C(0x9e3779b9);
static volatile uint32_t g_core_op_idiv = UINT32_C(7);
static volatile uint32_t g_core_op_idiv_mask = UINT32_C(0x80000000);
static volatile double g_core_op_fdiv = 1.000000000931322574615478515625;

/* ---------------------------------------------------------------- core ilp */

#define CORE_ILP_INT_STEP(acc)                                                                     \
    do {                                                                                           \
        (acc) = ((acc) * CORE_ILP_INT_MUL) + CORE_ILP_INT_ADD;                                     \
        PAL_KEEP_INT(acc);                                                                         \
    } while (0)

#define CORE_ILP_FP_STEP(acc)                                                                      \
    do {                                                                                           \
        (acc) = ((acc) * CORE_ILP_FP_MUL) + CORE_ILP_FP_ADD;                                       \
        PAL_KEEP_FP(acc);                                                                          \
    } while (0)

/*
 * Each function runs a fixed number of independent multiply-add chains. The
 * no-vectorize attribute plus PAL_KEEP_* keeps the chains scalar and prevents
 * the optimizer from merging them through SLP, so K chains stay independent.
 */
static PAL_NOINLINE PAL_NO_VECTORIZE uint64_t core_ilp_int_k1(uint64_t iterations)
{
    uint64_t a0 = UINT64_C(1);
    uint64_t i = 0u;

    PAL_NO_VECTORIZE_LOOP
    for (i = 0u; i < iterations; i++) {
        CORE_ILP_INT_STEP(a0);
    }
    PAL_BARRIER();
    g_core_sink = a0;
    return a0;
}

static PAL_NOINLINE PAL_NO_VECTORIZE uint64_t core_ilp_int_k2(uint64_t iterations)
{
    uint64_t a0 = UINT64_C(1);
    uint64_t a1 = UINT64_C(3);
    uint64_t i = 0u;

    PAL_NO_VECTORIZE_LOOP
    for (i = 0u; i < iterations; i++) {
        CORE_ILP_INT_STEP(a0);
        CORE_ILP_INT_STEP(a1);
    }
    PAL_BARRIER();
    g_core_sink = a0 + a1;
    return g_core_sink;
}

static PAL_NOINLINE PAL_NO_VECTORIZE uint64_t core_ilp_int_k4(uint64_t iterations)
{
    uint64_t a0 = UINT64_C(1);
    uint64_t a1 = UINT64_C(3);
    uint64_t a2 = UINT64_C(5);
    uint64_t a3 = UINT64_C(7);
    uint64_t i = 0u;

    PAL_NO_VECTORIZE_LOOP
    for (i = 0u; i < iterations; i++) {
        CORE_ILP_INT_STEP(a0);
        CORE_ILP_INT_STEP(a1);
        CORE_ILP_INT_STEP(a2);
        CORE_ILP_INT_STEP(a3);
    }
    PAL_BARRIER();
    g_core_sink = a0 + a1 + a2 + a3;
    return g_core_sink;
}

static PAL_NOINLINE PAL_NO_VECTORIZE uint64_t core_ilp_int_k6(uint64_t iterations)
{
    uint64_t a0 = UINT64_C(1);
    uint64_t a1 = UINT64_C(3);
    uint64_t a2 = UINT64_C(5);
    uint64_t a3 = UINT64_C(7);
    uint64_t a4 = UINT64_C(9);
    uint64_t a5 = UINT64_C(11);
    uint64_t i = 0u;

    PAL_NO_VECTORIZE_LOOP
    for (i = 0u; i < iterations; i++) {
        CORE_ILP_INT_STEP(a0);
        CORE_ILP_INT_STEP(a1);
        CORE_ILP_INT_STEP(a2);
        CORE_ILP_INT_STEP(a3);
        CORE_ILP_INT_STEP(a4);
        CORE_ILP_INT_STEP(a5);
    }
    PAL_BARRIER();
    g_core_sink = a0 + a1 + a2 + a3 + a4 + a5;
    return g_core_sink;
}

static PAL_NOINLINE PAL_NO_VECTORIZE uint64_t core_ilp_int_k8(uint64_t iterations)
{
    uint64_t a0 = UINT64_C(1);
    uint64_t a1 = UINT64_C(3);
    uint64_t a2 = UINT64_C(5);
    uint64_t a3 = UINT64_C(7);
    uint64_t a4 = UINT64_C(9);
    uint64_t a5 = UINT64_C(11);
    uint64_t a6 = UINT64_C(13);
    uint64_t a7 = UINT64_C(15);
    uint64_t i = 0u;

    PAL_NO_VECTORIZE_LOOP
    for (i = 0u; i < iterations; i++) {
        CORE_ILP_INT_STEP(a0);
        CORE_ILP_INT_STEP(a1);
        CORE_ILP_INT_STEP(a2);
        CORE_ILP_INT_STEP(a3);
        CORE_ILP_INT_STEP(a4);
        CORE_ILP_INT_STEP(a5);
        CORE_ILP_INT_STEP(a6);
        CORE_ILP_INT_STEP(a7);
    }
    PAL_BARRIER();
    g_core_sink = a0 + a1 + a2 + a3 + a4 + a5 + a6 + a7;
    return g_core_sink;
}

static PAL_NOINLINE PAL_NO_VECTORIZE uint64_t core_ilp_fp_k1(uint64_t iterations)
{
    double a0 = 1.0;
    uint64_t i = 0u;

    PAL_NO_VECTORIZE_LOOP
    for (i = 0u; i < iterations; i++) {
        CORE_ILP_FP_STEP(a0);
    }
    PAL_BARRIER();
    g_core_sink = (uint64_t)a0;
    return g_core_sink;
}

static PAL_NOINLINE PAL_NO_VECTORIZE uint64_t core_ilp_fp_k2(uint64_t iterations)
{
    double a0 = 1.0;
    double a1 = 3.0;
    uint64_t i = 0u;

    PAL_NO_VECTORIZE_LOOP
    for (i = 0u; i < iterations; i++) {
        CORE_ILP_FP_STEP(a0);
        CORE_ILP_FP_STEP(a1);
    }
    PAL_BARRIER();
    g_core_sink = (uint64_t)(a0 + a1);
    return g_core_sink;
}

static PAL_NOINLINE PAL_NO_VECTORIZE uint64_t core_ilp_fp_k4(uint64_t iterations)
{
    double a0 = 1.0;
    double a1 = 3.0;
    double a2 = 5.0;
    double a3 = 7.0;
    uint64_t i = 0u;

    PAL_NO_VECTORIZE_LOOP
    for (i = 0u; i < iterations; i++) {
        CORE_ILP_FP_STEP(a0);
        CORE_ILP_FP_STEP(a1);
        CORE_ILP_FP_STEP(a2);
        CORE_ILP_FP_STEP(a3);
    }
    PAL_BARRIER();
    g_core_sink = (uint64_t)(a0 + a1 + a2 + a3);
    return g_core_sink;
}

static PAL_NOINLINE PAL_NO_VECTORIZE uint64_t core_ilp_fp_k6(uint64_t iterations)
{
    double a0 = 1.0;
    double a1 = 3.0;
    double a2 = 5.0;
    double a3 = 7.0;
    double a4 = 9.0;
    double a5 = 11.0;
    uint64_t i = 0u;

    PAL_NO_VECTORIZE_LOOP
    for (i = 0u; i < iterations; i++) {
        CORE_ILP_FP_STEP(a0);
        CORE_ILP_FP_STEP(a1);
        CORE_ILP_FP_STEP(a2);
        CORE_ILP_FP_STEP(a3);
        CORE_ILP_FP_STEP(a4);
        CORE_ILP_FP_STEP(a5);
    }
    PAL_BARRIER();
    g_core_sink = (uint64_t)(a0 + a1 + a2 + a3 + a4 + a5);
    return g_core_sink;
}

static PAL_NOINLINE PAL_NO_VECTORIZE uint64_t core_ilp_fp_k8(uint64_t iterations)
{
    double a0 = 1.0;
    double a1 = 3.0;
    double a2 = 5.0;
    double a3 = 7.0;
    double a4 = 9.0;
    double a5 = 11.0;
    double a6 = 13.0;
    double a7 = 15.0;
    uint64_t i = 0u;

    PAL_NO_VECTORIZE_LOOP
    for (i = 0u; i < iterations; i++) {
        CORE_ILP_FP_STEP(a0);
        CORE_ILP_FP_STEP(a1);
        CORE_ILP_FP_STEP(a2);
        CORE_ILP_FP_STEP(a3);
        CORE_ILP_FP_STEP(a4);
        CORE_ILP_FP_STEP(a5);
        CORE_ILP_FP_STEP(a6);
        CORE_ILP_FP_STEP(a7);
    }
    PAL_BARRIER();
    g_core_sink = (uint64_t)(a0 + a1 + a2 + a3 + a4 + a5 + a6 + a7);
    return g_core_sink;
}

static const core_ilp_fn_t CORE_ILP_INT_FNS[] = {
    core_ilp_int_k1, core_ilp_int_k2, core_ilp_int_k4, core_ilp_int_k6, core_ilp_int_k8,
};

static const core_ilp_fn_t CORE_ILP_FP_FNS[] = {
    core_ilp_fp_k1, core_ilp_fp_k2, core_ilp_fp_k4, core_ilp_fp_k6, core_ilp_fp_k8,
};

static double core_ilp_sample(core_ilp_fn_t fn, uint64_t iterations, size_t chains)
{
    const uint64_t begin = pal_now_ns();
    const uint64_t sink = fn(iterations);
    uint64_t end = pal_now_ns();
    const double ops = (double)iterations * (double)chains;

    g_core_sink = sink;
    return lb_bench_ns_per_op(begin, end, (uint64_t)ops);
}

static void core_ilp_table(const lb_cfg_t *cfg, const char *type, const core_ilp_fn_t fns[],
                           uint32_t *best_chains, double *best_speedup)
{
    const uint64_t iterations = cfg->fast ? CORE_ILP_FAST_ITERATIONS : CORE_ILP_ITERATIONS;
    const size_t repeats = cfg->fast ? CORE_FAST_REPEATS : CORE_ILP_REPEATS;
    double base_ns = 0.0;
    size_t index = 0u;

    for (index = 0u; index < LB_ARRAY_SIZE(CORE_ILP_CHAINS); index++) {
        const size_t chains = CORE_ILP_CHAINS[index];
        double samples[CORE_ILP_REPEATS] = {0.0};
        double ns_per_op = 0.0;
        double speedup = 1.0;
        size_t repeat = 0u;

        (void)fns[index](CORE_ILP_WARMUP);
        for (repeat = 0u; repeat < repeats; repeat++) {
            samples[repeat] = core_ilp_sample(fns[index], iterations, chains);
        }
        lb_bench_cool(cfg);

        ns_per_op = stats_percentile(samples, repeats, STATS_NOISE_PERCENTILE);
        if (index == 0u) {
            base_ns = ns_per_op;
        }
        if (ns_per_op > 0.0) {
            speedup = base_ns / ns_per_op;
        }
        if (best_chains != NULL && best_speedup != NULL && speedup > *best_speedup) {
            *best_speedup = speedup;
            *best_chains = (uint32_t)chains;
        }

        tty_header(cfg, "  %-4s %7zu %10.4f %8.2fx", type, chains, ns_per_op, speedup);
        tty_csv_row(cfg, "core,ilp,%s,%zu,%.4f,%.2f", type, chains, ns_per_op, speedup);
    }
}

lb_status_t core_ilp_run(const lb_cfg_t *cfg)
{
    lb_passport_t *passport = lb_passport_mutable();
    uint64_t baseline = 0u;

    if (cfg == NULL) {
        return LB_STATUS_INVALID_ARG;
    }

    lb_bench_apply_runtime(cfg);

    tty_section(cfg, "Instruction-level parallelism");
    tty_kv(cfg, "Iterations / chains", "%" PRIu64 " / 1,2,4,6,8",
           cfg->fast ? CORE_ILP_FAST_ITERATIONS : CORE_ILP_ITERATIONS);
    tty_blank(cfg);
    tty_header(cfg, "  %-4s %7s %10s %9s", "Type", "Chains", "ns/op", "Speedup");
    tty_csv_row(cfg, "core,ilp,type,chains,ns_per_op,speedup");

    baseline = stats_canary_baseline(LB_BENCH_CANARY_MS);

    core_ilp_table(cfg, "ALU", CORE_ILP_INT_FNS, &passport->alu_ilp_chains,
                   &passport->alu_ilp_speedup);
    core_ilp_table(cfg, "FPU", CORE_ILP_FP_FNS, &passport->fpu_ilp_chains,
                   &passport->fpu_ilp_speedup);

    tty_json_printf(cfg,
                    "{\"module\":\"core\",\"subtest\":\"ilp\",\"alu_chains\":%" PRIu32
                    ",\"alu_speedup\":%.2f,\"fpu_chains\":%" PRIu32 ",\"fpu_speedup\":%.2f}\n",
                    passport->alu_ilp_chains, tty_json_finite(passport->alu_ilp_speedup),
                    passport->fpu_ilp_chains, tty_json_finite(passport->fpu_ilp_speedup));

    tty_blank(cfg);
    lb_bench_canary_finish(cfg, baseline, true);
    return LB_STATUS_OK;
}

/* ---------------------------------------------------------------- core mlp */

static lb_status_t core_mlp_build(core_node_t *nodes, size_t node_count, size_t chains,
                                  size_t *indices, const lb_chase_node_t *starts[])
{
    size_t group = 0u;
    size_t chain = 0u;

    if (nodes == NULL || indices == NULL || starts == NULL || chains == 0u) {
        return LB_STATUS_INVALID_ARG;
    }
    group = node_count / chains;
    if (group < 2u) {
        return LB_STATUS_NOMEM;
    }

    for (chain = 0u; chain < chains; chain++) {
        const uint64_t seed = UINT64_C(0x6a09e667f3bcc909) ^ ((uint64_t)chain << 32u) ^
                              ((uint64_t)group * UINT64_C(0x2545f4914f6cdd1d));
        size_t i = 0u;
        lb_status_t status = util_sattolo_indices(indices, group, seed);

        if (status != LB_STATUS_OK) {
            return status;
        }

        for (i = 0u; i < group; i++) {
            core_node_t *const node = &nodes[chain + (i * chains)];
            core_node_t *const next = &nodes[chain + (indices[i] * chains)];

            node->head.next = &next->head;
        }
        starts[chain] = &nodes[chain].head;
    }
    return LB_STATUS_OK;
}

static PAL_NOINLINE PAL_NO_VECTORIZE uint64_t core_mlp_chase(const lb_chase_node_t *const *starts,
                                                             size_t chains, uint64_t iterations)
{
    const lb_chase_node_t *p[CORE_MLP_MAX_CHAINS] = {NULL};
    uint64_t acc = 0u;
    uint64_t i = 0u;
    size_t chain = 0u;

    for (chain = 0u; chain < chains; chain++) {
        p[chain] = starts[chain];
    }

    for (i = 0u; i < iterations; i++) {
        PAL_NO_VECTORIZE_LOOP
        for (chain = 0u; chain < chains; chain++) {
            p[chain] = p[chain]->next;
        }
    }

    for (chain = 0u; chain < chains; chain++) {
        acc += (uint64_t)(uintptr_t)p[chain];
    }
    PAL_BARRIER();
    g_core_sink = acc;
    return acc;
}

static double core_mlp_sample(const lb_chase_node_t *const starts[], size_t chains,
                              uint64_t iterations)
{
    const uint64_t begin = pal_now_ns();
    const uint64_t sink = core_mlp_chase(starts, chains, iterations);
    uint64_t end = pal_now_ns();
    const double accesses = (double)iterations * (double)chains;

    g_core_sink = sink;
    return lb_bench_ns_per_op(begin, end, (uint64_t)accesses);
}

static void core_mlp_report_saturation(const lb_cfg_t *cfg, const double *throughput,
                                       size_t chain_count, double peak)
{
    size_t saturated = 0u;
    size_t chain_index = 0u;
    bool saturated_found = false;

    if (chain_count == 0u || !(peak > 0.0)) {
        return;
    }

    tty_blank(cfg);
    for (chain_index = 1u; chain_index < chain_count; chain_index++) {
        if (throughput[chain_index] <
            (throughput[chain_index - 1u] * (1.0 + (CORE_MLP_GAIN_MIN_PCT / 100.0)))) {
            saturated = chain_index - 1u;
            saturated_found = true;
            break;
        }
    }

    if (saturated_found) {
        tty_header(cfg,
                   "  Saturation: ~%zu chains (next step gains under %.0f%%, peak "
                   "%.1f M accesses/s)",
                   CORE_MLP_CHAINS[saturated], CORE_MLP_GAIN_MIN_PCT, peak);
    } else {
        tty_header(cfg, "  Saturation: not reached within %zu chains (peak %.1f M accesses/s)",
                   CORE_MLP_CHAINS[chain_count - 1u], peak);
    }
}

lb_status_t core_mlp_run(const lb_cfg_t *cfg)
{
    pal_mem_t *arena = NULL;
    core_node_t *nodes = NULL;
    size_t *indices = NULL;
    const lb_chase_node_t *starts[CORE_MLP_MAX_CHAINS] = {NULL};
    double throughput[CORE_MLP_MAX_CHAINS] = {0.0};
    uint64_t iterations = 0u;
    size_t repeats = 0u;
    size_t chain_count = 0u;
    size_t arena_bytes = 0u;
    size_t node_count = 0u;
    size_t chain_index = 0u;
    double peak = 0.0;
    uint64_t baseline = 0u;
    lb_status_t status = LB_STATUS_NOMEM;

    if (cfg == NULL) {
        return LB_STATUS_INVALID_ARG;
    }

    iterations = cfg->fast ? CORE_MLP_FAST_ITERATIONS : CORE_MLP_ITERATIONS;
    repeats = cfg->fast ? CORE_FAST_REPEATS : CORE_MLP_REPEATS;

    lb_bench_apply_runtime(cfg);

    arena_bytes = lb_bench_arena_cap(cfg, CORE_MLP_MAX_BYTES, true);
    if (arena_bytes < CORE_MIN_ARENA_BYTES) {
        tty_err("memory budget is too small for core mlp");
        return LB_STATUS_NOMEM;
    }
    arena_bytes = (arena_bytes / CORE_MLP_NODE_BYTES) * CORE_MLP_NODE_BYTES;
    node_count = arena_bytes / CORE_MLP_NODE_BYTES;
    if (node_count < ((size_t)2u * (size_t)CORE_MLP_MAX_CHAINS)) {
        tty_err("memory budget is too small for core mlp");
        return LB_STATUS_NOMEM;
    }

    arena = pal_mem_alloc(arena_bytes, lb_bench_arena_flags(cfg));
    if (arena == NULL) {
        tty_err("cannot allocate a %zu-byte core mlp arena", arena_bytes);
        goto cleanup;
    }
    nodes = pal_mem_data(arena);
    if (nodes == NULL) {
        goto cleanup;
    }

    indices = malloc(node_count * sizeof(*indices));
    if (indices == NULL) {
        goto cleanup;
    }

    {
        char human[LB_NAME_MAX] = {0};

        (void)tty_format_bytes((uint64_t)arena_bytes, human, sizeof(human));
        tty_section(cfg, "Memory-level parallelism");
        tty_kv(cfg, "Arena", "%s", human);
        tty_kv(cfg, "Nodes", "%zu", node_count);
        tty_kv(cfg, "Chains", "1,2,4,6,8,12,16,24");
        tty_kv(cfg, "Iterations / repeats", "%" PRIu64 " / %zu", iterations, repeats);
    }
    tty_blank(cfg);
    tty_header(cfg, "  %7s %12s %14s", "Chains", "ns/access", "M accesses/s");
    tty_csv_row(cfg, "core,mlp,chains,ns_per_access,m_accesses_per_s");

    baseline = stats_canary_baseline(LB_BENCH_CANARY_MS);

    for (chain_index = 0u; chain_index < LB_ARRAY_SIZE(CORE_MLP_CHAINS); chain_index++) {
        const size_t chains = CORE_MLP_CHAINS[chain_index];
        double samples[CORE_MLP_REPEATS] = {0.0};
        double ns_per_access = 0.0;
        double mega_accesses = 0.0;
        size_t repeat = 0u;

        if (node_count / chains < 2u) {
            break;
        }

        status = core_mlp_build(nodes, node_count, chains, indices, starts);
        if (status != LB_STATUS_OK) {
            goto cleanup;
        }

        (void)core_mlp_chase(starts, chains, iterations / 8u);
        for (repeat = 0u; repeat < repeats; repeat++) {
            samples[repeat] = core_mlp_sample(starts, chains, iterations);
        }
        lb_bench_cool(cfg);

        ns_per_access = stats_percentile(samples, repeats, STATS_NOISE_PERCENTILE);
        if (ns_per_access > 0.0) {
            mega_accesses = 1000.0 / ns_per_access;
        }
        throughput[chain_count] = mega_accesses;
        if (mega_accesses > peak) {
            peak = mega_accesses;
        }
        chain_count++;

        tty_header(cfg, "  %7zu %12.2f %14.1f", chains, ns_per_access, mega_accesses);
        tty_csv_row(cfg, "core,mlp,%zu,%.3f,%.2f", chains, ns_per_access, mega_accesses);
        if (chain_index == 0u) {
            tty_json_printf(cfg, "{\"module\":\"core\",\"subtest\":\"mlp\",\"series\":[");
        }
        tty_json_printf(cfg, "%s{\"chains\":%zu,\"m_accesses_per_s\":%.2f}",
                        (chain_index == 0u) ? "" : ",", chains, tty_json_finite(mega_accesses));
    }
    if (chain_count > 0u) {
        tty_json_printf(cfg, "],\"peak_m_accesses_per_s\":%.2f}\n", tty_json_finite(peak));
    }

    core_mlp_report_saturation(cfg, throughput, chain_count, peak);

    tty_blank(cfg);
    lb_bench_canary_finish(cfg, baseline, true);
    status = LB_STATUS_OK;

cleanup:
    free(indices);
    pal_mem_free(arena);
    return status;
}

/* -------------------------------------------------------------- core align */

static uint8_t *core_align_page(uint8_t *ptr, size_t page_size)
{
    const size_t remainder = (size_t)((uintptr_t)ptr % (uintptr_t)page_size);

    if (remainder == 0u) {
        return ptr;
    }
    return ptr + (page_size - remainder);
}

static PAL_NOINLINE PAL_NO_VECTORIZE uint64_t core_align_probe(const uint8_t *buf, size_t offset,
                                                               uint64_t iterations, uint64_t mask)
{
    uint64_t acc = 0u;
    uint64_t val = 0u;
    size_t next = offset;
    uint64_t i = 0u;

    PAL_NO_VECTORIZE_LOOP
    for (i = 0u; i < iterations; i++) {
        memcpy(&val, buf + next, sizeof(val));
        acc += val;
        PAL_KEEP_INT(acc);
        next = offset ^ (size_t)(val & mask);
    }

    PAL_BARRIER();
    g_core_sink = acc;
    return acc;
}

static double core_align_sample(const uint8_t *buf, size_t offset, uint64_t mask,
                                uint64_t iterations)
{
    const uint64_t begin = pal_now_ns();
    const uint64_t sink = core_align_probe(buf, offset, iterations, mask);
    uint64_t end = pal_now_ns();

    g_core_sink = sink;
    return lb_bench_ns_per_op(begin, end, iterations);
}

lb_status_t core_align_run(const lb_cfg_t *cfg)
{
    pal_mem_t *arena = NULL;
    uint8_t *base = NULL;
    size_t page_size = 0u;
    size_t arena_bytes = 0u;
    size_t offsets[CORE_ALIGN_CASES] = {0u};
    uint64_t mask = 0u;
    uint64_t iterations = 0u;
    size_t repeats = 0u;
    uint64_t baseline = 0u;
    size_t case_index = 0u;
    lb_status_t status = LB_STATUS_NOMEM;

    if (cfg == NULL) {
        return LB_STATUS_INVALID_ARG;
    }

    iterations = cfg->fast ? CORE_ALIGN_FAST_ITERATIONS : CORE_ALIGN_ITERATIONS;
    repeats = cfg->fast ? CORE_FAST_REPEATS : CORE_ALIGN_REPEATS;

    if (!lb_bench_require_page_size(&page_size)) {
        return LB_STATUS_UNSUPPORTED;
    }
    if (page_size > (SIZE_MAX / 3u)) {
        tty_err("page size %zu is too large for core align", page_size);
        return LB_STATUS_UNSUPPORTED;
    }

    lb_bench_apply_runtime(cfg);

    arena_bytes = 3u * page_size;
    arena = pal_mem_alloc(arena_bytes, lb_bench_arena_flags(cfg));
    if (arena == NULL) {
        tty_err("cannot allocate a %zu-byte core align buffer", arena_bytes);
        goto cleanup;
    }
    base = core_align_page((uint8_t *)pal_mem_data(arena), page_size);
    if (base == NULL) {
        goto cleanup;
    }
    memset(base, 0, 2u * page_size);

    for (case_index = 0u; case_index < (CORE_ALIGN_CASES - 1u); case_index++) {
        offsets[case_index] = CORE_ALIGN_OFFSETS[case_index];
    }
    offsets[CORE_ALIGN_CASES - 1u] = page_size - 4u;

    mask = g_core_zero_mask;

    {
        char human[LB_NAME_MAX] = {0};

        (void)tty_format_bytes(2u * (uint64_t)page_size, human, sizeof(human));
        tty_section(cfg, "Unaligned reads");
        tty_kv(cfg, "Page size", "%zu bytes", page_size);
        tty_kv(cfg, "Buffer", "%s", human);
        tty_kv(cfg, "Iterations / repeats", "%" PRIu64 " / %zu", iterations, repeats);
    }
    tty_blank(cfg);
    tty_header(cfg, "  %-12s %8s %12s", "Offset", "Bytes", "ns/read");
    tty_csv_row(cfg, "core,align,offset,ns_per_read");
    tty_json_printf(cfg, "{\"module\":\"core\",\"subtest\":\"align\",\"variants\":[");

    baseline = stats_canary_baseline(LB_BENCH_CANARY_MS);

    for (case_index = 0u; case_index < CORE_ALIGN_CASES; case_index++) {
        double samples[CORE_ALIGN_REPEATS] = {0.0};
        double ns_per_read = 0.0;
        size_t repeat = 0u;

        (void)core_align_probe(base, offsets[case_index], CORE_ALIGN_WARMUP, mask);
        for (repeat = 0u; repeat < repeats; repeat++) {
            samples[repeat] = core_align_sample(base, offsets[case_index], mask, iterations);
        }
        lb_bench_cool(cfg);

        ns_per_read = stats_percentile(samples, repeats, STATS_NOISE_PERCENTILE);
        tty_header(cfg, "  %-12s %8zu %12.4f", CORE_ALIGN_NAMES[case_index], offsets[case_index],
                   ns_per_read);
        tty_csv_row(cfg, "core,align,%zu,%.4f", offsets[case_index], ns_per_read);
        tty_json_printf(cfg, "%s{\"name\":", (case_index == 0u) ? "" : ",");
        tty_json_string(cfg, CORE_ALIGN_NAMES[case_index]);
        tty_json_printf(cfg, ",\"offset\":%zu,\"ns_per_read\":%.4f}", offsets[case_index],
                        tty_json_finite(ns_per_read));
    }
    tty_json_printf(cfg, "]}\n");

    tty_blank(cfg);
    lb_bench_canary_finish(cfg, baseline, true);
    status = LB_STATUS_OK;

cleanup:
    pal_mem_free(arena);
    return status;
}

/* --------------------------------------------------------------- core stlf */

/*
 * The store and the dependent load must reach the hardware as real memory
 * operations. Clang is aggressive about forwarding a store to a later load and
 * about hoisting a load whose address it can prove constant, which turns this
 * probe into a register-only loop (0.2 ns/op instead of a store-buffer stall).
 *
 * Both addresses are therefore derived before the loop from volatile offsets.
 * The compiler cannot fold them to constants, and because it cannot prove that
 * the write and the read do not alias, every iteration must issue a real store
 * and a real load. The only loop-carried dependency is the value loaded by one
 * iteration feeding the store of the next one; there is deliberately no
 * compiler barrier between the store and the load, since that would spill the
 * loop state to the stack and add stack store-forwarding traffic.
 */
static PAL_NOINLINE uint64_t core_stlf_full(uint8_t *buf, size_t page_size, uint64_t iterations,
                                            size_t offset)
{
    volatile size_t v_zero = 0u;
    volatile size_t v_off = offset;
    uint8_t *p_wr = (uint8_t *)PAL_ASSUME_ALIGNED(buf + v_zero, 8u);
    const uint8_t *p_rd = (const uint8_t *)PAL_ASSUME_ALIGNED(buf + v_off, 8u);
    uint64_t val = UINT64_C(1);
    uint64_t loaded = 0u;
    uint64_t i = 0u;

    (void)page_size;
    PAL_NO_VECTORIZE_LOOP
    for (i = 0u; i < iterations; i++) {
        memcpy(p_wr, &val, sizeof(val));
        memcpy(&loaded, p_rd, sizeof(loaded));
        val += loaded;
    }

    PAL_BARRIER();
    g_core_sink = val;
    return val;
}

static PAL_NOINLINE uint64_t core_stlf_narrow4(uint8_t *buf, size_t page_size, uint64_t iterations,
                                               size_t offset)
{
    volatile size_t v_zero = 0u;
    volatile size_t v_off = offset;
    uint8_t *p_wr = (uint8_t *)PAL_ASSUME_ALIGNED(buf + v_zero, 8u);
    const uint8_t *p_rd = (const uint8_t *)PAL_ASSUME_ALIGNED(buf + v_off, 4u);
    uint64_t val = UINT64_C(1);
    uint32_t loaded = 0u;
    uint64_t i = 0u;

    (void)page_size;
    PAL_NO_VECTORIZE_LOOP
    for (i = 0u; i < iterations; i++) {
        memcpy(p_wr, &val, sizeof(val));
        memcpy(&loaded, p_rd, sizeof(loaded));
        val += (uint64_t)loaded;
    }

    PAL_BARRIER();
    g_core_sink = val;
    return val;
}

static PAL_NOINLINE uint64_t core_stlf_partial4(uint8_t *buf, size_t page_size, uint64_t iterations,
                                                size_t offset)
{
    volatile size_t v_zero = 0u;
    volatile size_t v_off = offset + 1u;
    uint8_t *p_wr = (uint8_t *)PAL_ASSUME_ALIGNED(buf + v_zero, 8u);
    const uint8_t *p_rd = buf + v_off;
    uint64_t val = UINT64_C(1);
    uint32_t loaded = 0u;
    uint64_t i = 0u;

    (void)page_size;
    PAL_NO_VECTORIZE_LOOP
    for (i = 0u; i < iterations; i++) {
        memcpy(p_wr, &val, sizeof(val));
        memcpy(&loaded, p_rd, sizeof(loaded));
        val += (uint64_t)loaded;
    }

    PAL_BARRIER();
    g_core_sink = val;
    return val;
}

/*
 * Straddling 8-byte load that starts four bytes into the previous 8-byte store.
 * Modern Intel can forward the 4B @ +1 case quickly, but a load that crosses
 * the store's upper half still stalls on Intel, AMD, and ARM64.
 */
static PAL_NOINLINE uint64_t core_stlf_straddle8(uint8_t *buf, size_t page_size,
                                                 uint64_t iterations, size_t offset)
{
    volatile size_t v_zero = 0u;
    volatile size_t v_off = offset + CORE_STLF_STRADDLE_OFFSET;
    uint8_t *p_wr = (uint8_t *)PAL_ASSUME_ALIGNED(buf + v_zero, 8u);
    const uint8_t *p_rd = (const uint8_t *)PAL_ASSUME_ALIGNED(buf + v_off, 4u);
    uint64_t val = UINT64_C(1);
    uint64_t loaded = 0u;
    uint64_t i = 0u;

    (void)page_size;
    PAL_NO_VECTORIZE_LOOP
    for (i = 0u; i < iterations; i++) {
        memcpy(p_wr, &val, sizeof(val));
        memcpy(&loaded, p_rd, sizeof(loaded));
        val += loaded;
    }

    PAL_BARRIER();
    g_core_sink = val;
    return val;
}

static PAL_NOINLINE uint64_t core_stlf_partial1(uint8_t *buf, size_t page_size, uint64_t iterations,
                                                size_t offset)
{
    volatile size_t v_zero = 0u;
    volatile size_t v_off = offset + 1u;
    uint8_t *p_wr = (uint8_t *)PAL_ASSUME_ALIGNED(buf + v_zero, 8u);
    const uint8_t *p_rd = buf + v_off;
    uint64_t val = UINT64_C(1);
    uint8_t loaded = 0u;
    uint64_t i = 0u;

    (void)page_size;
    PAL_NO_VECTORIZE_LOOP
    for (i = 0u; i < iterations; i++) {
        memcpy(p_wr, &val, sizeof(val));
        memcpy(&loaded, p_rd, sizeof(loaded));
        val += (uint64_t)loaded;
    }

    PAL_BARRIER();
    g_core_sink = val;
    return val;
}

static PAL_NOINLINE uint64_t core_stlf_alias(uint8_t *buf, size_t page_size, uint64_t iterations,
                                             size_t offset)
{
    volatile size_t v_zero = 0u;
    volatile size_t v_page = page_size + offset;
    uint8_t *p_wr = (uint8_t *)PAL_ASSUME_ALIGNED(buf + v_zero, 8u);
    const uint8_t *p_rd = (const uint8_t *)PAL_ASSUME_ALIGNED(buf + v_page, 8u);
    uint64_t val = UINT64_C(1);
    uint64_t loaded = 0u;
    uint64_t i = 0u;

    PAL_NO_VECTORIZE_LOOP
    for (i = 0u; i < iterations; i++) {
        memcpy(p_wr, &val, sizeof(val));
        memcpy(&loaded, p_rd, sizeof(loaded));
        val += loaded;
    }

    PAL_BARRIER();
    g_core_sink = val;
    return val;
}

static const core_stlf_fn_t CORE_STLF_FNS[CORE_STLF_CASES] = {
    core_stlf_full,     core_stlf_narrow4,   core_stlf_partial4,
    core_stlf_partial1, core_stlf_straddle8, core_stlf_alias,
};

static double core_stlf_sample(core_stlf_fn_t fn, uint8_t *buf, size_t page_size, size_t offset,
                               uint64_t iterations)
{
    const uint64_t begin = pal_now_ns();
    const uint64_t sink = fn(buf, page_size, iterations, offset);
    uint64_t end = pal_now_ns();

    g_core_sink = sink;
    return lb_bench_ns_per_op(begin, end, iterations);
}

lb_status_t core_stlf_run(const lb_cfg_t *cfg)
{
    pal_mem_t *arena = NULL;
    uint8_t *base = NULL;
    size_t page_size = 0u;
    size_t arena_bytes = 0u;
    size_t offset = 0u;
    uint64_t iterations = 0u;
    size_t repeats = 0u;
    uint64_t baseline = 0u;
    uint64_t seed = UINT64_C(0x9e3779b97f4a7c15);
    size_t case_index = 0u;
    double base_ns = 0.0;
    double worst_stall_ns = 0.0;
    const char *worst_name = NULL;
    lb_status_t status = LB_STATUS_NOMEM;

    if (cfg == NULL) {
        return LB_STATUS_INVALID_ARG;
    }

    iterations = cfg->fast ? CORE_STLF_FAST_ITERATIONS : CORE_STLF_ITERATIONS;
    repeats = cfg->fast ? CORE_FAST_REPEATS : CORE_STLF_REPEATS;

    page_size = pal_page_size();
    if (page_size == 0u || (page_size % 8u) != 0u) {
        tty_err("cannot determine a usable system page size");
        return LB_STATUS_UNSUPPORTED;
    }
    if (page_size > (SIZE_MAX / 3u)) {
        tty_err("page size %zu is too large for core stlf", page_size);
        return LB_STATUS_UNSUPPORTED;
    }

    lb_bench_apply_runtime(cfg);

    arena_bytes = 3u * page_size;
    if (arena_bytes < (CORE_STLF_MIN_BUFFER_BYTES + page_size)) {
        arena_bytes = CORE_STLF_MIN_BUFFER_BYTES + page_size;
    }
    arena = pal_mem_alloc(arena_bytes, lb_bench_arena_flags(cfg));
    if (arena == NULL) {
        tty_err("cannot allocate a %zu-byte core stlf buffer", arena_bytes);
        goto cleanup;
    }
    base = core_align_page((uint8_t *)pal_mem_data(arena), page_size);
    if (base == NULL) {
        goto cleanup;
    }
    memset(base, 0, 2u * page_size);
    /* The aliasing probe reads this line while the store targets offset zero. */
    memcpy(base + page_size, &seed, sizeof(seed));

    offset = (size_t)g_core_zero_mask;

    {
        char human[LB_NAME_MAX] = {0};

        (void)tty_format_bytes(2u * (uint64_t)page_size, human, sizeof(human));
        tty_section(cfg, "Store-to-load forwarding");
        tty_kv(cfg, "Page size", "%zu bytes", page_size);
        tty_kv(cfg, "Buffer", "%s", human);
        tty_kv(cfg, "Iterations / repeats", "%" PRIu64 " / %zu", iterations, repeats);
    }
    tty_blank(cfg);
    tty_header(cfg, "  %-12s %12s %12s", "Variant", "ns/op", "delta ns");
    tty_csv_row(cfg, "core,stlf,variant,ns_per_op,delta_ns");
    tty_json_printf(cfg, "{\"module\":\"core\",\"subtest\":\"stlf\",\"variants\":[");

    baseline = stats_canary_baseline(LB_BENCH_CANARY_MS);

    for (case_index = 0u; case_index < CORE_STLF_CASES; case_index++) {
        double samples[CORE_STLF_REPEATS] = {0.0};
        double ns_per_op = 0.0;
        double delta_ns = 0.0;
        size_t repeat = 0u;

        (void)CORE_STLF_FNS[case_index](base, page_size, iterations / 20u, offset);
        for (repeat = 0u; repeat < repeats; repeat++) {
            samples[repeat] =
                core_stlf_sample(CORE_STLF_FNS[case_index], base, page_size, offset, iterations);
        }
        lb_bench_cool(cfg);

        ns_per_op = stats_percentile(samples, repeats, STATS_NOISE_PERCENTILE);
        if (case_index == 0u) {
            base_ns = ns_per_op;
        }
        delta_ns = ns_per_op - base_ns;
        if (case_index == 2u || case_index == 4u) {
            if (delta_ns > worst_stall_ns) {
                worst_stall_ns = delta_ns;
                worst_name = CORE_STLF_NAMES[case_index];
            }
        }
        tty_header(cfg, "  %-12s %12.4f %+12.4f", CORE_STLF_NAMES[case_index], ns_per_op, delta_ns);
        tty_csv_row(cfg, "core,stlf,%s,%.4f,%.4f", CORE_STLF_NAMES[case_index], ns_per_op,
                    delta_ns);
        tty_json_printf(cfg, "%s{\"variant\":", (case_index == 0u) ? "" : ",");
        tty_json_string(cfg, CORE_STLF_NAMES[case_index]);
        tty_json_printf(cfg, ",\"ns_per_op\":%.4f,\"delta_ns\":%.4f}", tty_json_finite(ns_per_op),
                        tty_json_finite(delta_ns));
    }
    tty_json_printf(cfg, "],\"worst_stall_ns\":%.4f}\n", tty_json_finite(worst_stall_ns));

    if (worst_stall_ns > CORE_STLF_STALL_MIN_NS) {
        lb_passport_mutable()->stlf_stall_ns = worst_stall_ns;
        lb_passport_mutable()->stlf_variant = worst_name;
    } else {
        lb_passport_mutable()->stlf_stall_ns = 0.0;
        lb_passport_mutable()->stlf_variant = NULL;
    }

    tty_blank(cfg);
    lb_bench_canary_finish(cfg, baseline, true);
    status = LB_STATUS_OK;

cleanup:
    pal_mem_free(arena);
    return status;
}

/* ---------------------------------------------------------------- core op */

#define CORE_OP_IMUL_STEP(x, mul)                                                                  \
    do {                                                                                           \
        (x) *= (mul);                                                                              \
        PAL_KEEP_INT(x);                                                                           \
    } while (0)

#define CORE_OP_IDIV_STEP(x, div, high_bit)                                                        \
    do {                                                                                           \
        (x) = ((x) / (div)) | (high_bit);                                                          \
        PAL_KEEP_INT(x);                                                                           \
    } while (0)

#define CORE_OP_FDIV_STEP(x, div)                                                                  \
    do {                                                                                           \
        (x) /= (div);                                                                              \
        PAL_KEEP_FP(x);                                                                            \
    } while (0)

#define CORE_OP_FSQRT_STEP(x)                                                                      \
    do {                                                                                           \
        (x) = pal_fsqrt_f64(x);                                                                    \
        PAL_KEEP_FP(x);                                                                            \
    } while (0)

static PAL_NOINLINE uint64_t core_op_imul_loop(uint32_t mul, uint64_t iterations)
{
    uint32_t x = UINT32_C(0x517cc1b7);
    uint64_t i = 0u;

    for (i = 0u; i < iterations; i++) {
        LB_UNROLL_8(CORE_OP_IMUL_STEP(x, mul));
    }

    PAL_BARRIER();
    g_core_sink = (uint64_t)x;
    return g_core_sink;
}

static PAL_NOINLINE uint64_t core_op_idiv_loop(uint32_t div, uint32_t high_bit, uint64_t iterations)
{
    uint32_t x = UINT32_C(0x80000001);
    uint64_t i = 0u;

    if (div == 0u) {
        div = UINT32_C(7);
    }
    for (i = 0u; i < iterations; i++) {
        LB_UNROLL_8(CORE_OP_IDIV_STEP(x, div, high_bit));
    }

    PAL_BARRIER();
    g_core_sink = (uint64_t)x;
    return g_core_sink;
}

static PAL_NOINLINE uint64_t core_op_fdiv_loop(double div, uint64_t iterations)
{
    double x = 1.5;
    uint64_t i = 0u;

    if (!(div > 1.0)) {
        div = 1.000000000931322574615478515625;
    }
    for (i = 0u; i < iterations; i++) {
        LB_UNROLL_8(CORE_OP_FDIV_STEP(x, div));
    }

    PAL_BARRIER();
    g_core_sink = (uint64_t)x;
    return g_core_sink;
}

static PAL_NOINLINE uint64_t core_op_fsqrt_loop(uint64_t iterations)
{
    double x = 2.5;
    uint64_t i = 0u;

    for (i = 0u; i < iterations; i++) {
        LB_UNROLL_8(CORE_OP_FSQRT_STEP(x));
        LB_UNROLL_8(CORE_OP_FSQRT_STEP(x));
        x += 1.0;
        PAL_KEEP_FP(x);
    }

    PAL_BARRIER();
    g_core_sink = (uint64_t)x;
    return g_core_sink;
}

static void core_op_report(const lb_cfg_t *cfg, const char *name, const char *csv_name,
                           double ns_per_op, double freq_ghz)
{
    if (freq_ghz > 0.0) {
        const double cycles = ns_per_op * freq_ghz;

        tty_header(cfg, "  %-20s %10.4f %10.2f", name, ns_per_op, cycles);
        tty_csv_row(cfg, "core,op,%s,%.4f,%.2f", csv_name, ns_per_op, cycles);
    } else {
        tty_header(cfg, "  %-20s %10.4f %10s", name, ns_per_op, "n/a");
        tty_csv_row(cfg, "core,op,%s,%.4f,0.00", csv_name, ns_per_op);
    }
}

typedef enum lb_core_op_kind_t {
    LB_CORE_OP_KIND_IMUL = 0,
    LB_CORE_OP_KIND_IDIV = 1,
    LB_CORE_OP_KIND_FDIV = 2,
    LB_CORE_OP_KIND_FSQRT = 3
} lb_core_op_kind_t;

static double core_op_measure_repeats(lb_core_op_kind_t kind, uint32_t mul, uint32_t div,
                                      uint32_t high_bit, double fdiv, uint64_t iters,
                                      size_t repeats, double *samples)
{
    size_t repeat = 0u;

    switch (kind) {
    case LB_CORE_OP_KIND_IMUL: {
        const uint64_t ops = iters * UINT64_C(8);

        for (repeat = 0u; repeat < repeats; repeat++) {
            const uint64_t begin = pal_now_ns();
            const uint64_t sink = core_op_imul_loop(mul, iters);
            const uint64_t end = pal_now_ns();

            g_core_sink = sink;
            samples[repeat] = lb_bench_ns_per_op(begin, end, ops);
        }
        break;
    }
    case LB_CORE_OP_KIND_IDIV: {
        const uint64_t ops = iters * UINT64_C(8);

        for (repeat = 0u; repeat < repeats; repeat++) {
            const uint64_t begin = pal_now_ns();
            const uint64_t sink = core_op_idiv_loop(div, high_bit, iters);
            const uint64_t end = pal_now_ns();

            g_core_sink = sink;
            samples[repeat] = lb_bench_ns_per_op(begin, end, ops);
        }
        break;
    }
    case LB_CORE_OP_KIND_FDIV: {
        const uint64_t ops = iters * UINT64_C(8);

        for (repeat = 0u; repeat < repeats; repeat++) {
            const uint64_t begin = pal_now_ns();
            const uint64_t sink = core_op_fdiv_loop(fdiv, iters);
            const uint64_t end = pal_now_ns();

            g_core_sink = sink;
            samples[repeat] = lb_bench_ns_per_op(begin, end, ops);
        }
        break;
    }
    case LB_CORE_OP_KIND_FSQRT: {
        const uint64_t ops = iters * (uint64_t)CORE_OP_FSQRT_UNROLL;

        for (repeat = 0u; repeat < repeats; repeat++) {
            const uint64_t begin = pal_now_ns();
            const uint64_t sink = core_op_fsqrt_loop(iters);
            const uint64_t end = pal_now_ns();

            g_core_sink = sink;
            samples[repeat] = lb_bench_ns_per_op(begin, end, ops);
        }
        break;
    }
    default:
        return 0.0;
    }
    return stats_percentile(samples, repeats, STATS_NOISE_PERCENTILE);
}

lb_status_t core_op_run(const lb_cfg_t *cfg)
{
    pal_mem_t *arena = NULL;
    core_node_t *nodes = NULL;
    size_t order[CORE_OP_LOAD_NODES] = {0u};
    double samples[CORE_OP_REPEATS] = {0.0};
    const uint64_t fast_iters =
        cfg != NULL && cfg->fast ? CORE_OP_FAST_LOAD_ITERS : CORE_OP_LOAD_ITERS;
    const uint64_t slow_iters =
        cfg != NULL && cfg->fast ? CORE_OP_FAST_SLOW_ITERS : CORE_OP_SLOW_ITERS;
    const size_t repeats = (cfg != NULL && cfg->fast) ? CORE_FAST_REPEATS : CORE_OP_REPEATS;
    const uint32_t mul = g_core_op_imul;
    const uint32_t div = g_core_op_idiv;
    const uint32_t high_bit = g_core_op_idiv_mask;
    const double fdiv = g_core_op_fdiv;
    double freq_ghz = 0.0;
    double load_ns = 0.0;
    double imul_ns = 0.0;
    double idiv_ns = 0.0;
    double fdiv_ns = 0.0;
    double fsqrt_ns = 0.0;
    uint64_t baseline = 0u;
    size_t repeat = 0u;
    lb_status_t status = LB_STATUS_NOMEM;

    if (cfg == NULL) {
        return LB_STATUS_INVALID_ARG;
    }

    lb_bench_apply_runtime(cfg);

    arena = pal_mem_alloc(CORE_OP_LOAD_BYTES, lb_bench_arena_flags(cfg));
    if (arena == NULL) {
        tty_err("cannot allocate a %zu-byte core op buffer", CORE_OP_LOAD_BYTES);
        return LB_STATUS_NOMEM;
    }
    nodes = pal_mem_data(arena);
    if (nodes == NULL) {
        goto cleanup;
    }

    status = lb_bench_link_strided(nodes, CORE_OP_LOAD_NODES, sizeof(*nodes), order,
                                   UINT64_C(0x9e3779b97f4a7c15));
    if (status != LB_STATUS_OK) {
        goto cleanup;
    }

    freq_ghz = cfg->auto_mode ? lb_passport_get()->freq_ghz : 0.0;
    if (!(freq_ghz > 0.0)) {
        freq_ghz = sys_freq_measure_ghz(cfg);
    }

    tty_section(cfg, "Operation latency");
    if (freq_ghz > 0.0) {
        tty_kv(cfg, "Clock reference", "%.3f GHz", freq_ghz);
    } else {
        tty_kv(cfg, "Clock reference", "unavailable");
    }
    tty_kv(cfg, "Repeats", "%zu", repeats);
    tty_blank(cfg);
    tty_header(cfg, "  %-20s %10s %10s", "Operation", "ns/op", "~cycles");
    tty_csv_row(cfg, "core,op,operation,ns_per_op,cycles");

    baseline = stats_canary_baseline(LB_BENCH_CANARY_MS);

    (void)lb_bench_chase_hops(&nodes[0].head, fast_iters / UINT64_C(10));
    for (repeat = 0u; repeat < repeats; repeat++) {
        samples[repeat] = lb_bench_chase_sample(&nodes[0].head, fast_iters);
    }
    load_ns = stats_percentile(samples, repeats, STATS_NOISE_PERCENTILE);
    lb_passport_mutable()->l1_load_ns = load_ns;
    core_op_report(cfg, "load-to-use (L1)", "load_l1", load_ns, freq_ghz);

    (void)core_op_imul_loop(mul, (fast_iters / UINT64_C(8)) / UINT64_C(10));
    imul_ns = core_op_measure_repeats(LB_CORE_OP_KIND_IMUL, mul, div, high_bit, fdiv,
                                      fast_iters / UINT64_C(8), repeats, samples);
    core_op_report(cfg, "imul (u32)", "imul_u32", imul_ns, freq_ghz);

    (void)core_op_idiv_loop(div, high_bit, (slow_iters / UINT64_C(8)) / UINT64_C(10));
    idiv_ns = core_op_measure_repeats(LB_CORE_OP_KIND_IDIV, mul, div, high_bit, fdiv,
                                      slow_iters / UINT64_C(8), repeats, samples);
    core_op_report(cfg, "idiv (u32)", "idiv_u32", idiv_ns, freq_ghz);

    (void)core_op_fdiv_loop(fdiv, (slow_iters / UINT64_C(8)) / UINT64_C(10));
    fdiv_ns = core_op_measure_repeats(LB_CORE_OP_KIND_FDIV, mul, div, high_bit, fdiv,
                                      slow_iters / UINT64_C(8), repeats, samples);
    core_op_report(cfg, "fdiv (f64)", "fdiv_f64", fdiv_ns, freq_ghz);

    /* cppcheck-suppress knownConditionTrueFalse */
    if (pal_fsqrt_supported()) {
        (void)core_op_fsqrt_loop((slow_iters / CORE_OP_FSQRT_UNROLL) / UINT64_C(10));
        fsqrt_ns = core_op_measure_repeats(LB_CORE_OP_KIND_FSQRT, mul, div, high_bit, fdiv,
                                           slow_iters / CORE_OP_FSQRT_UNROLL, repeats, samples);
        core_op_report(cfg, "fsqrt (f64)", "fsqrt_f64", fsqrt_ns, freq_ghz);
    } else {
        tty_header(cfg, "  %-20s %10s %10s", "fsqrt (f64)", "unsupported", "n/a");
        tty_csv_row(cfg, "core,op,fsqrt_f64,unsupported,0.00");
    }

    tty_json_printf(cfg,
                    "{\"module\":\"core\",\"subtest\":\"op\",\"freq_ghz\":%.3f,"
                    "\"load_l1_ns\":%.4f,\"imul_u32_ns\":%.4f,\"idiv_u32_ns\":%.4f,"
                    "\"fdiv_f64_ns\":%.4f,\"fsqrt_f64_ns\":%.4f}\n",
                    tty_json_finite(freq_ghz), tty_json_finite(load_ns), tty_json_finite(imul_ns),
                    tty_json_finite(idiv_ns), tty_json_finite(fdiv_ns), tty_json_finite(fsqrt_ns));

    tty_blank(cfg);
    lb_bench_canary_finish(cfg, baseline, true);
    status = LB_STATUS_OK;

cleanup:
    pal_mem_free(arena);
    return status;
}

/* ---------------------------------------------------------------- core rob */

#define CORE_ROB_FILL_8(a, b, c, d, e, f, g, h)                                                    \
    do {                                                                                           \
        (a) += 1u;                                                                                 \
        (b) += 1u;                                                                                 \
        (c) += 1u;                                                                                 \
        (d) += 1u;                                                                                 \
        (e) += 1.0;                                                                                \
        (f) += 1.0;                                                                                \
        (g) += 1.0;                                                                                \
        (h) += 1.0;                                                                                \
        PAL_KEEP_INT(a);                                                                           \
        PAL_KEEP_INT(b);                                                                           \
        PAL_KEEP_INT(c);                                                                           \
        PAL_KEEP_INT(d);                                                                           \
        PAL_KEEP_FP(e);                                                                            \
        PAL_KEEP_FP(f);                                                                            \
        PAL_KEEP_FP(g);                                                                            \
        PAL_KEEP_FP(h);                                                                            \
    } while (0)

#define CORE_ROB_FILL_32(a, b, c, d, e, f, g, h)                                                   \
    do {                                                                                           \
        CORE_ROB_FILL_8(a, b, c, d, e, f, g, h);                                                   \
        CORE_ROB_FILL_8(a, b, c, d, e, f, g, h);                                                   \
        CORE_ROB_FILL_8(a, b, c, d, e, f, g, h);                                                   \
        CORE_ROB_FILL_8(a, b, c, d, e, f, g, h);                                                   \
    } while (0)

static PAL_NOINLINE uint64_t core_rob_walk(const lb_chase_node_t *start_a,
                                           const lb_chase_node_t *start_b, size_t chunks,
                                           uint64_t pairs)
{
    const lb_chase_node_t *pa = start_a;
    const lb_chase_node_t *pb = start_b;
    uint32_t f0 = 1u;
    uint32_t f1 = 2u;
    uint32_t f2 = 3u;
    uint32_t f3 = 4u;
    double d0 = 1.0;
    double d1 = 2.0;
    double d2 = 3.0;
    double d3 = 4.0;
    uint64_t i = 0u;

    for (i = 0u; i < pairs; i++) {
        size_t k = 0u;

        pa = pa->next;
        for (k = 0u; k < chunks; k++) {
            CORE_ROB_FILL_32(f0, f1, f2, f3, d0, d1, d2, d3);
        }
        pb = pb->next;
        for (k = 0u; k < chunks; k++) {
            CORE_ROB_FILL_32(f0, f1, f2, f3, d0, d1, d2, d3);
        }
    }

    PAL_BARRIER();
    g_core_sink = (uint64_t)(uintptr_t)pa ^ (uint64_t)(uintptr_t)pb ^
                  (uint64_t)(f0 + f1 + f2 + f3) ^ (uint64_t)(d0 + d1 + d2 + d3);
    return g_core_sink;
}

static double core_rob_early_median(const size_t *ops, const double *ns_per_pair, size_t count,
                                    size_t start_idx, bool *ok_out)
{
    double early[3] = {0.0, 0.0, 0.0};
    size_t early_count = 0u;
    size_t i = 0u;

    if (ok_out != NULL) {
        *ok_out = false;
    }
    for (i = start_idx; i < count && ops[i] <= 96u && early_count < 3u; i++) {
        if (ns_per_pair[i] > 0.0) {
            early[early_count] = ns_per_pair[i];
            early_count++;
        }
    }
    if (early_count == 0u) {
        return 0.0;
    }

    for (i = 1u; i < early_count; i++) {
        const double value = early[i];
        size_t j = i;

        while (j > 0u && early[j - 1u] > value) {
            early[j] = early[j - 1u];
            j--;
        }
        early[j] = value;
    }
    if (ok_out != NULL) {
        *ok_out = true;
    }
    return early[early_count / 2u];
}

static bool core_rob_is_sustained_cliff(const double *ns_per_pair, size_t count, size_t index,
                                        double base_ns)
{
    double prev = 0.0;
    double cur = 0.0;
    double next = 0.0;
    size_t tail = 0u;

    if (ns_per_pair == NULL || index == 0u || (index + 1u) >= count) {
        return false;
    }
    prev = ns_per_pair[index - 1u];
    cur = ns_per_pair[index];
    next = ns_per_pair[index + 1u];
    if (prev <= 0.0) {
        return false;
    }
    /*
     * A real ROB cliff is a sharp, sustained step: every reference curve
     * rises by at least 1.45x from the previous point and 1.60x from the
     * plateau, and the whole tail stays at least 1.45x above the plateau.
     * Softer 1.35x-1.40x slopes on cloud VMs are noise, not a ROB exit.
     */
    if (!(prev <= (base_ns * 1.45) && cur >= (prev * 1.45) && cur >= (base_ns * 1.60) &&
          next >= (base_ns * 1.45))) {
        return false;
    }
    for (tail = index + 2u; tail < count; tail++) {
        if (ns_per_pair[tail] < (base_ns * 1.45)) {
            return false;
        }
    }
    return true;
}

bool core_rob_detect(const size_t *ops, const double *ns_per_pair, size_t count, size_t *rob_out)
{
    double base_ns = 0.0;
    size_t start_idx = 0u;
    size_t i = 0u;
    bool early_ok = false;

    if (rob_out != NULL) {
        *rob_out = 0u;
    }
    if (ops == NULL || ns_per_pair == NULL || count < 4u) {
        return false;
    }

    /*
     * When the first point has zero filler chunks, skip its loop-entry delta
     * (0 -> 32) so activating the inner filler loop cannot look like a ROB cliff.
     * The baseline is the median of the first three shallow points instead of
     * their minimum: a single low sample in a noisy VM cannot lower the plateau
     * and make a later 1.35x-1.40x slope look like a 1.6x cliff.
     */
    start_idx = (ops[0] < 32u) ? 1u : 0u;
    base_ns = core_rob_early_median(ops, ns_per_pair, count, start_idx, &early_ok);
    if (!early_ok) {
        return false;
    }
    /*
     * Two independent cache-resident hits (< 20 ns/pair) cannot expose a ROB
     * stall on DRAM misses; reject cache-level cliffs early.
     */
    if (!(base_ns >= 20.0)) {
        return false;
    }

    for (i = start_idx + 1u; (i + 1u) < count; i++) {
        if (core_rob_is_sustained_cliff(ns_per_pair, count, i, base_ns)) {
            if (rob_out != NULL) {
                *rob_out = ops[i];
            }
            return true;
        }
    }
    return false;
}

static void core_rob_report_and_quality(const lb_cfg_t *cfg, const size_t *ops, const double *lat,
                                        size_t arena_bytes, uint64_t baseline)
{
    size_t rob_est = 0u;
    size_t point = 0u;
    bool detected = false;
    double drift = 0.0;

    for (point = 0u; point < CORE_ROB_POINTS; point++) {
        const size_t fillers = CORE_ROB_CHUNKS[point] * (size_t)CORE_ROB_CHUNK_OPS;
        const double delta_pct = (lat[0] > 0.0) ? (((lat[point] - lat[0]) / lat[0]) * 100.0) : 0.0;

        tty_header(cfg, "  %9zu %12.2f %9.1f%%", fillers, lat[point], delta_pct);
        tty_csv_row(cfg, "core,rob,%zu,%.2f,%.2f", fillers, lat[point], delta_pct);
    }

    detected = core_rob_detect(ops, lat, CORE_ROB_POINTS, &rob_est);
    tty_blank(cfg);
    if (detected && rob_est <= (size_t)UINT32_MAX) {
        lb_passport_mutable()->rob_entries = (uint32_t)rob_est;
        tty_header(cfg, "  ROB threshold: ~%zu entries", rob_est);
        tty_csv_row(cfg, "core,rob,threshold,%zu,entries", rob_est);
    } else {
        lb_passport_mutable()->rob_entries = 0u;
        tty_header(cfg, "  ROB threshold: not detected (in-order or beyond %zu)",
                   ops[CORE_ROB_POINTS - 1u]);
        tty_csv_row(cfg, "core,rob,threshold,0,entries");
    }

    tty_json_printf(cfg,
                    "{\"module\":\"core\",\"subtest\":\"rob\",\"threshold_entries\":%zu,"
                    "\"points\":[",
                    detected ? rob_est : 0u);
    for (point = 0u; point < CORE_ROB_POINTS; point++) {
        const size_t fillers = CORE_ROB_CHUNKS[point] * (size_t)CORE_ROB_CHUNK_OPS;
        tty_json_printf(cfg, "%s{\"fillers\":%zu,\"ns_per_pair\":%.2f}", (point == 0u) ? "" : ",",
                        fillers, tty_json_finite(lat[point]));
    }
    tty_json_printf(cfg, "]}\n");

    tty_blank(cfg);
    drift = lb_bench_canary_finish_drift(cfg, baseline, true);
    {
        lb_passport_t *passport = lb_passport_mutable();
        const uint64_t l3_hint = pal_l3_cache_bytes_hint(cfg->cpu_id);

        if (lb_bench_check_above_llc(cfg, arena_bytes, 2u, &passport->quality.rob)) {
            if (l3_hint == 0u && lat[0] > 0.0 && lat[0] < 20.0) {
                lb_passport_set_quality(&passport->quality.rob, LB_QUALITY_BELOW_L3,
                                        "pair_lat_below_20ns");
            } else if (!detected) {
                if (pal_is_virtualized()) {
                    lb_passport_set_quality(&passport->quality.rob, LB_QUALITY_UNSUPPORTED,
                                            "virtualized_noise");
                } else {
                    lb_passport_set_quality(&passport->quality.rob, LB_QUALITY_UNSUPPORTED,
                                            "no_rob_cliff");
                }
            } else if (drift < -10.0) {
                lb_passport_set_quality(&passport->quality.rob, LB_QUALITY_NOISY, "dvfs_drift");
            } else {
                lb_passport_set_quality(&passport->quality.rob, LB_QUALITY_OK, "measured");
            }
        }
    }
}

lb_status_t core_rob_run(const lb_cfg_t *cfg)
{
    pal_mem_t *arena = NULL;
    core_node_t *nodes = NULL;
    size_t *order = NULL;
    size_t ops_grid[CORE_ROB_POINTS] = {0u};
    double lat[CORE_ROB_POINTS] = {0.0};
    size_t arena_bytes = 0u;
    size_t node_count = 0u;
    size_t half = 0u;
    uint64_t pairs = 0u;
    size_t repeats = 0u;
    uint64_t baseline = 0u;
    size_t point = 0u;
    lb_status_t status = LB_STATUS_NOMEM;

    if (cfg == NULL) {
        return LB_STATUS_INVALID_ARG;
    }

    pairs = cfg->fast ? CORE_ROB_FAST_PAIRS : CORE_ROB_PAIRS;
    repeats = CORE_ROB_REPEATS;

    lb_bench_apply_runtime(cfg);

    /*
     * Two independent chains split the arena in half; target 3x L3 so each
     * chain exceeds L3/2 and clears the 2x L3 validity floor even after rounding.
     */
    arena_bytes = lb_bench_working_set_bytes(
        cfg, cfg->fast ? CORE_ROB_FAST_BYTES : CORE_ROB_MAX_BYTES, 3u, true);
    arena_bytes = (arena_bytes / CORE_MLP_NODE_BYTES) * CORE_MLP_NODE_BYTES;
    node_count = arena_bytes / CORE_MLP_NODE_BYTES;
    half = node_count / 2u;
    if (half < (CORE_ROB_MIN_NODES / 2u)) {
        tty_err("memory budget is too small for core rob");
        return LB_STATUS_NOMEM;
    }
    node_count = half * 2u;
    arena_bytes = node_count * CORE_MLP_NODE_BYTES;
    lb_passport_mutable()->measurement.core_rob_arena_bytes = (uint64_t)arena_bytes;
    if (pairs > (uint64_t)half) {
        pairs = (uint64_t)half;
    }
    if (pairs < UINT64_C(4096)) {
        pairs = UINT64_C(4096);
    }

    arena = pal_mem_alloc(arena_bytes, lb_bench_arena_flags(cfg));
    if (arena == NULL) {
        tty_err("cannot allocate a %zu-byte core rob arena", arena_bytes);
        goto cleanup;
    }
    nodes = pal_mem_data(arena);
    if (nodes == NULL) {
        goto cleanup;
    }
    order = malloc(half * sizeof(*order));
    if (order == NULL) {
        goto cleanup;
    }

    status =
        lb_bench_link_strided(&nodes[0], half, sizeof(*nodes), order, UINT64_C(0x6a09e667f3bcc909));
    if (status != LB_STATUS_OK) {
        goto cleanup;
    }
    status = lb_bench_link_strided(&nodes[half], half, sizeof(*nodes), order,
                                   UINT64_C(0xbb67ae8584caa73b));
    if (status != LB_STATUS_OK) {
        goto cleanup;
    }

    {
        char human[LB_NAME_MAX] = {0};

        (void)tty_format_bytes((uint64_t)arena_bytes, human, sizeof(human));
        tty_section(cfg, "Reorder buffer");
        tty_kv(cfg, "Arena", "%s (2 independent chains)", human);
        tty_kv(cfg, "Pairs / repeats", "%" PRIu64 " / %zu", pairs, repeats);
    }
    tty_blank(cfg);
    tty_header(cfg, "  %9s %12s %10s", "Fillers", "ns/pair", "delta");
    tty_csv_row(cfg, "core,rob,fillers,ns_per_pair,delta_pct");

    baseline = stats_canary_baseline(LB_BENCH_CANARY_MS);

    (void)core_rob_walk(&nodes[0].head, &nodes[half].head, 0u, pairs / UINT64_C(4));
    for (point = 0u; point < CORE_ROB_POINTS; point++) {
        const size_t chunks = CORE_ROB_CHUNKS[point];
        const size_t fillers = chunks * (size_t)CORE_ROB_CHUNK_OPS;
        double samples[CORE_ROB_REPEATS] = {0.0};
        uint64_t point_pairs = pairs;
        size_t repeat = 0u;

        /*
         * Keep the dense 0..24-chunk window at full precision. Only the new
         * 32/48/64-chunk tail is time-scaled, where the filler work would
         * otherwise dominate the run time.
         */
        if (chunks > 24u) {
            const uint64_t filler_ops = (uint64_t)chunks * (uint64_t)CORE_ROB_CHUNK_OPS * 2u;

            point_pairs = CORE_ROB_TARGET_FILLER_OPS / filler_ops;
            if (point_pairs > pairs) {
                point_pairs = pairs;
            }
            if (point_pairs < CORE_ROB_MIN_POINT_PAIRS) {
                point_pairs = CORE_ROB_MIN_POINT_PAIRS;
            }
        }
        if (point_pairs > (uint64_t)half) {
            point_pairs = (uint64_t)half;
        }

        ops_grid[point] = fillers + (size_t)CORE_ROB_OVERHEAD_OPS;
        for (repeat = 0u; repeat < repeats; repeat++) {
            const uint64_t begin = pal_now_ns();
            const uint64_t sink =
                core_rob_walk(&nodes[0].head, &nodes[half].head, chunks, point_pairs);
            const uint64_t end = pal_now_ns();

            g_core_sink = sink;
            samples[repeat] = lb_bench_ns_per_op(begin, end, point_pairs);
        }
        lb_bench_cool(cfg);
        lat[point] = stats_percentile(samples, repeats, STATS_NOISE_PERCENTILE);
    }

    core_rob_report_and_quality(cfg, ops_grid, lat, arena_bytes, baseline);
    status = LB_STATUS_OK;

cleanup:
    free(order);
    pal_mem_free(arena);
    return status;
}
