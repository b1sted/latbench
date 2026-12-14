/* SPDX-License-Identifier: GPL-3.0 */

#include "cli.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "bench.h"
#include "defs.h"
#include "tty.h"
#include "types.h"
#include "util.h"

#define LB_AUTO_MAX_REPEATS 64u
#define LB_DEFAULT_BATCH_MS 20u
#define LB_DEFAULT_COOL_MS 0u

static const lb_subtest_t SYS_SUBTESTS[] = {
    {"info", "platform limits and runtime settings", sys_info_run},
    {"timer", "clock resolution and pal_now_ns() overhead", sys_timer_run},
    {"throttle", "5-10 s sustained-load turbo and throttle decay", sys_throttle_run},
    {"freq", "effective core clock frequency from a 1-cycle add chain", sys_freq_run},
};

static const lb_subtest_t MEM_SUBTESTS[] = {
    {"size", "cache size from random pointer-chase latency", mem_size_run},
    {"line", "cache line size from stride latency", mem_line_run},
    {"assoc", "cache associativity from a set-conflict scan", mem_assoc_run},
    {"prefetch", "sequential, strided, and random prefetcher probes", mem_prefetch_run},
    {"l1i", "L1 instruction and uop-cache capacity without indirect branches", mem_l1i_run},
};

static const lb_subtest_t TLB_SUBTESTS[] = {
    {"size", "TLB capacity from a randomized page pointer chase", tlb_size_run},
    {"fault", "first-touch page-fault latency versus a warm second pass", tlb_fault_run},
};

static const lb_subtest_t CORE_SUBTESTS[] = {
    {"ilp", "dependent-chain throughput for ALU and FPU execution ports", core_ilp_run},
    {"mlp", "parallel pointer-chase throughput and memory-level parallelism", core_mlp_run},
    {"align", "unaligned read latency inside and across a cache line", core_align_run},
    {"stlf", "store-to-load forwarding latency and 4K aliasing", core_stlf_run},
    {"op", "pure dependent latency of load-to-use, imul, idiv, fdiv, fsqrt", core_op_run},
    {"rob", "reorder buffer capacity from two independent DRAM misses", core_rob_run},
};

static const lb_subtest_t BRANCH_SUBTESTS[] = {
    {"hist", "predictor history and mispredict penalty from branch patterns", br_hist_run},
    {"rsb", "return-stack buffer capacity from recursive call chains", br_rsb_run},
    {"btb", "BTB and L1i capacity from indirect-call trampolines", br_btb_run},
};

static const lb_subtest_t DRAM_SUBTESTS[] = {
    {"bw", "sequential read, write, and copy bandwidth", dram_bw_run},
    {"row", "DRAM row-buffer locality versus random page switches", dram_row_run},
    {"lat", "pure DRAM latency (THP) versus 4 KiB page-walk penalty", dram_lat_run},
};

static const lb_subtest_t TOPO_SUBTESTS[] = {
    {"atomic", "uncontended atomic fetch-add and sequential fence cost", topo_atomic_run},
    {"falseshare", "two-core false sharing versus counter byte offset", topo_falseshare_run},
    {"pingpong", "core-to-core token ping-pong one-way latency (RTT/2)", topo_pingpong_run},
};

static const lb_subtest_t OS_SUBTESTS[] = {
    {"syscall", "userland timer versus a guaranteed kernel write() transition", os_syscall_run},
    {"ctx", "thread or process context switch over a pipe ping-pong", os_ctx_run},
    {"wakeup", "scheduler wakeup cost with mutex and condition variable", os_wakeup_run},
    {"shootdown", "mprotect TLB shootdown cost, single and multi-thread", os_shootdown_run},
    {"fork", "fork, child _exit(0), and parent waitpid cost", os_fork_run},
    {"sig", "self-delivered SIGUSR1 signal round trip", os_sig_run},
    {"sleep", "nanosleep overshoot at 1 us and 100 us targets", os_sleep_run},
    {"swap", "pageout via MADV_PAGEOUT and random swap-in fault latency", os_swap_run},
    {"sched", "scheduler preemption jitter and quantum noise", os_sched_run},
};

static const lb_subtest_t IPC_SUBTESTS[] = {
    {"sync", "uncontended lock/unlock and contended two-thread handoff cost", ipc_sync_run},
    {"msg", "1 B, 4 KiB, and 64 KiB message latency and throughput", ipc_msg_run},
};

