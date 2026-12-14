/* SPDX-License-Identifier: GPL-3.0 */

#include "bench.h"

#include <inttypes.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#include "bench_common.h"
#include "defs.h"
#include "pal/compiler.h"
#include "pal/pal.h"
#include "passport.h"
#include "stats.h"
#include "tty.h"
#include "types.h"
#include "util.h"

/* Cache lines are the natural granularity of the pointer-chase working set. */
#define MEM_NODE_BYTES 64u
#define MEM_NODE_PAD (MEM_NODE_BYTES - sizeof(void *) - sizeof(uint64_t))

/* Pointer hops between clock reads in the timed chase loops. */
#define MEM_CHASE_CHUNK 64u
#define MEM_CHASE_UNROLL 8u

/* Smallest arena worth measuring in any subtest. */
#define MEM_MIN_ARENA_BYTES 4096u

/* mem size: hardware-aligned sweep from one page to the safe RAM ceiling. */
#define MEM_SIZE_MIN_BYTES (2u * (size_t)MEM_NODE_BYTES)
#define MEM_SIZE_MAX_POINTS 96u
#define MEM_SIZE_SAMPLES 5u
#define MEM_SIZE_L3_FLOOR_BYTES (UINT64_C(8) * UINT64_C(1024) * UINT64_C(1024))
#define MEM_SIZE_HINT_MATCH_RATIO 2.0

static const unsigned int MEM_SIZE_HINT_SCALES[5][2] = {
    {1u, 2u}, {3u, 4u}, {1u, 1u}, {3u, 2u}, {2u, 1u},
};

/*
 * Hardware-aligned working-set grid in KiB. The small steps resolve the L1d,
 * L1i, and L2 boundaries of embedded cores, while the MiB steps cover desktop
 * and mobile last-level caches. A --max-mem above 256 MiB continues in 1.5x
 * steps past the table.
 */
static const size_t MEM_SIZE_GRID_KIB[] = {
    1u,     2u,     4u,     8u,     12u,    16u,    20u,     24u,     28u,     32u,    36u,
    40u,    48u,    56u,    64u,    72u,    80u,    96u,     112u,    128u,    160u,   192u,
    224u,   256u,   320u,   384u,   448u,   512u,   640u,    768u,    896u,    1024u,  1280u,
    1536u,  2048u,  2560u,  3072u,  4096u,  5120u,  6144u,   8192u,   10240u,  12288u, 16384u,
    20480u, 24576u, 32768u, 49152u, 65536u, 98304u, 131072u, 196608u, 262144u,
};

/* Automatic mem size sweeps stop here so the last point stays in RAM. */
#define MEM_SIZE_AUTO_MAX_BYTES (UINT64_C(256) * UINT64_C(1024) * UINT64_C(1024))

/*
 * Compact auto mode: a fine 1.25x sweep with a short batch keeps the whole
 * passport run short while still resolving the 32 KiB L1d boundary.
 */
#define MEM_FAST_MAX_BYTES (UINT64_C(256) * UINT64_C(1024) * UINT64_C(1024))
#define MEM_FAST_BATCH_MS 10u
#define MEM_ASSOC_FAST_MAX_BYTES (UINT64_C(8) * UINT64_C(1024) * UINT64_C(1024))
#define MEM_ASSOC_FAST_ACCESSES 32768u
#define MEM_PREFETCH_FAST_MAX_BYTES (UINT64_C(8) * UINT64_C(1024) * UINT64_C(1024))
#define MEM_PREFETCH_FAST_ACCESSES 262144u
#define MEM_PREFETCH_FAST_REPEATS 2u

/*
 * mem line: two dependent loads per hop over 512-byte blocks. The block start
 * holds the stride and the word at block + stride holds the next block, so a
 * stride below one cache line keeps both loads on the same line while larger
 * strides force a second line into the dependency chain.
 *
 * A 64 MiB arena holds 131072 blocks, so even the single line touched per block
 * at the smallest stride already covers 8 MiB and lands in RAM. That keeps the
 * whole sweep memory-resident and avoids an L3 capacity transition obscuring
 * the line-boundary jump. Each block base is rotated inside its 512-byte slot
 * by 0 or 128 bytes, which preserves 128-byte alignment for the 64 B vs 128 B
 * stride comparison.
 */
#define MEM_LINE_BLOCK_BYTES 512u
#define MEM_LINE_SKEW_BYTES 128u
#define MEM_LINE_SKEW_SLOTS 2u
#define MEM_LINE_SKEW_MAX ((size_t)MEM_LINE_SKEW_BYTES * (MEM_LINE_SKEW_SLOTS - 1u))
#define MEM_LINE_MAX_BYTES (UINT64_C(64) * UINT64_C(1024) * UINT64_C(1024))
#define MEM_LINE_ACCESSES 524288u
#define MEM_LINE_REPEATS 5u

/* Cache-line jump detection thresholds, tuned for x86 adjacent-line prefetch. */
#define MEM_LINE_DETECT_MIN_STRIDE 32u
#define MEM_LINE_JUMP_RATIO 1.20
#define MEM_LINE_JUMP_MIN_NS 1.0
#define MEM_LINE_SUSTAIN_RATIO 1.15

/* mem assoc: N lines spaced stride bytes apart, repeated over one cycle. */
#define MEM_ASSOC_MAX_NODES 32u
#define MEM_ASSOC_MAX_BYTES (UINT64_C(128) * UINT64_C(1024) * UINT64_C(1024))
#define MEM_ASSOC_ACCESSES 65536u
#define MEM_ASSOC_REPEATS 3u
#define MEM_ASSOC_RATIO_MIN 1.65
#define MEM_ASSOC_SUSTAIN_RATIO 1.50
#define MEM_ASSOC_JUMP_MIN_NS 0.25

/*
 * Below this stride the L1d set index is dominated by the offset inside a
 * single line, so the knee is not a clean associativity signal. The passport
 * consensus therefore uses only the larger strides, where the knee settles.
 */
#define MEM_ASSOC_CONSENSUS_MIN_STRIDE 8192u

/*
 * A knee below this jump factor is usually an L1-to-L2 transition on a stride
 * that aliases out of the L1d, not the associativity limit. Such knees would
 * otherwise drag the consensus towards a small way count on Intel cores whose
 * large strides skip a level.
 */
#define MEM_ASSOC_CONSENSUS_RATIO_MIN 2.50

/* mem prefetch: sequential, strided, and Sattolo-random line walks. */
#define MEM_PREFETCH_MAX_BYTES (UINT64_C(32) * UINT64_C(1024) * UINT64_C(1024))
#define MEM_PREFETCH_ACCESSES 1048576u
#define MEM_PREFETCH_REPEATS 3u
#define MEM_PREFETCH_CASES 5u

/*
 * mem l1i: six independent add chains per 256-byte chunk plus a permuted order
 * of direct calls, which keeps the linear instruction prefetcher from hiding
 * the L1i-to-L2 transition.
 */
#define MEM_L1I_POINTS 18u
#define MEM_L1I_SAMPLES 5u
#define MEM_L1I_OPS_PER_LINE 15u
#define MEM_L1I_TARGET_CHUNK_OPS UINT64_C(524288)
#define MEM_L1I_UOP_MAX_BYTES ((size_t)24u * 1024u)
#define MEM_L1I_UOP_MAX_RATIO 2.0
#define MEM_L1I_MAX_BYTES ((size_t)64u * 1024u)
#define MEM_L1I_MAX_LEVELS 3u
#define MEM_L1I_HINT_MIN_RATIO 0.50
#define MEM_L1I_HINT_MAX_RATIO 1.50

/* Low-noise fallback thresholds used when stats_detect_steps() sees nothing. */
#define MEM_L1I_LOW_NOISE_WINDOW 3u
#define MEM_L1I_LOW_NOISE_SPREAD_MAX 1.10
#define MEM_L1I_LOW_NOISE_RATIO_MIN 1.15
#define MEM_L1I_LOW_NOISE_JUMP_NS 0.05
#define MEM_L1I_LOW_NOISE_SUSTAIN_RATIO 1.12
#define MEM_L1I_LOW_NOISE_MERGE_POINTS 2u

/*
 * A single transition point between two plateaus (for example the uop-cache
 * overflow on Intel) must not break both three-point windows. When the
 * candidate is already above the lower plateau and the next point climbs again,
 * skip that one point and measure the upper window one slot later.
 */
#define MEM_L1I_LOW_NOISE_SKIP_RATIO 1.06

/*
 * The 64-bit payload comes first so the pointer that follows it never needs
 * implicit alignment padding. On 32-bit ARM, placing the pointer first would
 * insert four bytes before the uint64_t and grow the node to 72 bytes, while
 * the arena and index arrays are sized in 64-byte units.
 */
typedef struct mem_node_t {
    uint64_t payload;
    struct mem_node_t *next;
    /* Structural padding: fixes the node stride at one cache line. */
    uint8_t pad[MEM_NODE_PAD]; /* cppcheck-suppress unusedStructMember */
} mem_node_t;

typedef struct mem_pattern_t {
    const char *name;
    size_t step;
    bool backward;
    bool random;
} mem_pattern_t;

static const char *const MEM_SIZE_LEVELS[] = {"L1", "L2", "L3"};

static const size_t MEM_ASSOC_STRIDES[] = {
    2048u,   4096u,   8192u,   16384u,   32768u,   65536u,
    131072u, 262144u, 524288u, 1048576u, 2097152u, 4194304u,
};

static const size_t MEM_ASSOC_COLUMNS[] = {1u, 2u, 4u, 8u, 16u, 32u};

static const size_t MEM_LINE_STEPS[] = {8u, 16u, 32u, 64u, 128u, 256u};

/*
 * Volatile result sink. Every timed loop publishes its checksum here so the
 * optimizer cannot discard the dependent loads or the dirty stores.
 */
static volatile uint64_t g_mem_sink = 0u;

static void mem_publish_cache_steps(const stats_steps_t *steps)
{
    lb_passport_t *passport = lb_passport_mutable();

    if (steps == NULL) {
        return;
    }
    if (steps->count > 0u) {
        passport->l1d_bytes = (uint64_t)steps->items[0].x;
        passport->l1d_ns = steps->items[0].lower_ns;
    }
    if (steps->count > 1u) {
        passport->l2_bytes = (uint64_t)steps->items[1].x;
        passport->l2_ns = steps->items[1].lower_ns;
    }
    if (steps->count > 2u) {
        passport->l3_bytes = (uint64_t)steps->items[2].x;
        passport->l3_ns = steps->items[2].lower_ns;
    }
    /*
     * Fallback only: dram lat overwrites ram_ns with an exact DRAM figure when
     * it runs later in the auto profile.
     */
    if (passport->ram_ns == 0.0 && steps->count > 0u) {
        passport->ram_ns = steps->items[steps->count - 1u].upper_ns;
    }
}

/*
 * Publish the validity flag for one mem-size level. The L3 flag additionally
 * checks the sysfs hint and the 8 MiB absolute floor; L1d/L2 only care about a
 * detected step, plateau quality, a boundary clipped by the arena, DVFS drift,
 * and a >2x mismatch against the advisory hint. On a virtualized host the
 * physical hint can describe the host rather than the guest slice, so a hint
 * mismatch is advisory (OK + reason) instead of suspect.
 */
static void mem_publish_step_quality(lb_metric_quality_t *q, uint64_t metric_bytes,
                                     const stats_steps_t *steps, size_t index, size_t arena_bytes,
                                     double drift, uint64_t l2_hint, uint64_t l3_hint, bool is_l3,
                                     bool virtualized, bool l3_below_floor,
                                     bool read_write_diverged, bool repeat_stable)
{
    char arena_buf[32] = {0};
    char hint_buf[32] = {0};
    char reason[LB_LINE_MAX] = {0};
    const stats_step_t *step =
        (steps != NULL && steps->count > index) ? &steps->items[index] : NULL;
    bool advisory = false;

    (void)tty_format_bytes((uint64_t)arena_bytes, arena_buf, sizeof(arena_buf));

    if (is_l3 && l3_hint > 0u && !virtualized && (uint64_t)arena_bytes <= l3_hint) {
        (void)tty_format_bytes(l3_hint, hint_buf, sizeof(hint_buf));
        (void)snprintf(reason, sizeof(reason), "arena %s <= L3 %s", arena_buf, hint_buf);
        lb_passport_set_quality(q, LB_QUALITY_BELOW_L3, reason);
        return;
    }
    if (is_l3 && virtualized && (uint64_t)arena_bytes < MEM_SIZE_L3_FLOOR_BYTES) {
        (void)snprintf(reason, sizeof(reason), "arena %s < 8 MiB floor", arena_buf);
        lb_passport_set_quality(q, LB_QUALITY_BELOW_L3, reason);
        return;
    }
    if (step != NULL && step->x_upper >= arena_bytes) {
        lb_passport_set_quality(q, LB_QUALITY_ARENA_TOO_SMALL, "step_at_arena_boundary");
        return;
    }
    if (is_l3 && step != NULL && step->upper_count < 3u) {
        lb_passport_set_quality(q, LB_QUALITY_ARENA_TOO_SMALL, "no_upper_plateau");
        return;
    }
    if (metric_bytes == 0u) {
        if (is_l3 && l3_below_floor) {
            lb_passport_set_quality(q, LB_QUALITY_BELOW_L3, "below_l3_floor");
            return;
        }
        if (is_l3 && l3_hint == 0u && l2_hint == 0u &&
            (uint64_t)arena_bytes < MEM_SIZE_L3_FLOOR_BYTES) {
            (void)snprintf(reason, sizeof(reason), "arena %s < 8 MiB floor", arena_buf);
            lb_passport_set_quality(q, LB_QUALITY_ARENA_TOO_SMALL, reason);
        } else {
            lb_passport_set_quality(q, LB_QUALITY_NOT_DETECTED, "not_detected");
        }
        return;
    }
    if (read_write_diverged) {
        lb_passport_set_quality(q, LB_QUALITY_NOISY, "read_write_step_mismatch");
        return;
    }
    if (!repeat_stable) {
        lb_passport_set_quality(q, LB_QUALITY_NOISY, "unstable_across_repeats");
        return;
    }
    if (is_l3 && step != NULL && step->upper_spread > 1.50 && step->ratio < 1.80) {
        lb_passport_set_quality(q, LB_QUALITY_NOISY, "unstable_upper_plateau");
        return;
    }
    if (index == 1u && l2_hint > 0u &&
        ((metric_bytes * UINT64_C(2) < l2_hint) || (metric_bytes > l2_hint * UINT64_C(2)))) {
        (void)tty_format_bytes(l2_hint, hint_buf, sizeof(hint_buf));
        if (virtualized) {
            (void)snprintf(reason, sizeof(reason), "virtualized_l2_hint_%s", hint_buf);
            advisory = true;
        } else {
            (void)snprintf(reason, sizeof(reason), "differs_gt_2x_L2_hint_%s", hint_buf);
            lb_passport_set_quality(q, LB_QUALITY_SUSPECT, reason);
            return;
        }
    }
    if (is_l3 && l3_hint > 0u &&
        ((metric_bytes * UINT64_C(2) < l3_hint) || (metric_bytes > l3_hint * UINT64_C(2)))) {
        (void)tty_format_bytes(l3_hint, hint_buf, sizeof(hint_buf));
        if (virtualized) {
            (void)snprintf(reason, sizeof(reason), "virtualized_l3_hint_%s", hint_buf);
            advisory = true;
        } else {
            (void)snprintf(reason, sizeof(reason), "differs_gt_2x_L3_hint_%s", hint_buf);
            lb_passport_set_quality(q, LB_QUALITY_SUSPECT, reason);
            return;
        }
    }
    if (drift < -10.0) {
        lb_passport_set_quality(q, LB_QUALITY_NOISY, "dvfs_drift");
    } else if (advisory) {
        lb_passport_set_quality(q, LB_QUALITY_OK, reason);
    } else {
        lb_passport_set_quality(q, LB_QUALITY_OK, "measured");
    }
}

