/* SPDX-License-Identifier: GPL-3.0 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "cli.h"
#include "tty.h"
#include "types.h"
#include "../test_common.h"

#define TEST_CAPTURE_ERR "test_cli_capture.err"
#define TEST_MAX_ARGS 32
#define TEST_ARG_LEN 64u

static int g_checks = 0;
static int g_failures = 0;

static void check_true(bool condition, const char *name)
{
    test_check_to(stdout, &g_checks, &g_failures, condition, name);
}

static lb_status_t parse_list(const char *const *args, int count, lb_cfg_t *cfg,
                              lb_cli_result_t *res)
{
    /*
     * lb_cli_parse() keeps pointers into argv, so the backing storage must
     * outlive the call. Keep it static; the tests only inspect one parse
     * result before issuing the next call.
     */
    static char storage[TEST_MAX_ARGS][TEST_ARG_LEN];
    static char *argv[TEST_MAX_ARGS];
    int i = 0;

    if (count < 0 || count > TEST_MAX_ARGS) {
        return LB_STATUS_INVALID_ARG;
    }
    for (i = 0; i < count; i++) {
        (void)snprintf(storage[i], sizeof(storage[i]), "%s", args[i]);
        argv[i] = storage[i];
    }

    lb_cfg_init(cfg);
    return lb_cli_parse(count, argv, cfg, res);
}

static void test_defaults(void)
{
    lb_cfg_t cfg = {0};
    lb_cli_result_t res = {0};
    const char *const args[1] = {"latbench"};
    const lb_status_t status = parse_list(args, 1, &cfg, &res);

    check_true(status == LB_STATUS_OK, "bare invocation parses cleanly");
    check_true(cfg.cpu_id == -1, "default cpu_id is -1");
    check_true(cfg.batch_ms == 20u, "default batch_ms is 20");
    check_true(cfg.cool_ms == 0u, "default cool_ms is 0");
    check_true(cfg.no_thp && !cfg.thp_set, "default THP policy is no-thp and unset");
    check_true(cfg.os_ctx_mode == LB_OS_CTX_BOTH, "default os ctx mode is both");
    check_true(res.module_name == NULL && res.subtest_name == NULL, "no positional args");
}

