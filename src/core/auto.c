/* SPDX-License-Identifier: GPL-3.0 */

#include "auto.h"

#include <inttypes.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "bench.h"
#include "defs.h"
#include "pal/pal.h"
#include "passport.h"
#include "stats.h"
#include "tty.h"
#include "types.h"

#ifndef LB_VERSION
#define LB_VERSION "0.4.0"
#endif

typedef struct lb_auto_probe_t {
    const char *module;
    const char *name;
    lb_subtest_fn run;
} lb_auto_probe_t;

typedef enum auto_field_kind_t {
    LB_AUTO_FIELD_F64 = 0,
    LB_AUTO_FIELD_U32 = 1,
    LB_AUTO_FIELD_U64 = 2
} auto_field_kind_t;

typedef enum auto_sample_rule_t {
    LB_AUTO_SAMPLE_POSITIVE = 0,
    LB_AUTO_SAMPLE_DRAM_ROW = 1,
    LB_AUTO_SAMPLE_OS_SCHED = 2
} auto_sample_rule_t;

typedef struct auto_metric_desc_t {
    const char *name;
    const char *unit;
    size_t passport_off;
    size_t uncertainty_off;
    auto_field_kind_t kind;
    auto_sample_rule_t rule;
    int decimals;
} auto_metric_desc_t;

/* clang-format off */
/*
 * This initializer is a motherfucking landmine for clang-format.
 *
 * 18.1.3 keeps this two-line clusterfuck; 23.x wants every field on its own
 * fucking line. The block is pinned so neither version can fuck it up. Don't
 * reformat this shit with a newer clang-format; install 18.1.3 or leave the
 * damn thing alone.
 */
#define AUTO_DESC(field, unit_str, kind_val, rule_val, dec)                                        \
    {                                                                                              \
        #field, unit_str, offsetof(lb_passport_t, field),                                          \
            offsetof(lb_passport_uncertainty_t, field), kind_val, rule_val, dec                    \
    }
/* clang-format on */

static const auto_metric_desc_t AUTO_METRICS[] = {
    AUTO_DESC(freq_ghz, "ghz", LB_AUTO_FIELD_F64, LB_AUTO_SAMPLE_POSITIVE, 3),
    AUTO_DESC(l1d_bytes, "bytes", LB_AUTO_FIELD_U64, LB_AUTO_SAMPLE_POSITIVE, 0),
    AUTO_DESC(l1d_ns, "ns", LB_AUTO_FIELD_F64, LB_AUTO_SAMPLE_POSITIVE, 3),
    AUTO_DESC(l1i_bytes, "bytes", LB_AUTO_FIELD_U64, LB_AUTO_SAMPLE_POSITIVE, 0),
    AUTO_DESC(l1i_ns, "ns", LB_AUTO_FIELD_F64, LB_AUTO_SAMPLE_POSITIVE, 3),
    AUTO_DESC(l1d_ways, "ways", LB_AUTO_FIELD_U32, LB_AUTO_SAMPLE_POSITIVE, 0),
    AUTO_DESC(l2_bytes, "bytes", LB_AUTO_FIELD_U64, LB_AUTO_SAMPLE_POSITIVE, 0),
    AUTO_DESC(l2_ns, "ns", LB_AUTO_FIELD_F64, LB_AUTO_SAMPLE_POSITIVE, 3),
    AUTO_DESC(l3_bytes, "bytes", LB_AUTO_FIELD_U64, LB_AUTO_SAMPLE_POSITIVE, 0),
    AUTO_DESC(l3_ns, "ns", LB_AUTO_FIELD_F64, LB_AUTO_SAMPLE_POSITIVE, 3),
    AUTO_DESC(ram_ns, "ns", LB_AUTO_FIELD_F64, LB_AUTO_SAMPLE_POSITIVE, 3),
    AUTO_DESC(coherence_line_bytes, "bytes", LB_AUTO_FIELD_U32, LB_AUTO_SAMPLE_POSITIVE, 0),
    AUTO_DESC(l1dtlb_entries, "entries", LB_AUTO_FIELD_U32, LB_AUTO_SAMPLE_POSITIVE, 0),
    AUTO_DESC(alu_ilp_speedup, "x", LB_AUTO_FIELD_F64, LB_AUTO_SAMPLE_POSITIVE, 3),
    AUTO_DESC(fpu_ilp_speedup, "x", LB_AUTO_FIELD_F64, LB_AUTO_SAMPLE_POSITIVE, 3),
    AUTO_DESC(l1_load_ns, "ns", LB_AUTO_FIELD_F64, LB_AUTO_SAMPLE_POSITIVE, 3),
    AUTO_DESC(rob_entries, "entries", LB_AUTO_FIELD_U32, LB_AUTO_SAMPLE_POSITIVE, 0),
    AUTO_DESC(stlf_stall_ns, "ns", LB_AUTO_FIELD_F64, LB_AUTO_SAMPLE_POSITIVE, 3),
    AUTO_DESC(rsb_frames, "frames", LB_AUTO_FIELD_U64, LB_AUTO_SAMPLE_POSITIVE, 0),
    AUTO_DESC(btb_targets, "targets", LB_AUTO_FIELD_U64, LB_AUTO_SAMPLE_POSITIVE, 0),
    AUTO_DESC(mispredict_ns, "ns", LB_AUTO_FIELD_F64, LB_AUTO_SAMPLE_POSITIVE, 3),
    AUTO_DESC(dram_read_gibs, "gib_per_s", LB_AUTO_FIELD_F64, LB_AUTO_SAMPLE_POSITIVE, 3),
    AUTO_DESC(dram_write_gibs, "gib_per_s", LB_AUTO_FIELD_F64, LB_AUTO_SAMPLE_POSITIVE, 3),
    AUTO_DESC(row_delta_ns, "ns", LB_AUTO_FIELD_F64, LB_AUTO_SAMPLE_DRAM_ROW, 3),
    AUTO_DESC(row_delta_pct, "percent", LB_AUTO_FIELD_F64, LB_AUTO_SAMPLE_DRAM_ROW, 3),
    AUTO_DESC(pp_min_ns, "ns", LB_AUTO_FIELD_U64, LB_AUTO_SAMPLE_POSITIVE, 0),
    AUTO_DESC(pp_med_ns, "ns", LB_AUTO_FIELD_U64, LB_AUTO_SAMPLE_POSITIVE, 0),
    AUTO_DESC(pp_max_ns, "ns", LB_AUTO_FIELD_U64, LB_AUTO_SAMPLE_POSITIVE, 0),
    AUTO_DESC(numa_local_ns, "ns", LB_AUTO_FIELD_F64, LB_AUTO_SAMPLE_POSITIVE, 3),
    AUTO_DESC(numa_remote_ns, "ns", LB_AUTO_FIELD_F64, LB_AUTO_SAMPLE_POSITIVE, 3),
    AUTO_DESC(os_syscall_ns, "ns", LB_AUTO_FIELD_F64, LB_AUTO_SAMPLE_POSITIVE, 3),
    AUTO_DESC(os_ctx_thread_us, "us", LB_AUTO_FIELD_F64, LB_AUTO_SAMPLE_POSITIVE, 3),
    AUTO_DESC(os_ctx_proc_us, "us", LB_AUTO_FIELD_F64, LB_AUTO_SAMPLE_POSITIVE, 3),
    AUTO_DESC(os_wakeup_us, "us", LB_AUTO_FIELD_F64, LB_AUTO_SAMPLE_POSITIVE, 3),
    AUTO_DESC(os_shootdown_single_us, "us", LB_AUTO_FIELD_F64, LB_AUTO_SAMPLE_POSITIVE, 3),
    AUTO_DESC(os_shootdown_multi_us, "us", LB_AUTO_FIELD_F64, LB_AUTO_SAMPLE_POSITIVE, 3),
    AUTO_DESC(os_fork_us, "us", LB_AUTO_FIELD_F64, LB_AUTO_SAMPLE_POSITIVE, 3),
    AUTO_DESC(os_sleep_1us_p50_us, "us", LB_AUTO_FIELD_F64, LB_AUTO_SAMPLE_POSITIVE, 3),
    AUTO_DESC(os_sched_preemptions, "count", LB_AUTO_FIELD_U64, LB_AUTO_SAMPLE_OS_SCHED, 0),
    AUTO_DESC(os_sched_p999_us, "us", LB_AUTO_FIELD_F64, LB_AUTO_SAMPLE_OS_SCHED, 3),
    AUTO_DESC(os_sched_max_us, "us", LB_AUTO_FIELD_F64, LB_AUTO_SAMPLE_POSITIVE, 3),
};

static double auto_read_field(const lb_passport_t *p, const auto_metric_desc_t *desc)
{
    const char *base = (const char *)p;

    if (desc->kind == LB_AUTO_FIELD_F64) {
        double v = 0.0;

        (void)memcpy(&v, base + desc->passport_off, sizeof(v));
        return v;
    }
    if (desc->kind == LB_AUTO_FIELD_U32) {
        uint32_t v = 0u;

        (void)memcpy(&v, base + desc->passport_off, sizeof(v));
        return (double)v;
    }
    {
        uint64_t v = 0u;

        (void)memcpy(&v, base + desc->passport_off, sizeof(v));
        return (double)v;
    }
}

