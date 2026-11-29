/* SPDX-License-Identifier: GPL-3.0 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#include "bench.h"
#include "../test_common.h"

static int g_checks = 0;
static int g_failures = 0;

static void check_true(bool condition, const char *name)
{
    test_check_to(stderr, &g_checks, &g_failures, condition, name);
}

static void test_br_rsb_estimator(void)
{
    static const uint64_t DEPTHS[12] = {4u, 8u, 12u, 16u, 20u, 24u, 32u, 48u, 56u, 64u, 80u, 96u};
    static const double INTEL_20[12] = {0.8415, 0.7387, 0.7474, 0.7322, 0.7686, 1.3703,
                                        2.3629, 3.7338, 3.9804, 4.1675, 4.4650, 4.6427};
    static const double SM8650Q_32[12] = {0.7911, 0.7435, 0.7082, 0.7419, 0.7083, 0.7132,
                                          0.7055, 0.9960, 0.9898, 0.9851, 1.0110, 1.0214};
    static const double M1_48[12] = {0.9226, 0.9051, 1.0049, 1.0440, 0.9995, 0.9979,
                                     1.6093, 0.9485, 5.9192, 5.2468, 4.2164, 4.3295};
    static const double RISCV_16[12] = {5.8774, 5.2810, 5.5858, 6.4191, 7.1116, 7.4288,
                                        8.4083, 9.7899, 8.9203, 9.2226, 9.1101, 9.5869};
    static const double FLAT[12] = {1.0, 1.0, 1.0, 1.0, 1.0, 1.0, 1.0, 1.0, 1.0, 1.0, 1.0, 1.0};
    size_t base_index = 0u;
    size_t threshold_index = 0u;
    bool found = false;

    found = br_rsb_detect_threshold(DEPTHS, INTEL_20, 12u, &base_index, &threshold_index);
    check_true(found && threshold_index > 0u && DEPTHS[threshold_index - 1u] == 20u,
               "br_rsb detects 20-frame RSB on Intel curve");

    found = br_rsb_detect_threshold(DEPTHS, SM8650Q_32, 12u, &base_index, &threshold_index);
    check_true(found && threshold_index > 0u && DEPTHS[threshold_index - 1u] == 32u,
               "br_rsb detects 32-frame RSB on SM8650Q curve");

    found = br_rsb_detect_threshold(DEPTHS, M1_48, 12u, &base_index, &threshold_index);
    check_true(found && threshold_index > 0u && DEPTHS[threshold_index - 1u] == 48u,
               "br_rsb detects 48-frame RSB on M1 curve despite spike at 32");

    found = br_rsb_detect_threshold(DEPTHS, RISCV_16, 12u, &base_index, &threshold_index);
    check_true(found && threshold_index > 0u && DEPTHS[threshold_index - 1u] == 16u,
               "br_rsb detects 16-frame RSB on RISC-V C910 curve");

    found = br_rsb_detect_threshold(DEPTHS, FLAT, 12u, &base_index, &threshold_index);
    check_true(!found, "br_rsb reports no threshold on flat curve");

    check_true(!br_rsb_detect_threshold(NULL, FLAT, 12u, &base_index, &threshold_index),
               "br_rsb rejects NULL depths");
    check_true(!br_rsb_detect_threshold(DEPTHS, NULL, 12u, &base_index, &threshold_index),
               "br_rsb rejects NULL latencies");
    check_true(!br_rsb_detect_threshold(DEPTHS, FLAT, 1u, &base_index, &threshold_index),
               "br_rsb rejects count < 2");
}

int main(void)
{
    test_br_rsb_estimator();

    printf("test_rsb: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