static void test_valid_flags(void)
{
    lb_cfg_t cfg = {0};
    lb_cli_result_t res = {0};
    const char *const dram_args[] = {
        "latbench", "dram",      "bw",        "--cpu",      "2",     "--qos",
        "perf",     "--max-mem", "128",       "--batch-ms", "50",    "--cool-ms",
        "10",       "--thp",     "--threads", "4",          "--csv", "--no-color",
    };
    const char *const numa_args[] = {"latbench", "numa", "bw", "--threads", "4"};
    const char *const json_args[] = {"latbench", "auto", "--json"};
    const char *const emit_args[] = {"latbench", "auto",   "--out-dir",
                                     "/tmp",     "--emit", "text,csv,json"};
    const char *const out_dir_default[] = {"latbench", "auto", "--out-dir", "/tmp"};
    const char *const dram_scale_args[] = {"latbench", "auto", "--dram-scale", "6"};
    const char *const repeat_args[] = {"latbench", "auto",          "--repeat",
                                       "3",        "--raw-samples", "raw.csv"};
    const char *const quiet_args[] = {"latbench", "auto", "--quiet"};
    const char *const ctx_args[] = {"latbench", "os", "ctx", "--mode", "proc"};
    const char *const io_args[] = {"latbench", "io", "read", "--io-dir", "/tmp"};
    const char *const io_help_args[] = {"latbench", "io", "--io-dir", "/tmp", "--help"};
    const char *const ipc_sync_args[] = {"latbench", "ipc", "sync"};
    const char *const ipc_msg_args[] = {"latbench", "ipc", "msg"};
    const char *const help_args[] = {"latbench", "--help", "--no-color"};
    const char *const ver_args[] = {"latbench", "-V"};

    check_true(parse_list(dram_args, (int)(sizeof(dram_args) / sizeof(dram_args[0])), &cfg, &res) ==
                   LB_STATUS_OK,
               "dram bw with full options succeeds");
    check_true(strcmp(res.module_name, "dram") == 0 && strcmp(res.subtest_name, "bw") == 0,
               "positional module and subtest are recorded");
    check_true(cfg.cpu_id == 2 && cfg.qos_set && cfg.qos_perf, "cpu and qos perf are parsed");
    check_true(cfg.max_mem_mb == 128u && cfg.batch_ms == 50u && cfg.cool_ms == 10u,
               "numeric options are parsed");
    check_true(!cfg.no_thp && cfg.thp_set, "--thp overrides default no-thp");
    check_true(cfg.threads == 4u && cfg.csv && cfg.no_color, "--threads, --csv, --no-color parsed");

    check_true(parse_list(numa_args, (int)(sizeof(numa_args) / sizeof(numa_args[0])), &cfg, &res) ==
                   LB_STATUS_OK,
               "numa bw --threads succeeds");
    check_true(cfg.threads == 4u, "numa bw records --threads value");

    check_true(parse_list(json_args, (int)(sizeof(json_args) / sizeof(json_args[0])), &cfg, &res) ==
                   LB_STATUS_OK,
               "auto --json succeeds");
    check_true(cfg.json && !cfg.csv, "--json sets json flag without csv");

    check_true(parse_list(emit_args, (int)(sizeof(emit_args) / sizeof(emit_args[0])), &cfg, &res) ==
                   LB_STATUS_OK,
               "auto --out-dir /tmp --emit text,csv,json succeeds");
    check_true(cfg.auto_out_dir != NULL && strcmp(cfg.auto_out_dir, "/tmp") == 0 &&
                   cfg.auto_emit_mask == (LB_EMIT_TEXT | LB_EMIT_CSV | LB_EMIT_JSON),
               "--out-dir and --emit populate cfg");

    check_true(parse_list(out_dir_default,
                          (int)(sizeof(out_dir_default) / sizeof(out_dir_default[0])), &cfg,
                          &res) == LB_STATUS_OK,
               "auto --out-dir without --emit succeeds");
    check_true(cfg.auto_emit_mask == (LB_EMIT_TEXT | LB_EMIT_CSV | LB_EMIT_JSON),
               "--out-dir defaults to all formats");

    check_true(parse_list(dram_scale_args,
                          (int)(sizeof(dram_scale_args) / sizeof(dram_scale_args[0])), &cfg,
                          &res) == LB_STATUS_OK,
               "auto --dram-scale 6 succeeds");
    check_true(cfg.dram_scale == 6u, "--dram-scale stores multiplier");

    check_true(parse_list(repeat_args, (int)(sizeof(repeat_args) / sizeof(repeat_args[0])), &cfg,
                          &res) == LB_STATUS_OK,
               "auto --repeat 3 --raw-samples raw.csv succeeds");
    check_true(cfg.repeat == 3u && cfg.raw_samples != NULL &&
                   strcmp(cfg.raw_samples, "raw.csv") == 0,
               "--repeat and --raw-samples populate cfg");

    check_true(parse_list(quiet_args, (int)(sizeof(quiet_args) / sizeof(quiet_args[0])), &cfg,
                          &res) == LB_STATUS_OK,
               "auto --quiet succeeds");
    check_true(cfg.quiet, "--quiet sets the quiet flag");

    check_true(parse_list(ctx_args, (int)(sizeof(ctx_args) / sizeof(ctx_args[0])), &cfg, &res) ==
                   LB_STATUS_OK,
               "os ctx --mode proc succeeds");
    check_true(res.mode_set && !res.mode_is_topo && cfg.os_ctx_mode == LB_OS_CTX_PROC,
               "--mode proc updates os_ctx_mode");

    check_true(parse_list(io_args, (int)(sizeof(io_args) / sizeof(io_args[0])), &cfg, &res) ==
                   LB_STATUS_OK,
               "io read --io-dir /tmp succeeds");
    check_true(strcmp(res.module_name, "io") == 0 && strcmp(res.subtest_name, "read") == 0,
               "io read positional names are recorded");
    check_true(cfg.io_dir != NULL && strcmp(cfg.io_dir, "/tmp") == 0,
               "--io-dir stores the probe directory");

    check_true(parse_list(io_help_args, (int)(sizeof(io_help_args) / sizeof(io_help_args[0])), &cfg,
                          &res) == LB_STATUS_OK,
               "io --io-dir /tmp --help succeeds");
    check_true(res.show_help && cfg.io_dir != NULL && strcmp(cfg.io_dir, "/tmp") == 0,
               "--help keeps scanning and records --io-dir");

    check_true(parse_list(ipc_sync_args, (int)(sizeof(ipc_sync_args) / sizeof(ipc_sync_args[0])),
                          &cfg, &res) == LB_STATUS_OK,
               "ipc sync succeeds");
    check_true(strcmp(res.module_name, "ipc") == 0 && strcmp(res.subtest_name, "sync") == 0,
               "ipc sync positional names are recorded");

    check_true(parse_list(ipc_msg_args, (int)(sizeof(ipc_msg_args) / sizeof(ipc_msg_args[0])), &cfg,
                          &res) == LB_STATUS_OK,
               "ipc msg succeeds");
    check_true(strcmp(res.module_name, "ipc") == 0 && strcmp(res.subtest_name, "msg") == 0,
               "ipc msg positional names are recorded");

    check_true(parse_list(help_args, (int)(sizeof(help_args) / sizeof(help_args[0])), &cfg, &res) ==
                   LB_STATUS_OK,
               "--help with trailing --no-color succeeds");
    check_true(res.show_help && cfg.no_color, "--help continues scanning for --no-color");

    check_true(parse_list(ver_args, (int)(sizeof(ver_args) / sizeof(ver_args[0])), &cfg, &res) ==
                   LB_STATUS_OK,
               "-V succeeds");
    check_true(res.show_version, "-V sets show_version");
    tty_set_no_color(false);
}