static void auto_write_field(lb_passport_t *p, const auto_metric_desc_t *desc, double val)
{
    char *base = (char *)p;

    if (desc->kind == LB_AUTO_FIELD_F64) {
        (void)memcpy(base + desc->passport_off, &val, sizeof(val));
    } else if (desc->kind == LB_AUTO_FIELD_U32) {
        const uint32_t v = (val >= 0.0) ? (uint32_t)(val + 0.5) : 0u;

        (void)memcpy(base + desc->passport_off, &v, sizeof(v));
    } else {
        const uint64_t v = (val >= 0.0) ? (uint64_t)(val + 0.5) : 0u;

        (void)memcpy(base + desc->passport_off, &v, sizeof(v));
    }
}

static bool auto_sample_valid(const lb_passport_t *p, const auto_metric_desc_t *desc, double val)
{
    if (desc->rule == LB_AUTO_SAMPLE_DRAM_ROW) {
        return p->measurement.dram_row_arena_bytes > 0u;
    }
    if (desc->rule == LB_AUTO_SAMPLE_OS_SCHED) {
        return p->os_sched_max_us > 0.0;
    }
    return val > 0.0;
}

static const lb_uncertainty_stat_t *auto_read_stat(const lb_passport_t *p,
                                                   const auto_metric_desc_t *desc)
{
    return (const lb_uncertainty_stat_t *)(const void *)((const char *)&p->uncertainty +
                                                         desc->uncertainty_off);
}

static lb_uncertainty_stat_t *auto_mut_stat(lb_passport_t *p, const auto_metric_desc_t *desc)
{
    return (lb_uncertainty_stat_t *)(void *)((char *)&p->uncertainty + desc->uncertainty_off);
}

/*
 * Key probes only. The list is ordered from calibration through the OS layer so
 * the passport reads like a machine summary and each stage warms the next.
 */
static const lb_auto_probe_t AUTO_PROBES[] = {
    {"sys", "info", sys_info_run},
    {"sys", "timer", sys_timer_run},
    {"sys", "freq", sys_freq_run},
    {"mem", "size", mem_size_run},
    {"mem", "l1i", mem_l1i_run},
    {"mem", "assoc", mem_assoc_run},
    {"mem", "prefetch", mem_prefetch_run},
    {"mem", "line", mem_line_run},
    {"tlb", "size", tlb_size_run},
    {"tlb", "fault", tlb_fault_run},
    {"core", "ilp", core_ilp_run},
    {"core", "mlp", core_mlp_run},
    {"core", "align", core_align_run},
    {"core", "stlf", core_stlf_run},
    {"core", "op", core_op_run},
    {"core", "rob", core_rob_run},
    {"branch", "hist", br_hist_run},
    {"branch", "rsb", br_rsb_run},
    {"branch", "btb", br_btb_run},
    {"dram", "bw", dram_bw_run},
    {"dram", "lat", dram_lat_run},
    {"dram", "row", dram_row_run},
    {"topo", "atomic", topo_atomic_run},
    {"topo", "falseshare", topo_falseshare_run},
    {"topo", "pingpong", topo_pingpong_run},
    {"numa", "dist", numa_dist_run},
    {"os", "syscall", os_syscall_run},
    {"os", "ctx", os_ctx_run},
    {"os", "wakeup", os_wakeup_run},
    {"os", "shootdown", os_shootdown_run},
    {"os", "fork", os_fork_run},
    {"os", "sig", os_sig_run},
    {"os", "sleep", os_sleep_run},
    {"os", "sched", os_sched_run},
};

static const char *auto_text(const char *text, const char *fallback)
{
    return (text != NULL && text[0] != '\0') ? text : fallback;
}

/*
 * Apply --cpu and --qos exactly once for the whole auto run. Every probe skips
 * its own runtime setup when runtime_applied is set, so an unsupported request
 * produces one warning instead of one per subtest.
 */
static void auto_apply_runtime(lb_cfg_t *cfg)
{
    if (cfg->cpu_id >= 0) {
        if (pal_pin_cpu(cfg->cpu_id) != LB_STATUS_OK) {
            tty_warn("CPU pinning to %" PRId32 " was not applied", cfg->cpu_id);
        }
    }

    if (cfg->qos_set) {
        if (pal_set_qos(cfg->qos_perf) != LB_STATUS_OK) {
            tty_warn("QoS request '%s' was not applied", cfg->qos_perf ? "perf" : "bg");
        }
    }

    cfg->runtime_applied = true;
}

static const char *auto_quality_note(const lb_metric_quality_t *q, char *buf, size_t capacity)
{
    const char *tag = NULL;

    if (buf == NULL || capacity == 0u) {
        return "";
    }
    buf[0] = '\0';
    if (q == NULL || q->status == LB_QUALITY_UNSET || q->status == LB_QUALITY_OK) {
        return buf;
    }
    tag = (q->status == LB_QUALITY_NOISY) ? "noisy" : "invalid";
    (void)snprintf(buf, capacity, " [%s: %s (%s)]", tag, lb_quality_status_name(q->status),
                   (q->reason[0] != '\0') ? q->reason : lb_quality_status_name(q->status));
    return buf;
}

static const char *auto_quality_reason(const lb_metric_quality_t *q)
{
    if (q == NULL) {
        return "unset";
    }
    return (q->reason[0] != '\0') ? q->reason : lb_quality_status_name(q->status);
}

static void auto_publish_quality_csv(const lb_cfg_t *cfg, const char *metric,
                                     const lb_metric_quality_t *q)
{
    tty_csv_row(cfg, "auto,quality,%s,%s,%s", metric, lb_quality_status_name(q->status),
                auto_quality_reason(q));
}

static void auto_publish_quality_json(const lb_cfg_t *cfg, const char *name,
                                      const lb_metric_quality_t *q, bool first)
{
    tty_json_printf(cfg, "%s\"%s\":{\"status\":", first ? "" : ",", name);
    tty_json_string(cfg, lb_quality_status_name(q->status));
    tty_json_printf(cfg, ",\"reason\":");
    tty_json_string(cfg, auto_quality_reason(q));
    tty_json_printf(cfg, "}");
}

static const char *auto_range_note(const lb_cfg_t *cfg, const lb_uncertainty_stat_t *st,
                                   int decimals, char *buf, size_t capacity)
{
    (void)cfg;
    if (buf == NULL || capacity == 0u) {
        return "";
    }
    buf[0] = '\0';
    if (st == NULL || st->n < 2u) {
        return buf;
    }
    (void)snprintf(buf, capacity, " (min %.*f..max %.*f)", decimals, st->min, decimals, st->max);
    return buf;
}

static void auto_print_cpu_os(const lb_cfg_t *cfg, const lb_passport_t *p)
{
    char page[LB_NAME_MAX] = {0};
    char ram[LB_NAME_MAX] = {0};
    char max_mem[LB_NAME_MAX] = {0};
    char drift_text[LB_NAME_MAX] = {0};
    char hint[LB_NAME_MAX] = {0};
    char runline[LB_LINE_MAX * 2u] = {0};
    char rng_freq[LB_NAME_MAX] = {0};

    if (p->measurement.repeats > 1u) {
        (void)auto_range_note(cfg, &p->uncertainty.freq_ghz, 2, rng_freq, sizeof(rng_freq));
    }

    if (p->measurement.max_mem_mb == 0u) {
        (void)snprintf(max_mem, sizeof(max_mem), "auto");
    } else {
        (void)snprintf(max_mem, sizeof(max_mem), "%" PRIu32 " MiB", p->measurement.max_mem_mb);
    }
    if (p->measurement.have_drift) {
        (void)snprintf(drift_text, sizeof(drift_text), "%+.1f%%..%+.1f%%",
                       p->measurement.drift_min_pct, p->measurement.drift_max_pct);
    } else {
        (void)snprintf(drift_text, sizeof(drift_text), "n/a");
    }
    (void)snprintf(runline, sizeof(runline),
                   "repeats=%" PRIu32 ", max_mem=%s, batch=%" PRIu32 " ms, thp=%s, drift=%s",
                   (p->measurement.repeats > 0u) ? p->measurement.repeats : 1u, max_mem,
                   p->measurement.batch_ms, p->measurement.no_thp ? "off" : "on", drift_text);

    tty_header(cfg, "  CPU/OS");
    tty_kv(cfg, "Run", "%s", runline);
    if (p->measurement.l1i_hint_bytes > 0u) {
        (void)tty_format_bytes(p->measurement.l1i_hint_bytes, hint, sizeof(hint));
        tty_kv(cfg, "L1i hint", "%s (sysfs/sysctl, advisory only)", hint);
    }
    if (p->measurement.l3_hint_bytes > 0u) {
        (void)tty_format_bytes(p->measurement.l3_hint_bytes, hint, sizeof(hint));
        tty_kv(cfg, "L3 hint", "%s (sysfs/sysctl, advisory only)", hint);
    } else {
        tty_kv(cfg, "L3 hint", "unavailable");
    }
    tty_kv(cfg, "Virtualized", "%s", p->measurement.virtualized ? "yes (hints advisory)" : "no");
    tty_kv(cfg, "Arch", "%s", auto_text(p->arch, "unknown"));
    if (p->page_size > 0u) {
        (void)tty_format_bytes((uint64_t)p->page_size, page, sizeof(page));
        tty_kv(cfg, "Page size", "%s (%zu bytes)", page, p->page_size);
    } else {
        tty_kv(cfg, "Page size", "unknown");
    }
    if (p->ram_bytes > 0u) {
        (void)tty_format_bytes(p->ram_bytes, ram, sizeof(ram));
        tty_kv(cfg, "RAM", "%s", ram);
    } else {
        tty_kv(cfg, "RAM", "unknown");
    }
    tty_kv(cfg, "Logical CPUs", "%" PRIu32, p->cpu_count);
    if (p->freq_ghz > 0.0) {
        tty_kv(cfg, "Clock est.", "%.2f GHz%s", p->freq_ghz, rng_freq);
    } else {
        tty_kv(cfg, "Clock est.", "not detected");
    }
}

