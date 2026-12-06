/* SPDX-License-Identifier: GPL-3.0 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "bench.h"
#include "types.h"
#include "../test_common.h"

static int g_checks = 0;
static int g_failures = 0;

static void check_true(bool condition, const char *name)
{
    test_check_to(stderr, &g_checks, &g_failures, condition, name);
}

static void test_mem_line_estimator(void)
{
    static const size_t STEPS[6] = {8u, 16u, 32u, 64u, 128u, 256u};
    static const double RISCV_64B[6] = {179.7, 178.5, 177.6, 305.2, 307.2, 320.0};
    static const double M1_128B[6] = {130.3, 120.0, 109.1, 125.6, 214.2, 227.9};
    static const double LINE_32B[6] = {10.0, 10.0, 20.0, 20.5, 20.2, 20.1};
    static const double FLAT[6] = {10.0, 10.1, 10.0, 10.2, 10.1, 10.0};
    static const double SPIKE[6] = {10.0, 10.0, 10.0, 15.0, 10.0, 10.0};
    static const double MT6897_8B_BURST[6] = {110.6, 170.7, 171.7, 175.4, 178.0, 179.7};

    check_true(mem_line_estimate_p10(RISCV_64B, STEPS, 6u) == 64u,
               "mem_line detects 64 B cache line");
    check_true(mem_line_estimate_p10(M1_128B, STEPS, 6u) == 128u,
               "mem_line detects 128 B cache line");
    check_true(mem_line_estimate_p10(LINE_32B, STEPS, 6u) == 32u,
               "mem_line detects 32 B cache line");
    check_true(mem_line_estimate_p10(FLAT, STEPS, 6u) == 0u, "mem_line rejects flat latency curve");
    check_true(mem_line_estimate_p10(SPIKE, STEPS, 6u) == 0u,
               "mem_line rejects single unsustained spike");
    check_true(mem_line_estimate_p10(MT6897_8B_BURST, STEPS, 6u) == 0u,
               "mem_line ignores 8B->16B burst jump when 16B->32B is flat");
    check_true(mem_line_estimate_p10(NULL, STEPS, 6u) == 0u, "mem_line rejects NULL latencies");
    check_true(mem_line_estimate_p10(RISCV_64B, NULL, 6u) == 0u, "mem_line rejects NULL steps");
    check_true(mem_line_estimate_p10(RISCV_64B, STEPS, 0u) == 0u, "mem_line rejects zero count");
}

static void test_mem_assoc_estimator(void)
{
    double row[16] = {0.0};
    double ratio = 0.0;
    size_t i = 0u;

    for (i = 0u; i < 16u; i++) {
        row[i] = (i < 8u) ? 1.0 : 5.0;
    }
    check_true(mem_assoc_knee(row, 16u, &ratio) == 9u && ratio > 4.5,
               "mem_assoc detects 8-way knee at N=9");

    for (i = 0u; i < 16u; i++) {
        row[i] = (i < 4u) ? 1.0 : 3.2;
    }
    check_true(mem_assoc_knee(row, 16u, &ratio) == 5u && ratio > 3.0,
               "mem_assoc detects 4-way knee at N=5");

    for (i = 0u; i < 16u; i++) {
        row[i] = (i < 2u) ? 1.0 : 4.0;
    }
    check_true(mem_assoc_knee(row, 16u, &ratio) == 3u && ratio > 3.5,
               "mem_assoc detects 2-way knee at N=3");

    for (i = 0u; i < 16u; i++) {
        row[i] = 1.0;
    }
    row[4] = 6.0;
    check_true(mem_assoc_knee(row, 16u, &ratio) == 0u, "mem_assoc rejects single-point spike");
    check_true(mem_assoc_knee(NULL, 16u, &ratio) == 0u, "mem_assoc rejects NULL row");
    check_true(mem_assoc_knee(row, 3u, &ratio) == 0u, "mem_assoc rejects short row");
}

static void test_topo_fs_estimator(void)
{
    static const size_t OFFSETS[9] = {0u, 8u, 16u, 32u, 64u, 96u, 128u, 192u, 256u};
    static const double INTEL_64B[9] = {29.92, 29.74, 29.79, 29.99, 3.44, 3.44, 3.44, 3.44, 3.43};
    static const double M1_128B[9] = {42.38, 27.88, 39.33, 35.03, 12.91, 11.76, 8.75, 9.46, 10.66};
    static const double RISCV_64B[9] = {62.90, 62.78, 62.83, 62.82, 58.50,
                                        58.78, 58.85, 58.50, 58.41};
    static const double HT_NOISE[9] = {6.10, 6.05, 6.12, 6.08, 5.95, 6.00, 5.98, 6.02, 5.96};
    static const double HIGH_FLAT[9] = {60.0, 59.5, 60.2, 59.8, 59.2, 59.6, 59.4, 59.7, 59.1};
    static const double DRIFT[9] = {74.0, 72.0, 70.0, 68.0, 64.0, 62.0, 61.0, 60.0, 60.0};

    check_true(topo_fs_estimate_line_offsets(OFFSETS, INTEL_64B, 9u) == 64u,
               "topo_fs detects 64 B coherence line on fast atomics");
    check_true(topo_fs_estimate_line_offsets(OFFSETS, M1_128B, 9u) == 128u,
               "topo_fs detects 128 B coherence line");
    check_true(topo_fs_estimate_line_offsets(OFFSETS, RISCV_64B, 9u) == 64u,
               "topo_fs detects subtle 64 B plateau drop on expensive atomics");
    check_true(topo_fs_estimate_line_offsets(OFFSETS, HT_NOISE, 9u) == 0u,
               "topo_fs ignores SMT flat noise");
    check_true(topo_fs_estimate_line_offsets(OFFSETS, HIGH_FLAT, 9u) == 0u,
               "topo_fs ignores high-latency flat noise");
    check_true(topo_fs_estimate_line_offsets(OFFSETS, DRIFT, 9u) == 0u,
               "topo_fs rejects smooth downward DVFS drift");
    check_true(topo_fs_estimate_line_offsets(NULL, INTEL_64B, 9u) == 0u,
               "topo_fs rejects NULL offsets");
    check_true(topo_fs_estimate_line_offsets(OFFSETS, NULL, 9u) == 0u,
               "topo_fs rejects NULL samples");
    check_true(topo_fs_estimate_line_offsets(OFFSETS, INTEL_64B, 0u) == 0u,
               "topo_fs rejects zero count");
}

static void test_mem_l1i_estimator(void)
{
    static const size_t BYTES[17] = {
        1024u,  2048u,  4096u,  8192u,   12288u,  16384u,  20480u,  24576u,  32768u,
        49152u, 65536u, 98304u, 131072u, 196608u, 262144u, 327680u, 393216u,
    };
    static const double X86_UOP_L1I[17] = {
        1.00, 1.00, 1.00, 1.00, 1.80, 1.80, 1.80, 1.80, 1.80,
        4.20, 4.20, 4.20, 4.20, 4.20, 4.20, 4.20, 4.20,
    };
    static const double SINGLE_L1I[17] = {
        1.10, 1.10, 1.10, 1.10, 1.10, 1.10, 1.10, 1.10, 1.10,
        3.80, 3.80, 3.80, 3.80, 3.80, 3.80, 3.80, 3.80,
    };
    static const double CORTEX_A7[17] = {
        4.00, 4.00, 4.00, 4.00, 4.00,  4.00,  9.50,  9.50,  9.50,
        9.50, 9.50, 9.50, 9.50, 28.00, 28.00, 28.00, 28.00,
    };
    static const double APPLE_M1[17] = {
        0.90, 0.90, 0.90, 0.90, 0.90, 0.90, 0.90, 0.90, 0.90,
        0.90, 0.90, 0.90, 0.90, 0.90, 2.60, 2.60, 2.60,
    };
    static const double I5_14600KF[17] = {
        0.532, 0.528, 0.527, 0.528, 0.619, 0.632, 0.631, 0.633, 0.659,
        0.778, 0.781, 0.782, 0.785, 0.785, 0.785, 0.785, 0.785,
    };
    static const double LUCKFOX_AUTO[17] = {
        6.60,  6.60,  6.60,  6.60,  6.60,  6.60,  6.60,  6.60,  29.80,
        29.80, 29.80, 82.10, 82.10, 82.10, 82.10, 82.10, 82.10,
    };
    static const double RYZEN_NOISY[17] = {
        0.90, 0.93, 0.88, 0.91, 0.89, 0.92, 0.87, 0.90, 0.93,
        0.88, 0.91, 0.90, 0.89, 0.92, 0.88, 0.90, 0.91,
    };
    static const double INTEL_REAL[17] = {
        0.748, 0.750, 0.748, 0.863, 0.959, 0.960, 0.968, 1.001, 1.011,
        1.158, 1.180, 1.182, 1.183, 1.182, 1.182, 1.182, 1.186,
    };
    /* A lone 1.4x step at 12 KiB is a uop-cache exit, not a 12 KiB L1i. */
    static const double INTEL_UOP_ONLY_12K[17] = {
        1.00, 1.00, 1.00, 1.00, 1.00, 1.40, 1.40, 1.40, 1.40,
        1.40, 1.40, 1.40, 1.40, 1.40, 1.40, 1.40, 1.40,
    };
    static const double INTEL_UOP_12K_PLUS_L2[17] = {
        1.00, 1.00, 1.00, 1.00, 1.00, 1.35, 1.35, 1.35, 1.35,
        1.35, 1.35, 2.50, 2.50, 2.50, 2.50, 2.50, 2.50,
    };
    static const double MACOS_FLAT_L1I[17] = {
        0.45, 0.45, 0.46, 0.45, 0.46, 0.47, 0.46, 0.47, 0.47,
        0.48, 0.48, 0.48, 0.48, 0.49, 0.49, 0.49, 0.49,
    };
    static const double RYZEN_FLAT[17] = {
        1.159, 1.157, 1.160, 1.158, 1.161, 1.159, 1.162, 1.160, 1.158,
        1.285, 1.283, 1.284, 1.282, 1.244, 1.246, 1.243, 1.244,
    };
    static const double FLAT[17] = {
        1.00, 1.00, 1.00, 1.00, 1.00, 1.00, 1.00, 1.00, 1.00,
        1.00, 1.00, 1.00, 1.00, 1.00, 1.00, 1.00, 1.00,
    };
    size_t uop = 0u;
    size_t l1i = 0u;
    double l1i_ns = 0.0;

    check_true(mem_l1i_detect(BYTES, X86_UOP_L1I, 17u, &uop, &l1i, &l1i_ns) && uop == 8192u &&
                   l1i == 32768u && l1i_ns > 1.5,
               "mem_l1i detects 8 KiB uop-cache and 32 KiB L1i");
    check_true(mem_l1i_detect(BYTES, SINGLE_L1I, 17u, &uop, &l1i, &l1i_ns) && uop == 0u &&
                   l1i == 32768u && l1i_ns > 1.0,
               "mem_l1i detects single-step 32 KiB L1i");
    check_true(mem_l1i_detect(BYTES, CORTEX_A7, 17u, &uop, &l1i, &l1i_ns) && uop == 0u &&
                   l1i == 16384u && l1i_ns > 3.5,
               "mem_l1i separates 16 KiB L1i from 128 KiB L2");
    check_true(mem_l1i_detect(BYTES, APPLE_M1, 17u, &uop, &l1i, &l1i_ns) && uop == 0u &&
                   l1i == 196608u && l1i_ns > 0.8,
               "mem_l1i detects 192 KiB L1i");
    check_true(mem_l1i_detect(BYTES, I5_14600KF, 17u, &uop, &l1i, &l1i_ns) && uop == 8192u &&
                   (l1i == 24576u || l1i == 32768u),
               "mem_l1i detects i5-14600KF uop-cache and L1i");
    check_true(mem_l1i_detect(BYTES, INTEL_REAL, 17u, &uop, &l1i, &l1i_ns) && uop == 4096u &&
                   l1i == 32768u,
               "mem_l1i detects 4 KiB uop-cache exit and 32 KiB L1i on Intel real curve");
    check_true(!mem_l1i_detect(BYTES, INTEL_UOP_ONLY_12K, 17u, &uop, &l1i, &l1i_ns) &&
                   uop == 12288u && l1i == 0u,
               "mem_l1i does not publish a lone 12 KiB uop-cache step as L1i");
    check_true(!mem_l1i_detect(BYTES, INTEL_UOP_12K_PLUS_L2, 17u, &uop, &l1i, &l1i_ns) &&
                   uop == 12288u && l1i == 0u,
               "mem_l1i does not publish 12 KiB uop-cache when paired with >64 KiB L2");
    check_true(!mem_l1i_detect(BYTES, MACOS_FLAT_L1I, 17u, &uop, &l1i, &l1i_ns) && uop == 0u &&
                   l1i == 0u,
               "mem_l1i reports no threshold on gentle macOS-style flat drift");
    check_true(mem_l1i_detect(BYTES, LUCKFOX_AUTO, 17u, &uop, &l1i, &l1i_ns) && uop == 0u &&
                   l1i == 24576u,
               "mem_l1i keeps Cortex-A7 L1i at 24 KiB despite the 64 KiB L2 step");
    check_true(!mem_l1i_detect(BYTES, RYZEN_NOISY, 17u, &uop, &l1i, &l1i_ns) && uop == 0u &&
                   l1i == 0u,
               "mem_l1i reports no threshold on a noisy flat curve");
    check_true(!mem_l1i_detect(BYTES, RYZEN_FLAT, 17u, &uop, &l1i, &l1i_ns) && uop == 0u &&
                   l1i == 0u,
               "mem_l1i reports no threshold on the Ryzen real curve");
    check_true(!mem_l1i_detect(BYTES, FLAT, 17u, &uop, &l1i, &l1i_ns) && uop == 0u && l1i == 0u,
               "mem_l1i reports no threshold on flat curve");
    check_true(!mem_l1i_detect(NULL, FLAT, 17u, &uop, &l1i, &l1i_ns), "mem_l1i rejects NULL bytes");
    check_true(!mem_l1i_detect(BYTES, NULL, 17u, &uop, &l1i, &l1i_ns),
               "mem_l1i rejects NULL latencies");
    check_true(!mem_l1i_detect(BYTES, FLAT, 3u, &uop, &l1i, &l1i_ns), "mem_l1i rejects count < 4");
}