static const lb_subtest_t IO_SUBTESTS[] = {
    {"read", "direct and cached 4 KiB random-read latency", io_read_run},
    {"fsync", "fsync, fdatasync/F_FULLFSYNC, and pwrite durability latency", io_fsync_run},
};

static const lb_subtest_t NUMA_SUBTESTS[] = {
    {"dist", "local versus cross-node NUMA memory latency matrix", numa_dist_run},
    {"bw", "local versus cross-node NUMA read and write bandwidth", numa_bw_run},
};

static const lb_module_t BENCH_MODULES[] = {
    {"sys", "system calibration and clock diagnostics", SYS_SUBTESTS, LB_ARRAY_SIZE(SYS_SUBTESTS)},
    {"mem", "cache size, line, associativity, and prefetcher probes", MEM_SUBTESTS,
     LB_ARRAY_SIZE(MEM_SUBTESTS)},
    {"tlb", "TLB capacity and page-fault latency", TLB_SUBTESTS, LB_ARRAY_SIZE(TLB_SUBTESTS)},
    {"core", "pipeline ILP, MLP, alignment, and store-forwarding probes", CORE_SUBTESTS,
     LB_ARRAY_SIZE(CORE_SUBTESTS)},
    {"branch", "branch predictor, RSB, and BTB capacity probes", BRANCH_SUBTESTS,
     LB_ARRAY_SIZE(BRANCH_SUBTESTS)},
    {"dram", "memory bandwidth and DRAM row-buffer locality", DRAM_SUBTESTS,
     LB_ARRAY_SIZE(DRAM_SUBTESTS)},
    {"topo", "core-to-core atomics, false sharing, and ping-pong", TOPO_SUBTESTS,
     LB_ARRAY_SIZE(TOPO_SUBTESTS)},
    {"os", "syscall, context switch, shootdown, fork, signal, and sleep probes", OS_SUBTESTS,
     LB_ARRAY_SIZE(OS_SUBTESTS)},
    {"ipc", "synchronization primitives and message-transport latency", IPC_SUBTESTS,
     LB_ARRAY_SIZE(IPC_SUBTESTS)},
    {"io", "filesystem read latency and durability sync cost", IO_SUBTESTS,
     LB_ARRAY_SIZE(IO_SUBTESTS)},
    {"numa", "NUMA node latency and cross-node bandwidth", NUMA_SUBTESTS,
     LB_ARRAY_SIZE(NUMA_SUBTESTS)},
};

const lb_module_t *lb_bench_modules(size_t *count)
{
    if (count != NULL) {
        *count = LB_ARRAY_SIZE(BENCH_MODULES);
    }
    return BENCH_MODULES;
}

void lb_cfg_init(lb_cfg_t *cfg)
{
    if (cfg == NULL) {
        return;
    }

    (void)memset(cfg, 0, sizeof(*cfg));
    cfg->cpu_id = -1;
    cfg->batch_ms = LB_DEFAULT_BATCH_MS;
    cfg->cool_ms = LB_DEFAULT_COOL_MS;
    cfg->no_thp = true;
    cfg->os_ctx_mode = LB_OS_CTX_BOTH;
}

const lb_module_t *lb_cli_find_module(const char *name)
{
    const lb_module_t *modules = NULL;
    size_t count = 0u;
    size_t i = 0u;

    modules = lb_bench_modules(&count);
    if (name == NULL) {
        return NULL;
    }

    for (i = 0u; i < count; i++) {
        if (strcmp(modules[i].name, name) == 0) {
            return &modules[i];
        }
    }
    return NULL;
}

const lb_subtest_t *lb_cli_find_subtest(const lb_module_t *module, const char *name)
{
    size_t i = 0u;

    if (module == NULL || name == NULL) {
        return NULL;
    }

    for (i = 0u; i < module->subtest_count; i++) {
        if (strcmp(module->subtests[i].name, name) == 0) {
            return &module->subtests[i];
        }
    }
    return NULL;
}