static void auto_print_cache_tlb(const lb_cfg_t *cfg, const lb_passport_t *p)
{
    char l1[LB_NAME_MAX] = {0};
    char l2[LB_NAME_MAX] = {0};
    char l3[LB_NAME_MAX] = {0};
    char cache[LB_LINE_MAX * 4u] = {0};
    char note_l1d[LB_LINE_MAX] = {0};
    char note_l1i[LB_LINE_MAX] = {0};
    char note_l2[LB_LINE_MAX] = {0};
    char note_l3[LB_LINE_MAX] = {0};

    (void)auto_quality_note(&p->quality.l1d, note_l1d, sizeof(note_l1d));
    (void)auto_quality_note(&p->quality.l1i, note_l1i, sizeof(note_l1i));
    (void)auto_quality_note(&p->quality.l2, note_l2, sizeof(note_l2));
    (void)auto_quality_note(&p->quality.l3, note_l3, sizeof(note_l3));

    tty_header(cfg, "  Cache/TLB");
    if (p->l1d_bytes > 0u) {
        (void)tty_format_bytes(p->l1d_bytes, l1, sizeof(l1));
        if (p->l1d_ns > 0.0) {
            tty_kv(cfg, "L1d est.", "~%s (%.2f ns)%s", l1, p->l1d_ns, note_l1d);
        } else {
            tty_kv(cfg, "L1d est.", "~%s%s", l1, note_l1d);
        }
    } else {
        tty_kv(cfg, "L1d est.", "not detected%s", note_l1d);
    }
    if (p->l1i_bytes > 0u) {
        (void)tty_format_bytes(p->l1i_bytes, l1, sizeof(l1));
        if (p->l1i_ns > 0.0) {
            tty_kv(cfg, "L1i est.", "~%s (%.2f ns)%s", l1, p->l1i_ns, note_l1i);
        } else {
            tty_kv(cfg, "L1i est.", "~%s%s", l1, note_l1i);
        }
    } else {
        tty_kv(cfg, "L1i est.", "not detected%s", note_l1i);
    }
    if (p->l1d_ways > 0u) {
        tty_kv(cfg, "L1d ways", "%" PRIu32, p->l1d_ways);
    } else {
        tty_kv(cfg, "L1d ways", "not detected");
    }
    {
        char l2_part[LB_LINE_MAX] = {0};
        char l3_part[LB_LINE_MAX] = {0};

        (void)tty_format_bytes(p->l2_bytes, l2, sizeof(l2));
        (void)tty_format_bytes(p->l3_bytes, l3, sizeof(l3));
        if (p->l2_bytes > 0u) {
            if (p->l2_ns > 0.0) {
                (void)snprintf(l2_part, sizeof(l2_part), "~%s (%.2f ns)", l2, p->l2_ns);
            } else {
                (void)snprintf(l2_part, sizeof(l2_part), "~%s", l2);
            }
        } else {
            (void)snprintf(l2_part, sizeof(l2_part), "not detected");
        }
        if (p->l3_bytes > 0u) {
            if (p->l3_ns > 0.0) {
                (void)snprintf(l3_part, sizeof(l3_part), "~%s (%.2f ns)", l3, p->l3_ns);
            } else {
                (void)snprintf(l3_part, sizeof(l3_part), "~%s", l3);
            }
        } else {
            (void)snprintf(l3_part, sizeof(l3_part), "not detected");
        }
        (void)snprintf(cache, sizeof(cache), "%s / %s%s%s", l2_part, l3_part, note_l2, note_l3);
    }
    tty_kv(cfg, "L2/L3 est.", "%s", cache);
    if (p->coherence_line_bytes > 0u) {
        tty_kv(cfg, "Coherence line", "~%" PRIu32 " B", p->coherence_line_bytes);
    } else {
        tty_kv(cfg, "Coherence line", "not detected");
    }
    if (p->l1dtlb_entries > 0u) {
        char tlb[LB_LINE_MAX] = {0};
        const uint64_t bytes = (uint64_t)p->l1dtlb_entries * (uint64_t)p->page_size;

        (void)tty_format_bytes(bytes, l1, sizeof(l1));
        (void)snprintf(tlb, sizeof(tlb), "~%" PRIu32 " entries (%s)", p->l1dtlb_entries, l1);
        tty_kv(cfg, "L1 dTLB est.", "%s", tlb);
    } else {
        tty_kv(cfg, "L1 dTLB est.", "not detected");
    }
}

static void auto_print_core_branch(const lb_cfg_t *cfg, const lb_passport_t *p)
{
    char note_rob[LB_LINE_MAX] = {0};
    char note_rsb[LB_LINE_MAX] = {0};
    char note_btb[LB_LINE_MAX] = {0};
    char rng_l1_load[LB_NAME_MAX] = {0};

    (void)auto_quality_note(&p->quality.rob, note_rob, sizeof(note_rob));
    (void)auto_quality_note(&p->quality.rsb, note_rsb, sizeof(note_rsb));
    (void)auto_quality_note(&p->quality.btb, note_btb, sizeof(note_btb));
    if (p->measurement.repeats > 1u) {
        (void)auto_range_note(cfg, &p->uncertainty.l1_load_ns, 2, rng_l1_load, sizeof(rng_l1_load));
    }

    tty_header(cfg, "  Core/Branch");
    if (p->alu_ilp_chains > 0u && p->fpu_ilp_chains > 0u) {
        char ilp[LB_LINE_MAX] = {0};

        (void)snprintf(ilp, sizeof(ilp), "%" PRIu32 " chains (%.1fx) / %" PRIu32 " chains (%.1fx)",
                       p->alu_ilp_chains, p->alu_ilp_speedup, p->fpu_ilp_chains,
                       p->fpu_ilp_speedup);
        tty_kv(cfg, "ALU/FPU ILP", "%s", ilp);
    } else {
        tty_kv(cfg, "ALU/FPU ILP", "not detected");
    }
    if (p->l1_load_ns > 0.0) {
        tty_kv(cfg, "L1 load-to-use", "%.2f ns%s", p->l1_load_ns, rng_l1_load);
    } else {
        tty_kv(cfg, "L1 load-to-use", "not detected");
    }
    if (p->rob_entries > 0u) {
        tty_kv(cfg, "ROB est.", "~%" PRIu32 " entries%s", p->rob_entries, note_rob);
    } else {
        tty_kv(cfg, "ROB est.", "not detected%s", note_rob);
    }
    if (p->stlf_stall_ns > 0.0) {
        tty_kv(cfg, "STLF stall", "%.2f ns (%s)", p->stlf_stall_ns,
               auto_text(p->stlf_variant, "4B @ +1"));
    } else {
        tty_kv(cfg, "STLF stall", "not detected");
    }
    if (p->rsb_frames > 0u) {
        tty_kv(cfg, "RSB est.", "%s%" PRIu64 " frames%s", p->rsb_beyond ? ">" : "~", p->rsb_frames,
               note_rsb);
    } else {
        tty_kv(cfg, "RSB est.", "not detected%s", note_rsb);
    }
    if (p->btb_targets > 0u) {
        tty_kv(cfg, "BTB est.", "%s%" PRIu64 " targets%s", p->btb_beyond ? ">" : "~",
               p->btb_targets, note_btb);
    } else {
        tty_kv(cfg, "BTB est.", "not detected%s", note_btb);
    }
    if (p->mispredict_ns > 0.0) {
        tty_kv(cfg, "Branch mispredict", "~%.2f ns", p->mispredict_ns);
    } else {
        tty_kv(cfg, "Branch mispredict", "below noise");
    }
}

