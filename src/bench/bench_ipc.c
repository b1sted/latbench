/* SPDX-License-Identifier: GPL-3.0 */

#include "bench.h"

#include <inttypes.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#include "bench_common.h"
#include "pal/pal_ipc.h"
#include "stats.h"
#include "tty.h"
#include "types.h"

#define IPC_NS_PER_US 1000.0

/* Uncontended lock/unlock batches: keep the whole probe inside --batch-ms. */
#define IPC_SYNC_MIN_ITERATIONS 2000u
#define IPC_SYNC_MAX_ITERATIONS 200000u
#define IPC_SYNC_ITERATIONS_PER_MS 5000u

/* Two-thread wakeup handoffs are much slower, so fewer round trips suffice. */
#define IPC_CONTENDED_MIN_ROUNDS 1000u
#define IPC_CONTENDED_MAX_ROUNDS 20000u
#define IPC_CONTENDED_ROUNDS_PER_MS 50u

/*
 * pal_ipc_msg() exercises every payload size in one pass, so the round-trip
 * count is capped by the 64 KiB payload. The byte budget keeps a slow board
 * from moving hundreds of megabytes through a pipe just to time 1 B messages.
 */
#define IPC_MSG_MIN_ROUNDS 64u
#define IPC_MSG_MAX_ROUNDS 256u
#define IPC_MSG_ROUNDS_PER_MS 8u
#define IPC_MSG_64K_BYTES UINT64_C(65536)
#define IPC_MSG_64K_BUDGET_BYTES (UINT64_C(16) * UINT64_C(1024) * UINT64_C(1024))

#define IPC_MSG_THROUGHPUT_MIN_BYTES UINT64_C(4096)

static const char *const IPC_MSG_CHANNEL_NAMES[LB_IPC_MSG_CHANNEL_COUNT] = {
    "pipe",
    "socketpair",
    "shm",
    "eventfd+shm",
};

static const char *const IPC_MSG_SIZE_NAMES[LB_IPC_MSG_SIZE_COUNT] = {
    "1 B",
    "4 KiB",
    "64 KiB",
};

static uint32_t ipc_scale_u32(uint32_t base, uint32_t per_ms, uint32_t minimum, uint32_t maximum)
{
    uint64_t value = (uint64_t)base * (uint64_t)per_ms;

    if (value < (uint64_t)minimum) {
        return minimum;
    }
    if (value > (uint64_t)maximum) {
        return maximum;
    }
    return (uint32_t)value;
}

static const char *ipc_sync_platform_name(const pal_ipc_sync_uncontended_result_t *result)
{
    if (result->entries[LB_IPC_SYNC_UNFAIR_LOCK].supported) {
        return "os_unfair_lock";
    }
    return "CAS fast-path";
}

static const pal_ipc_sync_entry_t *
ipc_sync_platform_entry(const pal_ipc_sync_uncontended_result_t *result)
{
    if (result->entries[LB_IPC_SYNC_UNFAIR_LOCK].supported) {
        return &result->entries[LB_IPC_SYNC_UNFAIR_LOCK];
    }
    return &result->entries[LB_IPC_SYNC_CAS];
}

static const char *ipc_contended_platform_name(const pal_ipc_sync_contended_result_t *result)
{
    if (result->entries[LB_IPC_CONTENDED_DISPATCH].supported) {
        return "dispatch_sem";
    }
    return "futex";
}

static const pal_ipc_contended_entry_t *
ipc_contended_platform_entry(const pal_ipc_sync_contended_result_t *result)
{
    if (result->entries[LB_IPC_CONTENDED_DISPATCH].supported) {
        return &result->entries[LB_IPC_CONTENDED_DISPATCH];
    }
    return &result->entries[LB_IPC_CONTENDED_FUTEX];
}

static bool ipc_sync_any_supported(const pal_ipc_sync_uncontended_result_t *result)
{
    uint32_t i = 0u;

    for (i = 0u; i < (uint32_t)LB_IPC_SYNC_KIND_COUNT; i++) {
        if (result->entries[i].supported) {
            return true;
        }
    }
    return false;
}