static void test_sys_freq(void)
{
    lb_cfg_t cfg = {0};

    cfg.fast = true;
    cfg.batch_ms = 1u;
    check_true(sys_freq_measure_ghz(&cfg) > 0.0, "sys_freq_measure_ghz returns positive GHz");
}

static void test_core_rob_estimator(void)
{
    static const size_t OPS[16] = {
        12u, 44u, 76u, 108u, 140u, 172u, 204u, 236u, 268u, 332u, 396u, 460u, 524u, 588u, 652u, 780u,
    };
    static const double SKYLAKE[16] = {
        65.0,  65.0,  65.0,  66.0,  67.0,  68.0,  72.0,  118.0,
        124.0, 128.0, 130.0, 132.0, 134.0, 135.0, 136.0, 138.0,
    };
    static const double RAPTOR[16] = {
        64.0, 64.0, 64.0, 65.0, 66.0,  67.0,  69.0,  71.0,
        74.0, 78.0, 82.0, 86.0, 126.0, 130.0, 133.0, 138.0,
    };
    static const double ZEN4[16] = {
        125.82, 177.93, 180.81, 180.70, 171.32, 174.57, 182.93, 179.89,
        188.23, 329.24, 342.63, 342.31, 347.04, 342.16, 350.93, 363.12,
    };
    static const double IN_ORDER[16] = {
        430.0, 456.0, 481.0, 507.0, 532.0, 558.0, 584.0, 609.0,
        635.0, 686.0, 737.0, 788.0, 840.0, 891.0, 942.0, 1044.0,
    };
    static const double FLAT[16] = {
        65.0, 65.1, 65.0, 64.9, 65.2, 65.0, 65.1, 65.0,
        65.2, 65.1, 65.0, 65.2, 65.1, 65.0, 65.1, 65.2,
    };
    static const double LINEAR_CACHE[16] = {
        9.84,  9.16,  10.85, 13.83, 17.08, 20.38, 23.57, 26.58,
        29.89, 36.23, 42.67, 48.33, 55.05, 61.15, 66.98, 79.60,
    };
    static const double IN_ORDER_STEP[16] = {
        264.50, 370.59, 486.82, 500.71, 510.70,  547.05,  580.30,  625.43,
        665.42, 753.10, 825.48, 882.23, 1560.21, 1600.60, 1655.06, 1817.03,
    };
    static const double X4_OSCILLATION[16] = {
        68.68,  66.35, 66.39, 98.00,  102.00, 70.96,  120.31, 79.91,
        126.06, 81.14, 85.09, 142.14, 118.55, 130.34, 143.60, 204.77,
    };
    /*
     * Noisy VM slope: 1.35x-1.40x steps around the 76..172 filler window that
     * the old thresholds mistook for a ROB cliff. A real ROB exit jumps by at
     * least 1.45x from the previous point, so this must stay undetected.
     */
    static const double NOISY_SLOPE[16] = {
        65.0,  65.4,  64.8,  89.2,  123.5, 170.1, 236.4, 239.0,
        241.2, 238.5, 242.0, 240.1, 243.3, 239.7, 242.8, 244.0,
    };
    static const double CACHE_CLIFF[16] = {
        10.0, 10.1, 10.0, 10.2, 10.1, 10.0, 22.0, 22.5,
        22.3, 22.6, 22.4, 22.8, 22.5, 22.7, 22.9, 23.0,
    };
    size_t rob = 0u;

    check_true(core_rob_detect(OPS, SKYLAKE, 16u, &rob) && rob == 236u,
               "core_rob detects Skylake-scale ROB transition");
    check_true(core_rob_detect(OPS, RAPTOR, 16u, &rob) && rob == 524u,
               "core_rob detects Raptor-scale ROB transition");
    check_true(core_rob_detect(OPS, ZEN4, 16u, &rob) && rob == 332u,
               "core_rob detects Zen 4 320-filler ROB transition");
    check_true(!core_rob_detect(OPS, IN_ORDER, 16u, &rob),
               "core_rob rejects linear in-order filler ramp");
    check_true(!core_rob_detect(OPS, LINEAR_CACHE, 16u, &rob),
               "core_rob rejects linear cache-resident filler ramp");
    check_true(!core_rob_detect(OPS, IN_ORDER_STEP, 16u, &rob),
               "core_rob rejects noisy in-order curve");
    check_true(core_rob_detect(OPS, X4_OSCILLATION, 16u, &rob) && rob == 460u,
               "core_rob ignores transient prefetcher spikes before real ROB cliff");
    check_true(!core_rob_detect(OPS, NOISY_SLOPE, 16u, &rob),
               "core_rob rejects a noisy 1.35x-1.40x VM slope");
    check_true(!core_rob_detect(OPS, CACHE_CLIFF, 16u, &rob),
               "core_rob rejects a cache-resident (< 20 ns) latency cliff");
    check_true(!core_rob_detect(OPS, FLAT, 16u, &rob), "core_rob rejects flat curve");
    check_true(!core_rob_detect(NULL, FLAT, 16u, &rob), "core_rob rejects NULL ops");
    check_true(!core_rob_detect(OPS, NULL, 16u, &rob), "core_rob rejects NULL latencies");
    check_true(!core_rob_detect(OPS, FLAT, 3u, &rob), "core_rob rejects count < 4");
}