static void auto_print_dram_topo(const lb_cfg_t *cfg, const lb_passport_t *p)
{
    char note_bw[LB_LINE_MAX] = {0};
    char note_ram[LB_LINE_MAX] = {0};
    char note_row[LB_LINE_MAX] = {0};
    char rng_ram[LB_NAME_MAX] = {0};
    char rng_bw_r[LB_NAME_MAX] = {0};

    (void)auto_quality_note(&p->quality.dram_bw, note_bw, sizeof(note_bw));
    (void)auto_quality_note(&p->quality.ram, note_ram, sizeof(note_ram));
    (void)auto_quality_note(&p->quality.dram_row, note_row, sizeof(note_row));
    if (p->measurement.repeats > 1u) {
        (void)auto_range_note(cfg, &p->uncertainty.ram_ns, 2, rng_ram, sizeof(rng_ram));
        (void)auto_range_note(cfg, &p->uncertainty.dram_read_gibs, 2, rng_bw_r, sizeof(rng_bw_r));
    }

    tty_header(cfg, "  DRAM/Topo");
    if (p->dram_read_gibs > 0.0 || p->dram_write_gibs > 0.0) {
        tty_kv(cfg, "Read/Write BW", "%.2f / %.2f GiB/s%s%s", p->dram_read_gibs, p->dram_write_gibs,
               rng_bw_r, note_bw);
    } else {
        tty_kv(cfg, "Read/Write BW", "not detected%s", note_bw);
    }
    if (p->ram_ns > 0.0) {
        tty_kv(cfg, "RAM lat", "%.2f ns%s%s", p->ram_ns, rng_ram, note_ram);
    } else {
        tty_kv(cfg, "RAM lat", "not detected%s", note_ram);
    }
    if (p->row_delta_ns != 0.0 || p->row_delta_pct != 0.0) {
        tty_kv(cfg, "Row conflict delta", "%+.2f ns (%+.1f%%)%s", p->row_delta_ns, p->row_delta_pct,
               note_row);
    } else {
        tty_kv(cfg, "Row conflict delta", "not detected%s", note_row);
    }
    if (p->pp_max_ns > 0u) {
        tty_kv(cfg, "Core-to-core min/med/max", "%" PRIu64 " / %" PRIu64 " / %" PRIu64 " ns",
               p->pp_min_ns, p->pp_med_ns, p->pp_max_ns);
    } else {
        tty_kv(cfg, "Core-to-core min/med/max", "skipped (single CPU)");
    }
    if (p->numa_nodes >= 2u && p->numa_remote_ns > 0.0) {
        tty_kv(cfg, "NUMA local/remote", "%.1f / %.1f ns (%" PRIu32 " nodes)", p->numa_local_ns,
               p->numa_remote_ns, p->numa_nodes);
    } else if (p->numa_nodes >= 2u) {
        tty_kv(cfg, "NUMA local/remote", "skipped (unsupported)");
    } else {
        tty_kv(cfg, "NUMA local/remote", "skipped (single node)");
    }
}

static void auto_print_os(const lb_cfg_t *cfg, const lb_passport_t *p)
{
    char rng_sched[LB_NAME_MAX] = {0};

    if (p->measurement.repeats > 1u) {
        (void)auto_range_note(cfg, &p->uncertainty.os_sched_max_us, 2, rng_sched,
                              sizeof(rng_sched));
    }

    tty_header(cfg, "  OS");
    if (p->os_syscall_ns > 0.0) {
        tty_kv(cfg, "Syscall", "%.2f ns/call", p->os_syscall_ns);
    } else {
        tty_kv(cfg, "Syscall", "not detected");
    }
    if (p->os_ctx_thread_us > 0.0 || p->os_ctx_proc_us > 0.0) {
        tty_kv(cfg, "Ctx thread/proc", "%.3f / %.3f us", p->os_ctx_thread_us, p->os_ctx_proc_us);
    } else {
        tty_kv(cfg, "Ctx thread/proc", "not detected");
    }
    if (p->os_wakeup_us > 0.0) {
        tty_kv(cfg, "Wakeup", "%.3f us", p->os_wakeup_us);
    } else {
        tty_kv(cfg, "Wakeup", "not detected");
    }
    if (p->os_shootdown_single_us > 0.0) {
        if (p->os_shootdown_multi_us > 0.0) {
            tty_kv(cfg, "Shootdown 1T/MT", "%.3f / %.3f us", p->os_shootdown_single_us,
                   p->os_shootdown_multi_us);
        } else {
            tty_kv(cfg, "Shootdown 1T/MT", "%.3f us / n/a", p->os_shootdown_single_us);
        }
    } else {
        tty_kv(cfg, "Shootdown 1T/MT", "not detected");
    }
    if (p->os_fork_us > 0.0) {
        tty_kv(cfg, "Fork", "%.2f us", p->os_fork_us);
    } else {
        tty_kv(cfg, "Fork", "not detected");
    }
    if (p->os_sleep_1us_p50_us > 0.0) {
        tty_kv(cfg, "Sleep 1us", "p50 %.2f us", p->os_sleep_1us_p50_us);
    } else {
        tty_kv(cfg, "Sleep 1us", "not detected");
    }
    if (p->os_sched_max_us > 0.0) {
        tty_kv(cfg, "Sched jitter", "p99.9 %.2f / max %.2f us (%" PRIu64 " preempts)%s",
               p->os_sched_p999_us, p->os_sched_max_us, p->os_sched_preemptions, rng_sched);
    } else {
        tty_kv(cfg, "Sched jitter", "not detected");
    }
}

static void auto_print_passport(const lb_cfg_t *cfg, const lb_passport_t *p)
{
    if (p->measurement.repeats > 1u) {
        tty_section(cfg, "Passport (median across repeats)");
    } else {
        tty_section(cfg, "Passport");
    }

    auto_print_cpu_os(cfg, p);
    auto_print_cache_tlb(cfg, p);
    auto_print_core_branch(cfg, p);
    auto_print_dram_topo(cfg, p);
    auto_print_os(cfg, p);
}

