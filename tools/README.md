# Developer tools

Auxiliary scripts for verifying and cross-building latbench. Every script
resolves the repository root itself, so it can be run from any directory.
Reports are written under `results/`, which is git-ignored.

## Host verification

Both host harnesses accept an optional profile as the first positional
argument and default to `full` for backwards compatibility.

### `verify/linux.sh`

```sh
tools/verify/linux.sh                 # full profile (default)
tools/verify/linux.sh smoke           # fast gate, roughly 1-3 minutes
tools/verify/linux.sh full --rdir results/linux-custom
RUN_LEAKS=0 RUN_BUDGET=0 RUN_PERF=0 tools/verify/linux.sh full
```

`smoke` runs:

- the host environment report (`env.txt`)
- `make style-check` and `make format-check` when `clang-format` is installed
- a strict dev build (`-Werror`, honouring `${CC:-cc}`), the release build, and
  all native unit tests plus `selftest`
- a compact CLI contract for all 11 modules, including `ipc`, `io`, and
  `--io-dir` (exit 0 and exit 2 cases)
- `auto --batch-ms 1 --max-mem 4` in text (`auto.txt`), CSV (`auto.csv`), and
  JSON (`auto.json`), with JSON/NaN/Inf/ANSI validation
- the key probes `sys info`, `ipc sync`, `ipc msg`, `io read`, and `io fsync`,
  both on the default directory and through `--io-dir` inside the build tree

`full` adds the complete diagnostics and profiling matrix:

- style, formatting, and lint; `-O3`, `STATIC=1`, Clang, and GCC builds
- `make leaks` plus `latbench-asan` runs of `selftest`, `auto`, `ipc sync/msg`,
  and `io read/fsync`
- the full CLI contract and PTY `script` checks
- `auto` in all formats with five repeats (override with `AUTO_REPEATS`) plus
  edge flags; CPU clusters; every probe in text form
- the JSON/CSV matrix over every subtest, including `--io-dir`
- boundary flags (`--max-mem 1`, `--batch-ms 0`) and `taskset`/NUMA checks
- a 100x `ipc sync` and 20x `ipc msg` race stress test with a Python timeout
- a `$TMPDIR` versus real-disk I/O comparison (`io-comparison.txt`)
- `perf-probes.csv` (`probe,rc,wall_seconds,maxrss_kib`)
- `perf-stability.csv` (`probe,metric,min,p50,max,unit`, five runs)
- a best-effort `tools/perf/profile.sh --stat` report (`perf-stat.txt`); a
  restricted PMU or `kernel.perf_event_paranoid` is reported as `SKIP`
- `tools/perf/budget.sh --full`, `summary.log`, and a residual-file check for
  `.latbench-io-*` / `test_*_capture.*`

Options: `--rdir <dir>`, `-h`/`--help`. Environment: `RDIR`, `RUN_LEAKS`,
`RUN_BUDGET`, `RUN_PERF`, `AUTO_REPEATS` (default `full=5`; `smoke=5` in CI, else `1`), and
`AUTO_COOL_MS` (default `0`; a positive value adds `--cool-ms`). Reports go to
`results/linux-<host>-<arch>/`.

Requirements: Linux, GNU `make`, Python 3. Clang, `clang-format`,
`clang-tidy`, `cppcheck`, `numactl`, `taskset`, and `script` are used when
available.

### `verify/macos.sh`

```sh
tools/verify/macos.sh                 # full profile (default)
tools/verify/macos.sh smoke
tools/verify/macos.sh full --rdir results/macos-custom
RUN_LEAKS=0 RUN_BUDGET=0 tools/verify/macos.sh full
```

The macOS harness mirrors `verify/linux.sh` for Darwin and uses only built-in
tools (`clang`, `make`, `python3`, `script`); Homebrew is not required.

`smoke` runs style checks, a strict `CC=clang make dev`, the release build and
unit tests, a compact CLI contract (all 11 modules plus `--io-dir`), `auto` in
text/CSV/JSON form, and quick `ipc sync/msg` and `io read/fsync` probes.

