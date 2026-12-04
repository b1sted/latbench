/* SPDX-License-Identifier: GPL-3.0 */

#include "bench.h"

#include <inttypes.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#include "bench_common.h"
#include "pal/compiler.h"
#include "pal/pal.h"
#include "pal/pal_os.h"
#include "passport.h"
#include "stats.h"
#include "tty.h"
#include "types.h"

/* os syscall: userland clock reads versus a guaranteed kernel transition. */
#define OS_SYSCALL_CALLS 20000u

/* os ctx: pipe round trips for the thread and process ping-pong probes. */
#define OS_CTX_ROUNDS 2000u

/* os wakeup: mutex and condition-variable round trips. */
#define OS_WAKEUP_ROUNDS 5000u

/* os shootdown: mprotect permission flips per mode. */
#define OS_SHOOTDOWN_ITERATIONS 2000u

/* os fork: fork, _exit, and waitpid batches. */
#define OS_FORK_ITERATIONS 200u

/* os sig: self-delivered SIGUSR1 round trips. */
#define OS_SIG_ITERATIONS 20000u

/* os sleep: samples per target and the two requested targets. */
#define OS_SLEEP_SAMPLES 500u
#define OS_SLEEP_TARGET_SHORT_US 1u
#define OS_SLEEP_TARGET_LONG_US 100u

/* os swap: cap the paged-out working set to keep the probe bounded. */
#define OS_SWAP_MAX_PAGES 1024u
#define OS_SWAP_MIN_PAGES 64u

/* Compact auto mode: shorter batches keep the passport run inside its budget. */
#define OS_FAST_SYSCALL_CALLS 10000u
#define OS_FAST_CTX_ROUNDS 500u
#define OS_FAST_WAKEUP_ROUNDS 1000u
#define OS_FAST_SHOOTDOWN_ITERATIONS 500u
#define OS_FAST_FORK_ITERATIONS 50u
#define OS_FAST_SIG_ITERATIONS 5000u
#define OS_FAST_SLEEP_SAMPLES 100u

#define OS_NS_PER_US 1000.0
#define OS_NS_PER_MS 1000000.0

/* os sched: continuous spin-loop for scheduler preemption and jitter detection. */
#define OS_SCHED_DURATION_MS 1000u
#define OS_SCHED_FAST_DURATION_MS 150u
#define OS_SCHED_SLOT_NS UINT64_C(100000)
#define OS_SCHED_MAX_SLOTS 20000u
#define OS_SCHED_MAX_EVENTS 4096u
#define OS_SCHED_MIN_THRESHOLD_NS UINT64_C(2000)
#define OS_SCHED_THRESHOLD_MULT UINT64_C(10)
#define OS_SCHED_WARMUP_CALLS 1024u
#define OS_SCHED_CALIB_ATTEMPTS 256u
#define OS_SCHED_CALIB_SPIN_LIMIT 100000u

/* --------------------------------------------------------------- os syscall */

lb_status_t os_syscall_run(const lb_cfg_t *cfg)
{
    pal_os_syscall_result_t result = {0};
    uint32_t calls = 0u;
    uint64_t baseline = 0u;
    double timer_ns = 0.0;
    double syscall_ns = 0.0;
    double delta_ns = 0.0;
    lb_status_t status = LB_STATUS_OK;

    if (cfg == NULL) {
        return LB_STATUS_INVALID_ARG;
    }

    calls = cfg->fast ? OS_FAST_SYSCALL_CALLS : OS_SYSCALL_CALLS;

    lb_bench_apply_runtime(cfg);
    tty_csv_row(cfg, "os,syscall,path,ns_per_call");
    tty_section(cfg, "OS syscall");
    tty_kv(cfg, "Calls", "%" PRIu32, calls);
    baseline = stats_canary_baseline(LB_BENCH_CANARY_MS);

    status = pal_os_syscall_probe(calls, &result);
    if (status != LB_STATUS_OK || result.calls == 0u) {
        tty_err("os syscall: probe failed (status %d)", (int)status);
        return (status != LB_STATUS_OK) ? status : LB_STATUS_ERROR;
    }

    timer_ns = (double)result.timer_ns / (double)result.calls;
    syscall_ns = (double)result.syscall_ns / (double)result.calls;
    delta_ns = syscall_ns - timer_ns;
    lb_passport_mutable()->os_syscall_ns = syscall_ns;

    tty_blank(cfg);
    tty_header(cfg, "  %-24s %14s", "Path", "ns/call");
    tty_header(cfg, "  %-24s %14.2f", "vDSO/timer", timer_ns);
    tty_header(cfg, "  %-24s %14.2f", "kernel syscall (write)", syscall_ns);
    tty_blank(cfg);
    tty_kv(cfg, "Delta", "%.2f ns/call", delta_ns);
    tty_csv_row(cfg, "os,syscall,vdso_timer,%.2f", timer_ns);
    tty_csv_row(cfg, "os,syscall,kernel_write,%.2f", syscall_ns);
    tty_csv_row(cfg, "os,syscall,delta,%.2f", delta_ns);

    tty_json_printf(cfg,
                    "{\"module\":\"os\",\"subtest\":\"syscall\",\"vdso_timer_ns\":%.2f,"
                    "\"kernel_write_ns\":%.2f,\"delta_ns\":%.2f}\n",
                    tty_json_finite(timer_ns), tty_json_finite(syscall_ns),
                    tty_json_finite(delta_ns));

    tty_blank(cfg);
    lb_bench_canary_finish(cfg, baseline, false);
    return LB_STATUS_OK;
}