static void auto_publish_csv(const lb_cfg_t *cfg, const lb_passport_t *p)
{
    tty_csv_row(cfg, "module,subtest,metric,value,unit");
    tty_csv_row(cfg, "auto,passport,arch,%s,text", auto_text(p->arch, "unknown"));
    tty_csv_row(cfg, "auto,passport,page_size,%zu,bytes", p->page_size);
    tty_csv_row(cfg, "auto,passport,ram,%" PRIu64 ",bytes", p->ram_bytes);
    tty_csv_row(cfg, "auto,passport,cpu_count,%" PRIu32 ",count", p->cpu_count);
    tty_csv_row(cfg, "auto,passport,freq_ghz,%.3f,ghz", p->freq_ghz);
    tty_csv_row(cfg, "auto,passport,l1d,%" PRIu64 ",bytes", p->l1d_bytes);
    tty_csv_row(cfg, "auto,passport,l1d_ways,%" PRIu32 ",ways", p->l1d_ways);
    tty_csv_row(cfg, "auto,passport,l1i,%" PRIu64 ",bytes", p->l1i_bytes);
    tty_csv_row(cfg, "auto,passport,l1i_ns,%.3f,ns", p->l1i_ns);
    tty_csv_row(cfg, "auto,passport,l2,%" PRIu64 ",bytes", p->l2_bytes);
    tty_csv_row(cfg, "auto,passport,l3,%" PRIu64 ",bytes", p->l3_bytes);
    tty_csv_row(cfg, "auto,passport,l1d_ns,%.3f,ns", p->l1d_ns);
    tty_csv_row(cfg, "auto,passport,l2_ns,%.3f,ns", p->l2_ns);
    tty_csv_row(cfg, "auto,passport,l3_ns,%.3f,ns", p->l3_ns);
    tty_csv_row(cfg, "auto,passport,ram_ns,%.3f,ns", p->ram_ns);
    tty_csv_row(cfg, "auto,passport,coherence_line,%" PRIu32 ",bytes", p->coherence_line_bytes);
    tty_csv_row(cfg, "auto,passport,l1dtlb,%" PRIu32 ",entries", p->l1dtlb_entries);
    tty_csv_row(cfg, "auto,passport,alu_ilp_chains,%" PRIu32 ",chains", p->alu_ilp_chains);
    tty_csv_row(cfg, "auto,passport,alu_ilp_speedup,%.3f,x", p->alu_ilp_speedup);
    tty_csv_row(cfg, "auto,passport,fpu_ilp_chains,%" PRIu32 ",chains", p->fpu_ilp_chains);
    tty_csv_row(cfg, "auto,passport,fpu_ilp_speedup,%.3f,x", p->fpu_ilp_speedup);
    tty_csv_row(cfg, "auto,passport,l1_load_ns,%.3f,ns", p->l1_load_ns);
    tty_csv_row(cfg, "auto,passport,rob_entries,%" PRIu32 ",entries", p->rob_entries);
    tty_csv_row(cfg, "auto,passport,stlf_stall,%.3f,ns", p->stlf_stall_ns);
    tty_csv_row(cfg, "auto,passport,stlf_variant,%s,text", auto_text(p->stlf_variant, "none"));
    tty_csv_row(cfg, "auto,passport,rsb,%" PRIu64 ",frames", p->rsb_frames);
    tty_csv_row(cfg, "auto,passport,btb,%" PRIu64 ",targets", p->btb_targets);
    tty_csv_row(cfg, "auto,passport,mispredict,%.3f,ns", p->mispredict_ns);
    tty_csv_row(cfg, "auto,passport,dram_read,%.3f,gib_per_s", p->dram_read_gibs);
    tty_csv_row(cfg, "auto,passport,dram_write,%.3f,gib_per_s", p->dram_write_gibs);
    tty_csv_row(cfg, "auto,passport,row_delta,%.3f,ns", p->row_delta_ns);
    tty_csv_row(cfg, "auto,passport,row_delta_pct,%.3f,percent", p->row_delta_pct);
    tty_csv_row(cfg, "auto,passport,pingpong_min,%" PRIu64 ",ns", p->pp_min_ns);
    tty_csv_row(cfg, "auto,passport,pingpong_med,%" PRIu64 ",ns", p->pp_med_ns);
    tty_csv_row(cfg, "auto,passport,pingpong_max,%" PRIu64 ",ns", p->pp_max_ns);
    tty_csv_row(cfg, "auto,passport,numa_nodes,%" PRIu32 ",count", p->numa_nodes);
    tty_csv_row(cfg, "auto,passport,numa_local_ns,%.3f,ns", p->numa_local_ns);
    tty_csv_row(cfg, "auto,passport,numa_remote_ns,%.3f,ns", p->numa_remote_ns);
    tty_csv_row(cfg, "auto,passport,syscall,%.3f,ns", p->os_syscall_ns);
    tty_csv_row(cfg, "auto,passport,ctx_thread,%.3f,us", p->os_ctx_thread_us);
    tty_csv_row(cfg, "auto,passport,ctx_proc,%.3f,us", p->os_ctx_proc_us);
    tty_csv_row(cfg, "auto,passport,wakeup,%.3f,us", p->os_wakeup_us);
    tty_csv_row(cfg, "auto,passport,shootdown_single,%.3f,us", p->os_shootdown_single_us);
    tty_csv_row(cfg, "auto,passport,shootdown_multi,%.3f,us", p->os_shootdown_multi_us);
    tty_csv_row(cfg, "auto,passport,fork,%.3f,us", p->os_fork_us);
    tty_csv_row(cfg, "auto,passport,sleep_1us_p50,%.3f,us", p->os_sleep_1us_p50_us);
    tty_csv_row(cfg, "auto,passport,sched_preemptions,%" PRIu64 ",count", p->os_sched_preemptions);
    tty_csv_row(cfg, "auto,passport,sched_p999,%.3f,us", p->os_sched_p999_us);
    tty_csv_row(cfg, "auto,passport,sched_max,%.3f,us", p->os_sched_max_us);

    tty_csv_row(cfg, "auto,measurement,run_id,%s,text",
                auto_text(p->measurement.run_id, "unknown"));
    tty_csv_row(cfg, "auto,measurement,started_at,%s,text",
                auto_text(p->measurement.started_at, "unknown"));
    tty_csv_row(cfg, "auto,measurement,host,%s,text", auto_text(p->measurement.host, "unknown"));
    tty_csv_row(cfg, "auto,measurement,profile,%s,text", auto_text(p->measurement.profile, "auto"));
    tty_csv_row(cfg, "auto,measurement,fast,%d,bool", p->measurement.fast ? 1 : 0);
    tty_csv_row(cfg, "auto,measurement,max_mem_mb,%" PRIu32 ",mib", p->measurement.max_mem_mb);
    tty_csv_row(cfg, "auto,measurement,dram_scale,%" PRIu32 ",x",
                (p->measurement.dram_scale > 0u) ? p->measurement.dram_scale : 4u);
    tty_csv_row(cfg, "auto,measurement,repeats,%" PRIu32 ",count",
                (p->measurement.repeats > 0u) ? p->measurement.repeats : 1u);
    tty_csv_row(cfg, "auto,measurement,batch_ms,%" PRIu32 ",ms", p->measurement.batch_ms);
    tty_csv_row(cfg, "auto,measurement,cool_ms,%" PRIu32 ",ms", p->measurement.cool_ms);
    tty_csv_row(cfg, "auto,measurement,no_thp,%d,bool", p->measurement.no_thp ? 1 : 0);
    tty_csv_row(cfg, "auto,measurement,virtualized,%d,bool", p->measurement.virtualized ? 1 : 0);
    tty_csv_row(cfg, "auto,measurement,cpu_id,%" PRId32 ",index", p->measurement.cpu_id);
    tty_csv_row(cfg, "auto,measurement,qos,%s,text", auto_text(p->measurement.qos, "default"));
    tty_csv_row(cfg, "auto,measurement,l1i_hint,%" PRIu64 ",bytes", p->measurement.l1i_hint_bytes);
    tty_csv_row(cfg, "auto,measurement,l2_hint,%" PRIu64 ",bytes", p->measurement.l2_hint_bytes);
    tty_csv_row(cfg, "auto,measurement,l3_hint,%" PRIu64 ",bytes", p->measurement.l3_hint_bytes);
    tty_csv_row(cfg, "auto,measurement,probes_total,%" PRIu32 ",count",
                p->measurement.probes_total);
    tty_csv_row(cfg, "auto,measurement,probes_failed,%" PRIu32 ",count",
                p->measurement.probes_failed);
    tty_csv_row(cfg, "auto,measurement,probes_skipped,%" PRIu32 ",count",
                p->measurement.probes_skipped);
    tty_csv_row(cfg, "auto,measurement,drift_min_pct,%.3f,percent", p->measurement.drift_min_pct);
    tty_csv_row(cfg, "auto,measurement,drift_max_pct,%.3f,percent", p->measurement.drift_max_pct);
    tty_csv_row(cfg, "auto,measurement,drift_warnings,%" PRIu32 ",count",
                p->measurement.drift_warnings);

    auto_publish_quality_csv(cfg, "l1d", &p->quality.l1d);
    auto_publish_quality_csv(cfg, "l1i", &p->quality.l1i);
    auto_publish_quality_csv(cfg, "l2", &p->quality.l2);
    auto_publish_quality_csv(cfg, "l3", &p->quality.l3);
    auto_publish_quality_csv(cfg, "ram", &p->quality.ram);
    auto_publish_quality_csv(cfg, "dram_bw", &p->quality.dram_bw);
    auto_publish_quality_csv(cfg, "dram_row", &p->quality.dram_row);
    auto_publish_quality_csv(cfg, "rob", &p->quality.rob);
    auto_publish_quality_csv(cfg, "rsb", &p->quality.rsb);
    auto_publish_quality_csv(cfg, "btb", &p->quality.btb);

    if (p->measurement.repeats > 1u) {
        size_t m = 0u;

        for (m = 0u; m < LB_ARRAY_SIZE(AUTO_METRICS); m++) {
            const auto_metric_desc_t *desc = &AUTO_METRICS[m];
            const lb_uncertainty_stat_t *st = auto_read_stat(p, desc);

            if (st->n == 0u) {
                continue;
            }
            tty_csv_row(cfg, "auto,uncertainty,%s_min,%.*f,%s", desc->name, desc->decimals, st->min,
                        desc->unit);
            tty_csv_row(cfg, "auto,uncertainty,%s_p50,%.*f,%s", desc->name, desc->decimals, st->p50,
                        desc->unit);
            tty_csv_row(cfg, "auto,uncertainty,%s_max,%.*f,%s", desc->name, desc->decimals, st->max,
                        desc->unit);
        }
    }
}

