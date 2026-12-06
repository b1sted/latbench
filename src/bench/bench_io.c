/* SPDX-License-Identifier: GPL-3.0 */

#include "bench.h"

#include <inttypes.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#include "bench_common.h"
#include "pal/pal_io.h"
#include "stats.h"
#include "tty.h"
#include "types.h"

#define IO_NS_PER_US 1000.0
#define IO_US_PER_MS 1000.0

#define IO_READ_MIN_SAMPLES 16u
#define IO_READ_MAX_SAMPLES 512u
#define IO_READ_SAMPLES_PER_MS 4u

#define IO_FSYNC_MIN_SAMPLES 16u
#define IO_FSYNC_MAX_SAMPLES 1024u
#define IO_FSYNC_SAMPLES_PER_MS 4u

static uint32_t io_scale_samples(uint32_t batch_ms, uint32_t per_ms, uint32_t minimum,
                                 uint32_t maximum)
{
    uint64_t value = (uint64_t)batch_ms * (uint64_t)per_ms;

    if (value < (uint64_t)minimum) {
        return minimum;
    }
    if (value > (uint64_t)maximum) {
        return maximum;
    }
    return (uint32_t)value;
}

static lb_status_t io_resolve_dir(const lb_cfg_t *cfg, const char *subtest, pal_io_dir_info_t *info,
                                  bool *skipped)
{
    lb_status_t status = LB_STATUS_OK;

    *skipped = false;
    status = pal_io_probe_dir(cfg->io_dir, info);
    if (status == LB_STATUS_OK) {
        if (info->is_tmpfs) {
            tty_warn("target directory is on tmpfs (RAM): %s", info->path);
        }
        return LB_STATUS_OK;
    }

    if (cfg->io_dir != NULL) {
        tty_err("io %s: cannot use --io-dir '%s' (status %d)", subtest, cfg->io_dir, (int)status);
        return (status == LB_STATUS_IO) ? LB_STATUS_IO : LB_STATUS_ERROR;
    }

    *skipped = true;
    return LB_STATUS_OK;
}

static lb_status_t io_print_skip(const lb_cfg_t *cfg, const char *subtest, const char *title)
{
    tty_section(cfg, title);
    tty_header(cfg,
               "  io %s: skipped (default directory is not writable or has less than 256 KiB "
               "free)",
               subtest);
    tty_csv_row(cfg, "io,%s,status,skipped,text", subtest);
    tty_json_printf(cfg, "{\"module\":\"io\",\"subtest\":\"%s\",\"status\":\"skipped\"}\n",
                    subtest);
    return LB_STATUS_OK;
}

static void io_percentiles_us(const uint64_t *raw, size_t count, double *scratch, double *p10_out,
                              double *p50_out, double *p90_out)
{
    size_t i = 0u;

    for (i = 0u; i < count; i++) {
        scratch[i] = (double)raw[i];
    }
    *p10_out = stats_percentile(scratch, count, 10.0) / IO_NS_PER_US;
    *p50_out = stats_percentile(scratch, count, 50.0) / IO_NS_PER_US;
    *p90_out = stats_percentile(scratch, count, 90.0) / IO_NS_PER_US;
}

