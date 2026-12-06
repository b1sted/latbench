/* SPDX-License-Identifier: GPL-3.0 */
#ifndef LB_BENCH_COMMON_H
#define LB_BENCH_COMMON_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "pal/compiler.h"
#include "types.h"

/* Duration of each DVFS frequency-drift canary measurement. */
#define LB_BENCH_CANARY_MS 20u

/* Arena policy when the platform cannot report the amount of physical RAM. */
#define LB_BENCH_FALLBACK_BUDGET_BYTES (UINT64_C(4) * UINT64_C(1024) * UINT64_C(1024))

/* Default working-set multiplier over the advisory LLC hint for DRAM probes. */
#define LB_BENCH_DEFAULT_DRAM_SCALE 4u

/* Minimal pointer-chase node shared by strided and page-offset probes. */
typedef struct lb_chase_node_t {
    struct lb_chase_node_t *next;
} lb_chase_node_t;

/*
 * Apply --cpu and --qos once per run. Probes call this before measuring; when
 * the configuration already has runtime_applied set (for example because
 * "auto" applied it for the whole run), the helper is a no-op.
 */
void lb_bench_apply_runtime(const lb_cfg_t *cfg);

/*
 * Clip the requested arena to limit_bytes and to the platform's safe memory
 * budget. reserve_indices keeps one ninth of the budget free for Sattolo or
 * permutation index arrays.
 */
size_t lb_bench_arena_cap(const lb_cfg_t *cfg, uint64_t limit_bytes, bool reserve_indices);

/*
 * Adaptive working-set planner. When --max-mem is unset (0), scales
 * default_cap_bytes up to llc_mult * LLC hint (still bounded by 25% of RAM).
 * When --max-mem is set explicitly, honors the user's cap without inflating it
 * and still clips to 25% of RAM.
 */
size_t lb_bench_working_set_bytes(const lb_cfg_t *cfg, uint64_t default_cap_bytes,
                                  uint32_t llc_mult, bool reserve_indices);

/* Translate the --thp / --no-thp policy into pal_mem_alloc() flags. */
uint32_t lb_bench_arena_flags(const lb_cfg_t *cfg);

/* Sleep for --cool-ms when a cool-down was requested. */
void lb_bench_cool(const lb_cfg_t *cfg);

/*
 * Finish a DVFS canary run and report the drift. warn_drift is false for probes
 * that deliberately block and reschedule, where big.LITTLE migration moves the
 * canary far more than a DVFS change; those still print the measured value but
 * skip the [WARN] line.
 */
void lb_bench_canary_finish(const lb_cfg_t *cfg, uint64_t baseline, bool warn_drift);

/*
 * Finish the canary, fold the drift into the passport measurement statistics,
 * and return the measured drift percentage. warn_drift has the same meaning as
 * in lb_bench_canary_finish().
 */
double lb_bench_canary_finish_drift(const lb_cfg_t *cfg, uint64_t baseline, bool warn_drift);

/*
 * Validate that arena_bytes clears mult * L3/L2 hints (or an 8 MiB floor when
 * no hint is available). On failure q_out receives the invalid status and a
 * non-empty reason; on success q_out is left untouched. Returns true when the
 * arena clears the hints.
 */
bool lb_bench_check_above_llc(const lb_cfg_t *cfg, size_t arena_bytes, uint32_t mult,
                              lb_metric_quality_t *q_out);

/* Convert a [begin, end] clock interval into ns/op, clamping zero-tick spans. */
static inline double lb_bench_ns_per_op(uint64_t begin, uint64_t end, uint64_t ops)
{
    if (ops == 0u) {
        return 0.0;
    }
    if (end <= begin) {
        end = begin + 1u;
    }
    return (double)(end - begin) / (double)ops;
}

/* Return cfg->batch_ms capped at fast_cap_ms when cfg->fast is set. */
uint32_t lb_bench_batch_ms(const lb_cfg_t *cfg, uint32_t fast_cap_ms);

/* Read pal_page_size(), logging an error and returning false when unavailable. */
bool lb_bench_require_page_size(size_t *out);

/* Build a single-cycle Sattolo chain over nodes spaced stride_bytes apart. */
lb_status_t lb_bench_link_strided(void *base, size_t count, size_t stride_bytes, size_t *order,
                                  uint64_t seed);

/* Fixed-count and deadline-bounded pointer-chase loops over lb_chase_node_t. */
PAL_NOINLINE uint64_t lb_bench_chase_hops(const lb_chase_node_t *start, uint64_t accesses);
PAL_NOINLINE void lb_bench_chase_until(const lb_chase_node_t *start, uint64_t deadline,
                                       uint64_t *hops_out);

/* Timed wrappers around the pointer-chase helpers returning ns/access. */
double lb_bench_chase_sample(const lb_chase_node_t *start, uint64_t accesses);
double lb_bench_chase_timed_batch(const lb_chase_node_t *start, uint32_t batch_ms);

#endif /* LB_BENCH_COMMON_H */