`full` adds the `-O3` selftest, the Clang/release test matrix, `make leaks`
with ASan+UBSan (LeakSanitizer is unavailable on macOS), the full CLI contract
with BSD `script -q /dev/null ...` PTY checks, five-repeat `auto` with
`--qos perf/bg` and edge flags, every probe in text/CSV/JSON form, and
macOS-specific assertions for `os_unfair_lock`, `dispatch_sem`, `F_NOCACHE`,
and `fsync`/`F_FULLFSYNC`.
It also runs 50x `ipc sync` and 15x `ipc msg` stress tests, writes
`perf-probes.csv` and `perf-stability.csv` (with `ru_maxrss` converted from
bytes to KiB), runs `tools/perf/budget.sh`, and ends with `summary.log` and a
residual-file check. `STATIC=1` and `taskset` are never attempted on macOS.

Options: `--rdir <dir>`, `-h`/`--help`. Environment: `RDIR`, `RUN_LEAKS`,
`RUN_BUDGET`, `RUN_PERF`, `AUTO_REPEATS` (default `full=5`; `smoke=5` in CI, else `1`), and
`AUTO_COOL_MS` (default `0`; a positive value adds `--cool-ms`). Reports go to
`results/macos-<host>-<arch>/`.

### Quality summary and CI policy

All host harnesses parse the `auto` JSON and append a policy block to
`summary.log`:

```text
quality: noisy=0 suspect=0 not_detected=1 ok=8 unset=0 other=0 (drift_warnings=0)
quality: policy platform=linux arch=x86_64 profile=full virtualized=yes stable=l1d,l2,ram,dram_bw,dram_row,coherence_line advisory=l1i,l3,rob,rsb,btb
quality: advisory l1i=not_detected (flat_or_noisy)
quality: stable metrics ok
```

The full profile gates only the stable metrics:

| Platform | Stable | Advisory |
| --- | --- | --- |
| amd64 (`x86_64`) | coherence line, `l1d`, `l2`, `ram`, `dram_bw`, `dram_row` | `l1i`, `l3`, `rob`, `rsb`, `btb` |
| arm64 bare metal (`aarch64`) | `ram`, `dram_bw`, `dram_row`, `syscall`, `ctx` | `l1d`, `l2`, `l1i`, `l3`, `rob`, `rsb`, `btb` |
| arm64 virtualized (`aarch64`) | `ram`, `dram_bw`, `syscall`, `ctx` | `l1d`, `l2`, `l1i`, `l3`, `dram_row`, `rob`, `rsb`, `btb` |
| macOS virtualized (`arm64`) | `syscall`, `ctx` | `l1d`, `l2`, `l1i`, `l3`, `ram`, `dram_bw`, `dram_row`, `rob`, `rsb`, `btb` |
| Android/Termux (`aarch64`, `--platform android`) | `syscall`, `ctx` | `l1d`, `l2`, `l1i`, `l3`, `ram`, `dram_bw`, `dram_row`, `rob`, `rsb`, `btb` |
| RISC-V 64 | none by default | all metrics |

`noisy`, `suspect`, and `not_detected` are counted for every metric, but only a
non-ok stable metric fails the full profile. Advisory L1i, L3, and ROB flags on
virtual machines are therefore visible without producing false CI failures.
On a virtualized host, a stable metric that is `noisy` with reason
`dvfs_drift` is demoted to an advisory `dvfs-demoted` line when the canary
reported drift; `suspect`, `not_detected`, other noisy reasons, and DVFS drift
on bare metal still fail. Virtualized arm64 reports `dram_row` as advisory
because the host memory controller can invert the row-locality delta; `ram`
and `dram_bw` still gate. Virtualized macOS additionally reports cache, RAM,
and DRAM values as advisory because the host memory subsystem is shared and
outside the guest's control; `syscall` and `ctx` still gate. Android/Termux
uses the same narrow policy explicitly through `--platform android`: phones
throttle too aggressively for cache/RAM/DRAM values to be stable, while
`syscall` and `ctx` remain meaningful. Missing `quality`/`measurement`
metadata still fails the full profile; `smoke` and `live` print the summary
(with stable problems labelled `not gated`) without gating it.