/* ------------------------------------------------------------------- os ctx */

static lb_status_t os_ctx_run_one(const lb_cfg_t *cfg, const char *name, bool proc, uint32_t rounds)
{
    pal_os_ctx_result_t result = {0};
    double us_per_switch = 0.0;
    lb_status_t status = LB_STATUS_OK;

    status = proc ? pal_os_ctx_proc(rounds, &result) : pal_os_ctx_thread(rounds, &result);
    if (status != LB_STATUS_OK || result.switches == 0u) {
        tty_err("os ctx %s: probe failed (status %d)", name, (int)status);
        return (status != LB_STATUS_OK) ? status : LB_STATUS_ERROR;
    }

    us_per_switch = ((double)result.elapsed_ns / (double)result.switches) / OS_NS_PER_US;
    if (proc) {
        lb_passport_mutable()->os_ctx_proc_us = us_per_switch;
    } else {
        lb_passport_mutable()->os_ctx_thread_us = us_per_switch;
    }
    tty_header(cfg, "  %-10s %12" PRIu64 " %14.3f", name, result.switches, us_per_switch);
    tty_csv_row(cfg, "os,ctx,%s,%.3f", name, us_per_switch);
    return LB_STATUS_OK;
}

lb_status_t os_ctx_run(const lb_cfg_t *cfg)
{
    bool run_thread = false;
    bool run_proc = false;
    uint32_t rounds = 0u;
    uint64_t baseline = 0u;

    if (cfg == NULL) {
        return LB_STATUS_INVALID_ARG;
    }

    rounds = cfg->fast ? OS_FAST_CTX_ROUNDS : OS_CTX_ROUNDS;

    lb_bench_apply_runtime(cfg);
    run_thread = (cfg->os_ctx_mode == LB_OS_CTX_BOTH) || (cfg->os_ctx_mode == LB_OS_CTX_THREAD);
    run_proc = (cfg->os_ctx_mode == LB_OS_CTX_BOTH) || (cfg->os_ctx_mode == LB_OS_CTX_PROC);

    tty_csv_row(cfg, "os,ctx,mode,us_per_switch");
    tty_section(cfg, "OS context switch");
    tty_kv(cfg, "Rounds", "%" PRIu32 " per mode", rounds);
    tty_kv(cfg, "Mechanism", "1-byte pipe ping-pong");
    tty_blank(cfg);
    tty_header(cfg, "  %-10s %12s %14s", "Mode", "Switches", "us/switch");
    baseline = stats_canary_baseline(LB_BENCH_CANARY_MS);

    if (run_thread) {
        const lb_status_t status = os_ctx_run_one(cfg, "thread", false, rounds);

        if (status != LB_STATUS_OK) {
            return status;
        }
    }
    if (run_proc) {
        const lb_status_t status = os_ctx_run_one(cfg, "proc", true, rounds);

        if (status != LB_STATUS_OK) {
            return status;
        }
    }

    tty_json_printf(cfg,
                    "{\"module\":\"os\",\"subtest\":\"ctx\",\"thread_us\":%.3f,"
                    "\"proc_us\":%.3f}\n",
                    tty_json_finite(lb_passport_get()->os_ctx_thread_us),
                    tty_json_finite(lb_passport_get()->os_ctx_proc_us));

    tty_blank(cfg);
    lb_bench_canary_finish(cfg, baseline, false);
    return LB_STATUS_OK;
}

/* ---------------------------------------------------------------- os wakeup */

