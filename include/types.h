/* SPDX-License-Identifier: GPL-3.0 */
#ifndef LB_TYPES_H
#define LB_TYPES_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "defs.h"

/* Common return codes for public module interfaces. */
typedef enum lb_status_t {
    LB_STATUS_OK = 0,
    LB_STATUS_ERROR = 1,
    LB_STATUS_INVALID_ARG = 2,
    LB_STATUS_NOMEM = 3,
    LB_STATUS_IO = 4,
    LB_STATUS_UNSUPPORTED = 5
} lb_status_t;

/* Transparent huge page policy reported by the kernel. */
typedef enum lb_thp_mode_t {
    LB_THP_UNSUPPORTED = 0,
    LB_THP_ALWAYS = 1,
    LB_THP_MADVISE = 2,
    LB_THP_NEVER = 3
} lb_thp_mode_t;

/* Context-switch probe selection for "os ctx". */
typedef enum lb_os_ctx_mode_t {
    LB_OS_CTX_BOTH = 0,
    LB_OS_CTX_THREAD = 1,
    LB_OS_CTX_PROC = 2
} lb_os_ctx_mode_t;

/* Output formats accepted by `auto --emit` when `--out-dir` is given. */
#define LB_EMIT_TEXT 0x01u
#define LB_EMIT_CSV 0x02u
#define LB_EMIT_JSON 0x04u

/* Flat CLI and run configuration. Declared with {0} before use. */
typedef struct lb_cfg_t {
    int32_t cpu_id; /* -1 means no --cpu request */
    bool qos_perf;
    bool qos_set; /* true when --qos was given explicitly */
    uint32_t max_mem_mb;
    uint32_t batch_ms;
    uint32_t cool_ms;
    uint32_t dram_scale; /* 0 = default (4x LLC hint), >= 1 = explicit --dram-scale */
    bool no_thp;
    bool thp_set;             /* true when --thp or --no-thp was given explicitly */
    uint32_t threads;         /* 0 = auto, >= 1 = explicit */
    const char *io_dir;       /* --io-dir probe directory, NULL selects $TMPDIR or /tmp */
    const char *auto_out_dir; /* --out-dir directory for auto text/csv/json files */
    uint32_t auto_emit_mask;  /* LB_EMIT_* bitmask for auto --out-dir */
    uint32_t repeat;          /* --repeat <n> for auto (0/1 = single run) */
    const char *raw_samples;  /* --raw-samples <path> CSV output for auto repeats */
    bool csv;
    bool json;
    bool no_color;
    bool write;                   /* --write: modify words during the memory-size walk */
    bool throttle_long;           /* --long: extend sys throttle from 5 s to 10 s */
    bool topo_pingpong_cas;       /* --mode cas: CAS token handoff for topo pingpong */
    bool selftest_no_timing;      /* --no-timing: skip hardware ratio checks in selftest */
    bool fast;                    /* compact probe mode used by "auto" */
    bool auto_mode;               /* internal: collect a passport, hide probe detail */
    bool quiet;                   /* --quiet: suppress all informational output */
    bool suppress_drift_warn;     /* internal: big.LITTLE migration makes the canary noisy */
    bool runtime_applied;         /* internal: --cpu/--qos already applied once by "auto" */
    lb_os_ctx_mode_t os_ctx_mode; /* --mode thread|proc: os ctx selection */
} lb_cfg_t;

/* Validity state for one passport metric. */
typedef enum lb_quality_status_t {
    LB_QUALITY_UNSET = 0,
    LB_QUALITY_OK = 1,
    LB_QUALITY_NOT_DETECTED = 2,
    LB_QUALITY_ARENA_TOO_SMALL = 3,
    LB_QUALITY_BELOW_L3 = 4,
    LB_QUALITY_NOISY = 5,
    LB_QUALITY_NO_SIGNAL = 6,
    LB_QUALITY_UNSUPPORTED = 7,
    LB_QUALITY_SUSPECT = 8
} lb_quality_status_t;

/* One metric's validity flag plus a non-empty human-readable reason. */
typedef struct lb_metric_quality_t {
    lb_quality_status_t status;
    char reason[LB_NAME_MAX];
} lb_metric_quality_t;

/* Validity flags for every metric the auto passport reports. */
typedef struct lb_passport_quality_t {
    lb_metric_quality_t l1d;
    lb_metric_quality_t l1i;
    lb_metric_quality_t l2;
    lb_metric_quality_t l3;
    lb_metric_quality_t ram;
    lb_metric_quality_t dram_bw;
    lb_metric_quality_t dram_row;
    lb_metric_quality_t rob;
    lb_metric_quality_t rsb;
    lb_metric_quality_t btb;
} lb_passport_quality_t;

/*
 * Run metadata and arena bookkeeping. These describe how the measurement was
 * taken; they are never substituted for a measured latency or bandwidth.
 */
typedef struct lb_measurement_t {
    char run_id[LB_NAME_MAX];
    char started_at[LB_NAME_MAX];
    char host[LB_NAME_MAX];
    const char *profile;
    bool fast;
    uint32_t max_mem_mb;
    uint32_t batch_ms;
    uint32_t cool_ms;
    uint32_t repeats;
    uint32_t dram_scale;
    bool no_thp;
    bool virtualized;
    int32_t cpu_id;
    const char *qos;
    uint32_t probes_total;
    uint32_t probes_failed;
    uint32_t probes_skipped;
    uint64_t l1i_hint_bytes;
    uint64_t l2_hint_bytes;
    uint64_t l3_hint_bytes;
    uint64_t mem_size_arena_bytes;
    uint64_t dram_lat_arena_bytes;
    uint64_t dram_bw_arena_bytes;
    uint64_t dram_row_arena_bytes;
    uint64_t core_rob_arena_bytes;
    bool have_drift;
    double drift_min_pct;
    double drift_max_pct;
    uint32_t drift_warnings;
} lb_measurement_t;

