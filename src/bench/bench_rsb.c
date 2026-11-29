/* SPDX-License-Identifier: GPL-3.0 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "bench.h"
#include "stats.h"

/*
 * Fit Total(D) = intercept + slope * (D + 1) over [begin, end] with weights
 * 1 / (D + 1)^2, which is equivalent to ordinary least squares of
 * ns_per_call(D) against 1 / (D + 1). This keeps shallow depths (D = 2..8) and
 * deep tails (D = 64..96) on the same ns/call error scale while preserving the
 * exact affine Total(D) model.
 */
static void br_rsb_fit_segment(const uint64_t *depths, const double *ns_per_call, size_t begin,
                               size_t end, double *slope_out, double *intercept_out,
                               double *sse_out)
{
    const size_t n = (end - begin) + 1u;
    double u_sum = 0.0;
    double r_sum = 0.0;
    double u_mean = 0.0;
    double r_mean = 0.0;
    double cuu = 0.0;
    double cur = 0.0;
    double intercept = 0.0;
    double slope = 0.0;
    double sse = 0.0;
    size_t i = 0u;
    for (i = begin; i <= end; i++) {
        u_sum += 1.0 / (double)(depths[i] + UINT64_C(1));
        r_sum += ns_per_call[i];
    }
    u_mean = u_sum / (double)n;
    r_mean = r_sum / (double)n;
    for (i = begin; i <= end; i++) {
        const double du = (1.0 / (double)(depths[i] + UINT64_C(1))) - u_mean;
        const double dr = ns_per_call[i] - r_mean;
        cuu += du * du;
        cur += du * dr;
    }
    if (cuu > 1e-18) {
        intercept = cur / cuu;
    }
    slope = r_mean - (intercept * u_mean);
    for (i = begin; i <= end; i++) {
        const double u = 1.0 / (double)(depths[i] + UINT64_C(1));
        const double err = ns_per_call[i] - (slope + (intercept * u));
        sse += err * err;
    }
    *slope_out = slope;
    *intercept_out = intercept;
    *sse_out = sse;
}
static size_t br_rsb_min_index(const double *ns_per_call, size_t begin, size_t end)
{
    size_t best = begin;
    size_t i = 0u;
    for (i = begin + 1u; i <= end; i++) {
        if (ns_per_call[i] < ns_per_call[best]) {
            best = i;
        }
    }
    return best;
}
bool br_rsb_detect_threshold(const uint64_t *depths, const double *ns_per_call, size_t count,
                             size_t *base_index_out, size_t *threshold_index_out)
{
    size_t base_index = 0u;
    size_t threshold_index = 0u;
    size_t index = 0u;
    double single_slope = 0.0;
    double single_intercept = 0.0;
    double sse_single = 0.0;
    double best_sse = 0.0;
    size_t best_k = 0u;
    bool found = false;
    size_t k = 0u;

    if (base_index_out != NULL) {
        *base_index_out = 0u;
    }
    if (threshold_index_out != NULL) {
        *threshold_index_out = 0u;
    }
    if (depths == NULL || ns_per_call == NULL || count < 4u) {
        return false;
    }
    for (index = 0u; index < count; index++) {
        if (!(ns_per_call[index] > 0.0)) {
            return false;
        }
        if (depths[index] <= BR_RSB_SMALL_DEPTH && ns_per_call[index] < ns_per_call[base_index]) {
            base_index = index;
        }
    }

    /*
     * Null model: a single affine Total(D) = a + s * (D + 1) across every
     * depth. A genuine RSB overflow must cut the residual error sharply and
     * sustain higher per-call latency through the tail.
     */
    br_rsb_fit_segment(depths, ns_per_call, 0u, count - 1u, &single_slope, &single_intercept,
                       &sse_single);
    (void)single_slope;
    (void)single_intercept;

    for (k = 1u; (k + 2u) < count; k++) {
        double s1 = 0.0;
        double a1 = 0.0;
        double sse_left = 0.0;
        double s2 = 0.0;
        double a2 = 0.0;
        double sse_right = 0.0;
        double sse_pair = 0.0;
        double left_base = 0.0;
        double right_med = 0.0;
        double tail_avg = 0.0;
        double first_right = 0.0;

        br_rsb_fit_segment(depths, ns_per_call, 0u, k, &s1, &a1, &sse_left);
        br_rsb_fit_segment(depths, ns_per_call, k + 1u, count - 1u, &s2, &a2, &sse_right);
        (void)a1;
        (void)a2;

        left_base = stats_percentile(ns_per_call, k + 1u, 50.0);
        right_med = stats_percentile(ns_per_call + k + 1u, count - (k + 1u), 50.0);
        tail_avg = 0.5 * (ns_per_call[count - 2u] + ns_per_call[count - 1u]);
        first_right = ns_per_call[k + 1u];

        if (!(left_base > 0.0)) {
            continue;
        }
        if (right_med < (left_base * BR_RSB_RIGHT_RATIO_MIN) ||
            tail_avg < (left_base * BR_RSB_RIGHT_RATIO_MIN) ||
            first_right < (left_base * BR_RSB_FIRST_RIGHT_RATIO_MIN)) {
            continue;
        }
        if (!(s2 > s1) && right_med < (left_base * BR_RSB_STEP_RATIO_MIN)) {
            continue;
        }

        sse_pair = sse_left + sse_right;
        if (!found || sse_pair < best_sse) {
            best_sse = sse_pair;
            best_k = k;
            found = true;
        }
    }

    if (!found || !(sse_single > 0.0) || best_sse > (sse_single * BR_RSB_HINGE_SSE_RATIO_MAX)) {
        if (base_index_out != NULL) {
            *base_index_out = base_index;
        }
        return false;
    }

    base_index = br_rsb_min_index(ns_per_call, 0u, best_k);
    threshold_index = best_k + 1u;
    if (base_index_out != NULL) {
        *base_index_out = base_index;
    }
    if (threshold_index_out != NULL) {
        *threshold_index_out = threshold_index;
    }
    return true;
}