lb_status_t io_read_run(const lb_cfg_t *cfg)
{
    pal_io_dir_info_t info = {0};
    pal_io_read_result_t result = {0};
    uint64_t *direct_raw = NULL;
    uint64_t *cached_raw = NULL;
    double *scratch = NULL;
    uint32_t samples = 0u;
    uint64_t baseline = 0u;
    double direct_p10_us = 0.0;
    double direct_p50_us = 0.0;
    double direct_p90_us = 0.0;
    double cached_p10_us = 0.0;
    double cached_p50_us = 0.0;
    double cached_p90_us = 0.0;
    bool direct_ok = false;
    bool skipped = false;
    char size_buf[32] = {0};
    lb_status_t status = LB_STATUS_OK;

    if (cfg == NULL) {
        return LB_STATUS_INVALID_ARG;
    }

    tty_csv_row(cfg, "io,read,metric,value,unit");
    lb_bench_apply_runtime(cfg);

    status = io_resolve_dir(cfg, "read", &info, &skipped);
    if (status != LB_STATUS_OK) {
        return status;
    }
    if (skipped) {
        return io_print_skip(cfg, "read", "I/O read");
    }

    samples = io_scale_samples(cfg->batch_ms, IO_READ_SAMPLES_PER_MS, IO_READ_MIN_SAMPLES,
                               IO_READ_MAX_SAMPLES);

    direct_raw = malloc((size_t)samples * sizeof(*direct_raw));
    cached_raw = malloc((size_t)samples * sizeof(*cached_raw));
    scratch = malloc((size_t)samples * sizeof(*scratch));
    if (direct_raw == NULL || cached_raw == NULL || scratch == NULL) {
        tty_err("io read: cannot allocate sample buffers");
        status = LB_STATUS_NOMEM;
        goto cleanup;
    }

    tty_section(cfg, "I/O read");
    tty_kv(cfg, "Directory", "%s", info.path);
    tty_kv(cfg, "Filesystem", "%s", info.fs_name);
    tty_kv(cfg, "Samples", "%" PRIu32 " random 4 KiB reads", samples);
    baseline = stats_canary_baseline(LB_BENCH_CANARY_MS);

    status =
        pal_io_read_probe(cfg->io_dir, samples, direct_raw, cached_raw, (size_t)samples, &result);
    if (status != LB_STATUS_OK) {
        tty_err("io read: probe failed (status %d)", (int)status);
        goto cleanup;
    }
    if (result.cached_count == 0u) {
        tty_err("io read: probe produced no cached samples");
        status = LB_STATUS_ERROR;
        goto cleanup;
    }

    if (result.direct_supported && result.direct_count > 0u) {
        io_percentiles_us(direct_raw, result.direct_count, scratch, &direct_p10_us, &direct_p50_us,
                          &direct_p90_us);
        direct_ok = true;
    }
    io_percentiles_us(cached_raw, result.cached_count, scratch, &cached_p10_us, &cached_p50_us,
                      &cached_p90_us);

    (void)tty_format_bytes(result.file_bytes, size_buf, sizeof(size_buf));
    tty_kv(cfg, "File", "%s", size_buf);

    tty_blank(cfg);
    tty_header(cfg, "  %-10s %12s %12s %12s", "Path", "p10 us", "p50 us", "p90 us");
    if (direct_ok) {
        tty_header(cfg, "  %-10s %12.3f %12.3f %12.3f", "direct", direct_p10_us, direct_p50_us,
                   direct_p90_us);
    } else {
        tty_header(cfg, "  %-10s %12s %12s %12s", "direct", "unsupported", "", "");
    }
    tty_header(cfg, "  %-10s %12.3f %12.3f %12.3f", "cached", cached_p10_us, cached_p50_us,
               cached_p90_us);

    tty_csv_row(cfg, "io,read,file_bytes,%" PRIu64 ",bytes", result.file_bytes);
    tty_csv_row(cfg, "io,read,samples,%zu,count", result.cached_count);
    if (direct_ok) {
        tty_csv_row(cfg, "io,read,direct_p10_us,%.3f,us", direct_p10_us);
        tty_csv_row(cfg, "io,read,direct_p50_us,%.3f,us", direct_p50_us);
        tty_csv_row(cfg, "io,read,direct_p90_us,%.3f,us", direct_p90_us);
    } else {
        tty_csv_row(cfg, "io,read,direct,unsupported,text");
    }
    tty_csv_row(cfg, "io,read,cached_p10_us,%.3f,us", cached_p10_us);
    tty_csv_row(cfg, "io,read,cached_p50_us,%.3f,us", cached_p50_us);
    tty_csv_row(cfg, "io,read,cached_p90_us,%.3f,us", cached_p90_us);

    tty_json_printf(cfg, "{\"module\":\"io\",\"subtest\":\"read\",\"path\":");
    tty_json_string(cfg, info.path);
    tty_json_printf(cfg, ",\"fs\":");
    tty_json_string(cfg, info.fs_name);
    tty_json_printf(cfg,
                    ",\"file_bytes\":%" PRIu64 ",\"samples\":%zu,\"direct_supported\":%s,"
                    "\"direct_p10_us\":%.3f,\"direct_p50_us\":%.3f,\"direct_p90_us\":%.3f,"
                    "\"cached_p10_us\":%.3f,\"cached_p50_us\":%.3f,\"cached_p90_us\":%.3f}\n",
                    result.file_bytes, result.cached_count, direct_ok ? "true" : "false",
                    tty_json_finite(direct_p10_us), tty_json_finite(direct_p50_us),
                    tty_json_finite(direct_p90_us), tty_json_finite(cached_p10_us),
                    tty_json_finite(cached_p50_us), tty_json_finite(cached_p90_us));

    tty_blank(cfg);
    lb_bench_canary_finish(cfg, baseline, false);
    status = LB_STATUS_OK;

cleanup:
    free(scratch);
    free(cached_raw);
    free(direct_raw);
    return status;
}