lb_status_t os_wakeup_run(const lb_cfg_t *cfg)
{
    pal_os_wakeup_result_t result = {0};
    uint32_t rounds = 0u;
    uint64_t baseline = 0u;
    double us_per_wakeup = 0.0;
    lb_status_t status = LB_STATUS_OK;

    if (cfg == NULL) {
        return LB_STATUS_INVALID_ARG;
    }

    rounds = cfg->fast ? OS_FAST_WAKEUP_ROUNDS : OS_WAKEUP_ROUNDS;

    lb_bench_apply_runtime(cfg);
    tty_csv_row(cfg, "os,wakeup,metric,value,unit");
    tty_section(cfg, "OS wakeup");
    tty_kv(cfg, "Rounds", "%" PRIu32, rounds);
    tty_kv(cfg, "Mechanism", "pthread_mutex + pthread_cond_signal");
    baseline = stats_canary_baseline(LB_BENCH_CANARY_MS);

    status = pal_os_wakeup(rounds, &result);
    if (status != LB_STATUS_OK || result.wakeups == 0u) {
        tty_err("os wakeup: probe failed (status %d)", (int)status);
        return (status != LB_STATUS_OK) ? status : LB_STATUS_ERROR;
    }

    us_per_wakeup = ((double)result.elapsed_ns / (double)result.wakeups) / OS_NS_PER_US;
    lb_passport_mutable()->os_wakeup_us = us_per_wakeup;
    tty_kv(cfg, "Wakeups", "%" PRIu64, result.wakeups);
    tty_kv(cfg, "Latency", "%.3f us/wakeup", us_per_wakeup);
    tty_csv_row(cfg, "os,wakeup,us_per_wakeup,%.3f,us", us_per_wakeup);

    tty_json_printf(cfg, "{\"module\":\"os\",\"subtest\":\"wakeup\",\"us_per_wakeup\":%.3f}\n",
                    tty_json_finite(us_per_wakeup));

    tty_blank(cfg);
    lb_bench_canary_finish(cfg, baseline, false);
    return LB_STATUS_OK;
}

/* ------------------------------------------------------------- os shootdown */

lb_status_t os_shootdown_run(const lb_cfg_t *cfg)
{
    pal_os_shootdown_result_t result = {0};
    uint32_t iterations = 0u;
    uint64_t baseline = 0u;
    double single_us = 0.0;

    if (cfg == NULL) {
        return LB_STATUS_INVALID_ARG;
    }

    iterations = cfg->fast ? OS_FAST_SHOOTDOWN_ITERATIONS : OS_SHOOTDOWN_ITERATIONS;

    lb_bench_apply_runtime(cfg);
    tty_csv_row(cfg, "os,shootdown,mode,us_per_mprotect");
    tty_section(cfg, "OS shootdown");
    tty_kv(cfg, "Iterations", "%" PRIu32, iterations);
    tty_kv(cfg, "Page", "%zu bytes", pal_page_size());
    baseline = stats_canary_baseline(LB_BENCH_CANARY_MS);

    {
        const lb_status_t status = pal_os_shootdown(iterations, &result);

        if (status != LB_STATUS_OK || result.single_ops == 0u) {
            tty_err("os shootdown: probe failed (status %d)", (int)status);
            return (status != LB_STATUS_OK) ? status : LB_STATUS_ERROR;
        }
    }

    single_us = ((double)result.single_ns / (double)result.single_ops) / OS_NS_PER_US;
    lb_passport_mutable()->os_shootdown_single_us = single_us;
    tty_blank(cfg);
    tty_header(cfg, "  %-16s %14.3f us/mprotect", "1 thread", single_us);
    tty_csv_row(cfg, "os,shootdown,single,%.3f", single_us);

    tty_blank(cfg);
    if (result.multi_skipped) {
        tty_kv(cfg, "Multi-thread", "skipped (need at least 2 CPUs)");
        tty_csv_row(cfg, "os,shootdown,multi,skipped");
    } else if (result.multi_ops > 0u) {
        const double multi_us = ((double)result.multi_ns / (double)result.multi_ops) / OS_NS_PER_US;
        const double growth = (single_us > 0.0) ? (multi_us / single_us) : 0.0;

        lb_passport_mutable()->os_shootdown_multi_us = multi_us;
        tty_header(cfg, "  %-16s %14.3f us/mprotect", "multi-thread", multi_us);
        tty_kv(cfg, "Background", "%" PRIu32 " threads", result.background_threads);
        tty_kv(cfg, "Growth", "%.2fx", growth);
        tty_csv_row(cfg, "os,shootdown,multi,%.3f", multi_us);
        tty_csv_row(cfg, "os,shootdown,growth,%.2f", growth);
    } else {
        tty_warn("os shootdown: multi-thread probe produced no samples");
    }

    tty_json_printf(cfg,
                    "{\"module\":\"os\",\"subtest\":\"shootdown\",\"single_us\":%.3f,"
                    "\"multi_us\":%.3f,\"multi_skipped\":%s}\n",
                    tty_json_finite(single_us),
                    tty_json_finite(lb_passport_get()->os_shootdown_multi_us),
                    result.multi_skipped ? "true" : "false");

    tty_blank(cfg);
    lb_bench_canary_finish(cfg, baseline, false);
    return LB_STATUS_OK;
}

/* ------------------------------------------------------------------ os fork */

