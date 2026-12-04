/* SPDX-License-Identifier: GPL-3.0 */

#include "auto.h"

#include <inttypes.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "bench.h"
#include "defs.h"
#include "pal/pal.h"
#include "passport.h"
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

static void auto_print_passport(const lb_cfg_t *cfg, const lb_passport_t *p)
{
    char page[LB_NAME_MAX] = {0};
    char ram[LB_NAME_MAX] = {0};
    char l1[LB_NAME_MAX] = {0};
    char l2[LB_NAME_MAX] = {0};
    char l3[LB_NAME_MAX] = {0};
    char cache[LB_LINE_MAX * 3u] = {0};

    tty_section(cfg, "Passport");

    tty_header(cfg, "  CPU/OS");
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
        tty_kv(cfg, "Clock est.", "%.2f GHz", p->freq_ghz);
    } else {
        tty_kv(cfg, "Clock est.", "not detected");
    }

    tty_header(cfg, "  Cache/TLB");
    if (p->l1d_bytes > 0u) {
        (void)tty_format_bytes(p->l1d_bytes, l1, sizeof(l1));
        if (p->l1d_ns > 0.0) {
            tty_kv(cfg, "L1d est.", "~%s (%.2f ns)", l1, p->l1d_ns);
        } else {
            tty_kv(cfg, "L1d est.", "~%s", l1);
        }
    } else {
        tty_kv(cfg, "L1d est.", "not detected");
    }
    if (p->l1i_bytes > 0u) {
        (void)tty_format_bytes(p->l1i_bytes, l1, sizeof(l1));
        if (p->l1i_ns > 0.0) {
            tty_kv(cfg, "L1i est.", "~%s (%.2f ns)", l1, p->l1i_ns);
        } else {
            tty_kv(cfg, "L1i est.", "~%s", l1);
        }
    } else {
        tty_kv(cfg, "L1i est.", "not detected");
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
        (void)snprintf(cache, sizeof(cache), "%s / %s", l2_part, l3_part);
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
        tty_kv(cfg, "L1 load-to-use", "%.2f ns", p->l1_load_ns);
    } else {
        tty_kv(cfg, "L1 load-to-use", "not detected");
    }
    if (p->rob_entries > 0u) {
        tty_kv(cfg, "ROB est.", "~%" PRIu32 " entries", p->rob_entries);
    } else {
        tty_kv(cfg, "ROB est.", "not detected");
    }
    if (p->stlf_stall_ns > 0.0) {
        tty_kv(cfg, "STLF stall", "%.2f ns (%s)", p->stlf_stall_ns,
               auto_text(p->stlf_variant, "4B @ +1"));
    } else {
        tty_kv(cfg, "STLF stall", "not detected");
    }
    if (p->rsb_frames > 0u) {
        tty_kv(cfg, "RSB est.", "%s%" PRIu64 " frames", p->rsb_beyond ? ">" : "~", p->rsb_frames);
    } else {
        tty_kv(cfg, "RSB est.", "not detected");
    }
    if (p->btb_targets > 0u) {
        tty_kv(cfg, "BTB est.", "%s%" PRIu64 " targets", p->btb_beyond ? ">" : "~", p->btb_targets);
    } else {
        tty_kv(cfg, "BTB est.", "not detected");
    }
    if (p->mispredict_ns > 0.0) {
        tty_kv(cfg, "Branch mispredict", "~%.2f ns", p->mispredict_ns);
    } else {
        tty_kv(cfg, "Branch mispredict", "below noise");
    }

    tty_header(cfg, "  DRAM/Topo");
    if (p->dram_read_gibs > 0.0 || p->dram_write_gibs > 0.0) {
        tty_kv(cfg, "Read/Write BW", "%.2f / %.2f GiB/s", p->dram_read_gibs, p->dram_write_gibs);
    } else {
        tty_kv(cfg, "Read/Write BW", "not detected");
    }
    if (p->ram_ns > 0.0) {
        tty_kv(cfg, "RAM lat", "%.2f ns", p->ram_ns);
    } else {
        tty_kv(cfg, "RAM lat", "not detected");
    }
    if (p->row_delta_ns != 0.0 || p->row_delta_pct != 0.0) {
        tty_kv(cfg, "Row conflict delta", "%+.2f ns (%+.1f%%)", p->row_delta_ns, p->row_delta_pct);
    } else {
        tty_kv(cfg, "Row conflict delta", "not detected");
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
        tty_kv(cfg, "Sched jitter", "p99.9 %.2f / max %.2f us (%" PRIu64 " preempts)",
               p->os_sched_p999_us, p->os_sched_max_us, p->os_sched_preemptions);
    } else {
        tty_kv(cfg, "Sched jitter", "not detected");
    }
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

    tty_json_printf(cfg, "}}\n");
}

lb_status_t lb_auto_run(const lb_cfg_t *cfg)
{
    lb_cfg_t run = {0};
    lb_cfg_t render = {0};
    lb_passport_t *passport = NULL;
    uint32_t failures = 0u;
    uint64_t begin = 0u;
    uint64_t end = 0u;
    size_t index = 0u;

    if (cfg == NULL) {
        return LB_STATUS_INVALID_ARG;
    }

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

    lb_passport_reset();
    passport = lb_passport_mutable();
    passport->arch = pal_arch_name();
    passport->page_size = pal_page_size();
    passport->ram_bytes = pal_total_ram_bytes();
    passport->cpu_count = pal_cpu_count();

    begin = pal_now_ns();
    for (index = 0u; index < LB_ARRAY_SIZE(AUTO_PROBES); index++) {
        lb_status_t status = LB_STATUS_OK;

        if (strcmp(AUTO_PROBES[index].module, "topo") == 0 && passport->cpu_count < 2u) {
            tty_progress(&run, "auto: %s %s ... skipped (single CPU)", AUTO_PROBES[index].module,
                         AUTO_PROBES[index].name);
            continue;
        }
        /*
         * With CPU pinning available, topo falseshare measures the coherence
         * line without migration noise. Unpinned hosts (for example macOS)
         * use the single-threaded stride probe first so a migrating
         * false-sharing pair cannot publish a too-small line size.
         */
        if (strcmp(AUTO_PROBES[index].module, "mem") == 0 &&
            strcmp(AUTO_PROBES[index].name, "line") == 0 && pal_pin_supported()) {
            tty_progress(&run, "auto: %s %s ... skipped (CPU pinning available)",
                         AUTO_PROBES[index].module, AUTO_PROBES[index].name);
            continue;
        }

        tty_progress(&run, "auto: %s %s ...", AUTO_PROBES[index].module, AUTO_PROBES[index].name);
        status = AUTO_PROBES[index].run(&run);
        if (status != LB_STATUS_OK) {
            failures++;
            tty_warn("auto: %s %s failed (status %d)", AUTO_PROBES[index].module,
                     AUTO_PROBES[index].name, (int)status);
        }
    }
    end = pal_now_ns();
    tty_progress(&run, "auto: %zu probes in %.2f s (%" PRIu32 " failed)",
                 LB_ARRAY_SIZE(AUTO_PROBES), (double)(end - begin) / 1.0e9, failures);
    (void)fflush(stderr);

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

    return LB_STATUS_OK;
}