static lb_status_t mem_build_chain(mem_node_t *nodes, size_t count, size_t *indices, uint64_t seed)
{
    size_t i = 0u;
    lb_status_t status = LB_STATUS_OK;

    if (nodes == NULL || count == 0u) {
        return LB_STATUS_INVALID_ARG;
    }

    if (count == 1u) {
        nodes[0].next = &nodes[0];
        nodes[0].payload = 0u;
        return LB_STATUS_OK;
    }
    if (indices == NULL) {
        return LB_STATUS_INVALID_ARG;
    }

    status = util_sattolo_indices(indices, count, seed);
    if (status != LB_STATUS_OK) {
        return status;
    }

    for (i = 0u; i < count; i++) {
        nodes[i].next = &nodes[indices[i]];
        nodes[i].payload = (uint64_t)i;
    }
    return LB_STATUS_OK;
}

/*
 * One pointer-chase hop in write mode. The payload update dirties the node's
 * cache line, forcing a write-back when the line is evicted.
 */
static inline mem_node_t *mem_advance_write(mem_node_t *node)
{
    mem_node_t *const next = node->next;

    next->payload += 1u;
    return next;
}

static PAL_NOINLINE void mem_chase_read_until(const mem_node_t *start, uint64_t deadline,
                                              uint64_t *hops_out)
{
    const mem_node_t *p = start;
    uint64_t total = 0u;

    for (;;) {
        size_t chunk = 0u;

        for (chunk = 0u; chunk < MEM_CHASE_CHUNK; chunk++) {
            LB_UNROLL_8(p = p->next);
        }
        total += (uint64_t)MEM_CHASE_CHUNK * (uint64_t)MEM_CHASE_UNROLL;
        if (pal_now_ns() >= deadline) {
            break;
        }
    }

    PAL_BARRIER();
    g_mem_sink = (uint64_t)(uintptr_t)p;
    *hops_out = total;
}

static PAL_NOINLINE void mem_chase_write_until(mem_node_t *start, uint64_t deadline,
                                               uint64_t *hops_out)
{
    mem_node_t *p = start;
    uint64_t total = 0u;

    for (;;) {
        size_t chunk = 0u;

        for (chunk = 0u; chunk < MEM_CHASE_CHUNK; chunk++) {
            LB_UNROLL_8(p = mem_advance_write(p));
        }
        total += (uint64_t)MEM_CHASE_CHUNK * (uint64_t)MEM_CHASE_UNROLL;
        if (pal_now_ns() >= deadline) {
            break;
        }
    }

    PAL_BARRIER();
    g_mem_sink = (uint64_t)(uintptr_t)p;
    *hops_out = total;
}

static PAL_NOINLINE uint64_t mem_chase_hops(const mem_node_t *start, size_t hops)
{
    const mem_node_t *p = start;
    size_t done = 0u;

    while ((done + MEM_CHASE_UNROLL) <= hops) {
        LB_UNROLL_8(p = p->next);
        done += MEM_CHASE_UNROLL;
    }
    while (done < hops) {
        p = p->next;
        done++;
    }

    PAL_BARRIER();
    g_mem_sink = (uint64_t)(uintptr_t)p;
    return g_mem_sink;
}

static double mem_size_sample(mem_node_t *start, uint32_t batch_ms, bool write)
{
    const uint64_t begin = pal_now_ns();
    const uint64_t batch_ns = (uint64_t)batch_ms * UINT64_C(1000000);
    const uint64_t deadline = begin + batch_ns;
    uint64_t hops = 0u;
    uint64_t end = 0u;

    if (write) {
        mem_chase_write_until(start, deadline, &hops);
    } else {
        mem_chase_read_until(start, deadline, &hops);
    }

    end = pal_now_ns();
    return lb_bench_ns_per_op(begin, end, hops);
}

/*
 * Return the working-set size of grid point index. Indices past the table are
 * generated as 1.5x extensions of the last table entry so an explicit
 * --max-mem above 256 MiB keeps a bounded number of large steps.
 */
static bool mem_size_grid_point(size_t index, size_t *bytes)
{
    const size_t table_count = LB_ARRAY_SIZE(MEM_SIZE_GRID_KIB);
    size_t kib = 0u;

    if (bytes == NULL) {
        return false;
    }
    if (index < table_count) {
        kib = MEM_SIZE_GRID_KIB[index];
    } else {
        size_t steps = (index - table_count) + 1u;

        kib = MEM_SIZE_GRID_KIB[table_count - 1u];
        while (steps > 0u) {
            const size_t next = kib + (kib / 2u);

            if (next <= kib) {
                return false;
            }
            kib = next;
            steps--;
        }
    }

    if (kib > SIZE_MAX / 1024u) {
        return false;
    }
    *bytes = kib * 1024u;
    return true;
}

/*
 * Build the mem-size sweep from the fixed hardware grid plus five points
 * around each advisory L2/L3 hint. The hint-derived points resolve a cache
 * boundary that falls between two grid entries (common on ARM64 and Apple
 * Silicon) without replacing the measured value with the hint.
 */
static int mem_size_compare_points(const void *left, const void *right)
{
    const size_t a = *(const size_t *)left;
    const size_t b = *(const size_t *)right;

    if (a < b) {
        return -1;
    }
    if (a > b) {
        return 1;
    }
    return 0;
}

static bool mem_size_add_point(size_t *points, size_t *count, size_t capacity, size_t bytes)
{
    if (bytes < MEM_SIZE_MIN_BYTES) {
        return true;
    }
    bytes = (bytes / MEM_NODE_BYTES) * MEM_NODE_BYTES;
    if (bytes < MEM_SIZE_MIN_BYTES) {
        return true;
    }
    if (*count >= capacity) {
        return false;
    }
    points[*count] = bytes;
    (*count)++;
    return true;
}

static bool mem_size_scale_hint(uint64_t hint, unsigned int numerator, unsigned int denominator,
                                size_t *out)
{
    uint64_t scaled = 0u;

    if (hint == 0u || denominator == 0u) {
        return false;
    }
    scaled = (hint / denominator) * numerator;
    scaled += ((hint % denominator) * numerator) / denominator;
    if (scaled > (uint64_t)SIZE_MAX) {
        return false;
    }
    *out = (size_t)scaled;
    return true;
}

static size_t mem_size_collect_points(size_t arena_bytes, uint64_t l2_hint, uint64_t l3_hint,
                                      size_t *points, size_t capacity)
{
    const uint64_t hints[2] = {l2_hint, l3_hint};
    size_t count = 0u;
    size_t grid_index = 0u;
    size_t unique = 0u;
    size_t i = 0u;

    for (grid_index = 0u; grid_index < MEM_SIZE_MAX_POINTS; grid_index++) {
        size_t grid_size = 0u;

        if (!mem_size_grid_point(grid_index, &grid_size) || grid_size > arena_bytes) {
            break;
        }
        if (!mem_size_add_point(points, &count, capacity, grid_size)) {
            break;
        }
    }
    (void)mem_size_add_point(points, &count, capacity, arena_bytes);

    for (i = 0u; i < (sizeof(hints) / sizeof(hints[0])); i++) {
        size_t scale_index = 0u;

        if (hints[i] == 0u) {
            continue;
        }
        for (scale_index = 0u;
             scale_index < (sizeof(MEM_SIZE_HINT_SCALES) / sizeof(MEM_SIZE_HINT_SCALES[0]));
             scale_index++) {
            size_t hint_point = 0u;

            if (!mem_size_scale_hint(hints[i], MEM_SIZE_HINT_SCALES[scale_index][0],
                                     MEM_SIZE_HINT_SCALES[scale_index][1], &hint_point) ||
                hint_point > arena_bytes) {
                continue;
            }
            if (!mem_size_add_point(points, &count, capacity, hint_point)) {
                break;
            }
        }
    }

    qsort(points, count, sizeof(*points), mem_size_compare_points);
    for (i = 0u; i < count; i++) {
        if (unique == 0u || points[i] != points[unique - 1u]) {
            points[unique] = points[i];
            unique++;
        }
    }
    return unique;
}

/* True when steps[index] has a counterpart within a 2x working-set window. */
static bool mem_steps_have_match(const stats_steps_t *steps, const stats_steps_t *other,
                                 size_t index)
{
    size_t j = 0u;

    if (steps == NULL || other == NULL || index >= steps->count) {
        return true;
    }
    if (steps->items[index].x == 0u) {
        return false;
    }
    for (j = 0u; j < other->count; j++) {
        const size_t a = steps->items[index].x;
        const size_t b = other->items[j].x;
        const size_t larger = (a > b) ? a : b;
        const size_t smaller = (a > b) ? b : a;

        if (b == 0u) {
            continue;
        }
        if (((double)larger / (double)smaller) <= MEM_SIZE_HINT_MATCH_RATIO) {
            return true;
        }
    }
    return false;
}

/*
 * Verify the post-sweep cache steps and publish quality for each level. This
 * covers the absolute/hint-based L3 floor, read/write agreement, per-repeat
 * step visibility, and the per-level quality classification.
 */
static lb_status_t
mem_size_evaluate_quality(const stats_steps_t *steps, const stats_steps_t *steps_read,
                          const stats_steps_t *steps_write, const stats_series_t *primary_series,
                          size_t sample_count, size_t min_support, size_t arena_bytes, double drift,
                          uint64_t l2_hint, uint64_t l3_hint, bool virtualized)
{
    bool l3_below_floor = false;
    bool repeat_stable[3] = {true, true, true};
    bool read_write_diverged[3] = {false, false, false};
    size_t support[3] = {0u};
    lb_passport_t *passport = lb_passport_mutable();
    size_t level = 0u;

    /*
     * A step below the 8 MiB absolute floor, or below a quarter of a trusted
     * physical L3 hint, is not an L3 capacity. Publish below_l3 instead of a
     * misleading number. On a VM the physical hint may describe the host, so
     * only the absolute floor applies there.
     */
    if (steps->count > 2u && steps->items[2].x > 0u) {
        const uint64_t measured_l3 = (uint64_t)steps->items[2].x;

        if (measured_l3 < MEM_SIZE_L3_FLOOR_BYTES ||
            (!virtualized && l3_hint > 0u && measured_l3 < (l3_hint / 4u))) {
            l3_below_floor = true;
            passport->l3_bytes = 0u;
            passport->l3_ns = 0.0;
        }
    }

    /*
     * Read and write walks must resolve the same L2/L3 boundaries. A >2x
     * disagreement means the transition is a measurement artefact, not a
     * cache level.
     */
    read_write_diverged[1] = !mem_steps_have_match(steps, steps_write, 1u) ||
                             !mem_steps_have_match(steps, steps_read, 1u);
    read_write_diverged[2] = !mem_steps_have_match(steps, steps_write, 2u) ||
                             !mem_steps_have_match(steps, steps_read, 2u);

    /* A detected step must also be visible in most individual repeats. */
    for (level = 0u; level < sample_count; level++) {
        stats_steps_t sample_steps = {0};
        size_t index = 0u;
        lb_status_t status = stats_series_detect_steps_sample(primary_series, level, &sample_steps);

        if (status != LB_STATUS_OK) {
            return status;
        }
        for (index = 0u; index < LB_ARRAY_SIZE(support); index++) {
            if (mem_steps_have_match(steps, &sample_steps, index)) {
                support[index]++;
            }
        }
    }
    for (level = 0u; level < LB_ARRAY_SIZE(repeat_stable); level++) {
        repeat_stable[level] = (level >= steps->count) || (support[level] >= min_support);
    }

    mem_publish_step_quality(&passport->quality.l1d, passport->l1d_bytes, steps, 0u, arena_bytes,
                             drift, l2_hint, l3_hint, false, virtualized, false,
                             read_write_diverged[0], repeat_stable[0]);
    mem_publish_step_quality(&passport->quality.l2, passport->l2_bytes, steps, 1u, arena_bytes,
                             drift, l2_hint, l3_hint, false, virtualized, false,
                             read_write_diverged[1], repeat_stable[1]);
    mem_publish_step_quality(&passport->quality.l3, passport->l3_bytes, steps, 2u, arena_bytes,
                             drift, l2_hint, l3_hint, true, virtualized, l3_below_floor,
                             read_write_diverged[2], repeat_stable[2]);
    return LB_STATUS_OK;
}

