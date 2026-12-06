# Measurement metadata and quality flags

`latbench auto` produces two kinds of auxiliary information next to the
measured passport values:

* a `measurement` object that records **how** the run was taken, and
* one `quality` entry per metric that records **whether the value should be
  trusted**.

Both are emitted by the text, CSV, and JSON writers. They are never substituted
for a measured latency, capacity, or bandwidth.

## Measurement options

| Option | Effect |
| --- | --- |
| `--max-mem <MiB>` | Caps the arena size used by memory and DRAM probes. `0` (the default) uses up to 25% of installed RAM, still bounded by the per-probe ceilings (`mem size` 256 MiB, `dram bw` 512 MiB, `dram lat` 256 MiB, `dram row` 256 MiB). Values above the cap are clamped. |
| `--dram-scale <n>` | Multiplies the advisory last-level-cache hint to choose the `dram` working set in `dram` and `auto` modes. The default is `4`; `n` must be at least `1`. The row-buffer probe uses `3x` when no explicit scale is given. |
| `--repeat <n>` | Runs the whole `auto` profile `n` times (`1..64`). Reported values are medians across runs; `uncertainty` adds `min`, `p10`, `p50`, `p90`, and `max`. Quality is aggregated so a bad run cannot be hidden by good ones. |
| `--out-dir <dir>` | `auto` only. Writes the selected renderings of one measurement run into `<dir>` as `auto.txt`, `auto.csv`, and/or `auto.json`. |
| `--emit <list>` | `auto` only, together with `--out-dir`. Comma-separated `text`, `csv`, `json`, or `all`. Defaults to all formats when omitted. |

`--repeat` also accepts `--raw-samples <path>` to write the per-run metric
values as CSV.

## Reading `measurement`

The JSON form is:

```json
"measurement": {
  "run_id": "…",
  "started_at": "YYYY-MM-DDTHH:MM:SSZ",
  "host": "…",
  "profile": "auto",
  "fast": true,
  "max_mem_mb": 0,
  "dram_scale": 4,
  "repeats": 2,
  "batch_ms": 20,
  "cool_ms": 0,
  "no_thp": true,
  "virtualized": false,
  "cpu_id": -1,
  "qos": "default",
  "l1i_hint_bytes": 0,
  "l2_hint_bytes": 0,
  "l3_hint_bytes": 0,
  "probes_total": 0,
  "probes_failed": 0,
  "probes_skipped": 0,
  "drift_min_pct": 0.0,
  "drift_max_pct": 0.0,
  "drift_warnings": 0,
  "mem_size_arena_bytes": 0,
  "dram_lat_arena_bytes": 0,
  "dram_bw_arena_bytes": 0,
  "dram_row_arena_bytes": 0,
  "core_rob_arena_bytes": 0
}
```

Field notes:

* `max_mem_mb == 0` means the automatic 25%-of-RAM policy was used.
* `virtualized` is `true` when the process runs in a VM or hypervisor guest
  (Linux `/proc/cpuinfo` hypervisor flag / DMI, macOS `kern.hv_vmm_present`).
  The cache hints may then describe the host rather than the guest slice, so a
  `>2x` L2/L3 hint mismatch is reported as `ok` with a
  `virtualized_l2_hint_*` / `virtualized_l3_hint_*` reason instead of
  `suspect`.
* `l1i_hint_bytes` / `l2_hint_bytes` / `l3_hint_bytes` are **advisory** cache
  sizes read from Linux `sysfs`
  (`/sys/devices/system/cpu/cpuN/cache/index*/size`) or macOS `sysctl`
  (`hw.l1icachesize`, `hw.perflevel0.l2cachesize`, `hw.l2cachesize`,
  `hw.l3cachesize`). They are sanity hints only; `0` means the hint was
  unavailable.
* `*_arena_bytes` record the arena actually allocated for each probe, so a
  result can be reproduced or diagnosed without guessing.
* `drift_min_pct` / `drift_max_pct` / `drift_warnings` come from the DVFS
  canary. A sustained negative drift is reported as `noisy` on the affected
  metrics.
* `probes_total`, `probes_failed`, and `probes_skipped` summarize probe
  completion.

CSV writes the same fields as `auto,measurement,<name>,<value>,<unit>` rows.

## Reading `quality`

Each metric (`l1d`, `l1i`, `l2`, `l3`, `ram`, `dram_bw`, `dram_row`, `rob`,
`rsb`, `btb`) has a status and a short reason:

```json
"quality": {
  "l3": { "status": "suspect", "reason": "differs_gt_2x_L3_hint_32.0 MiB" }
}
```

CSV writes one row per metric:

```text
auto,quality,l3,suspect,differs_gt_2x_L3_hint_32.0 MiB
```

### Status values

| Status | Meaning |
| --- | --- |
| `ok` | The metric was measured and passed the validity checks. |
| `below_l3` | The working set did not exceed the advisory L3 size, so an L3 or DRAM-level value cannot be separated from cache. |
| `arena_too_small` | The arena was clipped by its cap or by the step location: `step_at_arena_boundary`, `no_upper_plateau`, an arena below the L2 hint, or an arena below the 8 MiB no-hint floor. |
| `noisy` | The value was measured but is unstable: `dvfs_drift`, `unstable_upper_plateau`, `unstable_across_repeats`, `read_write_step_mismatch`, `high_run_spread`, or `intermittent_detection`. |
| `suspect` | The value disagrees with an advisory cache hint by more than `2x` (`differs_gt_2x_L2_hint_*` or `differs_gt_2x_L3_hint_*`). On a virtualized host this check becomes `ok` with a `virtualized_l2_hint_*` / `virtualized_l3_hint_*` reason, because the hint may describe the host. Treat a suspect value as advisory, not automatically wrong: sysfs/sysctl hints can describe a different core, a shared/aggregate cache, or a firmware-reported size. |
| `no_signal` | The probe found no usable transition inside its search range (for example RSB/BTB beyond the deepest tested point, or a non-positive DRAM row delta). |
| `not_detected` | The sweep completed but no step was found for this metric. For L1i this is paired with `uop_cache_only`, `l1i_hint_mismatch`, or `flat_or_noisy`; an undetected L1i is never published as `l1i_bytes = 0` measured data. |
| `unsupported` | The host or platform does not provide the probe, or the ROB cliff could not be distinguished from virtualized noise (`virtualized_noise`) or was absent (`no_rob_cliff`). |

### Interaction with `--repeat`

Aggregation keeps the most informative failure instead of averaging it away:

* `below_l3`, `arena_too_small`, and `unsupported` take precedence.
* `noisy` preserves the reason of the first affected run
  (`dvfs_drift`, `unstable_upper_plateau`, …) instead of always saying
  `dvfs_drift`.
* `suspect` does not decay into `not_detected`: when the remaining runs are
  suspect, the aggregate keeps `suspect` and the first run's reason. A mixed
  OK/suspect set becomes `noisy` with `intermittent_detection`, and a noisy run
  takes precedence.
* Large run-to-run spread becomes `noisy` with `high_run_spread`.
* `rsb_beyond` / `btb_beyond` are recomputed from the aggregated quality, so a
  `no_signal` result is preserved in the passport.

When `--repeat` is greater than one, the JSON also contains an `uncertainty`
object with `n`, `min`, `p10`, `p50`, `p90`, and `max` for each available
metric.
