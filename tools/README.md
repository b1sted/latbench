# Developer tools

Auxiliary scripts for verifying and cross-building latbench. Every script
resolves the repository root itself, so it can be run from any directory.
Reports are written under `results/`, which is git-ignored.

## Host verification

### `verify/linux.sh`

Runs the complete Linux verification matrix on the current machine:

- machine and topology report (CPU caches, hybrid clusters, THP, NUMA, swap)
- style checks, formatting, linting, `-O3` and `STATIC=1` builds
- Clang and GCC strict builds plus unit tests
- AddressSanitizer and UndefinedBehaviorSanitizer runs
- CLI contract checks (exit codes, stdout/stderr routing, PTY color)
- `auto` in text, CSV, and JSON form
- every benchmark probe in text, CSV, and JSON form
- heterogeneous CPU cluster, `taskset`, and multi-node NUMA checks
- resource budgets: binary size, stack usage, `auto` RSS/runtime, DRAM workers

```sh
tools/verify/linux.sh
RUN_BUDGET=0 tools/verify/linux.sh   # skip the budget stage
```

Requirements: Linux, GNU `make`, Python 3. Clang, `clang-format`,
`clang-tidy`, `cppcheck`, `numactl`, and `script` are used when available.
Reports go to `results/linux-<hostname>-<arch>/`.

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

Runs the profiles used by the manual RISC-V workflows:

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
`--auto`/`--no-auto`, and `--extra`/`--no-extra`. Reports go to
`results/riscv64-<profile>/`.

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

```sh
tools/perf/budget.sh
tools/perf/budget.sh --clean --static
```

The checks target the harness, not the measured workload: the probes are
supposed to generate cache misses and DRAM traffic. The ceilings are
deliberately generous so CI catches order-of-magnitude regressions rather than
machine-to-machine noise. Reports go to `results/perf-<host>-<arch>/`.

`make budget` is a shortcut. `make stack-usage` only emits the `.su` reports
under `build/obj/stack/`.

Requirements: Linux or macOS, GNU `make`, a C compiler, and Python 3 (for
peak-RSS measurement). `--static` is Linux-only.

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
specific probe. `perf` may need `kernel.perf_event_paranoid <= 1`; `massif`
needs Valgrind. Reports go to `results/perf-<host>-<arch>/profiles/`.

## Repository checks

### `style-check.sh`

Mechanical SPDX, include-guard, and forbidden-construct checks that do not need
Clang tooling. It is invoked by `make style-check`.