static void test_invalid_flags(void)
{
    lb_cfg_t cfg = {0};
    lb_cli_result_t res = {0};
    const char *const bad_unknown[] = {"latbench", "--nope"};
    const char *const bad_cpu_neg[] = {"latbench", "sys", "info", "--cpu", "-1"};
    const char *const bad_cpu_txt[] = {"latbench", "sys", "info", "--cpu", "abc"};
    const char *const bad_qos[] = {"latbench", "sys", "info", "--qos", "fast"};
    const char *const bad_mode[] = {"latbench", "os", "ctx", "--mode", "bad"};
    const char *const bad_missing[] = {"latbench", "--cpu"};
    const char *const bad_threads_zero[] = {"latbench", "dram", "bw", "--threads", "0"};
    const char *const bad_threads_scope[] = {"latbench", "mem", "size", "--threads", "2"};
    const char *const bad_threads_numa[] = {"latbench", "numa", "dist", "--threads", "2"};
    const char *const bad_io_dir_missing[] = {"latbench", "io", "read", "--io-dir"};
    const char *const bad_io_dir_empty[] = {"latbench", "io", "read", "--io-dir", ""};
    const char *const bad_io_dir_scope_mem[] = {"latbench", "mem", "size", "--io-dir", "/tmp"};
    const char *const bad_io_dir_scope_auto[] = {"latbench", "auto", "--io-dir", "/tmp"};
    const char *const bad_ipc_threads[] = {"latbench", "ipc", "sync", "--threads", "2"};
    const char *const bad_io_mode[] = {"latbench", "io", "read", "--mode", "cas"};
    const char *const bad_csv_json[] = {"latbench", "auto", "--csv", "--json"};
    const char *const bad_extra_pos[] = {"latbench", "sys", "info", "extra"};
    const char *const bad_emit_no_dir[] = {"latbench", "auto", "--emit", "csv"};
    const char *const bad_emit_bad_val[] = {"latbench", "auto",   "--out-dir",
                                            "/tmp",     "--emit", "xml"};
    const char *const bad_out_dir_scope[] = {"latbench", "sys", "info", "--out-dir", "/tmp"};
    const char *const bad_out_dir_empty[] = {"latbench", "auto", "--out-dir", ""};
    const char *const bad_dram_scale_zero[] = {"latbench", "auto", "--dram-scale", "0"};
    const char *const bad_dram_scale_scope[] = {"latbench", "sys", "info", "--dram-scale", "4"};
    const char *const bad_repeat_zero[] = {"latbench", "auto", "--repeat", "0"};
    const char *const bad_repeat_huge[] = {"latbench", "auto", "--repeat", "65"};
    const char *const bad_repeat_scope[] = {"latbench", "sys", "info", "--repeat", "3"};
    const char *const bad_raw_empty[] = {"latbench", "auto", "--raw-samples", ""};
    char dummy_arg[] = "latbench";
    char *dummy_argv[1] = {NULL};
    FILE *err_file = NULL;
    char err_buf[512] = {0};
    size_t err_bytes = 0u;

    dummy_argv[0] = dummy_arg;
    check_true(parse_list(bad_unknown, 2, &cfg, &res) == LB_STATUS_INVALID_ARG,
               "unknown option is rejected");
    check_true(parse_list(bad_cpu_neg, 5, &cfg, &res) == LB_STATUS_INVALID_ARG,
               "negative --cpu is rejected");
    check_true(parse_list(bad_cpu_txt, 5, &cfg, &res) == LB_STATUS_INVALID_ARG,
               "non-numeric --cpu is rejected");
    check_true(parse_list(bad_qos, 5, &cfg, &res) == LB_STATUS_INVALID_ARG,
               "invalid --qos is rejected");
    check_true(parse_list(bad_mode, 5, &cfg, &res) == LB_STATUS_INVALID_ARG,
               "invalid --mode is rejected");
    check_true(parse_list(bad_missing, 2, &cfg, &res) == LB_STATUS_INVALID_ARG,
               "option without value is rejected");
    check_true(parse_list(bad_threads_zero, 5, &cfg, &res) == LB_STATUS_INVALID_ARG,
               "--threads 0 is rejected");
    check_true(parse_list(bad_threads_scope, 5, &cfg, &res) == LB_STATUS_INVALID_ARG,
               "--threads outside dram bw is rejected");
    check_true(parse_list(bad_threads_numa, 5, &cfg, &res) == LB_STATUS_INVALID_ARG,
               "--threads on numa dist is rejected");
    check_true(parse_list(bad_io_dir_missing, 4, &cfg, &res) == LB_STATUS_INVALID_ARG,
               "--io-dir without a value is rejected");
    check_true(parse_list(bad_io_dir_empty, 5, &cfg, &res) == LB_STATUS_INVALID_ARG,
               "--io-dir with an empty path is rejected");
    check_true(parse_list(bad_io_dir_scope_mem, 5, &cfg, &res) == LB_STATUS_INVALID_ARG,
               "--io-dir outside the io module is rejected");
    check_true(parse_list(bad_io_dir_scope_auto, 4, &cfg, &res) == LB_STATUS_INVALID_ARG,
               "--io-dir on auto is rejected");
    check_true(parse_list(bad_ipc_threads, 5, &cfg, &res) == LB_STATUS_INVALID_ARG,
               "--threads on ipc sync is rejected");
    check_true(parse_list(bad_io_mode, 5, &cfg, &res) == LB_STATUS_OK,
               "io read --mode cas parses for the mode validator");
    check_true(!lb_cli_mode_valid(res.module_name, res.subtest_name, res.mode_is_topo),
               "io read --mode cas is rejected by the mode check");
    check_true(parse_list(bad_csv_json, 4, &cfg, &res) == LB_STATUS_INVALID_ARG,
               "--csv and --json together are rejected");
    check_true(parse_list(bad_extra_pos, 4, &cfg, &res) == LB_STATUS_INVALID_ARG,
               "third positional argument is rejected");
    check_true(parse_list(bad_emit_no_dir, 4, &cfg, &res) == LB_STATUS_INVALID_ARG,
               "--emit without --out-dir is rejected");
    check_true(parse_list(bad_emit_bad_val, 6, &cfg, &res) == LB_STATUS_INVALID_ARG,
               "--emit with unknown format is rejected");
    check_true(parse_list(bad_out_dir_scope, 5, &cfg, &res) == LB_STATUS_INVALID_ARG,
               "--out-dir outside auto is rejected");
    check_true(parse_list(bad_out_dir_empty, 4, &cfg, &res) == LB_STATUS_INVALID_ARG,
               "--out-dir with empty path is rejected");
    check_true(parse_list(bad_dram_scale_zero, 4, &cfg, &res) == LB_STATUS_INVALID_ARG,
               "--dram-scale 0 is rejected");
    check_true(parse_list(bad_dram_scale_scope, 5, &cfg, &res) == LB_STATUS_INVALID_ARG,
               "--dram-scale outside auto/dram is rejected");
    check_true(parse_list(bad_repeat_zero, 4, &cfg, &res) == LB_STATUS_INVALID_ARG,
               "--repeat 0 is rejected");
    check_true(parse_list(bad_repeat_huge, 4, &cfg, &res) == LB_STATUS_INVALID_ARG,
               "--repeat > 64 is rejected");
    check_true(parse_list(bad_repeat_scope, 5, &cfg, &res) == LB_STATUS_INVALID_ARG,
               "--repeat outside auto is rejected");
    check_true(parse_list(bad_raw_empty, 4, &cfg, &res) == LB_STATUS_INVALID_ARG,
               "--raw-samples with empty path is rejected");

    check_true(lb_cli_parse(1, NULL, &cfg, &res) == LB_STATUS_INVALID_ARG, "NULL argv is rejected");
    check_true(lb_cli_parse(1, dummy_argv, NULL, &res) == LB_STATUS_INVALID_ARG,
               "NULL cfg is rejected");
    check_true(lb_cli_parse(1, dummy_argv, &cfg, NULL) == LB_STATUS_INVALID_ARG,
               "NULL out is rejected");

    (void)fflush(stderr);
    err_file = fopen(TEST_CAPTURE_ERR, "r");
    if (err_file != NULL) {
        err_bytes = fread(err_buf, 1u, sizeof(err_buf) - 1u, err_file);
        err_buf[err_bytes] = '\0';
        (void)fclose(err_file);
    }
    check_true(strstr(err_buf, "[ERROR]") != NULL, "CLI parse errors emit [ERROR] to stderr");
}