The full profile defaults to five `auto` repeats (`AUTO_REPEATS=5`) so macOS
and RISC-V DVFS drift is either reduced or explicitly reported as `noisy` with
the documented thresholds (`dvfs_drift` below `-10%`, `high_run_spread` above
`1.5x`, `intermittent_detection` for mixed runs). See
[`../docs/measurement.md`](../docs/measurement.md) for the full status table.
`make test` runs `tools/verify/test_quality_summary.sh`, which covers the
stable/advisory split and the missing-metadata path.

## Fake NUMA

### `verify/fake-numa.sh`

Boots a minimal Alpine LTS initramfs under QEMU with synthetic NUMA
topologies. The scenarios cover two nodes, four nodes with a distance matrix,
sparse node IDs, and a CPU-less node. The harness also verifies graceful
skipping when `mbind`/`set_mempolicy` are denied by seccomp or the process is
pinned to one node.

```sh
tools/verify/fake-numa.sh          # QEMU scenarios
tools/verify/fake-numa.sh --host   # use the current host's real NUMA topology
```

Requirements: `qemu-system-x86_64`, `cpio`, `gzip`, a C compiler, `make`,
Python 3, and `curl` or `wget`. KVM is used when `/dev/kvm` is accessible;
otherwise the harness falls back to slower TCG emulation. The Alpine kernel is
cached in `results/.cache/numa-qemu/`. Reports go to `results/fake-numa/`.

`verify/numa-init.c` is the PID 1 init process and pinning/seccomp helper that
the harness compiles into the initramfs.

## RISC-V 64

### `verify/riscv64.sh`

Runs the standalone RISC-V 64 verification profiles (the old dedicated
`riscv64*.yml` workflows were replaced by `tests.yml` and
`full-diagnostics.yml`, which cover RISC-V through the reusable `b1sted/ci`
workflows):

- `smoke` — style, strict build, release build, unit tests, and a quick
  CLI/auto smoke matrix.
- `live` — build and strict tests, environment report, optional ASan/UBSan,
  optional auto calibration, and optional standalone probes.
- `full` — full build matrix, ASan/UBSan, CLI contract, auto profiles, all
  probes, CSV/JSON validation, `taskset`, and boundary flags.

```sh
tools/verify/riscv64.sh smoke
RUN_AUTO=false tools/verify/riscv64.sh live
RUN_LEAKS=false RUN_ALL_PROBES=false tools/verify/riscv64.sh full
```

The optional stages can also be controlled with `--clang`/`--no-clang`,
`--leaks`/`--no-leaks`, `--all-probes`/`--no-all-probes`,
`--auto`/`--no-auto`, and `--extra`/`--no-extra`. `AUTO_REPEATS` defaults to
`full=5`, `live=3`, and `smoke=5` in CI (`1` locally); `AUTO_COOL_MS` defaults to `0`. Reports go to
`results/riscv64-<profile>/`.

`smoke` and `full` run `auto` with `--out-dir` and validate the resulting
`auto.txt`, `auto.csv`, and `auto.json`. `live` keeps its combined calibration
log in `live-info.txt`, writes the same three auto files, and preserves
`passport.csv` as a copy of `auto.csv`. `summary.log` records `PASS`/`SKIP`
lines and a `quality:` summary when Python 3 is available.

## Luckfox Pico Plus

### `luckfox/build.sh`

Cross-builds a static bundle for the ARMv7/uClibc board:

- a strict `-Werror` dev build to validate the toolchain
- an `-O3` static binary for the on-board selftest
- an `-O2` static release binary and all unit tests

```sh
CROSS_CC=/path/to/arm-rockchip830-linux-uclibcgnueabihf-gcc \
    tools/luckfox/build.sh
```

The default compiler path is
`$HOME/src/SDKs/luckfox-pico/bin/arm-rockchip830-linux-uclibcgnueabihf-gcc`.
The bundle is written to `results/luckfox-bundle/`.

### `luckfox/run-remote.sh`

