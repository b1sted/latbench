/* SPDX-License-Identifier: GPL-3.0 */

#include "bench.h"

#include <inttypes.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#include "bench_common.h"
#include "defs.h"
#include "pal/compiler.h"
#include "pal/pal.h"
#include "passport.h"
#include "stats.h"
#include "tty.h"
#include "types.h"

#define SYS_TIMER_RESOLUTION_ATTEMPTS 1000
#define SYS_TIMER_RESOLUTION_SPIN_LIMIT 1000000u
#define SYS_TIMER_WARMUP_CALLS 1000u
#define SYS_TIMER_OVERHEAD_CALLS 100000u

/* sys throttle: report the sustained-load decay in fixed 500 ms intervals. */
#define SYS_THROTTLE_INTERVAL_MS 500u
#define SYS_THROTTLE_SHORT_INTERVALS 10u
#define SYS_THROTTLE_LONG_INTERVALS 20u

/* sys freq: calibrated 1-cycle dependent integer add chain (64 adds/iter). */
#define SYS_FREQ_OPS_PER_ITER 64u
#define SYS_FREQ_CALIB_MIN_ITERS UINT64_C(4096)
#define SYS_FREQ_CALIB_MAX_ITERS UINT64_C(8388608)
#define SYS_FREQ_CALIB_TARGET_NS UINT64_C(1000000)
#define SYS_FREQ_MAX_ITERS UINT64_C(67108864)
#define SYS_FREQ_DEFAULT_MS 20u
#define SYS_FREQ_FAST_MS 10u
#define SYS_FREQ_REPEATS 5u
#define SYS_FREQ_FAST_REPEATS 3u

#define SYS_FREQ_STEP(x)                                                                           \
    do {                                                                                           \
        (x) += 1u;                                                                                 \
        PAL_KEEP_INT(x);                                                                           \
    } while (0)

static volatile uint64_t g_sys_sink = 0u;

static uint64_t sys_bytes_to_mib(uint64_t bytes)
{
    return bytes / (UINT64_C(1024) * UINT64_C(1024));
}

static void sys_format_bytes_mib(uint64_t bytes, char *out, size_t capacity)
{
    char human[LB_NAME_MAX] = {0};

    if (out == NULL || capacity == 0u) {
        return;
    }

    (void)tty_format_bytes(bytes, human, sizeof(human));
    (void)snprintf(out, capacity, "%s (%" PRIu64 " MiB)", human, sys_bytes_to_mib(bytes));
}

static void sys_format_affinity_qos(const lb_cfg_t *cfg, char *out, size_t capacity)
{
    if (out == NULL || capacity == 0u) {
        return;
    }

    if (cfg->cpu_id >= 0 && cfg->qos_set) {
        (void)snprintf(out, capacity, "CPU %" PRId32 " / QoS %s", cfg->cpu_id,
                       cfg->qos_perf ? "perf" : "bg");
    } else if (cfg->cpu_id >= 0) {
        (void)snprintf(out, capacity, "CPU %" PRId32, cfg->cpu_id);
    } else if (cfg->qos_set) {
        (void)snprintf(out, capacity, "QoS %s", cfg->qos_perf ? "perf" : "bg");
    } else {
        (void)snprintf(out, capacity, "OS default");
    }
}