bool lb_cli_mode_valid(const char *module, const char *subtest, bool mode_is_topo)
{
    if (module == NULL || subtest == NULL) {
        return false;
    }
    if (strcmp(module, "topo") == 0 && strcmp(subtest, "pingpong") == 0) {
        return mode_is_topo;
    }
    if (strcmp(module, "os") == 0 && strcmp(subtest, "ctx") == 0) {
        return !mode_is_topo;
    }
    return false;
}

typedef enum lb_cli_flag_kind_t {
    LB_CLI_FLAG_HELP = 0,
    LB_CLI_FLAG_VERSION,
    LB_CLI_FLAG_NO_COLOR,
    LB_CLI_FLAG_QUIET,
    LB_CLI_FLAG_CSV,
    LB_CLI_FLAG_JSON,
    LB_CLI_FLAG_NO_THP,
    LB_CLI_FLAG_THP,
    LB_CLI_FLAG_WRITE,
    LB_CLI_FLAG_LONG,
    LB_CLI_FLAG_NO_TIMING
} lb_cli_flag_kind_t;

typedef struct lb_cli_flag_t {
    const char *name;
    lb_cli_flag_kind_t kind;
} lb_cli_flag_t;

/* Set flags that scope validation needs after argv scanning has finished. */
typedef struct lb_cli_option_state_t {
    bool threads_set;
    bool io_dir_set;
    bool out_dir_set;
    bool emit_set;
    bool dram_scale_set;
    bool repeat_set;
    bool raw_samples_set;
} lb_cli_option_state_t;

typedef lb_status_t (*lb_cli_value_handler_t)(const char *option, const char *text, lb_cfg_t *cfg,
                                              lb_cli_option_state_t *state);

typedef struct lb_cli_value_option_t {
    const char *name;
    lb_cli_value_handler_t handler;
} lb_cli_value_option_t;

static lb_status_t lb_cli_parse_u32(const char *option, const char *text, uint32_t *out)
{
    uint64_t value = 0u;

    if (util_parse_u64(text, &value) != LB_STATUS_OK || value > (uint64_t)UINT32_MAX) {
        tty_err("invalid value for %s: '%s'", option, text);
        return LB_STATUS_INVALID_ARG;
    }

    *out = (uint32_t)value;
    return LB_STATUS_OK;
}

static lb_status_t lb_cli_parse_cpu(const char *option, const char *text, int32_t *out)
{
    int32_t value = 0;
    const lb_status_t status = util_parse_i32(text, &value);

    if (status != LB_STATUS_OK || value < 0) {
        tty_err("invalid value for %s: '%s'", option, text);
        return LB_STATUS_INVALID_ARG;
    }

    *out = value;
    return LB_STATUS_OK;
}

static lb_status_t lb_cli_parse_qos(const char *option, const char *text, lb_cfg_t *cfg)
{
    if (strcmp(text, "perf") == 0) {
        cfg->qos_perf = true;
    } else if (strcmp(text, "bg") == 0) {
        cfg->qos_perf = false;
    } else {
        tty_err("invalid value for %s: '%s' (expected perf or bg)", option, text);
        return LB_STATUS_INVALID_ARG;
    }

    cfg->qos_set = true;
    return LB_STATUS_OK;
}

static lb_status_t lb_cli_parse_emit(const char *option, const char *text, uint32_t *mask_out)
{
    const char *cursor = text;
    uint32_t mask = 0u;

    if (text == NULL || text[0] == '\0' || mask_out == NULL) {
        tty_err("invalid value for %s: format list must not be empty", option);
        return LB_STATUS_INVALID_ARG;
    }

    for (;;) {
        const char *scan = cursor;
        size_t len = 0u;

        while (*scan != '\0' && *scan != ',') {
            scan++;
        }
        len = (size_t)(scan - cursor);

        if (len == 0u) {
            tty_err("invalid value for %s: '%s'", option, text);
            return LB_STATUS_INVALID_ARG;
        }
        if (len == 4u && strncmp(cursor, "text", 4u) == 0) {
            mask |= LB_EMIT_TEXT;
        } else if (len == 3u && strncmp(cursor, "csv", 3u) == 0) {
            mask |= LB_EMIT_CSV;
        } else if (len == 4u && strncmp(cursor, "json", 4u) == 0) {
            mask |= LB_EMIT_JSON;
        } else if (len == 3u && strncmp(cursor, "all", 3u) == 0) {
            mask |= (LB_EMIT_TEXT | LB_EMIT_CSV | LB_EMIT_JSON);
        } else {
            tty_err("invalid value for %s: '%s' (expected text, csv, json, or all)", option, text);
            return LB_STATUS_INVALID_ARG;
        }
        if (*scan == '\0') {
            break;
        }
        cursor = scan + 1;
    }
    *mask_out = mask;
    return LB_STATUS_OK;
}