lb_status_t os_fork_run(const lb_cfg_t *cfg)
{
    pal_os_fork_result_t result = {0};
    uint32_t iterations = 0u;
    uint64_t baseline = 0u;
    double us_per_fork = 0.0;
    lb_status_t status = LB_STATUS_OK;

    if (cfg == NULL) {
        return LB_STATUS_INVALID_ARG;
    }

    iterations = cfg->fast ? OS_FAST_FORK_ITERATIONS : OS_FORK_ITERATIONS;

    lb_bench_apply_runtime(cfg);
    tty_csv_row(cfg, "os,fork,metric,value,unit");
    tty_section(cfg, "OS fork");
    tty_kv(cfg, "Batch", "%" PRIu32 " forks", iterations);
    tty_kv(cfg, "Path", "fork + _exit(0) + waitpid");
    baseline = stats_canary_baseline(LB_BENCH_CANARY_MS);

    status = pal_os_fork_once(iterations, &result);
    if (status != LB_STATUS_OK || result.forks == 0u) {
        tty_err("os fork: probe failed (status %d)", (int)status);
        return (status != LB_STATUS_OK) ? status : LB_STATUS_ERROR;
    }

    us_per_fork = ((double)result.elapsed_ns / (double)result.forks) / OS_NS_PER_US;
    lb_passport_mutable()->os_fork_us = us_per_fork;
    tty_kv(cfg, "Forks", "%" PRIu64, result.forks);
    tty_kv(cfg, "Latency", "%.3f us/fork", us_per_fork);
    tty_csv_row(cfg, "os,fork,us_per_fork,%.3f,us", us_per_fork);

    tty_json_printf(cfg, "{\"module\":\"os\",\"subtest\":\"fork\",\"us_per_fork\":%.3f}\n",
                    tty_json_finite(us_per_fork));

    tty_blank(cfg);
    lb_bench_canary_finish(cfg, baseline, false);
    return LB_STATUS_OK;
}

/* ------------------------------------------------------------------- os sig */

lb_status_t os_sig_run(const lb_cfg_t *cfg)
{
    pal_os_sig_result_t result = {0};
    uint32_t iterations = 0u;
    uint64_t baseline = 0u;
    double ns_per_signal = 0.0;
    double us_per_signal = 0.0;
    lb_status_t status = LB_STATUS_OK;

    if (cfg == NULL) {
        return LB_STATUS_INVALID_ARG;
    }

    iterations = cfg->fast ? OS_FAST_SIG_ITERATIONS : OS_SIG_ITERATIONS;

    lb_bench_apply_runtime(cfg);
    tty_csv_row(cfg, "os,sig,metric,value,unit");
    tty_section(cfg, "OS signal");
    tty_kv(cfg, "Signals", "%" PRIu32, iterations);
    tty_kv(cfg, "Path", "pthread_kill(pthread_self(), SIGUSR1)");
    baseline = stats_canary_baseline(LB_BENCH_CANARY_MS);

    status = pal_os_sig_roundtrip(iterations, &result);
    if (status != LB_STATUS_OK || result.signals == 0u) {
        tty_err("os sig: probe failed (status %d)", (int)status);
        return (status != LB_STATUS_OK) ? status : LB_STATUS_ERROR;
    }

    ns_per_signal = (double)result.elapsed_ns / (double)result.signals;
    us_per_signal = ns_per_signal / OS_NS_PER_US;
    tty_kv(cfg, "Delivered", "%" PRIu64, result.signals);
    tty_kv(cfg, "Latency", "%.2f ns/signal (%.3f us)", ns_per_signal, us_per_signal);
    tty_csv_row(cfg, "os,sig,ns_per_signal,%.2f,ns", ns_per_signal);

    tty_json_printf(cfg, "{\"module\":\"os\",\"subtest\":\"sig\",\"ns_per_signal\":%.2f}\n",
                    tty_json_finite(ns_per_signal));

    tty_blank(cfg);
    lb_bench_canary_finish(cfg, baseline, false);
    return LB_STATUS_OK;
}

/* ----------------------------------------------------------------- os sleep */