lb_status_t mem_size_run(const lb_cfg_t *cfg)
{
    pal_mem_t *arena = NULL;
    mem_node_t *nodes = NULL;
    size_t *indices = NULL;
    stats_series_t *series_read = NULL;
    stats_series_t *series_write = NULL;
    const stats_series_t *primary_series = NULL;
    stats_steps_t steps = {0};
    stats_steps_t steps_read = {0};
    stats_steps_t steps_write = {0};
    size_t sizes[MEM_SIZE_MAX_POINTS] = {0u};
    double samples[MEM_SIZE_SAMPLES] = {0.0};
    size_t sample_count = 0u;
    uint32_t batch_ms = 0u;
    uint64_t size_limit = 0u;
    size_t arena_bytes = 0u;
    size_t max_nodes = 0u;
    size_t point_count = 0u;
    size_t point_index = 0u;
    uint64_t baseline = 0u;
    uint64_t l2_hint = 0u;
    uint64_t l3_hint = 0u;
    double drift = 0.0;
    bool virtualized = false;
    size_t min_support = 0u;
    lb_status_t status = LB_STATUS_NOMEM;

    if (cfg == NULL) {
        return LB_STATUS_INVALID_ARG;
    }

    /*
     * auto/fast keeps the full sample count so the p10 estimate stays stable;
     * only the arena size and batch window shrink.
     */
    sample_count = MEM_SIZE_SAMPLES;
    min_support = (sample_count + 1u) / 2u;
    batch_ms = lb_bench_batch_ms(cfg, MEM_FAST_BATCH_MS);
    size_limit = cfg->fast ? MEM_FAST_MAX_BYTES : MEM_SIZE_AUTO_MAX_BYTES;
    virtualized = pal_is_virtualized();

    lb_bench_apply_runtime(cfg);

    /*
     * Target at least 3x L3 so the 1.5x grid places >= 3 points past the L3
     * step, which stats_detect_steps() requires to report an upper plateau.
     */
    arena_bytes = lb_bench_working_set_bytes(cfg, size_limit, 3u, true);
    arena_bytes = (arena_bytes / MEM_NODE_BYTES) * MEM_NODE_BYTES;
    if (arena_bytes < MEM_SIZE_MIN_BYTES) {
        tty_err("memory budget is too small for mem size");
        return LB_STATUS_NOMEM;
    }
    max_nodes = arena_bytes / MEM_NODE_BYTES;
    l2_hint = pal_l2_cache_bytes_hint(cfg->cpu_id);
    l3_hint = pal_l3_cache_bytes_hint(cfg->cpu_id);
    lb_passport_mutable()->measurement.virtualized = virtualized;
    lb_passport_mutable()->measurement.mem_size_arena_bytes = (uint64_t)arena_bytes;

    point_count =
        mem_size_collect_points(arena_bytes, l2_hint, l3_hint, sizes, MEM_SIZE_MAX_POINTS);
    if (point_count == 0u) {
        tty_err("memory budget is too small for mem size");
        return LB_STATUS_NOMEM;
    }

    arena = pal_mem_alloc(arena_bytes, lb_bench_arena_flags(cfg));
    if (arena == NULL) {
        tty_err("cannot allocate a %zu-byte mem size arena", arena_bytes);
        goto cleanup;
    }
    nodes = pal_mem_data(arena);
    if (nodes == NULL) {
        goto cleanup;
    }

    indices = malloc(max_nodes * sizeof(*indices));
    if (indices == NULL) {
        goto cleanup;
    }

    series_read = stats_series_create("mem size read", point_count);
    series_write = stats_series_create("mem size write", point_count);
    if (series_read == NULL || series_write == NULL) {
        goto cleanup;
    }

    {
        char human[LB_NAME_MAX] = {0};

        (void)tty_format_bytes((uint64_t)arena_bytes, human, sizeof(human));
        tty_section(cfg, "Cache size");
        tty_kv(cfg, "Walk mode", "read + write (primary %s)",
               cfg->write ? "write (dirty)" : "read-only");
        tty_kv(cfg, "Arena limit", "%s", human);
        tty_kv(cfg, "Sweep points", "%zu (grid + L2/L3 hint scales)", point_count);
        tty_kv(cfg, "Batch / samples", "%" PRIu32 " ms / %zu", batch_ms, sample_count);
    }
    tty_blank(cfg);

    baseline = stats_canary_baseline(LB_BENCH_CANARY_MS);

    for (point_index = 0u; point_index < point_count; point_index++) {
        const size_t size = sizes[point_index];
        const size_t count = size / MEM_NODE_BYTES;
        const uint64_t seed =
            UINT64_C(0x9e3779b97f4a7c15) ^ ((uint64_t)count * UINT64_C(0x2545f4914f6cdd1d));
        size_t sample = 0u;

        if (size < MEM_SIZE_MIN_BYTES) {
            continue;
        }
        status = mem_build_chain(nodes, count, indices, seed);
        if (status != LB_STATUS_OK) {
            goto cleanup;
        }

        for (sample = 0u; sample < sample_count; sample++) {
            samples[sample] = mem_size_sample(nodes, batch_ms, false);
        }
        lb_bench_cool(cfg);
        status = stats_series_push(series_read, size, samples, sample_count);
        if (status != LB_STATUS_OK) {
            goto cleanup;
        }

        for (sample = 0u; sample < sample_count; sample++) {
            samples[sample] = mem_size_sample(nodes, batch_ms, true);
        }
        lb_bench_cool(cfg);
        status = stats_series_push(series_write, size, samples, sample_count);
        if (status != LB_STATUS_OK) {
            goto cleanup;
        }
    }

    status = stats_series_detect_steps(series_read, &steps_read);
    if (status != LB_STATUS_OK) {
        goto cleanup;
    }
    status = stats_series_detect_steps(series_write, &steps_write);
    if (status != LB_STATUS_OK) {
        goto cleanup;
    }
    if (cfg->write) {
        primary_series = series_write;
        steps = steps_write;
    } else {
        primary_series = series_read;
        steps = steps_read;
    }

    mem_publish_cache_steps(&steps);
    status = tty_plot_series_ex(cfg, primary_series, &steps, MEM_SIZE_LEVELS,
                                LB_ARRAY_SIZE(MEM_SIZE_LEVELS), 0u, false);
    if (status != LB_STATUS_OK) {
        goto cleanup;
    }
    tty_blank(cfg);
    drift = lb_bench_canary_finish_drift(cfg, baseline, true);

    status =
        mem_size_evaluate_quality(&steps, &steps_read, &steps_write, primary_series, sample_count,
                                  min_support, arena_bytes, drift, l2_hint, l3_hint, virtualized);
    if (status != LB_STATUS_OK) {
        goto cleanup;
    }
    status = LB_STATUS_OK;

cleanup:
    stats_series_free(series_read);
    stats_series_free(series_write);
    free(indices);
    pal_mem_free(arena);
    return status;
}

static inline size_t mem_next_index(size_t index, size_t step, size_t length, bool backward)
{
    if (backward) {
        if (index >= step) {
            return index - step;
        }
        return length - (step - index);
    }

    index += step;
    if (index >= length) {
        return index - length;
    }
    return index;
}

static lb_status_t mem_line_build(uint8_t *buf, size_t block_count, size_t stride, size_t *indices,
                                  uint64_t seed)
{
    size_t i = 0u;
    lb_status_t status = LB_STATUS_INVALID_ARG;

    if (buf == NULL || indices == NULL || block_count < 2u) {
        return LB_STATUS_INVALID_ARG;
    }
    if ((stride < sizeof(uintptr_t)) ||
        ((stride + sizeof(uintptr_t) + MEM_LINE_SKEW_MAX) > MEM_LINE_BLOCK_BYTES)) {
        return LB_STATUS_INVALID_ARG;
    }
    if ((stride % sizeof(uintptr_t)) != 0u) {
        return LB_STATUS_INVALID_ARG;
    }

    status = util_sattolo_indices(indices, block_count, seed);
    if (status != LB_STATUS_OK) {
        return status;
    }

    for (i = 0u; i < block_count; i++) {
        uint8_t *const block = buf + (i * (size_t)MEM_LINE_BLOCK_BYTES) +
                               ((i % MEM_LINE_SKEW_SLOTS) * MEM_LINE_SKEW_BYTES);
        const uint8_t *const next = buf + (indices[i] * (size_t)MEM_LINE_BLOCK_BYTES) +
                                    ((indices[i] % MEM_LINE_SKEW_SLOTS) * MEM_LINE_SKEW_BYTES);

        *(uintptr_t *)(void *)block = (uintptr_t)stride;
        *(uintptr_t *)(void *)(block + stride) = (uintptr_t)next;
    }
    return LB_STATUS_OK;
}

/*
 * Two dependent loads per hop: the offset at the block start selects the word
 * that holds the next block address. Both words stay inside one cache line
 * while stride < cache_line, and the second load moves to a new line once the
 * stride crosses it.
 */
static PAL_NOINLINE uint64_t mem_line_chase(const uint8_t *start, size_t hops)
{
    const uint8_t *p = start;
    size_t done = 0u;

    PAL_NO_VECTORIZE_LOOP
    while (done < hops) {
        const uintptr_t off = *(const uintptr_t *)(const void *)p;

        p = (const uint8_t *)(*(const uintptr_t *)(const void *)(p + off));
        done++;
    }

    PAL_BARRIER();
    g_mem_sink = (uint64_t)(uintptr_t)p;
    return g_mem_sink;
}

/*
 * The first stride whose dependent pair crosses the cache-line boundary makes
 * the second load miss the line touched by the first. Adjacent-line prefetchers
 * soften that step on x86, so the detector asks for a moderate jump that holds
 * on the following stride instead of a sharp single-point spike.
 */
size_t mem_line_estimate_p10(const double *p10_ns, const size_t *steps, size_t count)
{
    double base = 0.0;
    size_t index = 0u;

    if (p10_ns == NULL || steps == NULL || count == 0u) {
        return 0u;
    }

    /*
     * Use the lowest of the sub-line offsets as the baseline so a single noisy
     * 8-byte sample cannot inflate the threshold and fake a wider line.
     */
    for (index = 0u; index < count && index < 3u; index++) {
        if (steps[index] < 64u && p10_ns[index] > 0.0 && (base <= 0.0 || p10_ns[index] < base)) {
            base = p10_ns[index];
        }
    }
    if (!(base > 0.0)) {
        return 0u;
    }

    for (index = 1u; index < count; index++) {
        const double p10 = p10_ns[index];

        if (steps[index] < (size_t)MEM_LINE_DETECT_MIN_STRIDE) {
            continue;
        }
        /*
         * Real cache lines top out at 128 B. The 256 B step only confirms that
         * a plateau holds and must never be reported as the line size.
         */
        if (steps[index] > 128u) {
            continue;
        }
        if (!(p10_ns[index - 1u] > 0.0)) {
            continue;
        }
        if (!(p10 >= (base * MEM_LINE_JUMP_RATIO)) ||
            !(p10 >= (p10_ns[index - 1u] * MEM_LINE_JUMP_RATIO))) {
            continue;
        }
        if ((p10 - base) < MEM_LINE_JUMP_MIN_NS ||
            (p10 - p10_ns[index - 1u]) < MEM_LINE_JUMP_MIN_NS) {
            continue;
        }
        if ((index + 1u) < count && !(p10_ns[index + 1u] >= (base * MEM_LINE_SUSTAIN_RATIO))) {
            continue;
        }
        return steps[index];
    }
    return 0u;
}

static size_t mem_line_estimate(const stats_series_t *series)
{
    double p10[LB_ARRAY_SIZE(MEM_LINE_STEPS)] = {0.0};
    size_t count = stats_series_count(series);
    size_t index = 0u;

    if (count > LB_ARRAY_SIZE(MEM_LINE_STEPS)) {
        count = LB_ARRAY_SIZE(MEM_LINE_STEPS);
    }
    if (count == 0u) {
        return 0u;
    }

    for (index = 0u; index < count; index++) {
        stats_point_summary_t summary = {0};

        if (stats_series_summary(series, index, &summary) != LB_STATUS_OK) {
            return 0u;
        }
        p10[index] = summary.p10_ns;
    }

    return mem_line_estimate_p10(p10, MEM_LINE_STEPS, count);
}

