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

## CI policy: stable vs advisory

The verification harnesses parse `auto.json` and write a policy block to
`summary.log`:

```text
quality: noisy=1 suspect=0 not_detected=2 ok=7 unset=0 other=0 (drift_warnings=0)
quality: policy platform=linux arch=x86_64 profile=full virtualized=yes stable=l1d,l2,ram,dram_bw,dram_row,coherence_line advisory=l1i,l3,rob,rsb,btb
quality: advisory l1i=not_detected (flat_or_noisy), l3=noisy (dvfs_drift)
quality: stable metrics ok
```

Only the `full` profile gates stable metrics. `smoke` and `live` still print the
counts, but they label stable problems as `stable issues (not gated)` and do
not turn a quality flag into a failure. A missing `quality`/`measurement`
object, or a missing `drift_warnings` field, fails the full profile.

| Platform | Stable metrics | Advisory metrics |
| --- | --- | --- |
| amd64 (`x86_64`) | coherence line, `l1d`, `l2`, `ram`, `dram_bw`, `dram_row` | `l1i`, `l3`, `rob`, `rsb`, `btb` |
| arm64 bare metal (`aarch64`) | `ram`, `dram_bw`, `dram_row`, `syscall`, `ctx` | `l1d`, `l2`, `l1i`, `l3`, `rob`, `rsb`, `btb` |
| arm64 virtualized (`aarch64`) | `ram`, `dram_bw`, `syscall`, `ctx` | `l1d`, `l2`, `l1i`, `l3`, `dram_row`, `rob`, `rsb`, `btb` |
| macOS virtualized (`arm64`) | `syscall`, `ctx` | `l1d`, `l2`, `l1i`, `l3`, `ram`, `dram_bw`, `dram_row`, `rob`, `rsb`, `btb` |
| Android/Termux (`aarch64`, `--platform android`) | `syscall`, `ctx` | `l1d`, `l2`, `l1i`, `l3`, `ram`, `dram_bw`, `dram_row`, `rob`, `rsb`, `btb` |
| RISC-V 64 | none by default | all metrics |

A virtualized arm64 guest cannot reliably observe row-buffer locality: the
host memory controller and page mapping can invert the same-row versus
cross-row delta. `dram_row` is therefore advisory there, while `ram` and
`dram_bw` remain gated.

A virtualized macOS guest runs on a shared Apple Silicon host. Its memory
subsystem, memory bandwidth, and frequency scaling are outside the guest's
control, so cache, RAM, and DRAM values are reported but not gated there. The
OS-level `syscall` and `ctx` metrics remain stable. Bare-metal macOS keeps the
normal `arm64` policy.

Android/Termux is bare metal, but a phone is not a quiet server. Thermal
throttling can drop the clock by more than 90% between repeats, and some mobile
memory controllers hide row-buffer locality almost completely. The explicit
`--platform android` policy therefore gates only `syscall` and `ctx`; cache,
RAM, and DRAM values stay visible as advisory. This is opt-in: a bare-metal
`aarch64` Linux server still uses the stricter `arm64` row above. Both the
Pixel-class and Snapdragon-class phones in the device matrix completed all
170 `auto` probes with zero failures while the full gate was red only because
of `dvfs_drift` (and, on one SoC, `dram_row=small_delta`).

A stable metric with any status other than `ok` or `unset` fails the full
profile, with deliberate exceptions for virtualized hosts. When the DVFS
canary itself reported drift (`drift_warnings > 0`) and the metric is `noisy`
with reason `dvfs_drift`, the metric is demoted to an advisory line instead of
failing the run:

```text
quality: dvfs-demoted dram_bw=noisy (dvfs_drift)
quality: stable metrics ok
```

The DVFS demotion is deliberately narrow. `suspect`, `not_detected`, `noisy`
for any other reason (for example `high_run_spread` or
`unstable_across_repeats`), and `dvfs_drift` on a non-virtualized host still
fail wherever the metric is gated. Host frequency scaling is outside the
guest's control, so failing CI
would not identify a latbench regression; the advisory line keeps the
instability visible without turning it into a false failure. The virtualized
macOS memory exception is similarly explicit: those metrics stay in the
summary, but they do not gate. An advisory `noisy`, `suspect`, or
`not_detected` flag is counted and printed, but never fails CI. This is the
intended distinction between a real regression and an honest "the guest
cannot control or expose this counter" result.

Bare-metal desktops are a separate case. A `powersave` governor, a hybrid
P/E-core CPU, or a background build can produce a real frequency drop during
the canary window, so the full gate can fail with `dvfs_drift` on a host that
is otherwise healthy. Run release validation with the `performance` governor
and no competing work, and treat a lone `dvfs_drift` flag as an environment
signal rather than a product regression. Do not blindly set `AUTO_COOL_MS` on
such a host: sleeping between repeats can let the CPU drop further and make
the canary drift worse. The default `AUTO_COOL_MS=0` is intentional.

### Why L1i, L3, and ROB may be `not_detected`

* **L1i** can be hidden by the µop cache, so the instruction footprint never
  reaches L1i before the µop-cache exit. The probe then reports
  `uop_cache_only` or `flat_or_noisy` instead of publishing a false size. A
  virtualized guest may also see a flat curve because the host front end is
  shared or the cache geometry is not exposed.
* **L3** is often shared or aggregated in the guest. The sysfs/sysctl hint can
  describe the host package rather than the guest slice, and a noisy upper
  plateau cannot be separated from DRAM. These cases are reported as
  `below_l3`, `arena_too_small`, `noisy`, or `not_detected`; on a virtualized
  host the `>2x` hint mismatch is downgraded to `ok` with a
  `virtualized_l3_hint_*` reason.
* **ROB** depends on a sharp, sustained latency cliff. Hypervisor scheduling,
  CPU steal, and DVFS can turn it into a gradual slope. A 1.35x–1.40x slope is
  explicitly rejected; only a sustained step of at least 1.45x from the
  previous point and 1.60x from the plateau is published. Otherwise the result
  is `not_detected`, `no_rob_cliff`, or `virtualized_noise`.

An advisory `not_detected` is not a measurement of zero. The corresponding
passport value remains zero or unset and must not be used as a cache or ROB
size.

### Repeatability and noise thresholds

The full host harnesses default to `AUTO_REPEATS=5`. The `smoke` profile also
uses `5` when `CI` is set (`true`, `1`, `yes`, or `on`) and `1` locally; the
RISC-V `live` profile uses `3`. Set `AUTO_REPEATS` to override this, or set
`AUTO_COOL_MS` to a positive value to pass `--cool-ms` between repeated runs.
The defaults reduce macOS and RISC-V DVFS drift on virtual machines without
turning a single noisy run into a stable-metric failure.

The existing thresholds remain explicit:

* a canary drift below `-10%` is `noisy` with `dvfs_drift`;
* a run-to-run spread above `1.5x` is `noisy` with `high_run_spread`;
* a mix of detected and undetected runs is `noisy` with
  `intermittent_detection`.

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