static lb_status_t lb_cli_parse_path(const char *option, const char *text, const char **out,
                                     bool *was_set)
{
    if (text[0] == '\0') {
        tty_err("invalid value for %s: path must not be empty", option);
        return LB_STATUS_INVALID_ARG;
    }

    *out = text;
    *was_set = true;
    return LB_STATUS_OK;
}

static lb_status_t lb_cli_apply_cpu(const char *option, const char *text, lb_cfg_t *cfg,
                                    lb_cli_option_state_t *state)
{
    (void)state;
    return lb_cli_parse_cpu(option, text, &cfg->cpu_id);
}

static lb_status_t lb_cli_apply_qos(const char *option, const char *text, lb_cfg_t *cfg,
                                    lb_cli_option_state_t *state)
{
    (void)state;
    return lb_cli_parse_qos(option, text, cfg);
}

static lb_status_t lb_cli_apply_max_mem(const char *option, const char *text, lb_cfg_t *cfg,
                                        lb_cli_option_state_t *state)
{
    (void)state;
    return lb_cli_parse_u32(option, text, &cfg->max_mem_mb);
}

static lb_status_t lb_cli_apply_batch_ms(const char *option, const char *text, lb_cfg_t *cfg,
                                         lb_cli_option_state_t *state)
{
    (void)state;
    return lb_cli_parse_u32(option, text, &cfg->batch_ms);
}

static lb_status_t lb_cli_apply_cool_ms(const char *option, const char *text, lb_cfg_t *cfg,
                                        lb_cli_option_state_t *state)
{
    (void)state;
    return lb_cli_parse_u32(option, text, &cfg->cool_ms);
}

static lb_status_t lb_cli_apply_dram_scale(const char *option, const char *text, lb_cfg_t *cfg,
                                           lb_cli_option_state_t *state)
{
    if (lb_cli_parse_u32(option, text, &cfg->dram_scale) != LB_STATUS_OK) {
        return LB_STATUS_INVALID_ARG;
    }
    if (cfg->dram_scale == 0u) {
        tty_err("invalid value for %s: '%s' (must be >= 1)", option, text);
        return LB_STATUS_INVALID_ARG;
    }

    state->dram_scale_set = true;
    return LB_STATUS_OK;
}

static lb_status_t lb_cli_apply_repeat(const char *option, const char *text, lb_cfg_t *cfg,
                                       lb_cli_option_state_t *state)
{
    if (lb_cli_parse_u32(option, text, &cfg->repeat) != LB_STATUS_OK) {
        return LB_STATUS_INVALID_ARG;
    }
    if (cfg->repeat == 0u || cfg->repeat > LB_AUTO_MAX_REPEATS) {
        tty_err("invalid value for %s: '%s' (expected 1..%u)", option, text, LB_AUTO_MAX_REPEATS);
        return LB_STATUS_INVALID_ARG;
    }

    state->repeat_set = true;
    return LB_STATUS_OK;
}

static lb_status_t lb_cli_apply_raw_samples(const char *option, const char *text, lb_cfg_t *cfg,
                                            lb_cli_option_state_t *state)
{
    return lb_cli_parse_path(option, text, &cfg->raw_samples, &state->raw_samples_set);
}

static lb_status_t lb_cli_apply_threads(const char *option, const char *text, lb_cfg_t *cfg,
                                        lb_cli_option_state_t *state)
{
    if (lb_cli_parse_u32(option, text, &cfg->threads) != LB_STATUS_OK) {
        return LB_STATUS_INVALID_ARG;
    }
    if (cfg->threads == 0u) {
        tty_err("invalid value for %s: '%s' (must be >= 1)", option, text);
        return LB_STATUS_INVALID_ARG;
    }

    state->threads_set = true;
    return LB_STATUS_OK;
}

static lb_status_t lb_cli_apply_io_dir(const char *option, const char *text, lb_cfg_t *cfg,
                                       lb_cli_option_state_t *state)
{
    return lb_cli_parse_path(option, text, &cfg->io_dir, &state->io_dir_set);
}