static void auto_publish_json(const lb_cfg_t *cfg, const lb_passport_t *p)
{
    tty_json_printf(cfg, "{\"version\":");
    tty_json_string(cfg, LB_VERSION);
    tty_json_printf(cfg, ",\"mode\":\"auto\",\"passport\":{");

    tty_json_printf(cfg, "\"cpu_os\":{\"arch\":");
    tty_json_string(cfg, auto_text(p->arch, "unknown"));
    tty_json_printf(cfg,
                    ",\"page_size_bytes\":%zu,\"ram_bytes\":%" PRIu64 ",\"cpu_count\":%" PRIu32
                    ",\"freq_ghz\":%.3f},",
                    p->page_size, p->ram_bytes, p->cpu_count, tty_json_finite(p->freq_ghz));

    tty_json_printf(
        cfg,
        "\"cache_tlb\":{\"l1d_bytes\":%" PRIu64 ",\"l1d_ns\":%.3f,\"l1i_bytes\":%" PRIu64
        ",\"l1i_ns\":%.3f,\"l1d_ways\":%" PRIu32 ",\"l2_bytes\":%" PRIu64
        ",\"l2_ns\":%.3f,\"l3_bytes\":%" PRIu64 ",\"l3_ns\":%.3f,\"coherence_line_bytes\":%" PRIu32
        ",\"l1dtlb_entries\":%" PRIu32 "},",
        p->l1d_bytes, tty_json_finite(p->l1d_ns), p->l1i_bytes, tty_json_finite(p->l1i_ns),
        p->l1d_ways, p->l2_bytes, tty_json_finite(p->l2_ns), p->l3_bytes, tty_json_finite(p->l3_ns),
        p->coherence_line_bytes, p->l1dtlb_entries);

    tty_json_printf(cfg,
                    "\"core_branch\":{\"alu_ilp_chains\":%" PRIu32
                    ",\"alu_ilp_speedup\":%.3f,\"fpu_ilp_chains\":%" PRIu32
                    ",\"fpu_ilp_speedup\":%.3f,\"l1_load_ns\":%.3f,\"rob_entries\":%" PRIu32
                    ",\"stlf_stall_ns\":%.3f,\"stlf_variant\":",
                    p->alu_ilp_chains, tty_json_finite(p->alu_ilp_speedup), p->fpu_ilp_chains,
                    tty_json_finite(p->fpu_ilp_speedup), tty_json_finite(p->l1_load_ns),
                    p->rob_entries, tty_json_finite(p->stlf_stall_ns));
    tty_json_string(cfg, auto_text(p->stlf_variant, "none"));
    tty_json_printf(
        cfg, ",\"rsb_frames\":%" PRIu64 ",\"btb_targets\":%" PRIu64 ",\"mispredict_ns\":%.3f},",
        p->rsb_frames, p->btb_targets, tty_json_finite(p->mispredict_ns));

    tty_json_printf(cfg,
                    "\"dram_topo\":{\"dram_read_gibs\":%.3f,\"dram_write_gibs\":%.3f,"
                    "\"ram_ns\":%.3f,\"row_delta_ns\":%.3f,\"row_delta_pct\":%.3f,"
                    "\"pingpong_min_ns\":%" PRIu64 ",\"pingpong_med_ns\":%" PRIu64
                    ",\"pingpong_max_ns\":%" PRIu64 ",\"numa_nodes\":%" PRIu32
                    ",\"numa_local_ns\":%.3f,\"numa_remote_ns\":%.3f},",
                    tty_json_finite(p->dram_read_gibs), tty_json_finite(p->dram_write_gibs),
                    tty_json_finite(p->ram_ns), tty_json_finite(p->row_delta_ns),
                    tty_json_finite(p->row_delta_pct), p->pp_min_ns, p->pp_med_ns, p->pp_max_ns,
                    p->numa_nodes, tty_json_finite(p->numa_local_ns),
                    tty_json_finite(p->numa_remote_ns));

    tty_json_printf(cfg,
                    "\"os\":{\"syscall_ns\":%.3f,\"ctx_thread_us\":%.3f,\"ctx_proc_us\":%.3f,"
                    "\"wakeup_us\":%.3f,\"shootdown_single_us\":%.3f,\"shootdown_multi_us\":%.3f,"
                    "\"fork_us\":%.3f,\"sleep_1us_p50_us\":%.3f,\"sched_preemptions\":%" PRIu64
                    ",\"sched_p999_us\":%.3f,\"sched_max_us\":%.3f}",
                    tty_json_finite(p->os_syscall_ns), tty_json_finite(p->os_ctx_thread_us),
                    tty_json_finite(p->os_ctx_proc_us), tty_json_finite(p->os_wakeup_us),
                    tty_json_finite(p->os_shootdown_single_us),
                    tty_json_finite(p->os_shootdown_multi_us), tty_json_finite(p->os_fork_us),
                    tty_json_finite(p->os_sleep_1us_p50_us), p->os_sched_preemptions,
                    tty_json_finite(p->os_sched_p999_us), tty_json_finite(p->os_sched_max_us));

    tty_json_printf(cfg, "},\"measurement\":{\"run_id\":");
    tty_json_string(cfg, auto_text(p->measurement.run_id, "unknown"));
    tty_json_printf(cfg, ",\"started_at\":");
    tty_json_string(cfg, auto_text(p->measurement.started_at, "unknown"));
    tty_json_printf(cfg, ",\"host\":");
    tty_json_string(cfg, auto_text(p->measurement.host, "unknown"));
    tty_json_printf(cfg, ",\"profile\":");
    tty_json_string(cfg, auto_text(p->measurement.profile, "auto"));
    tty_json_printf(cfg,
                    ",\"fast\":%s,\"max_mem_mb\":%" PRIu32 ",\"dram_scale\":%" PRIu32
                    ",\"repeats\":%" PRIu32 ",\"batch_ms\":%" PRIu32 ",\"cool_ms\":%" PRIu32
                    ",\"no_thp\":%s,\"virtualized\":%s,\"cpu_id\":%" PRId32 ",\"qos\":",
                    p->measurement.fast ? "true" : "false", p->measurement.max_mem_mb,
                    (p->measurement.dram_scale > 0u) ? p->measurement.dram_scale : 4u,
                    (p->measurement.repeats > 0u) ? p->measurement.repeats : 1u,
                    p->measurement.batch_ms, p->measurement.cool_ms,
                    p->measurement.no_thp ? "true" : "false",
                    p->measurement.virtualized ? "true" : "false", p->measurement.cpu_id);
    tty_json_string(cfg, auto_text(p->measurement.qos, "default"));
    tty_json_printf(
        cfg,
        ",\"l1i_hint_bytes\":%" PRIu64 ",\"l2_hint_bytes\":%" PRIu64 ",\"l3_hint_bytes\":%" PRIu64
        ",\"probes_total\":%" PRIu32 ",\"probes_failed\":%" PRIu32 ",\"probes_skipped\":%" PRIu32
        ",\"drift_min_pct\":%.3f,\"drift_max_pct\":%.3f"
        ",\"drift_warnings\":%" PRIu32 ",\"mem_size_arena_bytes\":%" PRIu64
        ",\"dram_lat_arena_bytes\":%" PRIu64 ",\"dram_bw_arena_bytes\":%" PRIu64
        ",\"dram_row_arena_bytes\":%" PRIu64 ",\"core_rob_arena_bytes\":%" PRIu64 "}",
        p->measurement.l1i_hint_bytes, p->measurement.l2_hint_bytes, p->measurement.l3_hint_bytes,
        p->measurement.probes_total, p->measurement.probes_failed, p->measurement.probes_skipped,
        tty_json_finite(p->measurement.drift_min_pct),
        tty_json_finite(p->measurement.drift_max_pct), p->measurement.drift_warnings,
        p->measurement.mem_size_arena_bytes, p->measurement.dram_lat_arena_bytes,
        p->measurement.dram_bw_arena_bytes, p->measurement.dram_row_arena_bytes,
        p->measurement.core_rob_arena_bytes);

    tty_json_printf(cfg, ",\"quality\":{");
    auto_publish_quality_json(cfg, "l1d", &p->quality.l1d, true);
    auto_publish_quality_json(cfg, "l1i", &p->quality.l1i, false);
    auto_publish_quality_json(cfg, "l2", &p->quality.l2, false);
    auto_publish_quality_json(cfg, "l3", &p->quality.l3, false);
    auto_publish_quality_json(cfg, "ram", &p->quality.ram, false);
    auto_publish_quality_json(cfg, "dram_bw", &p->quality.dram_bw, false);
    auto_publish_quality_json(cfg, "dram_row", &p->quality.dram_row, false);
    auto_publish_quality_json(cfg, "rob", &p->quality.rob, false);
    auto_publish_quality_json(cfg, "rsb", &p->quality.rsb, false);
    auto_publish_quality_json(cfg, "btb", &p->quality.btb, false);

    if (p->measurement.repeats > 1u) {
        bool first_unc = true;
        size_t m = 0u;

        tty_json_printf(cfg, "},\"uncertainty\":{");
        for (m = 0u; m < LB_ARRAY_SIZE(AUTO_METRICS); m++) {
            const auto_metric_desc_t *desc = &AUTO_METRICS[m];
            const lb_uncertainty_stat_t *st = auto_read_stat(p, desc);

            if (st->n == 0u) {
                continue;
            }
            tty_json_printf(cfg,
                            "%s\"%s\":{\"n\":%" PRIu32
                            ",\"min\":%.*f,\"p10\":%.*f,\"p50\":%.*f,\"p90\":%.*f,\"max\":%.*f}",
                            first_unc ? "" : ",", desc->name, st->n, desc->decimals,
                            tty_json_finite(st->min), desc->decimals, tty_json_finite(st->p10),
                            desc->decimals, tty_json_finite(st->p50), desc->decimals,
                            tty_json_finite(st->p90), desc->decimals, tty_json_finite(st->max));
            first_unc = false;
        }
    }
    tty_json_printf(cfg, "}}\n");
}

static FILE *auto_open_out_file(const char *dir, const char *filename)
{
    char path[LB_PATH_MAX] = {0};
    const int written = snprintf(path, sizeof(path), "%s/%s", dir, filename);

    if (written < 0 || (size_t)written >= sizeof(path)) {
        tty_err("auto: output path too long for '%s/%s'", dir, filename);
        return NULL;
    }
    {
        FILE *file = fopen(path, "w");

        if (file == NULL) {
            tty_err("auto: cannot open '%s' for writing", path);
        }
        return file;
    }
}