static lb_status_t os_sleep_run_target(const lb_cfg_t *cfg, uint32_t target_us, uint32_t samples)
{
    uint64_t raw[OS_SLEEP_SAMPLES] = {0};
    double values[OS_SLEEP_SAMPLES] = {0.0};
    size_t count = 0u;
    size_t i = 0u;
    double p10_ns = 0.0;
    double p50_ns = 0.0;
    double p90_ns = 0.0;
    double overshoot_us = 0.0;
    lb_status_t status = LB_STATUS_OK;

    status = pal_os_sleep_us(target_us, samples, raw, (size_t)OS_SLEEP_SAMPLES, &count);
    if (status != LB_STATUS_OK || count == 0u) {
        tty_err("os sleep %" PRIu32 " us: probe failed (status %d)", target_us, (int)status);
        return (status != LB_STATUS_OK) ? status : LB_STATUS_ERROR;
    }

    for (i = 0u; i < count; i++) {
        values[i] = (double)raw[i];
    }
    p10_ns = stats_percentile(values, count, 10.0);
    p50_ns = stats_percentile(values, count, 50.0);
    p90_ns = stats_percentile(values, count, 90.0);
    overshoot_us = (p50_ns - ((double)target_us * OS_NS_PER_US)) / OS_NS_PER_US;
    if (target_us == OS_SLEEP_TARGET_SHORT_US) {
        lb_passport_mutable()->os_sleep_1us_p50_us = p50_ns / OS_NS_PER_US;
    }

    tty_header(cfg, "  %8" PRIu32 " us %12.3f %12.3f %12.3f %12.3f", target_us,
               p10_ns / OS_NS_PER_US, p50_ns / OS_NS_PER_US, p90_ns / OS_NS_PER_US, overshoot_us);
    tty_csv_row(cfg, "os,sleep,%" PRIu32 ",%.3f,%.3f,%.3f,%.3f", target_us, p10_ns / OS_NS_PER_US,
                p50_ns / OS_NS_PER_US, p90_ns / OS_NS_PER_US, overshoot_us);
    tty_json_printf(cfg,
                    "{\"target_us\":%" PRIu32 ",\"p10_us\":%.3f,\"p50_us\":%.3f,"
                    "\"p90_us\":%.3f,\"overshoot_us\":%.3f}",
                    target_us, tty_json_finite(p10_ns / OS_NS_PER_US),
                    tty_json_finite(p50_ns / OS_NS_PER_US), tty_json_finite(p90_ns / OS_NS_PER_US),
                    tty_json_finite(overshoot_us));
    return LB_STATUS_OK;
}

lb_status_t os_sleep_run(const lb_cfg_t *cfg)
{
    uint32_t samples = 0u;
    uint64_t baseline = 0u;
    lb_status_t status = LB_STATUS_OK;

    if (cfg == NULL) {
        return LB_STATUS_INVALID_ARG;
    }

    samples = cfg->fast ? OS_FAST_SLEEP_SAMPLES : OS_SLEEP_SAMPLES;

    lb_bench_apply_runtime(cfg);
    tty_csv_row(cfg, "os,sleep,target_us,p10_us,p50_us,p90_us,overshoot_us");
    tty_section(cfg, "OS sleep");
    tty_kv(cfg, "Samples", "%" PRIu32 " per target", samples);
    tty_blank(cfg);
    tty_header(cfg, "  %10s %12s %12s %12s %12s", "Target", "p10", "p50", "p90", "overshoot");
    baseline = stats_canary_baseline(LB_BENCH_CANARY_MS);
    tty_json_printf(cfg, "{\"module\":\"os\",\"subtest\":\"sleep\",\"targets\":[");

    status = os_sleep_run_target(cfg, OS_SLEEP_TARGET_SHORT_US, samples);
    if (status != LB_STATUS_OK) {
        return status;
    }
    tty_json_printf(cfg, ",");
    status = os_sleep_run_target(cfg, OS_SLEEP_TARGET_LONG_US, samples);
    if (status != LB_STATUS_OK) {
        return status;
    }
    tty_json_printf(cfg, "]}\n");

    tty_blank(cfg);
    lb_bench_canary_finish(cfg, baseline, false);
    return LB_STATUS_OK;
}

/* ----------------------------------------------------------------- os swap */