lb_status_t sys_info_run(const lb_cfg_t *cfg)
{
    char value[LB_LINE_MAX] = {0};
    char selectors[LB_LINE_MAX] = {0};
    uint64_t ram_bytes = 0u;
    uint64_t max_mem_bytes = 0u;
    size_t page_size = 0u;
    uint32_t cpu_count = 0u;

    if (cfg == NULL) {
        return LB_STATUS_INVALID_ARG;
    }

    lb_bench_apply_runtime(cfg);

    page_size = pal_page_size();
    ram_bytes = pal_total_ram_bytes();
    max_mem_bytes = pal_safe_max_mem_bytes((uint64_t)cfg->max_mem_mb);
    cpu_count = pal_cpu_count();

    tty_csv_row(cfg, "module,subtest,metric,value,unit");

    tty_section(cfg, "Platform");
    tty_kv(cfg, "Architecture", "%s", pal_arch_name());
    if (page_size > 0u) {
        (void)tty_format_bytes((uint64_t)page_size, value, sizeof(value));
        tty_kv(cfg, "Page size", "%s (%zu bytes)", value, page_size);
    } else {
        tty_kv(cfg, "Page size", "unknown");
    }
    tty_csv_row(cfg, "sys,info,page_size,%zu,bytes", page_size);

    if (ram_bytes > 0u) {
        sys_format_bytes_mib(ram_bytes, value, sizeof(value));
        tty_kv(cfg, "Physical RAM", "%s", value);
    } else {
        tty_kv(cfg, "Physical RAM", "unknown");
    }
    tty_csv_row(cfg, "sys,info,total_ram,%" PRIu64 ",bytes", ram_bytes);

    tty_kv(cfg, "Logical CPUs", "%" PRIu32, cpu_count);
    tty_csv_row(cfg, "sys,info,cpu_count,%" PRIu32 ",count", cpu_count);

    tty_section(cfg, "Runtime");
    if (cfg->max_mem_mb > 0u) {
        tty_csv_row(cfg, "sys,info,requested_max_mem,%" PRIu32 ",mib", cfg->max_mem_mb);
    }

    if (max_mem_bytes > 0u) {
        sys_format_bytes_mib(max_mem_bytes, value, sizeof(value));
        tty_kv(cfg, "Arena limit", "%s", value);
    } else {
        tty_kv(cfg, "Arena limit", "unknown");
    }
    tty_csv_row(cfg, "sys,info,max_mem,%" PRIu64 ",bytes", max_mem_bytes);

    tty_kv(cfg, "THP policy", "%s", cfg->no_thp ? "no-thp" : "thp");
    tty_csv_row(cfg, "sys,info,thp_policy,%s,policy", cfg->no_thp ? "no-thp" : "thp");

    tty_kv(cfg, "Batch / cool", "%" PRIu32 " ms / %" PRIu32 " ms", cfg->batch_ms, cfg->cool_ms);
    tty_csv_row(cfg, "sys,info,batch_ms,%" PRIu32 ",ms", cfg->batch_ms);
    tty_csv_row(cfg, "sys,info,cool_ms,%" PRIu32 ",ms", cfg->cool_ms);

    sys_format_affinity_qos(cfg, selectors, sizeof(selectors));
    tty_kv(cfg, "Affinity / QoS", "%s", selectors);
    tty_csv_row(cfg, "sys,info,cpu_pin,%s,status",
                cfg->cpu_id >= 0 ? "requested" : "not-requested");
    tty_csv_row(cfg, "sys,info,cpu_id,%" PRId32 ",id", cfg->cpu_id);
    tty_csv_row(cfg, "sys,info,qos_mode,%s,mode",
                cfg->qos_set ? (cfg->qos_perf ? "perf" : "bg") : "none");
    tty_csv_row(cfg, "sys,info,qos_status,%s,status", cfg->qos_set ? "requested" : "not-requested");

    tty_json_printf(cfg, "{\"module\":\"sys\",\"subtest\":\"info\",\"arch\":");
    tty_json_string(cfg, pal_arch_name());
    tty_json_printf(cfg,
                    ",\"page_size\":%zu,\"total_ram\":%" PRIu64 ",\"cpu_count\":%" PRIu32
                    ",\"max_mem\":%" PRIu64 ",\"thp_policy\":\"%s\",\"batch_ms\":%" PRIu32
                    ",\"cool_ms\":%" PRIu32 "}\n",
                    page_size, ram_bytes, cpu_count, max_mem_bytes, cfg->no_thp ? "no-thp" : "thp",
                    cfg->batch_ms, cfg->cool_ms);

    return LB_STATUS_OK;
}