static lb_status_t auto_emit_files(const lb_cfg_t *cfg, const lb_passport_t *p)
{
    const uint32_t mask = (cfg->auto_emit_mask != 0u) ? cfg->auto_emit_mask
                                                      : (LB_EMIT_TEXT | LB_EMIT_CSV | LB_EMIT_JSON);
    lb_cfg_t render = *cfg;
    FILE *file = NULL;

    render.auto_mode = false;
    render.quiet = false;
    render.no_color = true;

    if ((mask & LB_EMIT_TEXT) != 0u) {
        file = auto_open_out_file(cfg->auto_out_dir, "auto.txt");
        if (file == NULL) {
            return LB_STATUS_IO;
        }
        render.csv = false;
        render.json = false;
        tty_set_out_stream(file);
        auto_print_passport(&render, p);
        tty_set_out_stream(NULL);
        if (fclose(file) != 0) {
            return LB_STATUS_IO;
        }
    }
    if ((mask & LB_EMIT_CSV) != 0u) {
        file = auto_open_out_file(cfg->auto_out_dir, "auto.csv");
        if (file == NULL) {
            return LB_STATUS_IO;
        }
        render.csv = true;
        render.json = false;
        tty_set_out_stream(file);
        auto_publish_csv(&render, p);
        tty_set_out_stream(NULL);
        if (fclose(file) != 0) {
            return LB_STATUS_IO;
        }
    }
    if ((mask & LB_EMIT_JSON) != 0u) {
        file = auto_open_out_file(cfg->auto_out_dir, "auto.json");
        if (file == NULL) {
            return LB_STATUS_IO;
        }
        render.csv = false;
        render.json = true;
        tty_set_out_stream(file);
        auto_publish_json(&render, p);
        tty_set_out_stream(NULL);
        if (fclose(file) != 0) {
            return LB_STATUS_IO;
        }
    }
    return LB_STATUS_OK;
}

static lb_status_t auto_write_raw_samples(const char *path, const lb_passport_t *runs,
                                          uint32_t repeats)
{
    FILE *file = NULL;
    uint32_t r = 0u;
    size_t m;

    if (path == NULL) {
        return LB_STATUS_OK;
    }
    file = fopen(path, "w");
    if (file == NULL) {
        tty_err("auto: cannot open --raw-samples path '%s'", path);
        return LB_STATUS_IO;
    }
    (void)fprintf(file, "run,metric,value,unit,valid\n");
    for (r = 0u; r < repeats; r++) {
        for (m = 0u; m < LB_ARRAY_SIZE(AUTO_METRICS); m++) {
            const auto_metric_desc_t *desc = &AUTO_METRICS[m];
            const double val = auto_read_field(&runs[r], desc);
            const bool valid = auto_sample_valid(&runs[r], desc, val);

            (void)fprintf(file, "%" PRIu32 ",%s,%.*f,%s,%s\n", r + 1u, desc->name, desc->decimals,
                          val, desc->unit, valid ? "true" : "false");
        }
    }
    if (fclose(file) != 0) {
        return LB_STATUS_IO;
    }
    return LB_STATUS_OK;
}

static void auto_aggregate_quality(lb_metric_quality_t *dst, const lb_passport_t *runs,
                                   uint32_t repeats, size_t q_offset,
                                   const lb_uncertainty_stat_t *st, bool check_spread)
{
    uint32_t r = 0u;
    uint32_t ok_count = 0u;
    bool any_below_l3 = false;
    bool any_small = false;
    bool any_unsupported = false;
    bool any_noisy = false;
    bool any_suspect = false;
    const lb_metric_quality_t *first_bad = NULL;
    const lb_metric_quality_t *last_q = NULL;

    for (r = 0u; r < repeats; r++) {
        const lb_metric_quality_t *q =
            (const lb_metric_quality_t *)(const void *)((const char *)&runs[r].quality + q_offset);

        last_q = q;
        if (q->status == LB_QUALITY_OK) {
            ok_count++;
        } else if (q->status == LB_QUALITY_BELOW_L3) {
            any_below_l3 = true;
            if (first_bad == NULL) {
                first_bad = q;
            }
        } else if (q->status == LB_QUALITY_ARENA_TOO_SMALL) {
            any_small = true;
            if (first_bad == NULL) {
                first_bad = q;
            }
        } else if (q->status == LB_QUALITY_UNSUPPORTED) {
            any_unsupported = true;
            if (first_bad == NULL) {
                first_bad = q;
            }
        } else if (q->status == LB_QUALITY_SUSPECT) {
            any_suspect = true;
            if (first_bad == NULL) {
                first_bad = q;
            }
        } else if (q->status == LB_QUALITY_NOISY) {
            any_noisy = true;
            if (first_bad == NULL) {
                first_bad = q;
            }
        }
    }

    if (any_below_l3) {
        lb_passport_set_quality(dst, LB_QUALITY_BELOW_L3, first_bad->reason);
    } else if (any_small) {
        lb_passport_set_quality(dst, LB_QUALITY_ARENA_TOO_SMALL, first_bad->reason);
    } else if (any_unsupported) {
        lb_passport_set_quality(dst, LB_QUALITY_UNSUPPORTED, first_bad->reason);
    } else if (st != NULL && st->n == 0u) {
        if (last_q != NULL && last_q->status != LB_QUALITY_UNSET) {
            *dst = *last_q;
        } else {
            lb_passport_set_quality(dst, LB_QUALITY_NOT_DETECTED, "not_detected");
        }
    } else if (any_noisy) {
        lb_passport_set_quality(dst, LB_QUALITY_NOISY, first_bad->reason);
    } else if (ok_count > 0u && ok_count < repeats) {
        lb_passport_set_quality(dst, LB_QUALITY_NOISY, "intermittent_detection");
    } else if (check_spread && st != NULL && st->n >= 2u && st->min > 0.0 &&
               (st->max / st->min) > 1.50) {
        lb_passport_set_quality(dst, LB_QUALITY_NOISY, "high_run_spread");
    } else if (any_suspect) {
        lb_passport_set_quality(dst, LB_QUALITY_SUSPECT, first_bad->reason);
    } else if (ok_count > 0u) {
        lb_passport_set_quality(dst, LB_QUALITY_OK, "measured");
    } else if (last_q != NULL) {
        *dst = *last_q;
    }
}

static lb_status_t auto_aggregate_runs(lb_passport_t *out, const lb_passport_t *runs,
                                       uint32_t repeats)
{
    double *samples = NULL;
    uint32_t r = 0u;
    size_t m = 0u;

    samples = malloc((size_t)repeats * sizeof(*samples));
    if (samples == NULL) {
        return LB_STATUS_NOMEM;
    }

    *out = runs[0];
    (void)memset(&out->uncertainty, 0, sizeof(out->uncertainty));
    out->measurement.repeats = repeats;
    out->measurement.probes_total = 0u;
    out->measurement.probes_failed = 0u;
    out->measurement.probes_skipped = 0u;
    out->measurement.drift_warnings = 0u;
    out->measurement.have_drift = false;

    for (r = 0u; r < repeats; r++) {
        out->measurement.probes_total += runs[r].measurement.probes_total;
        out->measurement.probes_failed += runs[r].measurement.probes_failed;
        out->measurement.probes_skipped += runs[r].measurement.probes_skipped;
        out->measurement.drift_warnings += runs[r].measurement.drift_warnings;
        if (runs[r].measurement.have_drift) {
            if (!out->measurement.have_drift) {
                out->measurement.have_drift = true;
                out->measurement.drift_min_pct = runs[r].measurement.drift_min_pct;
                out->measurement.drift_max_pct = runs[r].measurement.drift_max_pct;
            } else {
                if (runs[r].measurement.drift_min_pct < out->measurement.drift_min_pct) {
                    out->measurement.drift_min_pct = runs[r].measurement.drift_min_pct;
                }
                if (runs[r].measurement.drift_max_pct > out->measurement.drift_max_pct) {
                    out->measurement.drift_max_pct = runs[r].measurement.drift_max_pct;
                }
            }
        }
    }

    for (m = 0u; m < LB_ARRAY_SIZE(AUTO_METRICS); m++) {
        const auto_metric_desc_t *desc = &AUTO_METRICS[m];
        lb_uncertainty_stat_t *st = auto_mut_stat(out, desc);
        size_t n = 0u;

        for (r = 0u; r < repeats; r++) {
            const double val = auto_read_field(&runs[r], desc);

            if (auto_sample_valid(&runs[r], desc, val)) {
                samples[n] = val;
                n++;
            }
        }
        if (n > 0u) {
            st->n = (uint32_t)n;
            st->min = stats_percentile(samples, n, 0.0);
            st->p10 = stats_percentile(samples, n, 10.0);
            st->p50 = stats_percentile(samples, n, 50.0);
            st->p90 = stats_percentile(samples, n, 90.0);
            st->max = stats_percentile(samples, n, 100.0);
            auto_write_field(out, desc, st->p50);
        } else {
            auto_write_field(out, desc, 0.0);
        }
    }

    auto_aggregate_quality(&out->quality.l1d, runs, repeats, offsetof(lb_passport_quality_t, l1d),
                           &out->uncertainty.l1d_bytes, true);
    auto_aggregate_quality(&out->quality.l1i, runs, repeats, offsetof(lb_passport_quality_t, l1i),
                           &out->uncertainty.l1i_bytes, true);
    auto_aggregate_quality(&out->quality.l2, runs, repeats, offsetof(lb_passport_quality_t, l2),
                           &out->uncertainty.l2_bytes, true);
    auto_aggregate_quality(&out->quality.l3, runs, repeats, offsetof(lb_passport_quality_t, l3),
                           &out->uncertainty.l3_bytes, true);
    auto_aggregate_quality(&out->quality.ram, runs, repeats, offsetof(lb_passport_quality_t, ram),
                           &out->uncertainty.ram_ns, true);
    auto_aggregate_quality(&out->quality.dram_bw, runs, repeats,
                           offsetof(lb_passport_quality_t, dram_bw),
                           &out->uncertainty.dram_read_gibs, true);
    auto_aggregate_quality(&out->quality.dram_row, runs, repeats,
                           offsetof(lb_passport_quality_t, dram_row), NULL, false);
    auto_aggregate_quality(&out->quality.rob, runs, repeats, offsetof(lb_passport_quality_t, rob),
                           &out->uncertainty.rob_entries, true);
    auto_aggregate_quality(&out->quality.rsb, runs, repeats, offsetof(lb_passport_quality_t, rsb),
                           &out->uncertainty.rsb_frames, true);
    auto_aggregate_quality(&out->quality.btb, runs, repeats, offsetof(lb_passport_quality_t, btb),
                           &out->uncertainty.btb_targets, true);
    out->rsb_beyond = (out->quality.rsb.status == LB_QUALITY_NO_SIGNAL);
    out->btb_beyond = (out->quality.btb.status == LB_QUALITY_NO_SIGNAL);

    free(samples);
    return LB_STATUS_OK;
}