lb_status_t os_swap_run(const lb_cfg_t *cfg)
{
    uint64_t *raw = NULL;
    double *values = NULL;
    pal_os_swap_result_t result = {0};
    size_t count = 0u;
    size_t i = 0u;
    uint64_t baseline = 0u;
    double p10_us = 0.0;
    double p50_us = 0.0;
    double p90_us = 0.0;
    double p99_us = 0.0;
    lb_status_t status = LB_STATUS_NOMEM;

    if (cfg == NULL) {
        return LB_STATUS_INVALID_ARG;
    }

    raw = malloc((size_t)OS_SWAP_MAX_PAGES * sizeof(*raw));
    values = malloc((size_t)OS_SWAP_MAX_PAGES * sizeof(*values));
    if (raw == NULL || values == NULL) {
        tty_err("os swap: cannot allocate sample buffers");
        goto cleanup;
    }

    lb_bench_apply_runtime(cfg);
    baseline = stats_canary_baseline(LB_BENCH_CANARY_MS);

    status = pal_os_swap_probe(OS_SWAP_MAX_PAGES, raw, (size_t)OS_SWAP_MAX_PAGES, &count, &result);
    if (status == LB_STATUS_UNSUPPORTED) {
        tty_header(cfg, "os swap: skipped (no active swap or MADV_PAGEOUT unsupported)");
        tty_csv_row(cfg, "os,swap,metric,value,unit");
        tty_csv_row(cfg, "os,swap,status,skipped,text");
        tty_json_printf(cfg, "{\"module\":\"os\",\"subtest\":\"swap\",\"status\":\"skipped\"}\n");
        status = LB_STATUS_OK;
        goto cleanup;
    }
    if (status != LB_STATUS_OK || count == 0u) {
        tty_err("os swap: probe failed (status %d)", (int)status);
        if (status == LB_STATUS_OK) {
            status = LB_STATUS_ERROR;
        }
        goto cleanup;
    }

    if (count < (size_t)OS_SWAP_MIN_PAGES) {
        tty_warn("os swap: limited to %zu pages due to small swap/RAM budget", count);
    }
    if (result.major_faults == 0u) {
        tty_warn("os swap: 0 major faults recorded; pages may have remained in RAM");
        tty_header(cfg, "os swap: not measured (0 major faults; pages remained in RAM)");
        tty_csv_row(cfg, "os,swap,metric,value,unit");
        tty_csv_row(cfg, "os,swap,status,not_measured,text");
        tty_json_printf(cfg,
                        "{\"module\":\"os\",\"subtest\":\"swap\",\"status\":\"not_measured\","
                        "\"major_faults\":0,\"minor_faults\":%" PRIu64 "}\n",
                        result.minor_faults);
        status = LB_STATUS_OK;
        goto cleanup;
    }

    for (i = 0u; i < count; i++) {
        values[i] = (double)raw[i];
    }
    p10_us = stats_percentile(values, count, 10.0) / OS_NS_PER_US;
    p50_us = stats_percentile(values, count, 50.0) / OS_NS_PER_US;
    p90_us = stats_percentile(values, count, 90.0) / OS_NS_PER_US;
    p99_us = stats_percentile(values, count, 99.0) / OS_NS_PER_US;

    tty_section(cfg, "OS swap");
    tty_kv(cfg, "Pages", "%zu", count);
    tty_kv(cfg, "Swap free", "%" PRIu64 " KiB", result.swap_free_kib);
    tty_kv(cfg, "Major / minor faults", "%" PRIu64 " / %" PRIu64, result.major_faults,
           result.minor_faults);
    tty_blank(cfg);
    tty_header(cfg, "  %-10s %14s", "Percentile", "us");
    tty_header(cfg, "  %-10s %14.3f", "p10", p10_us);
    tty_header(cfg, "  %-10s %14.3f", "p50", p50_us);
    tty_header(cfg, "  %-10s %14.3f", "p90", p90_us);
    tty_header(cfg, "  %-10s %14.3f", "p99", p99_us);
    tty_csv_row(cfg, "os,swap,metric,value,unit");
    tty_csv_row(cfg, "os,swap,p10_us,%.3f,us", p10_us);
    tty_csv_row(cfg, "os,swap,p50_us,%.3f,us", p50_us);
    tty_csv_row(cfg, "os,swap,p90_us,%.3f,us", p90_us);
    tty_csv_row(cfg, "os,swap,p99_us,%.3f,us", p99_us);
    tty_csv_row(cfg, "os,swap,major_faults,%" PRIu64 ",count", result.major_faults);
    tty_csv_row(cfg, "os,swap,minor_faults,%" PRIu64 ",count", result.minor_faults);

    tty_json_printf(cfg,
                    "{\"module\":\"os\",\"subtest\":\"swap\",\"pages\":%zu,\"p10_us\":%.3f,"
                    "\"p50_us\":%.3f,\"p90_us\":%.3f,\"p99_us\":%.3f,\"major_faults\":%" PRIu64
                    ",\"minor_faults\":%" PRIu64 "}\n",
                    count, tty_json_finite(p10_us), tty_json_finite(p50_us),
                    tty_json_finite(p90_us), tty_json_finite(p99_us), result.major_faults,
                    result.minor_faults);

    tty_blank(cfg);
    lb_bench_canary_finish(cfg, baseline, false);
    status = LB_STATUS_OK;

cleanup:
    free(values);
    free(raw);
    return status;
}

/* ---------------------------------------------------------------- os sched */

uint64_t os_sched_threshold_ns(uint64_t timer_step_ns, uint64_t iter_ns)
{
    const uint64_t clock_floor = (timer_step_ns > iter_ns) ? timer_step_ns : iter_ns;

    if (clock_floor > (UINT64_MAX / OS_SCHED_THRESHOLD_MULT)) {
        return UINT64_MAX;
    }
    const uint64_t scaled = clock_floor * OS_SCHED_THRESHOLD_MULT;
    return (scaled > OS_SCHED_MIN_THRESHOLD_NS) ? scaled : OS_SCHED_MIN_THRESHOLD_NS;
}