static uint64_t sys_timer_min_step(void)
{
    uint64_t best = 0u;
    int attempt = 0;

    for (attempt = 0; attempt < SYS_TIMER_RESOLUTION_ATTEMPTS; attempt++) {
        const uint64_t start = pal_now_ns();
        uint64_t now = start;
        uint32_t spins = 0u;

        while (now == start && spins < SYS_TIMER_RESOLUTION_SPIN_LIMIT) {
            now = pal_now_ns();
            spins++;
        }
        if (now != start) {
            const uint64_t delta = now - start;

            if (best == 0u || delta < best) {
                best = delta;
            }
        } else if (attempt == 0) {
            /*
             * The clock did not move within the whole spin budget on the very
             * first attempt. Repeating the same million-iteration spin 999
             * more times cannot discover a finer step; stop immediately.
             */
            break;
        }
    }
    return best;
}

static uint64_t sys_timer_measure_overhead(void)
{
    uint64_t last = 0u;
    uint64_t start = 0u;
    uint64_t end = 0u;
    uint32_t i = 0u;

    for (i = 0u; i < SYS_TIMER_WARMUP_CALLS; i++) {
        last = pal_now_ns();
        PAL_BARRIER();
    }
    PAL_KEEP_INT(last);

    start = pal_now_ns();
    for (i = 0u; i < SYS_TIMER_OVERHEAD_CALLS; i++) {
        last = pal_now_ns();
        PAL_BARRIER();
    }
    end = pal_now_ns();
    PAL_KEEP_INT(last);

    return (end >= start) ? (end - start) : 0u;
}

static void sys_format_ns_per_call(uint64_t total_ns, uint32_t calls, char *out, size_t capacity)
{
    uint64_t whole = 0u;
    uint64_t centi = 0u;

    if (out == NULL || capacity == 0u || calls == 0u) {
        return;
    }

    whole = total_ns / (uint64_t)calls;
    centi = ((total_ns % (uint64_t)calls) * 100u) / (uint64_t)calls;
    (void)snprintf(out, capacity, "%" PRIu64 ".%02" PRIu64, whole, centi);
}

lb_status_t sys_timer_run(const lb_cfg_t *cfg)
{
    char overhead[LB_LINE_MAX] = {0};
    char step[LB_LINE_MAX] = {0};
    char batch[LB_LINE_MAX] = {0};
    const uint64_t calls = (uint64_t)SYS_TIMER_OVERHEAD_CALLS;
    uint64_t resolution_ns = 0u;
    uint64_t total_ns = 0u;
    bool clock_limited = false;

    if (cfg == NULL) {
        return LB_STATUS_INVALID_ARG;
    }

    lb_bench_apply_runtime(cfg);

    resolution_ns = sys_timer_min_step();
    total_ns = sys_timer_measure_overhead();
    sys_format_ns_per_call(total_ns, SYS_TIMER_OVERHEAD_CALLS, overhead, sizeof(overhead));
    clock_limited = (resolution_ns > 0u && resolution_ns <= total_ns / calls);

    tty_csv_row(cfg, "module,subtest,metric,value,unit");
    tty_section(cfg, "Timer");
    if (resolution_ns > 0u) {
        (void)tty_format_ns(resolution_ns, step, sizeof(step));
        if (clock_limited) {
            tty_kv(cfg, "Min step", "%s (bounded by call overhead)", step);
        } else {
            tty_kv(cfg, "Min step", "%s", step);
        }
    } else {
        tty_kv(cfg, "Min step", "not measurable");
    }
    tty_csv_row(cfg, "sys,timer,timer_resolution,%" PRIu64 ",ns", resolution_ns);

    tty_kv(cfg, "Call overhead", "%s ns/call", overhead);
    tty_csv_row(cfg, "sys,timer,now_ns_overhead,%s,ns/call", overhead);

    (void)tty_format_ns(total_ns, batch, sizeof(batch));
    tty_kv(cfg, "Batch total", "%s (%" PRIu64 " calls)", batch, calls);
    tty_csv_row(cfg, "sys,timer,now_ns_batch,%" PRIu32 ",calls",
                (uint32_t)SYS_TIMER_OVERHEAD_CALLS);
    tty_csv_row(cfg, "sys,timer,batch_total,%" PRIu64 ",ns", total_ns);
    tty_csv_row(cfg, "sys,timer,clock_step_le_overhead,%s,bool", clock_limited ? "true" : "false");

    tty_json_printf(cfg,
                    "{\"module\":\"sys\",\"subtest\":\"timer\",\"timer_resolution_ns\":%" PRIu64
                    ",\"now_ns_overhead_ns\":%s,\"batch_total_ns\":%" PRIu64
                    ",\"clock_step_le_overhead\":%s}\n",
                    resolution_ns, overhead, total_ns, clock_limited ? "true" : "false");

    return LB_STATUS_OK;
}