lb_status_t mem_line_run(const lb_cfg_t *cfg)
{
    pal_mem_t *arena = NULL;
    uint8_t *buf = NULL;
    size_t *indices = NULL;
    stats_series_t *series = NULL;
    double samples[MEM_LINE_REPEATS] = {0.0};
    size_t buffer_bytes = 0u;
    size_t block_count = 0u;
    size_t step_index = 0u;
    size_t line_bytes = 0u;
    uint64_t baseline = 0u;
    lb_status_t status = LB_STATUS_NOMEM;

    if (cfg == NULL) {
        return LB_STATUS_INVALID_ARG;
    }

    lb_bench_apply_runtime(cfg);

    buffer_bytes = lb_bench_arena_cap(cfg, MEM_LINE_MAX_BYTES, false);
    if (buffer_bytes < MEM_MIN_ARENA_BYTES) {
        tty_err("memory budget is too small for mem line");
        return LB_STATUS_NOMEM;
    }
    buffer_bytes = (buffer_bytes / MEM_LINE_BLOCK_BYTES) * MEM_LINE_BLOCK_BYTES;
    block_count = buffer_bytes / MEM_LINE_BLOCK_BYTES;
    if (block_count < 2u) {
        tty_err("memory budget is too small for mem line");
        return LB_STATUS_NOMEM;
    }

    arena = pal_mem_alloc(buffer_bytes, lb_bench_arena_flags(cfg));
    if (arena == NULL) {
        tty_err("cannot allocate a %zu-byte mem line buffer", buffer_bytes);
        goto cleanup;
    }
    buf = pal_mem_data(arena);
    if (buf == NULL) {
        goto cleanup;
    }

    indices = malloc(block_count * sizeof(*indices));
    if (indices == NULL) {
        goto cleanup;
    }

    series = stats_series_create("mem line", LB_ARRAY_SIZE(MEM_LINE_STEPS));
    if (series == NULL) {
        goto cleanup;
    }

    {
        char human[LB_NAME_MAX] = {0};
        char block[LB_NAME_MAX] = {0};

        (void)tty_format_bytes((uint64_t)buffer_bytes, human, sizeof(human));
        (void)tty_format_bytes((uint64_t)MEM_LINE_BLOCK_BYTES, block, sizeof(block));
        tty_section(cfg, "Cache line");
        tty_kv(cfg, "Buffer", "%s", human);
        tty_kv(cfg, "Block size", "%s (%zu blocks)", block, block_count);
        tty_kv(cfg, "Accesses / repeats", "%u / %u", MEM_LINE_ACCESSES, MEM_LINE_REPEATS);
    }
    tty_blank(cfg);

    baseline = stats_canary_baseline(LB_BENCH_CANARY_MS);

    for (step_index = 0u; step_index < LB_ARRAY_SIZE(MEM_LINE_STEPS); step_index++) {
        const size_t step = MEM_LINE_STEPS[step_index];
        const uint64_t seed =
            UINT64_C(0x452821e638d01377) ^ ((uint64_t)step * UINT64_C(0x2545f4914f6cdd1d));
        size_t repeat = 0u;

        status = mem_line_build(buf, block_count, step, indices, seed);
        if (status != LB_STATUS_OK) {
            goto cleanup;
        }

        for (repeat = 0u; repeat < MEM_LINE_REPEATS; repeat++) {
            const uint64_t begin = pal_now_ns();
            const uint64_t sink = mem_line_chase(buf, MEM_LINE_ACCESSES);
            uint64_t end = pal_now_ns();

            g_mem_sink = sink;
            samples[repeat] = lb_bench_ns_per_op(begin, end, MEM_LINE_ACCESSES);
        }
        lb_bench_cool(cfg);

        status = stats_series_push(series, step, samples, MEM_LINE_REPEATS);
        if (status != LB_STATUS_OK) {
            goto cleanup;
        }
    }

    status = tty_plot_series_ex(cfg, series, NULL, NULL, 0u, 0u, false);
    if (status != LB_STATUS_OK) {
        goto cleanup;
    }
    line_bytes = mem_line_estimate(series);
    if (line_bytes > 0u) {
        lb_passport_t *passport = lb_passport_mutable();

        /*
         * The stride probe runs on a single thread, so it is the most robust
         * coherence-line estimate on hosts without CPU pinning. Let auto
         * replace a false-sharing result only when this probe found a line.
         */
        if (passport->coherence_line_bytes == 0u || (cfg->auto_mode && !pal_pin_supported())) {
            passport->coherence_line_bytes = (uint32_t)line_bytes;
        }
    }
    tty_blank(cfg);
    if (line_bytes > 0u) {
        tty_kv(cfg, "Cache line", "~%zu B (stride jump threshold)", line_bytes);
    } else {
        tty_kv(cfg, "Cache line", "not detected (no clear jump)");
    }
    tty_blank(cfg);
    lb_bench_canary_finish(cfg, baseline, true);
    status = LB_STATUS_OK;

cleanup:
    stats_series_free(series);
    free(indices);
    pal_mem_free(arena);
    return status;
}

/*
 * Find the first sustained exit from the N=1..2 base plateau. The global
 * next/prev maximum used to lock onto a late L2-to-RAM transition (N=26 on
 * Cortex-A7), so the knee is now the first N whose latency clears the base by
 * 1.65x while the following N stays at least 1.50x above the base.
 */
size_t mem_assoc_knee(const double *row, size_t limit, double *ratio_out)
{
    double base = 0.0;
    size_t column = 0u;

    if (ratio_out != NULL) {
        *ratio_out = 0.0;
    }
    if (row == NULL || limit < 4u) {
        return 0u;
    }

    base = row[0];
    if (row[1] > base) {
        base = row[1];
    }
    if (!(base > 0.0)) {
        return 0u;
    }

    for (column = 2u; (column + 1u) < limit; column++) {
        const double upper = row[column];
        const double sustained = row[column + 1u];

        if ((upper - base) < MEM_ASSOC_JUMP_MIN_NS) {
            continue;
        }
        if (upper < (base * MEM_ASSOC_RATIO_MIN)) {
            continue;
        }
        if (sustained < (base * MEM_ASSOC_SUSTAIN_RATIO)) {
            continue;
        }
        if (ratio_out != NULL) {
            *ratio_out = upper / base;
        }
        return column + 1u;
    }
    return 0u;
}

/*
 * Publish the associativity consensus over the larger strides. The knee is the
 * first conflicting N, so the last fitting N is knee - 1. A lower median keeps
 * one noisy stride from moving the passport.
 */
static void mem_sort_ways(uint32_t *values, size_t count)
{
    size_t i = 0u;

    for (i = 1u; i < count; i++) {
        const uint32_t value = values[i];
        size_t j = i;

        while (j > 0u && values[j - 1u] > value) {
            values[j] = values[j - 1u];
            j--;
        }
        values[j] = value;
    }
}

/*
 * Publish the associativity consensus over the larger strides. The knee is the
 * first conflicting N, so the last fitting N is knee - 1. Knees with a weak
 * jump are L1-to-L2 transitions on aliasing strides, not an associativity
 * limit, so the consensus prefers the convincing knees and falls back to every
 * valid high-stride knee when too few are strong.
 */
static void mem_publish_assoc(double latencies[][MEM_ASSOC_MAX_NODES], const size_t limits[],
                              size_t stride_count)
{
    lb_passport_t *passport = lb_passport_mutable();
    uint32_t ways_all[LB_ARRAY_SIZE(MEM_ASSOC_STRIDES)] = {0u};
    uint32_t ways_strong[LB_ARRAY_SIZE(MEM_ASSOC_STRIDES)] = {0u};
    size_t all_count = 0u;
    size_t strong_count = 0u;
    size_t stride_index = 0u;

    for (stride_index = 0u; stride_index < stride_count; stride_index++) {
        double ratio = 0.0;
        size_t ways = 0u;

        if (MEM_ASSOC_STRIDES[stride_index] < MEM_ASSOC_CONSENSUS_MIN_STRIDE) {
            continue;
        }
        ways = mem_assoc_knee(latencies[stride_index], limits[stride_index], &ratio);
        if (ways > 1u && ways <= MEM_ASSOC_MAX_NODES) {
            const uint32_t last_fitting = (uint32_t)(ways - 1u);

            ways_all[all_count] = last_fitting;
            all_count++;
            if (ratio >= MEM_ASSOC_CONSENSUS_RATIO_MIN) {
                ways_strong[strong_count] = last_fitting;
                strong_count++;
            }
        }
    }

    if (strong_count >= 2u) {
        mem_sort_ways(ways_strong, strong_count);
        passport->l1d_ways = ways_strong[(strong_count - 1u) / 2u];
    } else if (all_count > 0u) {
        mem_sort_ways(ways_all, all_count);
        passport->l1d_ways = ways_all[(all_count - 1u) / 2u];
    } else {
        passport->l1d_ways = 0u;
    }
}

static void mem_assoc_table(const lb_cfg_t *cfg, double latencies[][MEM_ASSOC_MAX_NODES],
                            const size_t limits[], size_t stride_count)
{
    size_t stride_index = 0u;

    tty_header(cfg, "  %-10s %8s %8s %8s %8s %8s %8s  %s", "Stride", "N=1", "N=2", "N=4", "N=8",
               "N=16", "N=32", "Knee");

    for (stride_index = 0u; stride_index < stride_count; stride_index++) {
        const size_t stride = MEM_ASSOC_STRIDES[stride_index];
        const size_t limit = limits[stride_index];
        char stride_text[LB_NAME_MAX] = {0};
        char cells[LB_ARRAY_SIZE(MEM_ASSOC_COLUMNS)][16] = {{0}};
        char knee[LB_NAME_MAX] = {0};
        char line[LB_LINE_MAX] = {0};
        size_t best_node = 0u;
        double best_ratio = 0.0;
        size_t column = 0u;

        (void)tty_format_bytes((uint64_t)stride, stride_text, sizeof(stride_text));

        for (column = 0u; column < LB_ARRAY_SIZE(MEM_ASSOC_COLUMNS); column++) {
            const size_t nodes = MEM_ASSOC_COLUMNS[column];

            if (nodes <= limit) {
                (void)snprintf(cells[column], sizeof(cells[column]), "%.2f",
                               latencies[stride_index][nodes - 1u]);
            } else {
                (void)snprintf(cells[column], sizeof(cells[column]), "-");
            }
        }

        best_node = mem_assoc_knee(latencies[stride_index], limit, &best_ratio);

        if (best_node > 0u) {
            (void)snprintf(knee, sizeof(knee), "N=%zu x%.2f", best_node, best_ratio);
        } else {
            (void)snprintf(knee, sizeof(knee), "none");
        }

        (void)snprintf(line, sizeof(line), "  %-10s %8s %8s %8s %8s %8s %8s  %s", stride_text,
                       cells[0], cells[1], cells[2], cells[3], cells[4], cells[5], knee);
        tty_header(cfg, "%s", line);
    }
}

static lb_status_t mem_assoc_measure_stride(const lb_cfg_t *cfg, uint8_t *base, size_t stride,
                                            size_t nodes, size_t accesses, size_t repeats,
                                            double *latency_row)
{
    size_t node_count = 1u;

    for (node_count = 1u; node_count <= nodes; node_count++) {
        size_t order[MEM_ASSOC_MAX_NODES] = {0u};
        double samples[MEM_ASSOC_REPEATS] = {0.0};
        size_t i = 0u;
        size_t repeat = 0u;
        const uint64_t seed =
            UINT64_C(0x243f6a8885a308d3) ^ ((uint64_t)stride << 24u) ^ (uint64_t)node_count;
        lb_status_t status = LB_STATUS_OK;

        status = util_sattolo_indices(order, node_count, seed);
        if (status != LB_STATUS_OK) {
            return status;
        }
        for (i = 0u; i < node_count; i++) {
            mem_node_t *const node = (mem_node_t *)(void *)(base + (i * stride));
            mem_node_t *const next = (mem_node_t *)(void *)(base + (order[i] * stride));

            node->next = next;
            node->payload = (uint64_t)i;
        }

        for (repeat = 0u; repeat < repeats; repeat++) {
            const uint64_t begin = pal_now_ns();
            const uint64_t sink = mem_chase_hops((mem_node_t *)(void *)base, accesses);
            uint64_t end = pal_now_ns();

            g_mem_sink = sink;
            samples[repeat] = lb_bench_ns_per_op(begin, end, (uint64_t)accesses);
        }
        lb_bench_cool(cfg);

        latency_row[node_count - 1u] = stats_percentile(samples, repeats, STATS_NOISE_PERCENTILE);

        tty_csv_row(cfg, "mem,assoc,%zu,%zu,%.3f", stride, node_count,
                    latency_row[node_count - 1u]);
    }
    return LB_STATUS_OK;
}

lb_status_t mem_assoc_run(const lb_cfg_t *cfg)
{
    pal_mem_t *arena = NULL;
    uint8_t *base = NULL;
    double latencies[LB_ARRAY_SIZE(MEM_ASSOC_STRIDES)][MEM_ASSOC_MAX_NODES] = {{0.0}};
    size_t limits[LB_ARRAY_SIZE(MEM_ASSOC_STRIDES)] = {0u};
    size_t accesses = 0u;
    size_t repeats = 0u;
    size_t buffer_bytes = 0u;
    size_t stride_count = LB_ARRAY_SIZE(MEM_ASSOC_STRIDES);
    size_t stride_index = 0u;
    uint64_t baseline = 0u;
    lb_status_t status = LB_STATUS_NOMEM;

    if (cfg == NULL) {
        return LB_STATUS_INVALID_ARG;
    }

    accesses = cfg->fast ? MEM_ASSOC_FAST_ACCESSES : MEM_ASSOC_ACCESSES;
    /*
     * auto/fast keeps the full repeat count so the p10 estimate stays stable;
     * only the arena size and access count shrink.
     */
    repeats = MEM_ASSOC_REPEATS;

    lb_bench_apply_runtime(cfg);

    buffer_bytes =
        lb_bench_arena_cap(cfg, cfg->fast ? MEM_ASSOC_FAST_MAX_BYTES : MEM_ASSOC_MAX_BYTES, false);
    if (buffer_bytes < MEM_MIN_ARENA_BYTES) {
        tty_err("memory budget is too small for mem assoc");
        return LB_STATUS_NOMEM;
    }

    arena = pal_mem_alloc(buffer_bytes, lb_bench_arena_flags(cfg));
    if (arena == NULL) {
        tty_err("cannot allocate a %zu-byte mem assoc buffer", buffer_bytes);
        goto cleanup;
    }
    base = pal_mem_data(arena);
    if (base == NULL) {
        goto cleanup;
    }

    {
        char human[LB_NAME_MAX] = {0};

        (void)tty_format_bytes((uint64_t)buffer_bytes, human, sizeof(human));
        tty_section(cfg, "Cache associativity");
        tty_kv(cfg, "Buffer", "%s", human);
        tty_kv(cfg, "Accesses / repeats", "%zu / %zu", accesses, repeats);
    }
    tty_blank(cfg);

    tty_csv_row(cfg, "mem,assoc,stride_bytes,nodes,ns_per_access");

    baseline = stats_canary_baseline(LB_BENCH_CANARY_MS);

    for (stride_index = 0u; stride_index < stride_count; stride_index++) {
        const size_t stride = MEM_ASSOC_STRIDES[stride_index];
        size_t nodes = buffer_bytes / stride;

        if (nodes > MEM_ASSOC_MAX_NODES) {
            nodes = MEM_ASSOC_MAX_NODES;
        }
        limits[stride_index] = nodes;

        if (nodes == 0u) {
            continue;
        }

        status = mem_assoc_measure_stride(cfg, base, stride, nodes, accesses, repeats,
                                          latencies[stride_index]);
        if (status != LB_STATUS_OK) {
            goto cleanup;
        }
    }

    mem_publish_assoc(latencies, limits, stride_count);
    mem_assoc_table(cfg, latencies, limits, stride_count);
    tty_json_printf(cfg, "{\"module\":\"mem\",\"subtest\":\"assoc\",\"l1d_ways\":%" PRIu32 "}\n",
                    lb_passport_get()->l1d_ways);

    tty_blank(cfg);
    lb_bench_canary_finish(cfg, baseline, true);
    status = LB_STATUS_OK;

cleanup:
    pal_mem_free(arena);
    return status;
}