lb_status_t io_fsync_run(const lb_cfg_t *cfg)
{
    pal_io_dir_info_t info = {0};
    pal_io_fsync_result_t result = {0};
    uint64_t *fsync_raw = NULL;
    uint64_t *datasync_raw = NULL;
    uint64_t *pwrite_raw = NULL;
    double *scratch = NULL;
    uint32_t capacity = 0u;
    size_t pwrite_capacity = 0u;
    uint64_t baseline = 0u;
    double fsync_p10_us = 0.0;
    double fsync_p50_us = 0.0;
    double fsync_p90_us = 0.0;
    double datasync_p10_us = 0.0;
    double datasync_p50_us = 0.0;
    double datasync_p90_us = 0.0;
    double pwrite_p10_us = 0.0;
    double pwrite_p50_us = 0.0;
    double pwrite_p90_us = 0.0;
    double divisor = 1.0;
    const char *unit = "us";
    bool datasync_ok = false;
    bool pwrite_ok = false;
    bool skipped = false;
    char size_buf[32] = {0};
    lb_status_t status = LB_STATUS_OK;

    if (cfg == NULL) {
        return LB_STATUS_INVALID_ARG;
    }

    tty_csv_row(cfg, "io,fsync,metric,value,unit");
    lb_bench_apply_runtime(cfg);

    status = io_resolve_dir(cfg, "fsync", &info, &skipped);
    if (status != LB_STATUS_OK) {
        return status;
    }
    if (skipped) {
        return io_print_skip(cfg, "fsync", "I/O fsync");
    }

    capacity = io_scale_samples(cfg->batch_ms, IO_FSYNC_SAMPLES_PER_MS, IO_FSYNC_MIN_SAMPLES,
                                IO_FSYNC_MAX_SAMPLES);
    pwrite_capacity = (size_t)capacity * 2u;

    fsync_raw = malloc((size_t)capacity * sizeof(*fsync_raw));
    datasync_raw = malloc((size_t)capacity * sizeof(*datasync_raw));
    pwrite_raw = malloc(pwrite_capacity * sizeof(*pwrite_raw));
    scratch = malloc(pwrite_capacity * sizeof(*scratch));
    if (fsync_raw == NULL || datasync_raw == NULL || pwrite_raw == NULL || scratch == NULL) {
        tty_err("io fsync: cannot allocate sample buffers");
        status = LB_STATUS_NOMEM;
        goto cleanup;
    }

    tty_section(cfg, "I/O fsync");
    tty_kv(cfg, "Directory", "%s", info.path);
    tty_kv(cfg, "Filesystem", "%s", info.fs_name);
    tty_kv(cfg, "Minimum samples", "%" PRIu32 " per operation", IO_FSYNC_MIN_SAMPLES);
    baseline = stats_canary_baseline(LB_BENCH_CANARY_MS);

    status =
        pal_io_fsync_probe(cfg->io_dir, cfg->batch_ms, IO_FSYNC_MIN_SAMPLES, fsync_raw,
                           datasync_raw, pwrite_raw, pwrite_capacity, (size_t)capacity, &result);
    if (status != LB_STATUS_OK) {
        tty_err("io fsync: probe failed (status %d)", (int)status);
        goto cleanup;
    }
    if (result.fsync_count == 0u) {
        tty_err("io fsync: probe produced no fsync samples");
        status = LB_STATUS_ERROR;
        goto cleanup;
    }

    io_percentiles_us(fsync_raw, result.fsync_count, scratch, &fsync_p10_us, &fsync_p50_us,
                      &fsync_p90_us);
    if (result.datasync_supported && result.datasync_count > 0u) {
        io_percentiles_us(datasync_raw, result.datasync_count, scratch, &datasync_p10_us,
                          &datasync_p50_us, &datasync_p90_us);
        datasync_ok = true;
    }
    if (result.pwrite_count > 0u) {
        io_percentiles_us(pwrite_raw, result.pwrite_count, scratch, &pwrite_p10_us, &pwrite_p50_us,
                          &pwrite_p90_us);
        pwrite_ok = true;
    }

    if (fsync_p50_us >= IO_US_PER_MS) {
        divisor = IO_US_PER_MS;
        unit = "ms";
    }

    (void)tty_format_bytes(result.file_bytes, size_buf, sizeof(size_buf));
    tty_kv(cfg, "File", "%s", size_buf);
    tty_kv(cfg, "Samples", "fsync %zu, datasync %zu, pwrite %zu", result.fsync_count,
           result.datasync_count, result.pwrite_count);

    tty_blank(cfg);
    tty_header(cfg, "  %-22s %12s %12s %12s", "Operation", "p10", "p50", "p90");
    tty_header(cfg, "  %-22s %12s %12s %12s", "---------", "---", "---", "---");
    tty_header(cfg, "  %-22s %12.3f %12.3f %12.3f", "fsync", fsync_p10_us / divisor,
               fsync_p50_us / divisor, fsync_p90_us / divisor);
    if (datasync_ok) {
        tty_header(cfg, "  %-22s %12.3f %12.3f %12.3f", "fdatasync/F_FULLFSYNC",
                   datasync_p10_us / divisor, datasync_p50_us / divisor, datasync_p90_us / divisor);
    } else {
        tty_header(cfg, "  %-22s %12s %12s %12s", "fdatasync/F_FULLFSYNC", "unsupported", "", "");
    }
    if (pwrite_ok) {
        tty_header(cfg, "  %-22s %12.3f %12.3f %12.3f", "pwrite (4 KiB)", pwrite_p10_us / divisor,
                   pwrite_p50_us / divisor, pwrite_p90_us / divisor);
    } else {
        tty_header(cfg, "  %-22s %12s %12s %12s", "pwrite (4 KiB)", "unsupported", "", "");
    }
    tty_kv(cfg, "Unit", "%s", unit);

    tty_csv_row(cfg, "io,fsync,file_bytes,%" PRIu64 ",bytes", result.file_bytes);
    tty_csv_row(cfg, "io,fsync,fsync_samples,%zu,count", result.fsync_count);
    tty_csv_row(cfg, "io,fsync,fsync_p10_us,%.3f,us", fsync_p10_us);
    tty_csv_row(cfg, "io,fsync,fsync_p50_us,%.3f,us", fsync_p50_us);
    tty_csv_row(cfg, "io,fsync,fsync_p90_us,%.3f,us", fsync_p90_us);
    if (datasync_ok) {
        tty_csv_row(cfg, "io,fsync,datasync_samples,%zu,count", result.datasync_count);
        tty_csv_row(cfg, "io,fsync,datasync_p10_us,%.3f,us", datasync_p10_us);
        tty_csv_row(cfg, "io,fsync,datasync_p50_us,%.3f,us", datasync_p50_us);
        tty_csv_row(cfg, "io,fsync,datasync_p90_us,%.3f,us", datasync_p90_us);
    } else {
        tty_csv_row(cfg, "io,fsync,datasync,unsupported,text");
    }
    if (pwrite_ok) {
        tty_csv_row(cfg, "io,fsync,pwrite_samples,%zu,count", result.pwrite_count);
        tty_csv_row(cfg, "io,fsync,pwrite_p10_us,%.3f,us", pwrite_p10_us);
        tty_csv_row(cfg, "io,fsync,pwrite_p50_us,%.3f,us", pwrite_p50_us);
        tty_csv_row(cfg, "io,fsync,pwrite_p90_us,%.3f,us", pwrite_p90_us);
    } else {
        tty_csv_row(cfg, "io,fsync,pwrite,unsupported,text");
    }

    tty_json_printf(cfg, "{\"module\":\"io\",\"subtest\":\"fsync\",\"path\":");
    tty_json_string(cfg, info.path);
    tty_json_printf(cfg, ",\"fs\":");
    tty_json_string(cfg, info.fs_name);
    tty_json_printf(cfg,
                    ",\"file_bytes\":%" PRIu64 ",\"fsync_samples\":%zu,"
                    "\"datasync_supported\":%s,\"datasync_samples\":%zu,"
                    "\"pwrite_samples\":%zu,"
                    "\"fsync_p10_us\":%.3f,\"fsync_p50_us\":%.3f,\"fsync_p90_us\":%.3f,"
                    "\"datasync_p10_us\":%.3f,\"datasync_p50_us\":%.3f,"
                    "\"datasync_p90_us\":%.3f,"
                    "\"pwrite_p10_us\":%.3f,\"pwrite_p50_us\":%.3f,\"pwrite_p90_us\":%.3f}\n",
                    result.file_bytes, result.fsync_count, datasync_ok ? "true" : "false",
                    result.datasync_count, result.pwrite_count, tty_json_finite(fsync_p10_us),
                    tty_json_finite(fsync_p50_us), tty_json_finite(fsync_p90_us),
                    tty_json_finite(datasync_p10_us), tty_json_finite(datasync_p50_us),
                    tty_json_finite(datasync_p90_us), tty_json_finite(pwrite_p10_us),
                    tty_json_finite(pwrite_p50_us), tty_json_finite(pwrite_p90_us));

    tty_blank(cfg);
    lb_bench_canary_finish(cfg, baseline, false);
    status = LB_STATUS_OK;

cleanup:
    free(scratch);
    free(pwrite_raw);
    free(datasync_raw);
    free(fsync_raw);
    return status;
}