static lb_status_t lb_cli_apply_out_dir(const char *option, const char *text, lb_cfg_t *cfg,
                                        lb_cli_option_state_t *state)
{
    return lb_cli_parse_path(option, text, &cfg->auto_out_dir, &state->out_dir_set);
}

static lb_status_t lb_cli_apply_emit(const char *option, const char *text, lb_cfg_t *cfg,
                                     lb_cli_option_state_t *state)
{
    const lb_status_t status = lb_cli_parse_emit(option, text, &cfg->auto_emit_mask);

    if (status == LB_STATUS_OK) {
        state->emit_set = true;
    }
    return status;
}

static const lb_cli_value_option_t CLI_VALUE_OPTIONS[] = {
    {"--cpu", lb_cli_apply_cpu},         {"--qos", lb_cli_apply_qos},
    {"--max-mem", lb_cli_apply_max_mem}, {"--batch-ms", lb_cli_apply_batch_ms},
    {"--cool-ms", lb_cli_apply_cool_ms}, {"--dram-scale", lb_cli_apply_dram_scale},
    {"--repeat", lb_cli_apply_repeat},   {"--raw-samples", lb_cli_apply_raw_samples},
    {"--threads", lb_cli_apply_threads}, {"--io-dir", lb_cli_apply_io_dir},
    {"--out-dir", lb_cli_apply_out_dir}, {"--emit", lb_cli_apply_emit},
};

static const lb_cli_flag_t CLI_FLAGS[] = {
    {"-h", LB_CLI_FLAG_HELP},
    {"--help", LB_CLI_FLAG_HELP},
    {"-V", LB_CLI_FLAG_VERSION},
    {"--version", LB_CLI_FLAG_VERSION},
    {"--no-color", LB_CLI_FLAG_NO_COLOR},
    {"--quiet", LB_CLI_FLAG_QUIET},
    {"--csv", LB_CLI_FLAG_CSV},
    {"--json", LB_CLI_FLAG_JSON},
    {"--no-thp", LB_CLI_FLAG_NO_THP},
    {"--thp", LB_CLI_FLAG_THP},
    {"--write", LB_CLI_FLAG_WRITE},
    {"--long", LB_CLI_FLAG_LONG},
    {"--no-timing", LB_CLI_FLAG_NO_TIMING},
};

static bool lb_cli_apply_flag(lb_cli_flag_kind_t kind, lb_cfg_t *cfg, lb_cli_result_t *out)
{
    switch (kind) {
    case LB_CLI_FLAG_HELP:
        out->show_help = true;
        return true;
    case LB_CLI_FLAG_VERSION:
        out->show_version = true;
        return true;
    case LB_CLI_FLAG_NO_COLOR:
        cfg->no_color = true;
        tty_set_no_color(true);
        return true;
    case LB_CLI_FLAG_QUIET:
        cfg->quiet = true;
        return true;
    case LB_CLI_FLAG_CSV:
        cfg->csv = true;
        return true;
    case LB_CLI_FLAG_JSON:
        cfg->json = true;
        return true;
    case LB_CLI_FLAG_NO_THP:
        cfg->no_thp = true;
        cfg->thp_set = true;
        return true;
    case LB_CLI_FLAG_THP:
        cfg->no_thp = false;
        cfg->thp_set = true;
        return true;
    case LB_CLI_FLAG_WRITE:
        cfg->write = true;
        return true;
    case LB_CLI_FLAG_LONG:
        cfg->throttle_long = true;
        return true;
    case LB_CLI_FLAG_NO_TIMING:
        cfg->selftest_no_timing = true;
        return true;
    default:
        return false;
    }
}

static bool lb_cli_handle_flag(const char *arg, lb_cfg_t *cfg, lb_cli_result_t *out)
{
    size_t i = 0u;

    for (i = 0u; i < LB_ARRAY_SIZE(CLI_FLAGS); i++) {
        if (strcmp(arg, CLI_FLAGS[i].name) == 0) {
            return lb_cli_apply_flag(CLI_FLAGS[i].kind, cfg, out);
        }
    }
    return false;
}