lb_status_t sys_throttle_run(const lb_cfg_t *cfg)
{
    uint32_t intervals = SYS_THROTTLE_SHORT_INTERVALS;
    double first_ops_per_us = 0.0;
    double min_pct = 100.0;
    double final_pct = 100.0;
    uint32_t index = 0u;

    if (cfg == NULL) {
        return LB_STATUS_INVALID_ARG;
    }

    lb_bench_apply_runtime(cfg);

    if (cfg->throttle_long) {
        intervals = SYS_THROTTLE_LONG_INTERVALS;
    }

    tty_csv_row(cfg, "sys,throttle,interval,elapsed_s,ops_per_us,percent_of_first");
    tty_section(cfg, "Sustained-load throttle");
    tty_kv(cfg, "Load", "dependent ALU canary, no idle gaps");
    tty_kv(cfg, "Duration", "%" PRIu32 " ms (%" PRIu32 " intervals)",
           intervals * SYS_THROTTLE_INTERVAL_MS, intervals);
    tty_kv(cfg, "Interval", "%u ms", SYS_THROTTLE_INTERVAL_MS);
    tty_blank(cfg);
    tty_header(cfg, "  %8s %12s %12s", "Elapsed", "ops/us", "% first");

    for (index = 0u; index < intervals; index++) {
        const uint64_t ops = stats_canary_measure(SYS_THROTTLE_INTERVAL_MS);
        const double ops_per_us = (double)ops / ((double)SYS_THROTTLE_INTERVAL_MS * 1000.0);
        const double elapsed_s = (double)(index + 1u) * ((double)SYS_THROTTLE_INTERVAL_MS / 1000.0);
        double pct = 100.0;

        if (index == 0u) {
            first_ops_per_us = ops_per_us;
        }
        if (first_ops_per_us > 0.0) {
            pct = (ops_per_us / first_ops_per_us) * 100.0;
        }
        if (pct < min_pct) {
            min_pct = pct;
        }
        final_pct = pct;

        tty_header(cfg, "  %7.1f s %12.2f %11.1f%%", elapsed_s, ops_per_us, pct);
        tty_csv_row(cfg, "sys,throttle,%" PRIu32 ",%.1f,%.2f,%.1f", index + 1u, elapsed_s,
                    ops_per_us, pct);
    }

    tty_blank(cfg);
    tty_header(cfg, "  Minimum: %.1f%% (drop %.1f%%), final: %.1f%%", min_pct, 100.0 - min_pct,
               final_pct);
    tty_csv_row(cfg, "sys,throttle,minimum,%.1f,percent", min_pct);
    tty_csv_row(cfg, "sys,throttle,drop,%.1f,percent", 100.0 - min_pct);
    tty_csv_row(cfg, "sys,throttle,final,%.1f,percent", final_pct);

    tty_json_printf(cfg,
                    "{\"module\":\"sys\",\"subtest\":\"throttle\",\"minimum_pct\":%.1f,"
                    "\"drop_pct\":%.1f,\"final_pct\":%.1f}\n",
                    tty_json_finite(min_pct), tty_json_finite(100.0 - min_pct),
                    tty_json_finite(final_pct));

    return LB_STATUS_OK;
}