static void os_sched_calibrate(uint64_t *step_out, uint64_t *iter_out)
{
    uint64_t best_step = 0u;
    uint64_t prev = 0u;
    uint64_t begin = 0u;
    uint64_t end = 0u;
    uint32_t i = 0u;

    for (i = 0u; i < OS_SCHED_CALIB_ATTEMPTS; i++) {
        const uint64_t start = pal_now_ns();
        uint64_t now = start;
        uint32_t spins = 0u;

        while (now == start && spins < OS_SCHED_CALIB_SPIN_LIMIT) {
            now = pal_now_ns();
            spins++;
        }
        if (now > start) {
            const uint64_t delta = now - start;

            if (best_step == 0u || delta < best_step) {
                best_step = delta;
            }
        } else if (i == 0u) {
            break;
        }
    }

    for (i = 0u; i < OS_SCHED_WARMUP_CALLS; i++) {
        prev = pal_now_ns();
        PAL_BARRIER();
    }
    PAL_KEEP_INT(prev);

    begin = pal_now_ns();
    for (i = 0u; i < OS_SCHED_WARMUP_CALLS; i++) {
        prev = pal_now_ns();
        PAL_BARRIER();
    }
    end = pal_now_ns();
    PAL_KEEP_INT(prev);

    *step_out = best_step;
    *iter_out = (end > begin) ? ((end - begin) / (uint64_t)OS_SCHED_WARMUP_CALLS) : 0u;
}