static const lb_cli_value_option_t *lb_cli_find_value_option(const char *arg)
{
    size_t i = 0u;

    for (i = 0u; i < LB_ARRAY_SIZE(CLI_VALUE_OPTIONS); i++) {
        if (strcmp(arg, CLI_VALUE_OPTIONS[i].name) == 0) {
            return &CLI_VALUE_OPTIONS[i];
        }
    }
    return NULL;
}

static lb_status_t lb_cli_take_value(int argc, char *const *argv, int *index, const char *option,
                                     const char **value)
{
    if (*index + 1 >= argc || argv[*index + 1] == NULL) {
        tty_err("option %s requires a value", option);
        return LB_STATUS_INVALID_ARG;
    }

    *index += 1;
    *value = argv[*index];
    return LB_STATUS_OK;
}

static lb_status_t lb_cli_parse_mode(const char *text, lb_cfg_t *cfg, lb_cli_result_t *out)
{
    if (strcmp(text, "cas") == 0) {
        cfg->topo_pingpong_cas = true;
        out->mode_set = true;
        out->mode_is_topo = true;
    } else if (strcmp(text, "flag") == 0) {
        cfg->topo_pingpong_cas = false;
        out->mode_set = true;
        out->mode_is_topo = true;
    } else if (strcmp(text, "thread") == 0) {
        cfg->os_ctx_mode = LB_OS_CTX_THREAD;
        out->mode_set = true;
        out->mode_is_topo = false;
    } else if (strcmp(text, "proc") == 0) {
        cfg->os_ctx_mode = LB_OS_CTX_PROC;
        out->mode_set = true;
        out->mode_is_topo = false;
    } else {
        tty_err("invalid value for --mode: '%s' (expected cas, flag, thread, or proc)", text);
        return LB_STATUS_INVALID_ARG;
    }

    return LB_STATUS_OK;
}

static bool lb_cli_result_module_is(const lb_cli_result_t *out, const char *module)
{
    return out->module_name != NULL && strcmp(out->module_name, module) == 0;
}

static bool lb_cli_result_target_is(const lb_cli_result_t *out, const char *module,
                                    const char *subtest)
{
    return out->module_name != NULL && out->subtest_name != NULL &&
           strcmp(out->module_name, module) == 0 && strcmp(out->subtest_name, subtest) == 0;
}

static lb_status_t lb_cli_validate_format_conflict(const lb_cfg_t *cfg)
{
    if (cfg->csv && cfg->json) {
        tty_err("--csv and --json cannot be used together");
        return LB_STATUS_INVALID_ARG;
    }
    return LB_STATUS_OK;
}

static lb_status_t lb_cli_validate_threads_scope(const lb_cli_result_t *out,
                                                 const lb_cli_option_state_t *state)
{
    if (!state->threads_set || out->show_help) {
        return LB_STATUS_OK;
    }
    if (lb_cli_result_target_is(out, "dram", "bw") || lb_cli_result_target_is(out, "numa", "bw")) {
        return LB_STATUS_OK;
    }

    tty_err("--threads is only valid for 'dram bw' and 'numa bw'");
    return LB_STATUS_INVALID_ARG;
}

static lb_status_t lb_cli_validate_io_dir_scope(const lb_cli_result_t *out,
                                                const lb_cli_option_state_t *state)
{
    if (!state->io_dir_set || out->show_help) {
        return LB_STATUS_OK;
    }
    if (!lb_cli_result_module_is(out, "io")) {
        tty_err("--io-dir is only valid for the 'io' module");
        return LB_STATUS_INVALID_ARG;
    }
    return LB_STATUS_OK;
}

static lb_status_t lb_cli_validate_output_scope(lb_cfg_t *cfg, const lb_cli_result_t *out,
                                                const lb_cli_option_state_t *state)
{
    if ((!state->out_dir_set && !state->emit_set) || out->show_help) {
        return LB_STATUS_OK;
    }
    if (!lb_cli_result_module_is(out, "auto")) {
        tty_err("--out-dir and --emit are only valid for 'auto'");
        return LB_STATUS_INVALID_ARG;
    }
    if (state->emit_set && !state->out_dir_set) {
        tty_err("--emit requires --out-dir");
        return LB_STATUS_INVALID_ARG;
    }
    if (state->out_dir_set && !state->emit_set) {
        cfg->auto_emit_mask = LB_EMIT_TEXT | LB_EMIT_CSV | LB_EMIT_JSON;
    }
    return LB_STATUS_OK;
}

