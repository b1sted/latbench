/* SPDX-License-Identifier: GPL-3.0 */

#include "bench_common.h"

#include <inttypes.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#include "bench.h"
#include "pal/compiler.h"
#include "pal/pal.h"
#include "passport.h"
#include "stats.h"
#include "tty.h"
#include "types.h"
#include "util.h"

#define LB_BENCH_CHASE_CHUNK 64u
#define LB_BENCH_CHASE_UNROLL 8u

/* Result sink for shared pointer-chase loops. */
static volatile uint64_t g_lb_bench_sink = 0u;

static const char *lb_bench_status_name(lb_status_t status)
{
    switch (status) {
    case LB_STATUS_OK:
        return "ok";
    case LB_STATUS_ERROR:
        return "error";
    case LB_STATUS_INVALID_ARG:
        return "invalid-arg";
    case LB_STATUS_NOMEM:
        return "nomem";
    case LB_STATUS_IO:
        return "io";
    case LB_STATUS_UNSUPPORTED:
        return "unsupported";
    default:
        return "unknown";
    }
}

void lb_bench_apply_runtime(const lb_cfg_t *cfg)
{
    if (cfg == NULL || cfg->runtime_applied) {
        return;
    }

    if (cfg->cpu_id >= 0) {
        const lb_status_t status = pal_pin_cpu(cfg->cpu_id);

        if (status != LB_STATUS_OK) {
            tty_warn("CPU pinning to %" PRId32 " was not applied (%s)", cfg->cpu_id,
                     lb_bench_status_name(status));
        }
    }

    if (cfg->qos_set) {
        const lb_status_t status = pal_set_qos(cfg->qos_perf);

        if (status != LB_STATUS_OK) {
            tty_warn("QoS request '%s' was not applied (%s)", cfg->qos_perf ? "perf" : "bg",
                     lb_bench_status_name(status));
        }
    }
}

size_t lb_bench_arena_cap(const lb_cfg_t *cfg, uint64_t limit_bytes, bool reserve_indices)
{
    uint64_t budget = 0u;

    if (cfg == NULL) {
        return 0u;
    }

    budget = pal_safe_max_mem_bytes((uint64_t)cfg->max_mem_mb);
    if (budget == 0u) {
        budget = LB_BENCH_FALLBACK_BUDGET_BYTES;
    }
    if (reserve_indices) {
        /* Leave one ninth of the budget for Sattolo/permutation arrays. */
        budget = (budget / 9u) * 8u;
    }
    if (budget > limit_bytes) {
        budget = limit_bytes;
    }
#if SIZE_MAX < UINT64_MAX
    if (budget > (uint64_t)SIZE_MAX) {
        budget = (uint64_t)SIZE_MAX;
    }
#endif
    return (size_t)budget;
}

size_t lb_bench_working_set_bytes(const lb_cfg_t *cfg, uint64_t default_cap_bytes,
                                  uint32_t llc_mult, bool reserve_indices)
{
    uint64_t limit = default_cap_bytes;

    if (cfg == NULL) {
        return 0u;
    }

    if (cfg->max_mem_mb > 0u) {
        const uint64_t requested = (uint64_t)cfg->max_mem_mb * UINT64_C(1024) * UINT64_C(1024);

        if (requested > limit) {
            limit = requested;
        }
    } else if (llc_mult > 0u) {
        const uint64_t l3_hint = pal_l3_cache_bytes_hint(cfg->cpu_id);
        const uint64_t l2_hint = pal_l2_cache_bytes_hint(cfg->cpu_id);
        const uint64_t hint = (l3_hint > 0u) ? l3_hint : l2_hint;

        if (hint > 0u) {
            uint64_t scaled = UINT64_MAX;

            if (hint <= (UINT64_MAX / (uint64_t)llc_mult)) {
                scaled = hint * (uint64_t)llc_mult;
            }
            if (scaled > limit) {
                limit = scaled;
            }
        }
    }
    return lb_bench_arena_cap(cfg, limit, reserve_indices);
}