static bool ipc_contended_any_supported(const pal_ipc_sync_contended_result_t *result)
{
    uint32_t i = 0u;

    for (i = 0u; i < (uint32_t)LB_IPC_CONTENDED_KIND_COUNT; i++) {
        if (result->entries[i].supported) {
            return true;
        }
    }
    return false;
}

static void ipc_sync_print_ns_row(const lb_cfg_t *cfg, const char *name,
                                  const pal_ipc_sync_entry_t *entry)
{
    if (entry->supported && entry->ops > 0u) {
        const double ns_per_op = entry->ns_per_op;

        tty_header(cfg, "  %-18s %14.2f", name, ns_per_op);
        tty_csv_row(cfg, "ipc,sync,%s,ns_per_op,%.3f,ns", name, ns_per_op);
    } else {
        tty_header(cfg, "  %-18s %14s", name, "unsupported");
        tty_csv_row(cfg, "ipc,sync,%s,status,unsupported,text", name);
    }
}

static void ipc_sync_print_us_row(const lb_cfg_t *cfg, const char *name,
                                  const pal_ipc_contended_entry_t *entry)
{
    if (entry->supported && entry->handoffs > 0u) {
        const double us_per_handoff =
            ((double)entry->elapsed_ns / (double)entry->handoffs) / IPC_NS_PER_US;

        tty_header(cfg, "  %-18s %14.3f", name, us_per_handoff);
        tty_csv_row(cfg, "ipc,sync,%s,us_per_handoff,%.3f,us", name, us_per_handoff);
    } else {
        tty_header(cfg, "  %-18s %14s", name, "unsupported");
        tty_csv_row(cfg, "ipc,sync,%s,status,unsupported,text", name);
    }
}

static void ipc_sync_json_ns_row(const lb_cfg_t *cfg, bool *first, const char *name,
                                 const pal_ipc_sync_entry_t *entry)
{
    tty_json_printf(cfg, "%s{\"name\":", *first ? "" : ",");
    tty_json_string(cfg, name);
    tty_json_printf(cfg, ",\"ns_per_op\":%.3f,\"supported\":%s}", tty_json_finite(entry->ns_per_op),
                    entry->supported ? "true" : "false");
    *first = false;
}

static void ipc_sync_json_us_row(const lb_cfg_t *cfg, bool *first, const char *name,
                                 const pal_ipc_contended_entry_t *entry)
{
    double us_per_handoff = 0.0;

    if (entry->supported && entry->handoffs > 0u) {
        us_per_handoff = ((double)entry->elapsed_ns / (double)entry->handoffs) / IPC_NS_PER_US;
    }

    tty_json_printf(cfg, "%s{\"name\":", *first ? "" : ",");
    tty_json_string(cfg, name);
    tty_json_printf(cfg, ",\"us_per_handoff\":%.3f,\"supported\":%s}",
                    tty_json_finite(us_per_handoff), entry->supported ? "true" : "false");
    *first = false;
}