static lb_status_t lb_cli_validate_repeat_scope(const lb_cli_result_t *out,
                                                const lb_cli_option_state_t *state)
{
    if ((!state->repeat_set && !state->raw_samples_set) || out->show_help) {
        return LB_STATUS_OK;
    }
    if (!lb_cli_result_module_is(out, "auto")) {
        tty_err("--repeat and --raw-samples are only valid for 'auto'");
        return LB_STATUS_INVALID_ARG;
    }
    return LB_STATUS_OK;
}

static lb_status_t lb_cli_validate_dram_scale_scope(const lb_cli_result_t *out,
                                                    const lb_cli_option_state_t *state)
{
    if (!state->dram_scale_set || out->show_help) {
        return LB_STATUS_OK;
    }
    if (!lb_cli_result_module_is(out, "auto") && !lb_cli_result_module_is(out, "dram")) {
        tty_err("--dram-scale is only valid for 'auto' and 'dram'");
        return LB_STATUS_INVALID_ARG;
    }
    return LB_STATUS_OK;
}

static lb_status_t lb_cli_validate_scopes(lb_cfg_t *cfg, const lb_cli_result_t *out,
                                          const lb_cli_option_state_t *state)
{
    lb_status_t status = LB_STATUS_OK;

    status = lb_cli_validate_format_conflict(cfg);
    if (status != LB_STATUS_OK) {
        return status;
    }
    status = lb_cli_validate_threads_scope(out, state);
    if (status != LB_STATUS_OK) {
        return status;
    }
    status = lb_cli_validate_io_dir_scope(out, state);
    if (status != LB_STATUS_OK) {
        return status;
    }
    status = lb_cli_validate_output_scope(cfg, out, state);
    if (status != LB_STATUS_OK) {
        return status;
    }
    status = lb_cli_validate_repeat_scope(out, state);
    if (status != LB_STATUS_OK) {
        return status;
    }
    return lb_cli_validate_dram_scale_scope(out, state);
}

lb_status_t lb_cli_parse(int argc, char *const *argv, lb_cfg_t *cfg, lb_cli_result_t *out)
{
    const char *positionals[2] = {NULL, NULL};
    int positional_count = 0;
    int i = 0;
    lb_cli_option_state_t state = {0};
    lb_status_t status = LB_STATUS_OK;

    if (cfg == NULL || out == NULL || argc < 0 || (argc > 0 && argv == NULL)) {
        return LB_STATUS_INVALID_ARG;
    }
    (void)memset(out, 0, sizeof(*out));

    for (i = 1; i < argc; i++) {
        const char *arg = argv[i];
        const char *value = NULL;
        const lb_cli_value_option_t *option = NULL;

        if (arg == NULL) {
            return LB_STATUS_INVALID_ARG;
        }

        /*
         * Keep scanning after --help so a later --no-color still reaches the
         * renderer. Help output is printed after parsing completes.
         */
        if (lb_cli_handle_flag(arg, cfg, out)) {
            if (out->show_version) {
                return LB_STATUS_OK;
            }
            continue;
        }

        if (strcmp(arg, "--mode") == 0) {
            status = lb_cli_take_value(argc, argv, &i, arg, &value);
            if (status != LB_STATUS_OK) {
                return status;
            }
            status = lb_cli_parse_mode(value, cfg, out);
            if (status != LB_STATUS_OK) {
                return status;
            }
            continue;
        }

        option = lb_cli_find_value_option(arg);
        if (option != NULL) {
            status = lb_cli_take_value(argc, argv, &i, arg, &value);
            if (status != LB_STATUS_OK) {
                return status;
            }
            status = option->handler(arg, value, cfg, &state);
            if (status != LB_STATUS_OK) {
                return status;
            }
            continue;
        }

        if (arg[0] == '-') {
            tty_err("unknown option '%s'", arg);
            return LB_STATUS_INVALID_ARG;
        }
        if (positional_count >= 2) {
            tty_err("unexpected argument '%s'", arg);
            return LB_STATUS_INVALID_ARG;
        }

        positionals[positional_count] = arg;
        positional_count++;
    }

    out->module_name = positionals[0];
    out->subtest_name = positionals[1];

    return lb_cli_validate_scopes(cfg, out, &state);
}