/* Summary distribution across repeated auto runs for one metric. */
typedef struct lb_uncertainty_stat_t {
    uint32_t n;
    double min;
    double p10;
    double p50;
    double p90;
    double max;
} lb_uncertainty_stat_t;

/* Per-metric uncertainty bounds populated when auto runs with --repeat > 1. */
typedef struct lb_passport_uncertainty_t {
    lb_uncertainty_stat_t freq_ghz;
    lb_uncertainty_stat_t l1d_bytes;
    lb_uncertainty_stat_t l1d_ns;
    lb_uncertainty_stat_t l1i_bytes;
    lb_uncertainty_stat_t l1i_ns;
    lb_uncertainty_stat_t l1d_ways;
    lb_uncertainty_stat_t l2_bytes;
    lb_uncertainty_stat_t l2_ns;
    lb_uncertainty_stat_t l3_bytes;
    lb_uncertainty_stat_t l3_ns;
    lb_uncertainty_stat_t ram_ns;
    lb_uncertainty_stat_t coherence_line_bytes;
    lb_uncertainty_stat_t l1dtlb_entries;
    lb_uncertainty_stat_t alu_ilp_speedup;
    lb_uncertainty_stat_t fpu_ilp_speedup;
    lb_uncertainty_stat_t l1_load_ns;
    lb_uncertainty_stat_t rob_entries;
    lb_uncertainty_stat_t stlf_stall_ns;
    lb_uncertainty_stat_t rsb_frames;
    lb_uncertainty_stat_t btb_targets;
    lb_uncertainty_stat_t mispredict_ns;
    lb_uncertainty_stat_t dram_read_gibs;
    lb_uncertainty_stat_t dram_write_gibs;
    lb_uncertainty_stat_t row_delta_ns;
    lb_uncertainty_stat_t row_delta_pct;
    lb_uncertainty_stat_t pp_min_ns;
    lb_uncertainty_stat_t pp_med_ns;
    lb_uncertainty_stat_t pp_max_ns;
    lb_uncertainty_stat_t numa_local_ns;
    lb_uncertainty_stat_t numa_remote_ns;
    lb_uncertainty_stat_t os_syscall_ns;
    lb_uncertainty_stat_t os_ctx_thread_us;
    lb_uncertainty_stat_t os_ctx_proc_us;
    lb_uncertainty_stat_t os_wakeup_us;
    lb_uncertainty_stat_t os_shootdown_single_us;
    lb_uncertainty_stat_t os_shootdown_multi_us;
    lb_uncertainty_stat_t os_fork_us;
    lb_uncertainty_stat_t os_sleep_1us_p50_us;
    lb_uncertainty_stat_t os_sched_preemptions;
    lb_uncertainty_stat_t os_sched_p999_us;
    lb_uncertainty_stat_t os_sched_max_us;
} lb_passport_uncertainty_t;

/*
 * Flat machine passport collected by the "auto" profile. Probes publish their
 * key results here; zero means "not measured" for every field. The struct is
 * POD and may live on the stack, so it is safe to copy and render.
 */
typedef struct lb_passport_t {
    const char *arch;
    size_t page_size;
    uint64_t ram_bytes;
    uint32_t cpu_count;
    double freq_ghz;

    uint64_t l1d_bytes;
    double l1d_ns;
    uint64_t l1i_bytes;
    double l1i_ns;
    uint32_t l1d_ways;
    uint64_t l2_bytes;
    double l2_ns;
    uint64_t l3_bytes;
    double l3_ns;
    double ram_ns;
    uint32_t coherence_line_bytes;
    uint32_t l1dtlb_entries;

    uint32_t alu_ilp_chains;
    uint32_t fpu_ilp_chains;
    double alu_ilp_speedup;
    double fpu_ilp_speedup;
    double l1_load_ns;
    uint32_t rob_entries;
    double stlf_stall_ns;
    const char *stlf_variant;
    uint64_t rsb_frames;
    bool rsb_beyond;
    uint64_t btb_targets;
    bool btb_beyond;
    double mispredict_ns;

    double dram_read_gibs;
    double dram_write_gibs;
    double row_delta_ns;
    double row_delta_pct;
    uint64_t pp_min_ns;
    uint64_t pp_med_ns;
    uint64_t pp_max_ns;

    double os_syscall_ns;
    double os_ctx_thread_us;
    double os_ctx_proc_us;
    double os_wakeup_us;
    double os_shootdown_single_us;
    double os_shootdown_multi_us;
    double os_fork_us;
    double os_sleep_1us_p50_us;
    uint64_t os_sched_preemptions;
    double os_sched_p999_us;
    double os_sched_max_us;
    uint32_t numa_nodes;
    double numa_local_ns;
    double numa_remote_ns;

    lb_measurement_t measurement;
    lb_passport_quality_t quality;
    lb_passport_uncertainty_t uncertainty;
} lb_passport_t;

/* One measured latency sample. */
typedef struct lb_point_t {
    uint64_t seq;
    uint64_t ns;
} lb_point_t;

#endif /* LB_TYPES_H */