static PAL_NOINLINE uint64_t mem_stream_probe(const uint8_t *buf, size_t length, size_t step,
                                              bool backward, size_t accesses)
{
    uint64_t sum = 0u;
    size_t index = backward ? (length - 1u) : 0u;
    size_t done = 0u;

    PAL_NO_VECTORIZE_LOOP
    while (done < accesses) {
        sum += (uint64_t)buf[index];
        index = mem_next_index(index, step, length, backward);
        done++;
    }

    PAL_BARRIER();
    return sum;
}

static double mem_pattern_ns_per_access(const uint8_t *buf, size_t length,
                                        const mem_pattern_t *pattern, size_t accesses)
{
    const uint64_t begin = pal_now_ns();
    const uint64_t sum = mem_stream_probe(buf, length, pattern->step, pattern->backward, accesses);
    uint64_t end = pal_now_ns();

    g_mem_sink = sum;
    return lb_bench_ns_per_op(begin, end, (uint64_t)accesses);
}

lb_status_t mem_prefetch_run(const lb_cfg_t *cfg)
{
    pal_mem_t *arena = NULL;
    uint8_t *buf = NULL;
    mem_node_t *nodes = NULL;
    size_t *indices = NULL;
    double results[MEM_PREFETCH_CASES] = {0.0};
    double samples[MEM_PREFETCH_REPEATS] = {0.0};
    size_t accesses = 0u;
    size_t repeats = 0u;
    mem_pattern_t patterns[MEM_PREFETCH_CASES] = {{0}};
    size_t buffer_bytes = 0u;
    size_t node_count = 0u;
    size_t page_step = 0u;
    size_t case_index = 0u;
    uint64_t baseline = 0u;
    lb_status_t status = LB_STATUS_NOMEM;

    if (cfg == NULL) {
        return LB_STATUS_INVALID_ARG;
    }

    accesses = cfg->fast ? MEM_PREFETCH_FAST_ACCESSES : MEM_PREFETCH_ACCESSES;
    repeats = cfg->fast ? MEM_PREFETCH_FAST_REPEATS : MEM_PREFETCH_REPEATS;

    lb_bench_apply_runtime(cfg);

    buffer_bytes = lb_bench_arena_cap(
        cfg, cfg->fast ? MEM_PREFETCH_FAST_MAX_BYTES : MEM_PREFETCH_MAX_BYTES, true);
    if (buffer_bytes < MEM_MIN_ARENA_BYTES) {
        tty_err("memory budget is too small for mem prefetch");
        return LB_STATUS_NOMEM;
    }

    arena = pal_mem_alloc(buffer_bytes, lb_bench_arena_flags(cfg));
    if (arena == NULL) {
        tty_err("cannot allocate a %zu-byte mem prefetch buffer", buffer_bytes);
        goto cleanup;
    }
    buf = pal_mem_data(arena);
    if (buf == NULL) {
        goto cleanup;
    }

    node_count = buffer_bytes / MEM_NODE_BYTES;
    if (node_count < 2u) {
        goto cleanup;
    }
    nodes = (mem_node_t *)(void *)buf;
    indices = malloc(node_count * sizeof(*indices));
    if (indices == NULL) {
        goto cleanup;
    }
    status = mem_build_chain(nodes, node_count, indices,
                             UINT64_C(0x13198a2e03707344) ^ (uint64_t)node_count);
    if (status != LB_STATUS_OK) {
        goto cleanup;
    }

    page_step = pal_page_size() + MEM_NODE_BYTES;
    if (page_step >= buffer_bytes / 2u) {
        page_step = buffer_bytes / 2u;
    }
    if (page_step == 0u) {
        page_step = 1u;
    }

    patterns[0].name = "sequential";
    patterns[0].step = 1u;
    patterns[1].name = "stride-64";
    patterns[1].step = MEM_NODE_BYTES;
    patterns[2].name = "page-cross";
    patterns[2].step = page_step;
    patterns[3].name = "page-cross-back";
    patterns[3].step = page_step;
    patterns[3].backward = true;
    patterns[4].name = "sattolo-random";
    patterns[4].random = true;

    {
        char human[LB_NAME_MAX] = {0};

        (void)tty_format_bytes((uint64_t)buffer_bytes, human, sizeof(human));
        tty_section(cfg, "Prefetcher");
        tty_kv(cfg, "Buffer", "%s", human);
        tty_kv(cfg, "Accesses / repeats", "%zu / %zu", accesses, repeats);
    }
    tty_blank(cfg);

    tty_csv_row(cfg, "mem,prefetch,variant,ns_per_access");

    baseline = stats_canary_baseline(LB_BENCH_CANARY_MS);

    for (case_index = 0u; case_index < MEM_PREFETCH_CASES; case_index++) {
        size_t repeat = 0u;

        for (repeat = 0u; repeat < repeats; repeat++) {
            if (patterns[case_index].random) {
                const uint64_t begin = pal_now_ns();
                const uint64_t sink = mem_chase_hops(nodes, accesses);
                uint64_t end = pal_now_ns();

                g_mem_sink = sink;
                samples[repeat] = lb_bench_ns_per_op(begin, end, (uint64_t)accesses);
            } else {
                samples[repeat] =
                    mem_pattern_ns_per_access(buf, buffer_bytes, &patterns[case_index], accesses);
            }
        }
        lb_bench_cool(cfg);

        results[case_index] = stats_percentile(samples, repeats, STATS_NOISE_PERCENTILE);
        tty_csv_row(cfg, "mem,prefetch,%s,%.3f", patterns[case_index].name, results[case_index]);
    }

    tty_header(cfg, "  %-22s %12s", "Pattern", "ns/access");
    for (case_index = 0u; case_index < MEM_PREFETCH_CASES; case_index++) {
        tty_header(cfg, "  %-22s %12.3f", patterns[case_index].name, results[case_index]);
    }
    tty_json_printf(cfg, "{\"module\":\"mem\",\"subtest\":\"prefetch\",\"patterns\":[");
    for (case_index = 0u; case_index < MEM_PREFETCH_CASES; case_index++) {
        tty_json_printf(cfg, "%s{\"name\":", (case_index == 0u) ? "" : ",");
        tty_json_string(cfg, patterns[case_index].name);
        tty_json_printf(cfg, ",\"ns_per_access\":%.3f}", tty_json_finite(results[case_index]));
    }
    tty_json_printf(cfg, "]}\n");

    tty_blank(cfg);
    lb_bench_canary_finish(cfg, baseline, true);
    status = LB_STATUS_OK;

cleanup:
    free(indices);
    pal_mem_free(arena);
    return status;
}

/* ----------------------------------------------------------------- mem l1i */

/*
 * Six independent add chains per chunk. Every addend is above 31 and at most
 * 127 because RISC-V c.addi only encodes [-32, 31]; this keeps each add at four
 * bytes on x86_64, aarch64, and riscv64, so the code footprint stays tied to the
 * operation count. Six chains keep enough independent work in flight and still
 * fit in caller-saved registers on x86_64, so a chunk needs no callee-saved
 * spill.
 */
#define MEM_L1I_HEX(a0, a1, a2, a3, a4, a5)                                                        \
    do {                                                                                           \
        (a0) += (uintptr_t)41u;                                                                    \
        PAL_KEEP_INT(a0);                                                                          \
        (a1) += (uintptr_t)43u;                                                                    \
        PAL_KEEP_INT(a1);                                                                          \
        (a2) += (uintptr_t)47u;                                                                    \
        PAL_KEEP_INT(a2);                                                                          \
        (a3) += (uintptr_t)53u;                                                                    \
        PAL_KEEP_INT(a3);                                                                          \
        (a4) += (uintptr_t)59u;                                                                    \
        PAL_KEEP_INT(a4);                                                                          \
        (a5) += (uintptr_t)61u;                                                                    \
        PAL_KEEP_INT(a5);                                                                          \
    } while (0)

/* One 256-byte chunk: 60 independent adds spread over six chains. */
#define MEM_L1I_60(a0, a1, a2, a3, a4, a5)                                                         \
    do {                                                                                           \
        MEM_L1I_HEX(a0, a1, a2, a3, a4, a5);                                                       \
        MEM_L1I_HEX(a0, a1, a2, a3, a4, a5);                                                       \
        MEM_L1I_HEX(a0, a1, a2, a3, a4, a5);                                                       \
        MEM_L1I_HEX(a0, a1, a2, a3, a4, a5);                                                       \
        MEM_L1I_HEX(a0, a1, a2, a3, a4, a5);                                                       \
        MEM_L1I_HEX(a0, a1, a2, a3, a4, a5);                                                       \
        MEM_L1I_HEX(a0, a1, a2, a3, a4, a5);                                                       \
        MEM_L1I_HEX(a0, a1, a2, a3, a4, a5);                                                       \
        MEM_L1I_HEX(a0, a1, a2, a3, a4, a5);                                                       \
        MEM_L1I_HEX(a0, a1, a2, a3, a4, a5);                                                       \
    } while (0)

/*
 * A row is 16 chunks of 256 B, i.e. 4 KiB, and 128 rows cover the 512 KiB
 * sweep. The unique (row, col) salt in the final mixing keeps -fipa-icf from
 * folding two chunks into one. It is a compile-time 31-bit constant, so on
 * x86_64 it is encoded directly in xor rax, imm32 without a register.
 */
#define MEM_L1I_CHUNK(row, col)                                                                    \
    static PAL_NOINLINE uintptr_t mem_l1i_c_##row##_##col(uintptr_t acc)                           \
    {                                                                                              \
        uintptr_t a0 = acc;                                                                        \
        uintptr_t a1 = acc ^ (uintptr_t)0x101u;                                                    \
        uintptr_t a2 = acc + (uintptr_t)0x203u;                                                    \
        uintptr_t a3 = acc ^ (uintptr_t)0x405u;                                                    \
        uintptr_t a4 = acc + (uintptr_t)0x807u;                                                    \
        uintptr_t a5 = acc ^ (uintptr_t)0x1009u;                                                   \
                                                                                                   \
        MEM_L1I_60(a0, a1, a2, a3, a4, a5);                                                        \
        return ((a0 + a1 + a2) ^ (a3 + a4 + a5)) ^                                                 \
               (uintptr_t)((((uint32_t)(row) * 16u) + (uint32_t)(col) + 1u) * 0x10203u);           \
    }

/* clang-format off */
#define MEM_L1I_SEQ_16(m, row)                                                                     \
    m(row, 0) m(row, 1) m(row, 2) m(row, 3) m(row, 4) m(row, 5) m(row, 6) m(row, 7)                \
    m(row, 8) m(row, 9) m(row, 10) m(row, 11) m(row, 12) m(row, 13) m(row, 14) m(row, 15)