lb_status_t os_sched_run(const lb_cfg_t *cfg)
{
    uint64_t *slot_max = NULL;
    double *slot_values = NULL;
    double *spikes = NULL;
    double *quanta = NULL;
    uint32_t duration_ms = 0u;
    size_t max_slots = 0u;
    size_t slot_count = 0u;
    size_t spike_count = 0u;
    uint64_t timer_step_ns = 0u;
    uint64_t iter_ns = 0u;
    uint64_t threshold_ns = 0u;
    uint64_t baseline = 0u;
    uint64_t duration_ns = 0u;
    uint64_t start_ns = 0u;
    uint64_t deadline_ns = 0u;
    uint64_t prev_ns = 0u;
    uint64_t run_start_ns = 0u;
    uint64_t next_slot_ns = 0u;
    uint64_t cur_slot_max = 0u;
    uint64_t max_gap_ns = 0u;
    uint64_t preemptions = 0u;
    uint64_t stolen_ns = 0u;
    uint64_t total_ns = 0u;
    double stolen_pct = 0.0;
    double quantum_p50_ms = 0.0;
    double spike_p50_us = 0.0;
    double spike_max_us = 0.0;
    double p50_us = 0.0;
    double p99_us = 0.0;
    double p999_us = 0.0;
    double max_us = 0.0;
    size_t i = 0u;
    lb_status_t status = LB_STATUS_NOMEM;

    if (cfg == NULL) {
        return LB_STATUS_INVALID_ARG;
    }

    duration_ms = cfg->fast ? OS_SCHED_FAST_DURATION_MS : OS_SCHED_DURATION_MS;
    max_slots = ((size_t)duration_ms * 10u) + 1u;
    if (max_slots > (size_t)OS_SCHED_MAX_SLOTS) {
        max_slots = (size_t)OS_SCHED_MAX_SLOTS;
    }

    slot_max = calloc(max_slots, sizeof(*slot_max));
    slot_values = malloc(max_slots * sizeof(*slot_values));
    spikes = malloc((size_t)OS_SCHED_MAX_EVENTS * sizeof(*spikes));
    quanta = malloc((size_t)OS_SCHED_MAX_EVENTS * sizeof(*quanta));
    if (slot_max == NULL || slot_values == NULL || spikes == NULL || quanta == NULL) {
        tty_err("os sched: cannot allocate sample buffers");
        goto cleanup;
    }

    lb_bench_apply_runtime(cfg);
    os_sched_calibrate(&timer_step_ns, &iter_ns);
    threshold_ns = os_sched_threshold_ns(timer_step_ns, iter_ns);

    tty_csv_row(cfg, "os,sched,metric,value,unit");
    tty_section(cfg, "OS scheduler noise");
    tty_kv(cfg, "Duration", "%" PRIu32 " ms", duration_ms);
    tty_kv(cfg, "Timer step / call", "%" PRIu64 " / %" PRIu64 " ns", timer_step_ns, iter_ns);
    tty_kv(cfg, "Preempt threshold", "%.2f us", (double)threshold_ns / OS_NS_PER_US);

    baseline = stats_canary_baseline(LB_BENCH_CANARY_MS);
    duration_ns = (uint64_t)duration_ms * UINT64_C(1000000);

    start_ns = pal_now_ns();
    deadline_ns = start_ns + duration_ns;
    prev_ns = start_ns;
    run_start_ns = start_ns;
    next_slot_ns = start_ns + OS_SCHED_SLOT_NS;

    for (;;) {
        const uint64_t now = pal_now_ns();
        const uint64_t delta = (now > prev_ns) ? (now - prev_ns) : 0u;

        if (delta > max_gap_ns) {
            max_gap_ns = delta;
        }
        if (delta > cur_slot_max) {
            cur_slot_max = delta;
        }

        if (delta >= threshold_ns) {
            const uint64_t run_ns = (prev_ns > run_start_ns) ? (prev_ns - run_start_ns) : 0u;

            if (spike_count < (size_t)OS_SCHED_MAX_EVENTS) {
                spikes[spike_count] = (double)delta / OS_NS_PER_US;
                quanta[spike_count] = (double)run_ns / OS_NS_PER_MS;
                spike_count++;
            }
            preemptions++;
            stolen_ns += delta;
            run_start_ns = now;
        }

        if (now >= next_slot_ns && slot_count < max_slots) {
            slot_max[slot_count] = cur_slot_max;
            slot_count++;
            cur_slot_max = 0u;
            next_slot_ns += OS_SCHED_SLOT_NS;
            if (now >= next_slot_ns) {
                next_slot_ns = now + OS_SCHED_SLOT_NS;
            }
        }

        prev_ns = now;
        if (now >= deadline_ns) {
            break;
        }
    }

    if (slot_count == 0u || (cur_slot_max > 0u && slot_count < max_slots)) {
        slot_max[slot_count] = cur_slot_max;
        slot_count++;
    }

    total_ns = (prev_ns > start_ns) ? (prev_ns - start_ns) : 1u;
    stolen_pct = ((double)stolen_ns / (double)total_ns) * 100.0;

    for (i = 0u; i < slot_count; i++) {
        slot_values[i] = (double)slot_max[i] / OS_NS_PER_US;
    }
    p50_us = stats_percentile(slot_values, slot_count, 50.0);
    p99_us = stats_percentile(slot_values, slot_count, 99.0);
    p999_us = stats_percentile(slot_values, slot_count, 99.9);
    max_us = (double)max_gap_ns / OS_NS_PER_US;

    if (spike_count > 0u) {
        quantum_p50_ms = stats_percentile(quanta, spike_count, 50.0);
        spike_p50_us = stats_percentile(spikes, spike_count, 50.0);
        spike_max_us = stats_percentile(spikes, spike_count, 100.0);
    }

    lb_passport_mutable()->os_sched_preemptions = preemptions;
    lb_passport_mutable()->os_sched_p999_us = p999_us;
    lb_passport_mutable()->os_sched_max_us = max_us;

    tty_kv(cfg, "Preemptions", "%" PRIu64 " (%.3f%% stolen)", preemptions, stolen_pct);
    if (spike_count > 0u) {
        tty_kv(cfg, "Quantum p50", "%.2f ms (spike p50 %.2f / max %.2f us)", quantum_p50_ms,
               spike_p50_us, spike_max_us);
    } else {
        tty_kv(cfg, "Quantum p50", "n/a (uninterrupted)");
    }
    tty_blank(cfg);
    tty_header(cfg, "  %-18s %12s", "100 us window", "us");
    tty_header(cfg, "  %-18s %12.3f", "p50", p50_us);
    tty_header(cfg, "  %-18s %12.3f", "p99", p99_us);
    tty_header(cfg, "  %-18s %12.3f", "p99.9", p999_us);
    tty_header(cfg, "  %-18s %12.3f", "max", max_us);

    tty_csv_row(cfg, "os,sched,threshold_ns,%" PRIu64 ",ns", threshold_ns);
    tty_csv_row(cfg, "os,sched,preemptions,%" PRIu64 ",count", preemptions);
    tty_csv_row(cfg, "os,sched,stolen_pct,%.4f,percent", stolen_pct);
    tty_csv_row(cfg, "os,sched,quantum_p50_ms,%.3f,ms", quantum_p50_ms);
    tty_csv_row(cfg, "os,sched,p50_us,%.3f,us", p50_us);
    tty_csv_row(cfg, "os,sched,p99_us,%.3f,us", p99_us);
    tty_csv_row(cfg, "os,sched,p999_us,%.3f,us", p999_us);
    tty_csv_row(cfg, "os,sched,max_us,%.3f,us", max_us);

    tty_json_printf(cfg,
                    "{\"module\":\"os\",\"subtest\":\"sched\",\"threshold_ns\":%" PRIu64
                    ",\"preemptions\":%" PRIu64 ",\"stolen_pct\":%.4f,\"quantum_p50_ms\":%.3f,"
                    "\"p50_us\":%.3f,\"p99_us\":%.3f,\"p999_us\":%.3f,\"max_us\":%.3f}\n",
                    threshold_ns, preemptions, tty_json_finite(stolen_pct),
                    tty_json_finite(quantum_p50_ms), tty_json_finite(p50_us),
                    tty_json_finite(p99_us), tty_json_finite(p999_us), tty_json_finite(max_us));

    tty_blank(cfg);
    lb_bench_canary_finish(cfg, baseline, false);
    status = LB_STATUS_OK;

cleanup:
    free(quanta);
    free(spikes);
    free(slot_values);
    free(slot_max);
    return status;
}