static void test_parse_edge_cases(void)
{
    lb_cfg_t cfg = {0};
    lb_cli_result_t res = {0};
    const char *const ver_short_circuit[] = {"latbench", "--version", "--nope"};
    const char *const help_threads_scope[] = {"latbench",  "mem", "size",
                                              "--threads", "2",   "--help"};
    const char *const help_csv_json[] = {"latbench", "--help", "--csv", "--json"};
    const char *const help_out_dir[] = {"latbench", "auto", "--out-dir", "/tmp", "--help"};

    check_true(parse_list(ver_short_circuit, 3, &cfg, &res) == LB_STATUS_OK,
               "--version stops parsing before later arguments");
    check_true(res.show_version && !res.show_help && res.module_name == NULL,
               "--version records its flag and leaves positionals unset");

    check_true(parse_list(help_threads_scope, 6, &cfg, &res) == LB_STATUS_OK,
               "--help bypasses --threads scope validation");
    check_true(res.show_help && cfg.threads == 2u, "--help keeps scanning and records --threads");

    check_true(parse_list(help_csv_json, 4, &cfg, &res) == LB_STATUS_INVALID_ARG,
               "--help does not suppress the --csv/--json conflict");

    check_true(parse_list(help_out_dir, 5, &cfg, &res) == LB_STATUS_OK,
               "--help bypasses --out-dir scope validation");
    check_true(res.show_help && cfg.auto_emit_mask == 0u,
               "--out-dir default mask is not applied when --help is present");
}