static void test_dram_row_delta_quality(void)
{
    lb_metric_quality_t q = {0};

    dram_row_delta_quality(-5.1, -34.9, &q);
    check_true(q.status == LB_QUALITY_NO_SIGNAL && strcmp(q.reason, "non_positive_delta") == 0,
               "dram_row_delta_quality rejects negative row delta");

    (void)memset(&q, 0, sizeof(q));
    dram_row_delta_quality(0.0, 0.0, &q);
    check_true(q.status == LB_QUALITY_NO_SIGNAL && strcmp(q.reason, "non_positive_delta") == 0,
               "dram_row_delta_quality rejects zero row delta");

    (void)memset(&q, 0, sizeof(q));
    dram_row_delta_quality(1.0, 4.9, &q);
    check_true(q.status == LB_QUALITY_NOISY && strcmp(q.reason, "small_delta") == 0,
               "dram_row_delta_quality marks a small positive delta as noisy");

    (void)memset(&q, 0, sizeof(q));
    dram_row_delta_quality(1.0, 5.0, &q);
    check_true(q.status == LB_QUALITY_OK && strcmp(q.reason, "measured") == 0,
               "dram_row_delta_quality accepts a 5 percent row delta");

    (void)memset(&q, 0, sizeof(q));
    dram_row_delta_quality(10.0, 25.0, &q);
    check_true(q.status == LB_QUALITY_OK && strcmp(q.reason, "measured") == 0,
               "dram_row_delta_quality accepts a clear positive row delta");

    dram_row_delta_quality(-1.0, -10.0, NULL);
    check_true(true, "dram_row_delta_quality tolerates NULL output");
}