/*
 * Execute one full probe sweep and return the number of failed probes. The
 * caller owns repeat scheduling, run bookkeeping, and artifact emission.
 */
static uint32_t auto_run_single_pass(const lb_cfg_t *run, const lb_cfg_t *cfg, const char *run_id,
                                     const char *started_at, const char *host, uint32_t repeats)
{
    lb_passport_t *passport = NULL;
    uint32_t failures = 0u;
    size_t index = 0u;

    lb_passport_reset();
    passport = lb_passport_mutable();
    passport->arch = pal_arch_name();
    passport->page_size = pal_page_size();
    passport->ram_bytes = pal_total_ram_bytes();
    passport->cpu_count = pal_cpu_count();

    (void)snprintf(passport->measurement.run_id, sizeof(passport->measurement.run_id), "%s",
                   run_id);
    (void)snprintf(passport->measurement.started_at, sizeof(passport->measurement.started_at), "%s",
                   started_at);
    (void)snprintf(passport->measurement.host, sizeof(passport->measurement.host), "%s", host);
    passport->measurement.profile = "auto";
    passport->measurement.fast = run->fast;
    passport->measurement.max_mem_mb = run->max_mem_mb;
    passport->measurement.dram_scale = run->dram_scale;
    passport->measurement.repeats = repeats;
    passport->measurement.batch_ms = run->batch_ms;
    passport->measurement.cool_ms = run->cool_ms;
    passport->measurement.no_thp = run->no_thp;
    passport->measurement.virtualized = pal_is_virtualized();
    passport->measurement.cpu_id = run->cpu_id;
    passport->measurement.qos = cfg->qos_set ? (cfg->qos_perf ? "perf" : "bg") : "default";
    passport->measurement.l1i_hint_bytes = pal_l1i_cache_bytes_hint(run->cpu_id);
    passport->measurement.l2_hint_bytes = pal_l2_cache_bytes_hint(run->cpu_id);
    passport->measurement.l3_hint_bytes = pal_l3_cache_bytes_hint(run->cpu_id);
    passport->measurement.probes_total = (uint32_t)LB_ARRAY_SIZE(AUTO_PROBES);

    for (index = 0u; index < LB_ARRAY_SIZE(AUTO_PROBES); index++) {
        lb_status_t probe_status = LB_STATUS_OK;

        if (strcmp(AUTO_PROBES[index].module, "topo") == 0 && passport->cpu_count < 2u) {
            tty_progress(run, "auto: %s %s ... skipped (single CPU)", AUTO_PROBES[index].module,
                         AUTO_PROBES[index].name);
            passport->measurement.probes_skipped++;
            continue;
        }
        if (strcmp(AUTO_PROBES[index].module, "mem") == 0 &&
            strcmp(AUTO_PROBES[index].name, "line") == 0 && pal_pin_supported()) {
            tty_progress(run, "auto: %s %s ... skipped (CPU pinning available)",
                         AUTO_PROBES[index].module, AUTO_PROBES[index].name);
            passport->measurement.probes_skipped++;
            continue;
        }

        tty_progress(run, "auto: %s %s ...", AUTO_PROBES[index].module, AUTO_PROBES[index].name);
        probe_status = AUTO_PROBES[index].run(run);
        if (probe_status != LB_STATUS_OK) {
            failures++;
            passport->measurement.probes_failed++;
            tty_warn("auto: %s %s failed (status %d)", AUTO_PROBES[index].module,
                     AUTO_PROBES[index].name, (int)probe_status);
        }
    }
    return failures;
}

lb_status_t lb_auto_run(const lb_cfg_t *cfg)
{
    lb_cfg_t run = {0};
    lb_cfg_t render = {0};
    lb_passport_t *passport = NULL;
    lb_passport_t *runs = NULL;
    lb_passport_t *aggregated = NULL;
    lb_status_t emit_status = LB_STATUS_OK;
    uint32_t repeats = 1u;
    uint32_t repeat_idx = 0u;
    char shared_run_id[LB_NAME_MAX] = {0};
    char shared_started[LB_NAME_MAX] = {0};
    char shared_host[LB_NAME_MAX] = {0};
    uint64_t begin = 0u;
    uint64_t end = 0u;
    uint32_t total_failures = 0u;
    lb_status_t status = LB_STATUS_OK;

    if (cfg == NULL) {
        return LB_STATUS_INVALID_ARG;
    }
    repeats = (cfg->repeat > 0u) ? cfg->repeat : 1u;

    run = *cfg;
    run.fast = true;
    run.auto_mode = true;
    /*
     * The passport always reports both context-switch mechanisms. A --mode
     * selection intended for topo ping-pong must not zero one of them.
     */
    run.os_ctx_mode = LB_OS_CTX_BOTH;
    run.topo_pingpong_cas = false;
    run.runtime_applied = false;
    /*
     * On Linux with THP available, let the auto profile use huge pages even
     * though the standalone default is --no-thp. This keeps mem size from
     * smearing L2/L3 and ram_ns with 4K TLB misses, while an explicit
     * --no-thp/--thp from the user keeps priority.
     */
    if (!cfg->thp_set) {
        const lb_thp_mode_t thp = pal_thp_mode();

        if (thp == LB_THP_ALWAYS || thp == LB_THP_MADVISE) {
            run.no_thp = false;
        }
    }
    auto_apply_runtime(&run);
    pal_run_id(shared_run_id, sizeof(shared_run_id));
    pal_timestamp_utc(shared_started, sizeof(shared_started));
    pal_hostname(shared_host, sizeof(shared_host));

    if (repeats > 1u || cfg->raw_samples != NULL) {
        runs = calloc((size_t)repeats, sizeof(*runs));
        if (runs == NULL) {
            return LB_STATUS_NOMEM;
        }
    }

    begin = pal_now_ns();
    for (repeat_idx = 0u; repeat_idx < repeats; repeat_idx++) {
        total_failures +=
            auto_run_single_pass(&run, cfg, shared_run_id, shared_started, shared_host, repeats);
        if (runs != NULL) {
            runs[repeat_idx] = *lb_passport_mutable();
        }
        if (cfg->cool_ms > 0u && (repeat_idx + 1u) < repeats) {
            pal_sleep_ms(cfg->cool_ms);
        }
    }
    end = pal_now_ns();
    passport = lb_passport_mutable();
    tty_progress(&run, "auto: %zu probes x %" PRIu32 " in %.2f s (%" PRIu32 " failed)",
                 LB_ARRAY_SIZE(AUTO_PROBES), repeats, (double)(end - begin) / 1.0e9,
                 total_failures);
    (void)fflush(stderr);

    if (repeats > 1u && runs != NULL) {
        aggregated = calloc(1u, sizeof(*aggregated));
        if (aggregated == NULL) {
            status = LB_STATUS_NOMEM;
            goto cleanup;
        }
        status = auto_aggregate_runs(aggregated, runs, repeats);
        if (status != LB_STATUS_OK) {
            goto cleanup;
        }
        *passport = *aggregated;
    }
    if (cfg->raw_samples != NULL && runs != NULL) {
        status = auto_write_raw_samples(cfg->raw_samples, runs, repeats);
        if (status != LB_STATUS_OK) {
            goto cleanup;
        }
    }

    if (cfg->auto_out_dir != NULL) {
        emit_status = auto_emit_files(cfg, passport);
        if (emit_status != LB_STATUS_OK) {
            status = emit_status;
            goto cleanup;
        }
    }

    if (cfg->csv) {
        /*
         * Probe CSV/JSON rows are suppressed while auto_mode is set. Render
         * the final passport through a copy that clears it so stdout holds
         * only the unified passport output.
         */
        render = *cfg;
        render.csv = cfg->csv;
        render.auto_mode = false;
        auto_publish_csv(&render, passport);
    } else if (cfg->json) {
        render = *cfg;
        render.json = cfg->json;
        render.auto_mode = false;
        auto_publish_json(&render, passport);
    } else if (!cfg->quiet) {
        render = *cfg;
        render.csv = false;
        render.auto_mode = false;
        render.quiet = false;
        auto_print_passport(&render, passport);
    }

cleanup:
    free(aggregated);
    free(runs);
    return status;
}