/* 128 rows of 16 chunks: all 2048 chunk functions of the 512 KiB sweep. */
#define MEM_L1I_ALL_128(m)                                                                         \
    MEM_L1I_SEQ_16(m, 0) MEM_L1I_SEQ_16(m, 1) MEM_L1I_SEQ_16(m, 2) MEM_L1I_SEQ_16(m, 3)            \
    MEM_L1I_SEQ_16(m, 4) MEM_L1I_SEQ_16(m, 5) MEM_L1I_SEQ_16(m, 6) MEM_L1I_SEQ_16(m, 7)            \
    MEM_L1I_SEQ_16(m, 8) MEM_L1I_SEQ_16(m, 9) MEM_L1I_SEQ_16(m, 10) MEM_L1I_SEQ_16(m, 11)          \
    MEM_L1I_SEQ_16(m, 12) MEM_L1I_SEQ_16(m, 13) MEM_L1I_SEQ_16(m, 14) MEM_L1I_SEQ_16(m, 15)        \
    MEM_L1I_SEQ_16(m, 16) MEM_L1I_SEQ_16(m, 17) MEM_L1I_SEQ_16(m, 18) MEM_L1I_SEQ_16(m, 19)        \
    MEM_L1I_SEQ_16(m, 20) MEM_L1I_SEQ_16(m, 21) MEM_L1I_SEQ_16(m, 22) MEM_L1I_SEQ_16(m, 23)        \
    MEM_L1I_SEQ_16(m, 24) MEM_L1I_SEQ_16(m, 25) MEM_L1I_SEQ_16(m, 26) MEM_L1I_SEQ_16(m, 27)        \
    MEM_L1I_SEQ_16(m, 28) MEM_L1I_SEQ_16(m, 29) MEM_L1I_SEQ_16(m, 30) MEM_L1I_SEQ_16(m, 31)        \
    MEM_L1I_SEQ_16(m, 32) MEM_L1I_SEQ_16(m, 33) MEM_L1I_SEQ_16(m, 34) MEM_L1I_SEQ_16(m, 35)        \
    MEM_L1I_SEQ_16(m, 36) MEM_L1I_SEQ_16(m, 37) MEM_L1I_SEQ_16(m, 38) MEM_L1I_SEQ_16(m, 39)        \
    MEM_L1I_SEQ_16(m, 40) MEM_L1I_SEQ_16(m, 41) MEM_L1I_SEQ_16(m, 42) MEM_L1I_SEQ_16(m, 43)        \
    MEM_L1I_SEQ_16(m, 44) MEM_L1I_SEQ_16(m, 45) MEM_L1I_SEQ_16(m, 46) MEM_L1I_SEQ_16(m, 47)        \
    MEM_L1I_SEQ_16(m, 48) MEM_L1I_SEQ_16(m, 49) MEM_L1I_SEQ_16(m, 50) MEM_L1I_SEQ_16(m, 51)        \
    MEM_L1I_SEQ_16(m, 52) MEM_L1I_SEQ_16(m, 53) MEM_L1I_SEQ_16(m, 54) MEM_L1I_SEQ_16(m, 55)        \
    MEM_L1I_SEQ_16(m, 56) MEM_L1I_SEQ_16(m, 57) MEM_L1I_SEQ_16(m, 58) MEM_L1I_SEQ_16(m, 59)        \
    MEM_L1I_SEQ_16(m, 60) MEM_L1I_SEQ_16(m, 61) MEM_L1I_SEQ_16(m, 62) MEM_L1I_SEQ_16(m, 63)        \
    MEM_L1I_SEQ_16(m, 64) MEM_L1I_SEQ_16(m, 65) MEM_L1I_SEQ_16(m, 66) MEM_L1I_SEQ_16(m, 67)        \
    MEM_L1I_SEQ_16(m, 68) MEM_L1I_SEQ_16(m, 69) MEM_L1I_SEQ_16(m, 70) MEM_L1I_SEQ_16(m, 71)        \
    MEM_L1I_SEQ_16(m, 72) MEM_L1I_SEQ_16(m, 73) MEM_L1I_SEQ_16(m, 74) MEM_L1I_SEQ_16(m, 75)        \
    MEM_L1I_SEQ_16(m, 76) MEM_L1I_SEQ_16(m, 77) MEM_L1I_SEQ_16(m, 78) MEM_L1I_SEQ_16(m, 79)        \
    MEM_L1I_SEQ_16(m, 80) MEM_L1I_SEQ_16(m, 81) MEM_L1I_SEQ_16(m, 82) MEM_L1I_SEQ_16(m, 83)        \
    MEM_L1I_SEQ_16(m, 84) MEM_L1I_SEQ_16(m, 85) MEM_L1I_SEQ_16(m, 86) MEM_L1I_SEQ_16(m, 87)        \
    MEM_L1I_SEQ_16(m, 88) MEM_L1I_SEQ_16(m, 89) MEM_L1I_SEQ_16(m, 90) MEM_L1I_SEQ_16(m, 91)        \
    MEM_L1I_SEQ_16(m, 92) MEM_L1I_SEQ_16(m, 93) MEM_L1I_SEQ_16(m, 94) MEM_L1I_SEQ_16(m, 95)        \
    MEM_L1I_SEQ_16(m, 96) MEM_L1I_SEQ_16(m, 97) MEM_L1I_SEQ_16(m, 98) MEM_L1I_SEQ_16(m, 99)        \
    MEM_L1I_SEQ_16(m, 100) MEM_L1I_SEQ_16(m, 101) MEM_L1I_SEQ_16(m, 102) MEM_L1I_SEQ_16(m, 103)    \
    MEM_L1I_SEQ_16(m, 104) MEM_L1I_SEQ_16(m, 105) MEM_L1I_SEQ_16(m, 106) MEM_L1I_SEQ_16(m, 107)    \
    MEM_L1I_SEQ_16(m, 108) MEM_L1I_SEQ_16(m, 109) MEM_L1I_SEQ_16(m, 110) MEM_L1I_SEQ_16(m, 111)    \
    MEM_L1I_SEQ_16(m, 112) MEM_L1I_SEQ_16(m, 113) MEM_L1I_SEQ_16(m, 114) MEM_L1I_SEQ_16(m, 115)    \
    MEM_L1I_SEQ_16(m, 116) MEM_L1I_SEQ_16(m, 117) MEM_L1I_SEQ_16(m, 118) MEM_L1I_SEQ_16(m, 119)    \
    MEM_L1I_SEQ_16(m, 120) MEM_L1I_SEQ_16(m, 121) MEM_L1I_SEQ_16(m, 122) MEM_L1I_SEQ_16(m, 123)    \
    MEM_L1I_SEQ_16(m, 124) MEM_L1I_SEQ_16(m, 125) MEM_L1I_SEQ_16(m, 126) MEM_L1I_SEQ_16(m, 127)

MEM_L1I_ALL_128(MEM_L1I_CHUNK)

/* One direct call to chunk (row, col). */
#define MEM_L1I_TAP_1(c, r0)                                                                       \
    acc = mem_l1i_c_##r0##_##c(acc);

#define MEM_L1I_TAP_2(c, r0, r1)                                                                   \
    acc = mem_l1i_c_##r0##_##c(acc);                                                               \
    acc = mem_l1i_c_##r1##_##c(acc);

#define MEM_L1I_TAP_3(c, r0, r1, r2)                                                               \
    acc = mem_l1i_c_##r0##_##c(acc);                                                               \
    acc = mem_l1i_c_##r1##_##c(acc);                                                               \
    acc = mem_l1i_c_##r2##_##c(acc);

#define MEM_L1I_TAP_4(c, r0, r1, r2, r3)                                                           \
    acc = mem_l1i_c_##r0##_##c(acc);                                                               \
    acc = mem_l1i_c_##r1##_##c(acc);                                                               \
    acc = mem_l1i_c_##r2##_##c(acc);                                                               \
    acc = mem_l1i_c_##r3##_##c(acc);

/*
 * Strided column order: consecutive chunks land 5 slots apart modulo 16, so
 * the next 256-byte chunk is neither adjacent nor on the next cache line of
 * an obvious linear stream.
 */
#define MEM_L1I_CALL_1(r0)                                                                         \
    MEM_L1I_TAP_1(0, r0) MEM_L1I_TAP_1(5, r0)                                                      \
    MEM_L1I_TAP_1(10, r0) MEM_L1I_TAP_1(15, r0)                                                    \
    MEM_L1I_TAP_1(4, r0) MEM_L1I_TAP_1(9, r0)                                                      \
    MEM_L1I_TAP_1(14, r0) MEM_L1I_TAP_1(3, r0)                                                     \
    MEM_L1I_TAP_1(8, r0) MEM_L1I_TAP_1(13, r0)                                                     \
    MEM_L1I_TAP_1(2, r0) MEM_L1I_TAP_1(7, r0)                                                      \
    MEM_L1I_TAP_1(12, r0) MEM_L1I_TAP_1(1, r0)                                                     \
    MEM_L1I_TAP_1(6, r0) MEM_L1I_TAP_1(11, r0)

#define MEM_L1I_CALL_2(r0, r1)                                                                     \
    MEM_L1I_TAP_2(0, r0, r1) MEM_L1I_TAP_2(5, r0, r1)                                              \
    MEM_L1I_TAP_2(10, r0, r1) MEM_L1I_TAP_2(15, r0, r1)                                            \
    MEM_L1I_TAP_2(4, r0, r1) MEM_L1I_TAP_2(9, r0, r1)                                              \
    MEM_L1I_TAP_2(14, r0, r1) MEM_L1I_TAP_2(3, r0, r1)                                             \
    MEM_L1I_TAP_2(8, r0, r1) MEM_L1I_TAP_2(13, r0, r1)                                             \
    MEM_L1I_TAP_2(2, r0, r1) MEM_L1I_TAP_2(7, r0, r1)                                              \
    MEM_L1I_TAP_2(12, r0, r1) MEM_L1I_TAP_2(1, r0, r1)                                             \
    MEM_L1I_TAP_2(6, r0, r1) MEM_L1I_TAP_2(11, r0, r1)

#define MEM_L1I_CALL_3(r0, r1, r2)                                                                 \
    MEM_L1I_TAP_3(0, r0, r1, r2) MEM_L1I_TAP_3(5, r0, r1, r2)                                      \
    MEM_L1I_TAP_3(10, r0, r1, r2) MEM_L1I_TAP_3(15, r0, r1, r2)                                    \
    MEM_L1I_TAP_3(4, r0, r1, r2) MEM_L1I_TAP_3(9, r0, r1, r2)                                      \
    MEM_L1I_TAP_3(14, r0, r1, r2) MEM_L1I_TAP_3(3, r0, r1, r2)                                     \
    MEM_L1I_TAP_3(8, r0, r1, r2) MEM_L1I_TAP_3(13, r0, r1, r2)                                     \
    MEM_L1I_TAP_3(2, r0, r1, r2) MEM_L1I_TAP_3(7, r0, r1, r2)                                      \
    MEM_L1I_TAP_3(12, r0, r1, r2) MEM_L1I_TAP_3(1, r0, r1, r2)                                     \
    MEM_L1I_TAP_3(6, r0, r1, r2) MEM_L1I_TAP_3(11, r0, r1, r2)

#define MEM_L1I_CALL_4ROWS(r0, r1, r2, r3)                                                         \
    MEM_L1I_TAP_4(0, r0, r1, r2, r3) MEM_L1I_TAP_4(5, r0, r1, r2, r3)                              \
    MEM_L1I_TAP_4(10, r0, r1, r2, r3) MEM_L1I_TAP_4(15, r0, r1, r2, r3)                            \
    MEM_L1I_TAP_4(4, r0, r1, r2, r3) MEM_L1I_TAP_4(9, r0, r1, r2, r3)                              \
    MEM_L1I_TAP_4(14, r0, r1, r2, r3) MEM_L1I_TAP_4(3, r0, r1, r2, r3)                             \
    MEM_L1I_TAP_4(8, r0, r1, r2, r3) MEM_L1I_TAP_4(13, r0, r1, r2, r3)                             \
    MEM_L1I_TAP_4(2, r0, r1, r2, r3) MEM_L1I_TAP_4(7, r0, r1, r2, r3)                              \
    MEM_L1I_TAP_4(12, r0, r1, r2, r3) MEM_L1I_TAP_4(1, r0, r1, r2, r3)                             \
    MEM_L1I_TAP_4(6, r0, r1, r2, r3) MEM_L1I_TAP_4(11, r0, r1, r2, r3)

/* 1 KiB and 2 KiB keep their dedicated short permutations. */
#define MEM_L1I_CALL_4CHUNKS(r0)                                                                   \
    MEM_L1I_TAP_1(0, r0) MEM_L1I_TAP_1(2, r0) MEM_L1I_TAP_1(1, r0) MEM_L1I_TAP_1(3, r0)

#define MEM_L1I_CALL_8CHUNKS(r0)                                                                   \
    MEM_L1I_TAP_1(0, r0) MEM_L1I_TAP_1(5, r0) MEM_L1I_TAP_1(2, r0) MEM_L1I_TAP_1(7, r0)            \
    MEM_L1I_TAP_1(4, r0) MEM_L1I_TAP_1(1, r0) MEM_L1I_TAP_1(6, r0) MEM_L1I_TAP_1(3, r0)

#define MEM_L1I_DRV(tag, body)                                                                     \
    static PAL_NOINLINE uint64_t mem_l1i_drv_##tag(uint64_t iters)                                 \
    {                                                                                              \
        uintptr_t acc = (uintptr_t)0x9e3779b9u;                                                    \
        uint64_t i = 0u;                                                                           \
                                                                                                   \
        for (i = 0u; i < iters; i++) {                                                             \
            body                                                                                   \
        }                                                                                          \
        PAL_BARRIER();                                                                             \
        g_mem_sink = (uint64_t)acc;                                                                \
        return (uint64_t)acc;                                                                      \
    }

MEM_L1I_DRV(1k, MEM_L1I_CALL_4CHUNKS(0))

MEM_L1I_DRV(2k, MEM_L1I_CALL_8CHUNKS(0))

MEM_L1I_DRV(4k, MEM_L1I_CALL_1(0))

MEM_L1I_DRV(8k, MEM_L1I_CALL_2(0, 1))

MEM_L1I_DRV(12k, MEM_L1I_CALL_3(0, 1, 2))

MEM_L1I_DRV(16k, MEM_L1I_CALL_4ROWS(0, 1, 2, 3))

MEM_L1I_DRV(20k,
            MEM_L1I_CALL_3(0, 2, 4)
            MEM_L1I_CALL_2(1, 3))

MEM_L1I_DRV(24k,
            MEM_L1I_CALL_3(0, 2, 4)
            MEM_L1I_CALL_3(1, 3, 5))

MEM_L1I_DRV(32k,
            MEM_L1I_CALL_4ROWS(0, 2, 4, 6)
            MEM_L1I_CALL_4ROWS(1, 3, 5, 7))

MEM_L1I_DRV(48k,
            MEM_L1I_CALL_4ROWS(0, 3, 6, 9)
            MEM_L1I_CALL_4ROWS(1, 4, 7, 10)
            MEM_L1I_CALL_4ROWS(2, 5, 8, 11))

MEM_L1I_DRV(64k,
            MEM_L1I_CALL_4ROWS(0, 4, 8, 12)
            MEM_L1I_CALL_4ROWS(1, 5, 9, 13)
            MEM_L1I_CALL_4ROWS(2, 6, 10, 14)
            MEM_L1I_CALL_4ROWS(3, 7, 11, 15))