static void test_os_sched_threshold(void)
{
    check_true(os_sched_threshold_ns(0u, 0u) == UINT64_C(2000),
               "os_sched applies 2 us minimum floor");
    check_true(os_sched_threshold_ns(42u, 20u) == UINT64_C(2000),
               "os_sched keeps 2 us floor on fast timers");
    check_true(os_sched_threshold_ns(333u, 40u) == UINT64_C(3330),
               "os_sched scales threshold with 333 ns coarse timer step");
    check_true(os_sched_threshold_ns(100u, 500u) == UINT64_C(5000),
               "os_sched scales threshold with slow timer call overhead");
    check_true(os_sched_threshold_ns(UINT64_MAX, 0u) == UINT64_MAX,
               "os_sched clamps overflowing timer step");
}

static void test_numa_dist_summarize(void)
{
    static const uint64_t MAT_2[4] = {50u, 120u, 118u, 52u};
    static const uint64_t MAT_4[16] = {
        50u, 120u, 140u, 145u, 118u, 54u, 142u, 138u, 144u, 136u, 56u, 122u, 148u, 139u, 124u, 58u,
    };
    static const uint64_t MAT_1[1] = {50u};
    double local_med = 0.0;
    double remote_med = 0.0;

    check_true(numa_dist_summarize(MAT_2, 2u, &local_med, &remote_med) && local_med == 50.0 &&
                   remote_med == 118.0,
               "numa_dist_summarize extracts 2-node local and remote medians");
    check_true(numa_dist_summarize(MAT_4, 4u, &local_med, &remote_med) && local_med == 54.0 &&
                   remote_med == 138.0,
               "numa_dist_summarize extracts 4-node local and remote medians");
    check_true(!numa_dist_summarize(MAT_1, 1u, &local_med, &remote_med) && local_med == 0.0 &&
                   remote_med == 0.0,
               "numa_dist_summarize rejects single-node matrix");
    check_true(!numa_dist_summarize(NULL, 2u, &local_med, &remote_med),
               "numa_dist_summarize rejects NULL matrix");
    check_true(!numa_dist_summarize(MAT_2, 32u, &local_med, &remote_med),
               "numa_dist_summarize rejects oversized node count");
}

int main(void)
{
    test_mem_line_estimator();
    test_mem_assoc_estimator();
    test_topo_fs_estimator();
    test_sys_freq();
    test_mem_l1i_estimator();
    test_core_rob_estimator();
    test_dram_row_delta_quality();
    test_os_sched_threshold();
    test_numa_dist_summarize();

    printf("test_bench: %d checks, %d failures\n", g_checks, g_failures);
    return (g_failures == 0) ? 0 : 1;
}