PAL_NOINLINE uint32_t sys_freq_chain(uint64_t iterations)
{
    uint32_t x = UINT32_C(1);
    uint64_t i = 0u;

    for (i = 0u; i < iterations; i++) {
        LB_UNROLL_8(SYS_FREQ_STEP(x));
        LB_UNROLL_8(SYS_FREQ_STEP(x));
        LB_UNROLL_8(SYS_FREQ_STEP(x));
        LB_UNROLL_8(SYS_FREQ_STEP(x));
        LB_UNROLL_8(SYS_FREQ_STEP(x));
        LB_UNROLL_8(SYS_FREQ_STEP(x));
        LB_UNROLL_8(SYS_FREQ_STEP(x));
        LB_UNROLL_8(SYS_FREQ_STEP(x));
    }

    PAL_BARRIER();
    g_sys_sink = (uint64_t)x;
    return x;
}

static uint32_t sys_freq_target_ms(const lb_cfg_t *cfg)
{
    uint32_t target_ms = SYS_FREQ_DEFAULT_MS;

    if (cfg != NULL && cfg->batch_ms > 0u) {
        target_ms = cfg->batch_ms;
    }
    if (cfg != NULL && cfg->fast && target_ms > SYS_FREQ_FAST_MS) {
        target_ms = SYS_FREQ_FAST_MS;
    }
    return target_ms;
}

static uint64_t sys_freq_calibrate_iters(uint32_t target_ms)
{
    const uint64_t target_ns = (uint64_t)target_ms * UINT64_C(1000000);
    uint64_t chunk = SYS_FREQ_CALIB_MIN_ITERS;
    uint64_t elapsed = 0u;
    uint64_t scaled = 0u;

    while (chunk <= SYS_FREQ_CALIB_MAX_ITERS) {
        const uint64_t begin = pal_now_ns();
        const uint32_t sink = sys_freq_chain(chunk);
        const uint64_t end = pal_now_ns();

        g_sys_sink = (uint64_t)sink;
        elapsed = (end > begin) ? (end - begin) : 0u;
        if (elapsed >= SYS_FREQ_CALIB_TARGET_NS || chunk == SYS_FREQ_CALIB_MAX_ITERS) {
            break;
        }
        chunk *= UINT64_C(2);
    }

    if (elapsed == 0u) {
        return SYS_FREQ_CALIB_MIN_ITERS;
    }
    scaled = (uint64_t)(((double)chunk * (double)target_ns) / (double)elapsed);
    if (scaled < SYS_FREQ_CALIB_MIN_ITERS) {
        scaled = SYS_FREQ_CALIB_MIN_ITERS;
    }
    if (scaled > SYS_FREQ_MAX_ITERS) {
        scaled = SYS_FREQ_MAX_ITERS;
    }
    return scaled;
}

double sys_freq_measure_ghz(const lb_cfg_t *cfg)
{
    const uint32_t target_ms = sys_freq_target_ms(cfg);
    const uint64_t iters = sys_freq_calibrate_iters(target_ms);
    const uint64_t ops = iters * (uint64_t)SYS_FREQ_OPS_PER_ITER;
    double samples[SYS_FREQ_FAST_REPEATS] = {0.0};
    size_t repeat = 0u;
    double p10_ns = 0.0;

    for (repeat = 0u; repeat < SYS_FREQ_FAST_REPEATS; repeat++) {
        const uint64_t begin = pal_now_ns();
        const uint32_t sink = sys_freq_chain(iters);
        const uint64_t end = pal_now_ns();

        g_sys_sink = (uint64_t)sink;
        samples[repeat] = lb_bench_ns_per_op(begin, end, ops);
    }
    p10_ns = stats_percentile(samples, SYS_FREQ_FAST_REPEATS, STATS_NOISE_PERCENTILE);
    return (p10_ns > 0.0) ? (1.0 / p10_ns) : 0.0;
}