uint32_t lb_bench_arena_flags(const lb_cfg_t *cfg)
{
    if (cfg == NULL) {
        return PAL_MEM_NO_THP;
    }
    return cfg->no_thp ? PAL_MEM_NO_THP : PAL_MEM_THP;
}

void lb_bench_cool(const lb_cfg_t *cfg)
{
    if (cfg != NULL && cfg->cool_ms > 0u) {
        pal_sleep_ms(cfg->cool_ms);
    }
}

double lb_bench_canary_finish_drift(const lb_cfg_t *cfg, uint64_t baseline, bool warn_drift)
{
    const uint64_t after = stats_canary_measure(LB_BENCH_CANARY_MS);
    const double drift = stats_canary_drift_pct(baseline, after);
    lb_measurement_t *m = &lb_passport_mutable()->measurement;

    if (baseline > 0u) {
        if (!m->have_drift) {
            m->have_drift = true;
            m->drift_min_pct = drift;
            m->drift_max_pct = drift;
        } else {
            if (drift < m->drift_min_pct) {
                m->drift_min_pct = drift;
            }
            if (drift > m->drift_max_pct) {
                m->drift_max_pct = drift;
            }
        }
    }

    if (warn_drift) {
        if (cfg != NULL && !cfg->suppress_drift_warn && drift < -10.0) {
            m->drift_warnings++;
        }
        tty_warn_drift(cfg, drift);
    }
    tty_kv(cfg, "DVFS drift", "%+.1f%%", drift);
    return drift;
}

void lb_bench_canary_finish(const lb_cfg_t *cfg, uint64_t baseline, bool warn_drift)
{
    (void)lb_bench_canary_finish_drift(cfg, baseline, warn_drift);
}

bool lb_bench_check_above_llc(const lb_cfg_t *cfg, size_t arena_bytes, uint32_t mult,
                              lb_metric_quality_t *q_out)
{
    const int32_t cpu = (cfg != NULL) ? cfg->cpu_id : -1;
    const uint64_t l3_hint = pal_l3_cache_bytes_hint(cpu);
    const uint64_t l2_hint = pal_l2_cache_bytes_hint(cpu);
    char arena_buf[32] = {0};
    char hint_buf[32] = {0};
    char reason[LB_LINE_MAX] = {0};

    (void)tty_format_bytes((uint64_t)arena_bytes, arena_buf, sizeof(arena_buf));

    if (l3_hint > 0u && (uint64_t)arena_bytes <= ((uint64_t)mult * l3_hint)) {
        (void)tty_format_bytes(l3_hint, hint_buf, sizeof(hint_buf));
        (void)snprintf(reason, sizeof(reason), "arena %s <= %" PRIu32 "x L3 %s", arena_buf, mult,
                       hint_buf);
        lb_passport_set_quality(q_out, LB_QUALITY_BELOW_L3, reason);
        return false;
    }
    if (l2_hint > 0u && (uint64_t)arena_bytes <= ((uint64_t)mult * l2_hint)) {
        (void)tty_format_bytes(l2_hint, hint_buf, sizeof(hint_buf));
        (void)snprintf(reason, sizeof(reason), "arena %s <= %" PRIu32 "x L2 %s", arena_buf, mult,
                       hint_buf);
        lb_passport_set_quality(q_out, LB_QUALITY_ARENA_TOO_SMALL, reason);
        return false;
    }
    if (l3_hint == 0u && l2_hint == 0u &&
        (uint64_t)arena_bytes < (UINT64_C(8) * UINT64_C(1024) * UINT64_C(1024))) {
        (void)snprintf(reason, sizeof(reason), "arena %s < 8 MiB floor", arena_buf);
        lb_passport_set_quality(q_out, LB_QUALITY_ARENA_TOO_SMALL, reason);
        return false;
    }
    return true;
}