lb_status_t ipc_sync_run(const lb_cfg_t *cfg)
{
    pal_ipc_sync_uncontended_result_t uncontended = {0};
    pal_ipc_sync_contended_result_t contended = {0};
    uint32_t iterations = 0u;
    uint32_t round_trips = 0u;
    uint64_t baseline = 0u;
    lb_status_t status = LB_STATUS_OK;

    if (cfg == NULL) {
        return LB_STATUS_INVALID_ARG;
    }

    iterations = ipc_scale_u32(cfg->batch_ms, IPC_SYNC_ITERATIONS_PER_MS, IPC_SYNC_MIN_ITERATIONS,
                               IPC_SYNC_MAX_ITERATIONS);
    round_trips = ipc_scale_u32(cfg->batch_ms, IPC_CONTENDED_ROUNDS_PER_MS,
                                IPC_CONTENDED_MIN_ROUNDS, IPC_CONTENDED_MAX_ROUNDS);

    lb_bench_apply_runtime(cfg);
    tty_csv_row(cfg, "ipc,sync,primitive,metric,value,unit");
    tty_section(cfg, "IPC sync");
    tty_kv(cfg, "Iterations", "%" PRIu32 " lock/unlock pairs", iterations);
    tty_kv(cfg, "Handoffs", "%" PRIu32 " two-thread round trips", round_trips);
    baseline = stats_canary_baseline(LB_BENCH_CANARY_MS);

    status = pal_ipc_sync_uncontended(iterations, &uncontended);
    if (!ipc_sync_any_supported(&uncontended)) {
        tty_err("ipc sync: no uncontended primitive could be measured (status %d)", (int)status);
        return (status != LB_STATUS_OK) ? status : LB_STATUS_ERROR;
    }

    tty_blank(cfg);
    tty_header(cfg, "  %-18s %14s", "Primitive", "ns/op");
    tty_header(cfg, "  %-18s %14s", "---------", "-----");
    ipc_sync_print_ns_row(cfg, "pthread_mutex", &uncontended.entries[LB_IPC_SYNC_MUTEX]);
    ipc_sync_print_ns_row(cfg, "POSIX sem", &uncontended.entries[LB_IPC_SYNC_POSIX_SEM]);
    ipc_sync_print_ns_row(cfg, ipc_sync_platform_name(&uncontended),
                          ipc_sync_platform_entry(&uncontended));

    status = pal_ipc_sync_contended(round_trips, &contended);
    if (!ipc_contended_any_supported(&contended)) {
        tty_err("ipc sync: no contended primitive could be measured (status %d)", (int)status);
        return (status != LB_STATUS_OK) ? status : LB_STATUS_ERROR;
    }

    tty_blank(cfg);
    tty_header(cfg, "  %-18s %14s", "Primitive", "us/handoff");
    tty_header(cfg, "  %-18s %14s", "---------", "----------");
    ipc_sync_print_us_row(cfg, "pthread_cond", &contended.entries[LB_IPC_CONTENDED_COND]);
    ipc_sync_print_us_row(cfg, "POSIX sem", &contended.entries[LB_IPC_CONTENDED_POSIX_SEM]);
    ipc_sync_print_us_row(cfg, ipc_contended_platform_name(&contended),
                          ipc_contended_platform_entry(&contended));

    {
        bool first = true;

        tty_json_printf(cfg,
                        "{\"module\":\"ipc\",\"subtest\":\"sync\",\"iterations\":%" PRIu32
                        ",\"round_trips\":%" PRIu32 ",\"uncontended\":[",
                        iterations, round_trips);
        ipc_sync_json_ns_row(cfg, &first, "pthread_mutex", &uncontended.entries[LB_IPC_SYNC_MUTEX]);
        ipc_sync_json_ns_row(cfg, &first, "POSIX sem", &uncontended.entries[LB_IPC_SYNC_POSIX_SEM]);
        ipc_sync_json_ns_row(cfg, &first, ipc_sync_platform_name(&uncontended),
                             ipc_sync_platform_entry(&uncontended));
        tty_json_printf(cfg, "],\"contended\":[");
        first = true;
        ipc_sync_json_us_row(cfg, &first, "pthread_cond",
                             &contended.entries[LB_IPC_CONTENDED_COND]);
        ipc_sync_json_us_row(cfg, &first, "POSIX sem",
                             &contended.entries[LB_IPC_CONTENDED_POSIX_SEM]);
        ipc_sync_json_us_row(cfg, &first, ipc_contended_platform_name(&contended),
                             ipc_contended_platform_entry(&contended));
        tty_json_printf(cfg, "]}\n");
    }

    tty_blank(cfg);
    lb_bench_canary_finish(cfg, baseline, false);
    return LB_STATUS_OK;
}