Uploads the bundle over a single multiplexed SSH connection and runs unit
tests, selftests, the CLI contract, all probes, and the boundary flags on the
board. Reports go to `results/luckfox/`.

```sh
tools/luckfox/run-remote.sh root@172.32.0.93
```

Set `TARGET`, `BUNDLE`, `RDIR`, `RWORK`, `SSH_PORT`, or `CONTROL_PERSIST` to
override the defaults. The remote scratch directory is removed on exit.

## Resource budgets

### `perf/budget.sh`

Checks the deterministic resource ceilings in `perf/limits.env`:

- release binary size
- worst stack frame from `make stack-usage`
- peak RSS and wall time of `auto --batch-ms 1 --max-mem 4`
- DRAM worker count at `--threads 64`
- with `--full`, also `auto --max-mem 0` wall time and the 25% RAM RSS cap

```sh
tools/perf/budget.sh
tools/perf/budget.sh --clean --static
tools/perf/budget.sh --full
```

The checks target the harness, not the measured workload: the probes are
supposed to generate cache misses and DRAM traffic. The ceilings are
deliberately generous so CI catches order-of-magnitude regressions rather than
machine-to-machine noise. Reports go to `results/perf-<host>-<arch>/`.

`make budget` is a shortcut. `make stack-usage` only emits the `.su` reports
under `build/obj/stack/`.

Requirements: Linux or macOS, GNU `make`, a C compiler, and Python 3 (for
peak-RSS measurement). `--static` is Linux-only. `make test` runs
`tools/perf/test_budget.sh`, which exercises the `--full` path with fake build
and probe commands.

## Profiling

### `perf/profile.sh`

Builds `build/bin/latbench-prof` (`-O2 -g -fno-omit-frame-pointer`) and runs a
developer-selected profiler:

```sh
tools/perf/profile.sh                       # perf record (default)
tools/perf/profile.sh --stat                # hardware counters
tools/perf/profile.sh --massif              # Valgrind Massif
tools/perf/profile.sh --all
tools/perf/profile.sh --stat -- dram bw --threads 4 --max-mem 8
```

This is not a CI gate and not a license to rewrite measurement loops: a
profile of `auto` is dominated by intentional cache and DRAM misses. Use it
for setup/teardown, statistics, and formatting paths, or to understand a
specific probe. `perf stat` first tries rich default counters, then explicit
generic events (`-e cycles,instructions,...`), then `-e cycles`; this avoids
the missing ``Default`` metric group on some arm64 guests. Every attempt is
kept in `profiles/perf-stat-attempts.txt` for diagnosis. `perf` may need
`kernel.perf_event_paranoid <= 1`; `massif` needs Valgrind. Reports go to
`results/perf-<host>-<arch>/profiles/`. `make test` runs
`tools/perf/test_profile.sh`, which verifies that restricted PMU, permission,
missing-metric-group, and unsupported-counter cases become `SKIP` instead of
failures, while unexpected errors still fail.

## Repository checks

### `style-check.sh`

Mechanical SPDX, include-guard, and forbidden-construct checks that do not need
Clang tooling. It is invoked by `make style-check`.

### clang-format version

The reference formatter is **clang-format 18.1.3**. `make format-check` and the
host harnesses use whatever `clang-format` is first in `PATH`, so a newer
release can change the result without any source change.

This matters for one specific construct: the `AUTO_DESC` initializer in
`src/core/auto.c`. clang-format 18.x keeps it wrapped as a two-line initializer
with a continuation indent; 23.x wants to split every field onto its own line.
The block is pinned with `/* clang-format off */` ... `/* clang-format on */`
and carries an intentionally blunt comment so nobody "fixes" it by running a
newer formatter over the tree. With the pin in place, **both 18.1.3 and 23.1.5
pass `make format-check`**; the reference version remains 18.1.3, and the pin
exists so future releases cannot silently rewrite the macro.

The same rule applies to CI: pin 18.1.3 there, and keep the `clang-format off`
block intact. If a future formatter changes another construct, add a targeted
pin with an explanation rather than reformatting the whole tree.