uint32_t lb_bench_batch_ms(const lb_cfg_t *cfg, uint32_t fast_cap_ms)
{
    uint32_t batch = 0u;

    if (cfg == NULL) {
        return 0u;
    }
    batch = cfg->batch_ms;
    if (!cfg->fast || fast_cap_ms == 0u) {
        return batch;
    }
    if (batch == 0u || batch > fast_cap_ms) {
        batch = fast_cap_ms;
    }
    return batch;
}

bool lb_bench_require_page_size(size_t *out)
{
    const size_t page_size = pal_page_size();

    if (page_size == 0u) {
        tty_err("cannot determine the system page size");
        if (out != NULL) {
            *out = 0u;
        }
        return false;
    }
    if (out != NULL) {
        *out = page_size;
    }
    return true;
}

lb_status_t lb_bench_link_strided(void *base, size_t count, size_t stride_bytes, size_t *order,
                                  uint64_t seed)
{
    uint8_t *bytes = base;
    size_t i = 0u;
    lb_status_t status = LB_STATUS_OK;

    if (bytes == NULL || order == NULL || count == 0u || stride_bytes < sizeof(lb_chase_node_t)) {
        return LB_STATUS_INVALID_ARG;
    }

    status = util_sattolo_indices(order, count, seed);
    if (status != LB_STATUS_OK) {
        return status;
    }

    for (i = 0u; i < count; i++) {
        lb_chase_node_t *const node = (lb_chase_node_t *)(void *)(bytes + (i * stride_bytes));
        lb_chase_node_t *const next =
            (lb_chase_node_t *)(void *)(bytes + (order[i] * stride_bytes));

        node->next = next;
    }
    return LB_STATUS_OK;
}

PAL_NOINLINE uint64_t lb_bench_chase_hops(const lb_chase_node_t *start, uint64_t accesses)
{
    const lb_chase_node_t *p = start;
    uint64_t done = 0u;

    while ((done + UINT64_C(8)) <= accesses) {
        LB_UNROLL_8(p = p->next);
        done += UINT64_C(8);
    }
    while (done < accesses) {
        p = p->next;
        done++;
    }

    PAL_BARRIER();
    g_lb_bench_sink = (uint64_t)(uintptr_t)p;
    return g_lb_bench_sink;
}

PAL_NOINLINE void lb_bench_chase_until(const lb_chase_node_t *start, uint64_t deadline,
                                       uint64_t *hops_out)
{
    const lb_chase_node_t *p = start;
    uint64_t total = 0u;

    for (;;) {
        size_t chunk = 0u;

        for (chunk = 0u; chunk < LB_BENCH_CHASE_CHUNK; chunk++) {
            LB_UNROLL_8(p = p->next);
        }
        total += (uint64_t)LB_BENCH_CHASE_CHUNK * (uint64_t)LB_BENCH_CHASE_UNROLL;
        if (pal_now_ns() >= deadline) {
            break;
        }
    }

    PAL_BARRIER();
    g_lb_bench_sink = (uint64_t)(uintptr_t)p;
    if (hops_out != NULL) {
        *hops_out = total;
    }
}

double lb_bench_chase_sample(const lb_chase_node_t *start, uint64_t accesses)
{
    const uint64_t begin = pal_now_ns();
    const uint64_t sink = lb_bench_chase_hops(start, accesses);
    const uint64_t end = pal_now_ns();

    g_lb_bench_sink = sink;
    return lb_bench_ns_per_op(begin, end, accesses);
}

double lb_bench_chase_timed_batch(const lb_chase_node_t *start, uint32_t batch_ms)
{
    const uint64_t begin = pal_now_ns();
    const uint64_t deadline = begin + ((uint64_t)batch_ms * UINT64_C(1000000));
    uint64_t hops = 0u;
    uint64_t end = 0u;

    lb_bench_chase_until(start, deadline, &hops);
    end = pal_now_ns();
    return lb_bench_ns_per_op(begin, end, hops);
}