static uint32_t ipc_msg_rounds(const lb_cfg_t *cfg)
{
    uint32_t rounds = 0u;
    uint32_t byte_cap = 0u;

    rounds =
        ipc_scale_u32(cfg->batch_ms, IPC_MSG_ROUNDS_PER_MS, IPC_MSG_MIN_ROUNDS, IPC_MSG_MAX_ROUNDS);
    byte_cap = (uint32_t)(IPC_MSG_64K_BUDGET_BYTES / (IPC_MSG_64K_BYTES * UINT64_C(2)));
    if (rounds > byte_cap) {
        rounds = byte_cap;
    }
    if (rounds < IPC_MSG_MIN_ROUNDS) {
        rounds = IPC_MSG_MIN_ROUNDS;
    }
    return rounds;
}

static void ipc_msg_format_latency(uint64_t oneway_ns, char *out, size_t capacity)
{
    if (oneway_ns < UINT64_C(1000)) {
        (void)snprintf(out, capacity, "%.2f ns", (double)oneway_ns);
    } else {
        (void)snprintf(out, capacity, "%.3f us", (double)oneway_ns / IPC_NS_PER_US);
    }
}

static void ipc_msg_format_throughput(uint64_t bytes, uint64_t messages, uint64_t elapsed_ns,
                                      char *out, size_t capacity)
{
    double mib_per_s = 0.0;

    if (bytes < IPC_MSG_THROUGHPUT_MIN_BYTES || elapsed_ns == 0u || messages == 0u) {
        (void)snprintf(out, capacity, "n/a");
        return;
    }

    mib_per_s = ((double)bytes * (double)messages * 1.0e9) / (double)elapsed_ns / (1024.0 * 1024.0);
    if (mib_per_s >= 1024.0) {
        (void)snprintf(out, capacity, "%.3f GiB/s", mib_per_s / 1024.0);
    } else {
        (void)snprintf(out, capacity, "%.2f MiB/s", mib_per_s);
    }
}