MEM_L1I_DRV(96k,
            MEM_L1I_CALL_4ROWS(0, 6, 12, 18)
            MEM_L1I_CALL_4ROWS(1, 7, 13, 19)
            MEM_L1I_CALL_4ROWS(2, 8, 14, 20)
            MEM_L1I_CALL_4ROWS(3, 9, 15, 21)
            MEM_L1I_CALL_4ROWS(4, 10, 16, 22)
            MEM_L1I_CALL_4ROWS(5, 11, 17, 23))

MEM_L1I_DRV(128k,
            MEM_L1I_CALL_4ROWS(0, 8, 16, 24)
            MEM_L1I_CALL_4ROWS(1, 9, 17, 25)
            MEM_L1I_CALL_4ROWS(2, 10, 18, 26)
            MEM_L1I_CALL_4ROWS(3, 11, 19, 27)
            MEM_L1I_CALL_4ROWS(4, 12, 20, 28)
            MEM_L1I_CALL_4ROWS(5, 13, 21, 29)
            MEM_L1I_CALL_4ROWS(6, 14, 22, 30)
            MEM_L1I_CALL_4ROWS(7, 15, 23, 31))

MEM_L1I_DRV(192k,
            MEM_L1I_CALL_4ROWS(0, 12, 24, 36)
            MEM_L1I_CALL_4ROWS(1, 13, 25, 37)
            MEM_L1I_CALL_4ROWS(2, 14, 26, 38)
            MEM_L1I_CALL_4ROWS(3, 15, 27, 39)
            MEM_L1I_CALL_4ROWS(4, 16, 28, 40)
            MEM_L1I_CALL_4ROWS(5, 17, 29, 41)
            MEM_L1I_CALL_4ROWS(6, 18, 30, 42)
            MEM_L1I_CALL_4ROWS(7, 19, 31, 43)
            MEM_L1I_CALL_4ROWS(8, 20, 32, 44)
            MEM_L1I_CALL_4ROWS(9, 21, 33, 45)
            MEM_L1I_CALL_4ROWS(10, 22, 34, 46)
            MEM_L1I_CALL_4ROWS(11, 23, 35, 47))

MEM_L1I_DRV(256k,
            MEM_L1I_CALL_4ROWS(0, 16, 32, 48)
            MEM_L1I_CALL_4ROWS(1, 17, 33, 49)
            MEM_L1I_CALL_4ROWS(2, 18, 34, 50)
            MEM_L1I_CALL_4ROWS(3, 19, 35, 51)
            MEM_L1I_CALL_4ROWS(4, 20, 36, 52)
            MEM_L1I_CALL_4ROWS(5, 21, 37, 53)
            MEM_L1I_CALL_4ROWS(6, 22, 38, 54)
            MEM_L1I_CALL_4ROWS(7, 23, 39, 55)
            MEM_L1I_CALL_4ROWS(8, 24, 40, 56)
            MEM_L1I_CALL_4ROWS(9, 25, 41, 57)
            MEM_L1I_CALL_4ROWS(10, 26, 42, 58)
            MEM_L1I_CALL_4ROWS(11, 27, 43, 59)
            MEM_L1I_CALL_4ROWS(12, 28, 44, 60)
            MEM_L1I_CALL_4ROWS(13, 29, 45, 61)
            MEM_L1I_CALL_4ROWS(14, 30, 46, 62)
            MEM_L1I_CALL_4ROWS(15, 31, 47, 63))

MEM_L1I_DRV(320k,
            MEM_L1I_CALL_4ROWS(0, 20, 40, 60)
            MEM_L1I_CALL_4ROWS(1, 21, 41, 61)
            MEM_L1I_CALL_4ROWS(2, 22, 42, 62)
            MEM_L1I_CALL_4ROWS(3, 23, 43, 63)
            MEM_L1I_CALL_4ROWS(4, 24, 44, 64)
            MEM_L1I_CALL_4ROWS(5, 25, 45, 65)
            MEM_L1I_CALL_4ROWS(6, 26, 46, 66)
            MEM_L1I_CALL_4ROWS(7, 27, 47, 67)
            MEM_L1I_CALL_4ROWS(8, 28, 48, 68)
            MEM_L1I_CALL_4ROWS(9, 29, 49, 69)
            MEM_L1I_CALL_4ROWS(10, 30, 50, 70)
            MEM_L1I_CALL_4ROWS(11, 31, 51, 71)
            MEM_L1I_CALL_4ROWS(12, 32, 52, 72)
            MEM_L1I_CALL_4ROWS(13, 33, 53, 73)
            MEM_L1I_CALL_4ROWS(14, 34, 54, 74)
            MEM_L1I_CALL_4ROWS(15, 35, 55, 75)
            MEM_L1I_CALL_4ROWS(16, 36, 56, 76)
            MEM_L1I_CALL_4ROWS(17, 37, 57, 77)
            MEM_L1I_CALL_4ROWS(18, 38, 58, 78)
            MEM_L1I_CALL_4ROWS(19, 39, 59, 79))

MEM_L1I_DRV(384k,
            MEM_L1I_CALL_4ROWS(0, 24, 48, 72)
            MEM_L1I_CALL_4ROWS(1, 25, 49, 73)
            MEM_L1I_CALL_4ROWS(2, 26, 50, 74)
            MEM_L1I_CALL_4ROWS(3, 27, 51, 75)
            MEM_L1I_CALL_4ROWS(4, 28, 52, 76)
            MEM_L1I_CALL_4ROWS(5, 29, 53, 77)
            MEM_L1I_CALL_4ROWS(6, 30, 54, 78)
            MEM_L1I_CALL_4ROWS(7, 31, 55, 79)
            MEM_L1I_CALL_4ROWS(8, 32, 56, 80)
            MEM_L1I_CALL_4ROWS(9, 33, 57, 81)
            MEM_L1I_CALL_4ROWS(10, 34, 58, 82)
            MEM_L1I_CALL_4ROWS(11, 35, 59, 83)
            MEM_L1I_CALL_4ROWS(12, 36, 60, 84)
            MEM_L1I_CALL_4ROWS(13, 37, 61, 85)
            MEM_L1I_CALL_4ROWS(14, 38, 62, 86)
            MEM_L1I_CALL_4ROWS(15, 39, 63, 87)
            MEM_L1I_CALL_4ROWS(16, 40, 64, 88)
            MEM_L1I_CALL_4ROWS(17, 41, 65, 89)
            MEM_L1I_CALL_4ROWS(18, 42, 66, 90)
            MEM_L1I_CALL_4ROWS(19, 43, 67, 91)
            MEM_L1I_CALL_4ROWS(20, 44, 68, 92)
            MEM_L1I_CALL_4ROWS(21, 45, 69, 93)
            MEM_L1I_CALL_4ROWS(22, 46, 70, 94)
            MEM_L1I_CALL_4ROWS(23, 47, 71, 95))

MEM_L1I_DRV(512k,
            MEM_L1I_CALL_4ROWS(0, 32, 64, 96)
            MEM_L1I_CALL_4ROWS(1, 33, 65, 97)
            MEM_L1I_CALL_4ROWS(2, 34, 66, 98)
            MEM_L1I_CALL_4ROWS(3, 35, 67, 99)
            MEM_L1I_CALL_4ROWS(4, 36, 68, 100)
            MEM_L1I_CALL_4ROWS(5, 37, 69, 101)
            MEM_L1I_CALL_4ROWS(6, 38, 70, 102)
            MEM_L1I_CALL_4ROWS(7, 39, 71, 103)
            MEM_L1I_CALL_4ROWS(8, 40, 72, 104)
            MEM_L1I_CALL_4ROWS(9, 41, 73, 105)
            MEM_L1I_CALL_4ROWS(10, 42, 74, 106)
            MEM_L1I_CALL_4ROWS(11, 43, 75, 107)
            MEM_L1I_CALL_4ROWS(12, 44, 76, 108)
            MEM_L1I_CALL_4ROWS(13, 45, 77, 109)
            MEM_L1I_CALL_4ROWS(14, 46, 78, 110)
            MEM_L1I_CALL_4ROWS(15, 47, 79, 111)
            MEM_L1I_CALL_4ROWS(16, 48, 80, 112)
            MEM_L1I_CALL_4ROWS(17, 49, 81, 113)
            MEM_L1I_CALL_4ROWS(18, 50, 82, 114)
            MEM_L1I_CALL_4ROWS(19, 51, 83, 115)
            MEM_L1I_CALL_4ROWS(20, 52, 84, 116)
            MEM_L1I_CALL_4ROWS(21, 53, 85, 117)
            MEM_L1I_CALL_4ROWS(22, 54, 86, 118)
            MEM_L1I_CALL_4ROWS(23, 55, 87, 119)
            MEM_L1I_CALL_4ROWS(24, 56, 88, 120)
            MEM_L1I_CALL_4ROWS(25, 57, 89, 121)
            MEM_L1I_CALL_4ROWS(26, 58, 90, 122)
            MEM_L1I_CALL_4ROWS(27, 59, 91, 123)
            MEM_L1I_CALL_4ROWS(28, 60, 92, 124)
            MEM_L1I_CALL_4ROWS(29, 61, 93, 125)
            MEM_L1I_CALL_4ROWS(30, 62, 94, 126)
            MEM_L1I_CALL_4ROWS(31, 63, 95, 127))

/* clang-format on */

typedef uint64_t (*mem_l1i_fn_t)(uint64_t iters);

typedef struct mem_l1i_case_t {
    size_t bytes;
    uint64_t ops_per_iter;
    mem_l1i_fn_t fn;
} mem_l1i_case_t;

static const mem_l1i_case_t MEM_L1I_CASES[MEM_L1I_POINTS] = {
    {1024u, UINT64_C(240), mem_l1i_drv_1k},       {2048u, UINT64_C(480), mem_l1i_drv_2k},
    {4096u, UINT64_C(960), mem_l1i_drv_4k},       {8192u, UINT64_C(1920), mem_l1i_drv_8k},
    {12288u, UINT64_C(2880), mem_l1i_drv_12k},    {16384u, UINT64_C(3840), mem_l1i_drv_16k},
    {20480u, UINT64_C(4800), mem_l1i_drv_20k},    {24576u, UINT64_C(5760), mem_l1i_drv_24k},
    {32768u, UINT64_C(7680), mem_l1i_drv_32k},    {49152u, UINT64_C(11520), mem_l1i_drv_48k},
    {65536u, UINT64_C(15360), mem_l1i_drv_64k},   {98304u, UINT64_C(23040), mem_l1i_drv_96k},
    {131072u, UINT64_C(30720), mem_l1i_drv_128k}, {196608u, UINT64_C(46080), mem_l1i_drv_192k},
    {262144u, UINT64_C(61440), mem_l1i_drv_256k}, {327680u, UINT64_C(76800), mem_l1i_drv_320k},
    {393216u, UINT64_C(92160), mem_l1i_drv_384k}, {524288u, UINT64_C(122880), mem_l1i_drv_512k},
};

static double mem_l1i_sample(mem_l1i_fn_t fn, uint64_t ops_per_iter, uint32_t batch_ms)
{
    const uint64_t batch_ns = (uint64_t)batch_ms * UINT64_C(1000000);
    uint64_t chunk_iters = MEM_L1I_TARGET_CHUNK_OPS / ops_per_iter;
    uint64_t total_ops = 0u;
    uint64_t begin = 0u;
    uint64_t deadline = 0u;
    uint64_t end = 0u;

    if (chunk_iters == 0u) {
        chunk_iters = 1u;
    }

    begin = pal_now_ns();
    deadline = begin + batch_ns;
    for (;;) {
        g_mem_sink = fn(chunk_iters);
        total_ops += chunk_iters * ops_per_iter;
        if (pal_now_ns() >= deadline) {
            break;
        }
    }
    end = pal_now_ns();
    return lb_bench_ns_per_op(begin, end, total_ops) * (double)MEM_L1I_OPS_PER_LINE;
}

static bool mem_l1i_classify_steps(const stats_steps_t *steps, size_t *uop_bytes_out,
                                   size_t *l1i_bytes_out, double *l1i_ns_out)
{
    size_t uop_bytes = 0u;
    size_t l1i_bytes = 0u;
    double l1i_ns = 0.0;

    if (steps == NULL || steps->count == 0u) {
        return false;
    }

    /*
     * A uop-cache exit is a moderate 1.12x..1.65x rise. A much sharper jump at
     * a small working set is the real L1i overflow of a core without a uop
     * cache, so it must become the L1i estimate instead of the uop cache.
     */
    if (steps->count >= 2u && steps->items[0].x <= MEM_L1I_UOP_MAX_BYTES &&
        steps->items[0].ratio <= MEM_L1I_UOP_MAX_RATIO &&
        steps->items[1].x_upper <= MEM_L1I_MAX_BYTES) {
        uop_bytes = steps->items[0].x;
        l1i_bytes = steps->items[1].x;
        l1i_ns = steps->items[1].lower_ns;
    } else if (steps->items[0].x <= (size_t)12288u && steps->items[0].ratio <= 1.50) {
        /*
         * A moderate step at <= 12 KiB (alone, or paired with an L2 step past
         * MEM_L1I_MAX_BYTES) is the uop-cache exit before L1i->L2 was
         * resolved, not an L1i capacity of 8..12 KiB.
         * Report only the uop-cache hint and leave L1i undetected.
         */
        uop_bytes = steps->items[0].x;
        l1i_bytes = 0u;
        l1i_ns = 0.0;
    } else {
        l1i_bytes = steps->items[0].x;
        l1i_ns = steps->items[0].lower_ns;
    }

    if (uop_bytes_out != NULL) {
        *uop_bytes_out = uop_bytes;
    }
    if (l1i_bytes_out != NULL) {
        *l1i_bytes_out = l1i_bytes;
    }
    if (l1i_ns_out != NULL) {
        *l1i_ns_out = l1i_ns;
    }
    return l1i_bytes > 0u;
}