lb_status_t sys_freq_run(const lb_cfg_t *cfg)
{
    double samples[SYS_FREQ_REPEATS] = {0.0};
    uint32_t target_ms = 0u;
    size_t repeats = 0u;
    uint64_t iters = 0u;
    uint64_t ops = 0u;
    uint64_t baseline = 0u;
    double p10_ns = 0.0;
    double p50_ns = 0.0;
    double p90_ns = 0.0;
    double p10_ghz = 0.0;
    double p50_ghz = 0.0;
    double p90_ghz = 0.0;
    size_t repeat = 0u;

    if (cfg == NULL) {
        return LB_STATUS_INVALID_ARG;
    }

    lb_bench_apply_runtime(cfg);
    target_ms = sys_freq_target_ms(cfg);
    repeats = cfg->fast ? SYS_FREQ_FAST_REPEATS : SYS_FREQ_REPEATS;

    baseline = stats_canary_baseline(LB_BENCH_CANARY_MS);
    iters = sys_freq_calibrate_iters(target_ms);
    ops = iters * (uint64_t)SYS_FREQ_OPS_PER_ITER;

    tty_section(cfg, "Effective frequency");
    tty_kv(cfg, "Chain", "%u dependent 1-cycle adds/iter", SYS_FREQ_OPS_PER_ITER);
    tty_kv(cfg, "Iterations / repeats", "%" PRIu64 " / %zu", iters, repeats);
    tty_blank(cfg);
    tty_header(cfg, "  %-14s %12s %12s", "Metric", "ns/cycle", "GHz");
    tty_csv_row(cfg, "module,subtest,metric,value,unit");

    for (repeat = 0u; repeat < repeats; repeat++) {
        const uint64_t begin = pal_now_ns();
        const uint32_t sink = sys_freq_chain(iters);
        const uint64_t end = pal_now_ns();

        g_sys_sink = (uint64_t)sink;
        samples[repeat] = lb_bench_ns_per_op(begin, end, ops);
    }
    lb_bench_cool(cfg);

    p10_ns = stats_percentile(samples, repeats, STATS_NOISE_PERCENTILE);
    p50_ns = stats_percentile(samples, repeats, 50.0);
    p90_ns = stats_percentile(samples, repeats, 90.0);
    p10_ghz = (p10_ns > 0.0) ? (1.0 / p10_ns) : 0.0;
    p50_ghz = (p50_ns > 0.0) ? (1.0 / p50_ns) : 0.0;
    p90_ghz = (p90_ns > 0.0) ? (1.0 / p90_ns) : 0.0;

    lb_passport_mutable()->freq_ghz = p10_ghz;

    tty_header(cfg, "  %-14s %12.4f %12.3f", "p10 (peak)", p10_ns, p10_ghz);
    tty_header(cfg, "  %-14s %12.4f %12.3f", "p50 (median)", p50_ns, p50_ghz);
    tty_header(cfg, "  %-14s %12.4f %12.3f", "p90", p90_ns, p90_ghz);

    tty_csv_row(cfg, "sys,freq,freq_ghz,%.3f,ghz", p10_ghz);
    tty_csv_row(cfg, "sys,freq,freq_p50_ghz,%.3f,ghz", p50_ghz);
    tty_csv_row(cfg, "sys,freq,ns_per_cycle,%.4f,ns", p10_ns);

    tty_json_printf(cfg,
                    "{\"module\":\"sys\",\"subtest\":\"freq\",\"freq_ghz\":%.3f,"
                    "\"freq_p50_ghz\":%.3f,\"ns_per_cycle\":%.4f}\n",
                    tty_json_finite(p10_ghz), tty_json_finite(p50_ghz), tty_json_finite(p10_ns));

    tty_blank(cfg);
    lb_bench_canary_finish(cfg, baseline, true);
    return LB_STATUS_OK;
}