lb_status_t ipc_msg_run(const lb_cfg_t *cfg)
{
    pal_ipc_msg_result_t result = {0};
    uint32_t rounds = 0u;
    uint64_t baseline = 0u;
    bool any_supported = false;
    uint32_t channel;
    uint32_t size_index;
    lb_status_t status = LB_STATUS_OK;

    if (cfg == NULL) {
        return LB_STATUS_INVALID_ARG;
    }

    rounds = ipc_msg_rounds(cfg);

    lb_bench_apply_runtime(cfg);
    tty_csv_row(cfg, "ipc,msg,channel,size_bytes,status,oneway_ns,throughput_mib_s");
    tty_section(cfg, "IPC message transport");
    tty_kv(cfg, "Rounds", "%" PRIu32 " per channel/size", rounds);
    tty_kv(cfg, "Latency", "one-way (RTT / 2)");
    baseline = stats_canary_baseline(LB_BENCH_CANARY_MS);

    status = pal_ipc_msg(rounds, &result);
    for (channel = 0u; channel < (uint32_t)LB_IPC_MSG_CHANNEL_COUNT; channel++) {
        for (size_index = 0u; size_index < (uint32_t)LB_IPC_MSG_SIZE_COUNT; size_index++) {
            if (result.entries[channel][size_index].supported) {
                any_supported = true;
            }
        }
    }
    if (!any_supported) {
        tty_err("ipc msg: no message channel could be measured (status %d)", (int)status);
        return (status != LB_STATUS_OK) ? status : LB_STATUS_ERROR;
    }

    tty_blank(cfg);
    tty_header(cfg, "  %-13s %8s %14s %14s", "Channel", "Size", "one-way", "throughput");
    tty_header(cfg, "  %-13s %8s %14s %14s", "-------", "----", "-------", "----------");

    for (channel = 0u; channel < (uint32_t)LB_IPC_MSG_CHANNEL_COUNT; channel++) {
        for (size_index = 0u; size_index < (uint32_t)LB_IPC_MSG_SIZE_COUNT; size_index++) {
            const pal_ipc_msg_entry_t *entry = &result.entries[channel][size_index];
            const char *status_text = "unsupported";
            char latency[32] = {0};
            char throughput[32] = {0};
            uint64_t oneway_ns = 0u;
            double throughput_mib_s = 0.0;

            if (channel == (uint32_t)LB_IPC_MSG_CHANNEL_SHM && result.shm_skipped) {
                status_text = "skipped";
            } else if (entry->supported && entry->messages > 0u) {
                status_text = "ok";
                oneway_ns = entry->elapsed_ns / entry->messages;
                if (entry->bytes >= IPC_MSG_THROUGHPUT_MIN_BYTES && entry->elapsed_ns > 0u) {
                    throughput_mib_s = ((double)entry->bytes * (double)entry->messages * 1.0e9) /
                                       (double)entry->elapsed_ns / (1024.0 * 1024.0);
                }
            }

            if (oneway_ns > 0u) {
                ipc_msg_format_latency(oneway_ns, latency, sizeof(latency));
            } else {
                (void)snprintf(latency, sizeof(latency), "%s", status_text);
            }
            ipc_msg_format_throughput(entry->bytes, entry->messages, entry->elapsed_ns, throughput,
                                      sizeof(throughput));

            tty_header(cfg, "  %-13s %8s %14s %14s", IPC_MSG_CHANNEL_NAMES[channel],
                       IPC_MSG_SIZE_NAMES[size_index], latency, throughput);
            tty_csv_row(cfg, "ipc,msg,%s,%" PRIu64 ",%s,%" PRIu64 ",%.3f",
                        IPC_MSG_CHANNEL_NAMES[channel], entry->bytes, status_text, oneway_ns,
                        throughput_mib_s);
        }
    }

    tty_json_printf(cfg,
                    "{\"module\":\"ipc\",\"subtest\":\"msg\",\"rounds\":%" PRIu32
                    ",\"shm_skipped\":%s,\"entries\":[",
                    rounds, result.shm_skipped ? "true" : "false");
    {
        bool first = true;

        for (channel = 0u; channel < (uint32_t)LB_IPC_MSG_CHANNEL_COUNT; channel++) {
            for (size_index = 0u; size_index < (uint32_t)LB_IPC_MSG_SIZE_COUNT; size_index++) {
                const pal_ipc_msg_entry_t *entry = &result.entries[channel][size_index];
                const char *status_text = "unsupported";
                uint64_t oneway_ns = 0u;
                double throughput_mib_s = 0.0;

                if (channel == (uint32_t)LB_IPC_MSG_CHANNEL_SHM && result.shm_skipped) {
                    status_text = "skipped";
                } else if (entry->supported && entry->messages > 0u) {
                    status_text = "ok";
                    oneway_ns = entry->elapsed_ns / entry->messages;
                    if (entry->bytes >= IPC_MSG_THROUGHPUT_MIN_BYTES && entry->elapsed_ns > 0u) {
                        throughput_mib_s =
                            ((double)entry->bytes * (double)entry->messages * 1.0e9) /
                            (double)entry->elapsed_ns / (1024.0 * 1024.0);
                    }
                }

                tty_json_printf(cfg, "%s{\"channel\":", first ? "" : ",");
                tty_json_string(cfg, IPC_MSG_CHANNEL_NAMES[channel]);
                tty_json_printf(cfg, ",\"size_bytes\":%" PRIu64 ",\"size\":", entry->bytes);
                tty_json_string(cfg, IPC_MSG_SIZE_NAMES[size_index]);
                tty_json_printf(cfg, ",\"status\":");
                tty_json_string(cfg, status_text);
                tty_json_printf(cfg, ",\"oneway_ns\":%" PRIu64 ",\"throughput_mib_s\":%.3f}",
                                oneway_ns, tty_json_finite(throughput_mib_s));
                first = false;
            }
        }
    }
    tty_json_printf(cfg, "]}\n");

    tty_blank(cfg);
    lb_bench_canary_finish(cfg, baseline, false);
    return LB_STATUS_OK;
}