static double mem_l1i_median3(const double *values)
{
    const double a = values[0];
    const double b = values[1];
    const double c = values[2];

    if (((a <= b) && (b <= c)) || ((c <= b) && (b <= a))) {
        return b;
    }
    if (((b <= a) && (a <= c)) || ((c <= a) && (a <= b))) {
        return a;
    }
    return c;
}

/*
 * Median and max/min spread of one three-point window of the smoothed curve.
 * Returns false when the window contains a non-positive value.
 */
static bool mem_l1i_window_stats(const double *values, size_t begin, double *median_out,
                                 double *spread_out)
{
    double min_value = values[begin];
    double max_value = values[begin];
    size_t index = 0u;

    for (index = begin + 1u; index < (begin + MEM_L1I_LOW_NOISE_WINDOW); index++) {
        if (values[index] < min_value) {
            min_value = values[index];
        }
        if (values[index] > max_value) {
            max_value = values[index];
        }
    }
    if (!(min_value > 0.0)) {
        return false;
    }

    *median_out = mem_l1i_median3(values + begin);
    *spread_out = max_value / min_value;
    return true;
}

/*
 * Detect mem l1i levels. stats_detect_steps() owns large, noisy cache steps;
 * when it finds nothing, look for stable low-noise transitions such as the
 * uop-cache-to-L1i and L1i-to-L2 steps of a desktop Intel core. Candidates
 * must sit between two low-spread windows, rise by at least 15 percent and
 * 0.05 ns, and the tail of the sweep must stay above the lower plateau. A
 * single transition point between two plateaus may be skipped so one outlier
 * at the uop-cache overflow does not hide both steps.
 */
static lb_status_t mem_l1i_find_low_noise_steps(const size_t *bytes, const double *p10_ns,
                                                size_t count, stats_steps_t *steps)
{
    double *smoothed = NULL;
    size_t last_edge = 0u;
    size_t index = 0u;
    lb_status_t status = LB_STATUS_INVALID_ARG;

    if (count > SIZE_MAX / sizeof(*smoothed)) {
        return LB_STATUS_NOMEM;
    }

    smoothed = malloc(count * sizeof(*smoothed));
    if (smoothed == NULL) {
        return LB_STATUS_NOMEM;
    }
    status = stats_smooth_median3(p10_ns, count, smoothed);
    if (status != LB_STATUS_OK) {
        free(smoothed);
        return status;
    }

    for (index = MEM_L1I_LOW_NOISE_WINDOW; (index + MEM_L1I_LOW_NOISE_WINDOW) <= count; index++) {
        size_t upper_start = index;
        double lower = 0.0;
        double upper = 0.0;
        double spread_low = 0.0;
        double spread_high = 0.0;

        if (!mem_l1i_window_stats(smoothed, index - MEM_L1I_LOW_NOISE_WINDOW, &lower,
                                  &spread_low)) {
            continue;
        }
        if ((smoothed[index] > (lower * MEM_L1I_LOW_NOISE_SKIP_RATIO)) &&
            ((index + MEM_L1I_LOW_NOISE_WINDOW) < count) &&
            (smoothed[index + 1u] > (smoothed[index] * MEM_L1I_LOW_NOISE_SKIP_RATIO))) {
            upper_start = index + 1u;
        }
        if (!mem_l1i_window_stats(smoothed, upper_start, &upper, &spread_high)) {
            continue;
        }
        if (spread_low > MEM_L1I_LOW_NOISE_SPREAD_MAX ||
            spread_high > MEM_L1I_LOW_NOISE_SPREAD_MAX) {
            continue;
        }
        if (upper < (lower * MEM_L1I_LOW_NOISE_RATIO_MIN)) {
            continue;
        }
        if ((upper - lower) < MEM_L1I_LOW_NOISE_JUMP_NS) {
            continue;
        }
        if (p10_ns[count - 1u] < (lower * MEM_L1I_LOW_NOISE_SUSTAIN_RATIO) ||
            p10_ns[count - 2u] < (lower * MEM_L1I_LOW_NOISE_SUSTAIN_RATIO)) {
            continue;
        }

        if (steps->count > 0u && (index - last_edge) <= MEM_L1I_LOW_NOISE_MERGE_POINTS) {
            stats_step_t *const previous = &steps->items[steps->count - 1u];

            previous->x_upper = bytes[upper_start];
            previous->upper_ns = upper;
            previous->ratio = previous->upper_ns / previous->lower_ns;
            last_edge = index;
            if (upper_start != index) {
                index = upper_start;
            }
            continue;
        }
        if (steps->count >= STATS_MAX_STEPS) {
            break;
        }
        {
            stats_step_t *const step = &steps->items[steps->count];

            step->x_lower = bytes[index - 1u];
            step->x_upper = bytes[upper_start];
            step->x = step->x_lower;
            step->lower_ns = lower;
            step->upper_ns = upper;
            step->ratio = upper / lower;
        }
        last_edge = index;
        steps->count++;
        if (upper_start != index) {
            index = upper_start;
        }
    }

    free(smoothed);
    return LB_STATUS_OK;
}

static lb_status_t mem_l1i_find_steps(const size_t *bytes, const double *p10_ns, size_t count,
                                      stats_steps_t *steps)
{
    lb_status_t status = LB_STATUS_INVALID_ARG;

    if (steps == NULL) {
        return LB_STATUS_INVALID_ARG;
    }

    status = stats_detect_steps(bytes, p10_ns, count, steps);
    if (status != LB_STATUS_OK || steps->count > 0u ||
        count < ((size_t)2u * MEM_L1I_LOW_NOISE_WINDOW)) {
        return status;
    }
    return mem_l1i_find_low_noise_steps(bytes, p10_ns, count, steps);
}

bool mem_l1i_detect(const size_t *bytes, const double *ns_per_line, size_t count,
                    size_t *uop_bytes_out, size_t *l1i_bytes_out, double *l1i_ns_out)
{
    stats_steps_t steps = {0};
    lb_status_t status = LB_STATUS_INVALID_ARG;

    if (uop_bytes_out != NULL) {
        *uop_bytes_out = 0u;
    }
    if (l1i_bytes_out != NULL) {
        *l1i_bytes_out = 0u;
    }
    if (l1i_ns_out != NULL) {
        *l1i_ns_out = 0.0;
    }
    if (bytes == NULL || ns_per_line == NULL || count < 4u) {
        return false;
    }

    status = mem_l1i_find_steps(bytes, ns_per_line, count, &steps);
    if (status != LB_STATUS_OK) {
        return false;
    }
    return mem_l1i_classify_steps(&steps, uop_bytes_out, l1i_bytes_out, l1i_ns_out);
}

static void mem_l1i_print_summary(const lb_cfg_t *cfg, uint64_t l1i_hint, size_t uop_bytes,
                                  size_t l1i_bytes, double l1i_ns, bool l1i_hint_mismatch)
{
    tty_blank(cfg);
    if (l1i_hint > 0u) {
        char hint_str[LB_NAME_MAX] = {0};

        (void)tty_format_bytes(l1i_hint, hint_str, sizeof(hint_str));
        tty_kv(cfg, "L1i hint", "%s (sysfs/sysctl, advisory only)", hint_str);
    }
    if (uop_bytes > 0u) {
        char uop_str[LB_NAME_MAX] = {0};

        (void)tty_format_bytes((uint64_t)uop_bytes, uop_str, sizeof(uop_str));
        tty_kv(cfg, "uop-cache est.", "~%s", uop_str);
    }
    if (l1i_bytes > 0u) {
        char l1i_str[LB_NAME_MAX] = {0};

        (void)tty_format_bytes((uint64_t)l1i_bytes, l1i_str, sizeof(l1i_str));
        tty_kv(cfg, "L1i est.", "~%s (%.2f ns/line)", l1i_str, l1i_ns);
    } else if (l1i_hint_mismatch) {
        tty_kv(cfg, "L1i est.", "not detected (hint mismatch; uop-cache only)");
    } else {
        tty_kv(cfg, "L1i est.", "not detected");
    }
    tty_blank(cfg);
}

static void mem_l1i_publish_quality(double drift, size_t uop_bytes, size_t l1i_bytes,
                                    bool l1i_hint_mismatch)
{
    lb_passport_t *passport = lb_passport_mutable();

    if (l1i_bytes > 0u) {
        lb_passport_set_quality(&passport->quality.l1i,
                                (drift < -10.0) ? LB_QUALITY_NOISY : LB_QUALITY_OK,
                                (drift < -10.0) ? "dvfs_drift" : "measured");
    } else if (l1i_hint_mismatch) {
        lb_passport_set_quality(&passport->quality.l1i, LB_QUALITY_NOT_DETECTED,
                                (uop_bytes > 0u) ? "uop_cache_only" : "l1i_hint_mismatch");
    } else {
        lb_passport_set_quality(&passport->quality.l1i, LB_QUALITY_NOT_DETECTED,
                                (uop_bytes > 0u) ? "uop_cache_only" : "flat_or_noisy");
    }
}

lb_status_t mem_l1i_run(const lb_cfg_t *cfg)
{
    stats_series_t *series = NULL;
    stats_steps_t steps = {0};
    double samples[MEM_L1I_SAMPLES] = {0.0};
    const char *level_names[MEM_L1I_MAX_LEVELS] = {"L1i", "L2", "L3"};
    size_t level_count = 2u;
    size_t uop_bytes = 0u;
    size_t l1i_bytes = 0u;
    double l1i_ns = 0.0;
    uint64_t l1i_hint = 0u;
    bool l1i_hint_mismatch = false;
    uint32_t batch_ms = 0u;
    uint64_t baseline = 0u;
    double drift = 0.0;
    size_t point = 0u;
    lb_status_t status = LB_STATUS_NOMEM;

    if (cfg == NULL) {
        return LB_STATUS_INVALID_ARG;
    }

    batch_ms = lb_bench_batch_ms(cfg, MEM_FAST_BATCH_MS);
    lb_bench_apply_runtime(cfg);
    l1i_hint = pal_l1i_cache_bytes_hint(cfg->cpu_id);
    lb_passport_mutable()->measurement.l1i_hint_bytes = l1i_hint;

    series = stats_series_create("mem l1i", MEM_L1I_POINTS);
    if (series == NULL) {
        return LB_STATUS_NOMEM;
    }

    tty_section(cfg, "Instruction cache");
    tty_kv(cfg, "Code footprint", "1 KiB .. 512 KiB (permuted, 6 chains)");
    tty_kv(cfg, "Metric", "ns per 64 B line (15 ops)");
    tty_kv(cfg, "Batch / samples", "%" PRIu32 " ms / %u", batch_ms, MEM_L1I_SAMPLES);
    tty_blank(cfg);

    baseline = stats_canary_baseline(LB_BENCH_CANARY_MS);

    for (point = 0u; point < MEM_L1I_POINTS; point++) {
        const mem_l1i_case_t *entry = &MEM_L1I_CASES[point];
        size_t sample = 0u;

        g_mem_sink = entry->fn(1u);
        for (sample = 0u; sample < MEM_L1I_SAMPLES; sample++) {
            samples[sample] = mem_l1i_sample(entry->fn, entry->ops_per_iter, batch_ms);
        }
        lb_bench_cool(cfg);

        status = stats_series_push(series, entry->bytes, samples, MEM_L1I_SAMPLES);
        if (status != LB_STATUS_OK) {
            goto cleanup;
        }
    }

    {
        size_t bytes[MEM_L1I_POINTS] = {0u};
        double p10_ns[MEM_L1I_POINTS] = {0.0};
        size_t index = 0u;
        size_t count = stats_series_count(series);

        if (count > MEM_L1I_POINTS) {
            count = MEM_L1I_POINTS;
        }
        for (index = 0u; index < count; index++) {
            stats_point_summary_t summary = {0};

            status = stats_series_summary(series, index, &summary);
            if (status != LB_STATUS_OK) {
                goto cleanup;
            }
            bytes[index] = summary.x;
            p10_ns[index] = summary.p10_ns;
        }
        status = mem_l1i_find_steps(bytes, p10_ns, count, &steps);
        if (status != LB_STATUS_OK) {
            goto cleanup;
        }
    }

    if (mem_l1i_classify_steps(&steps, &uop_bytes, &l1i_bytes, &l1i_ns)) {
        if (l1i_hint > 0u) {
            const double ratio = (double)l1i_bytes / (double)l1i_hint;

            if (ratio < MEM_L1I_HINT_MIN_RATIO || ratio > MEM_L1I_HINT_MAX_RATIO) {
                /*
                 * A measured 8..49 KiB step on a 32 KiB L1i (or a 192 KiB step
                 * on a 128 KiB L1i) is the uop cache or a neighbouring level,
                 * not the instruction cache. Publish an explicit
                 * uop_cache_only/not_detected result instead of a false size.
                 */
                l1i_hint_mismatch = true;
                l1i_bytes = 0u;
                l1i_ns = 0.0;
            }
        }
    }
    if (l1i_bytes > 0u) {
        lb_passport_mutable()->l1i_bytes = (uint64_t)l1i_bytes;
        lb_passport_mutable()->l1i_ns = l1i_ns;
        if (uop_bytes > 0u) {
            level_names[0] = "uop-cache";
            level_names[1] = "L1i";
            level_names[2] = "L2";
            level_count = 3u;
        }
    }

    status = tty_plot_series_ex(cfg, series, &steps, level_names, level_count, 0u, false);
    if (status != LB_STATUS_OK) {
        goto cleanup;
    }

    mem_l1i_print_summary(cfg, l1i_hint, uop_bytes, l1i_bytes, l1i_ns, l1i_hint_mismatch);
    drift = lb_bench_canary_finish_drift(cfg, baseline, true);
    mem_l1i_publish_quality(drift, uop_bytes, l1i_bytes, l1i_hint_mismatch);
    status = LB_STATUS_OK;

cleanup:
    stats_series_free(series);
    return status;
}