static void test_lookup_and_modes(void)
{
    const lb_module_t *dram = lb_cli_find_module("dram");
    const lb_subtest_t *bw = lb_cli_find_subtest(dram, "bw");
    const lb_module_t *mem = lb_cli_find_module("mem");
    const lb_module_t *sys = lb_cli_find_module("sys");
    const lb_module_t *core = lb_cli_find_module("core");
    const lb_module_t *os = lb_cli_find_module("os");
    const lb_module_t *ipc = lb_cli_find_module("ipc");
    const lb_module_t *io = lb_cli_find_module("io");
    const lb_module_t *numa = lb_cli_find_module("numa");

    check_true(dram != NULL && bw != NULL && bw->run != NULL,
               "module and subtest lookup finds dram bw");
    check_true(lb_cli_find_subtest(sys, "freq") != NULL, "sys module exposes freq subtest");
    check_true(lb_cli_find_subtest(os, "sched") != NULL, "os module exposes sched subtest");
    check_true(lb_cli_find_subtest(mem, "l1i") != NULL, "mem module exposes l1i subtest");
    check_true(lb_cli_find_subtest(core, "op") != NULL, "core module exposes op subtest");
    check_true(lb_cli_find_subtest(core, "rob") != NULL, "core module exposes rob subtest");
    check_true(ipc != NULL && lb_cli_find_subtest(ipc, "sync") != NULL &&
                   lb_cli_find_subtest(ipc, "msg") != NULL,
               "ipc module exposes sync and msg subtests");
    check_true(io != NULL && lb_cli_find_subtest(io, "read") != NULL &&
                   lb_cli_find_subtest(io, "fsync") != NULL,
               "io module exposes read and fsync subtests");
    check_true(numa != NULL && lb_cli_find_subtest(numa, "dist") != NULL &&
                   lb_cli_find_subtest(numa, "bw") != NULL,
               "numa module exposes dist and bw subtests");
    check_true(lb_cli_find_module("nonexistent") == NULL, "unknown module returns NULL");
    check_true(lb_cli_find_module(NULL) == NULL, "NULL module returns NULL");
    check_true(lb_cli_find_subtest(dram, "nope") == NULL, "unknown subtest returns NULL");
    check_true(lb_cli_find_subtest(NULL, "bw") == NULL, "NULL module to find_subtest returns NULL");

    check_true(lb_cli_mode_valid("topo", "pingpong", true), "topo mode is valid for topo pingpong");
    check_true(!lb_cli_mode_valid("topo", "pingpong", false),
               "os mode is invalid for topo pingpong");
    check_true(lb_cli_mode_valid("os", "ctx", false), "os mode is valid for os ctx");
    check_true(!lb_cli_mode_valid("os", "ctx", true), "topo mode is invalid for os ctx");
    check_true(!lb_cli_mode_valid("mem", "size", true), "mode is invalid for other subtests");
    check_true(!lb_cli_mode_valid(NULL, "ctx", false), "NULL module is rejected by mode check");
}

int main(void)
{
    if (freopen(TEST_CAPTURE_ERR, "w", stderr) == NULL) {
        printf("FAIL: cannot redirect stderr for test_cli\n");
        return 1;
    }

    test_defaults();
    test_valid_flags();
    test_invalid_flags();
    test_parse_edge_cases();
    test_lookup_and_modes();

    (void)fflush(stderr);
    (void)remove(TEST_CAPTURE_ERR);

    printf("test_cli: %d checks, %d failures\n", g_checks, g_failures);
    return (g_failures == 0) ? 0 : 1;
}
