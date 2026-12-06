<h3 align="center">latbench</h3>

<p align="center">
    <strong>
    Empirical CPU, cache, TLB, DRAM, and OS latency microbenchmarking suite.
    </strong>
</p>
<p align="center">
    <a href="https://github.com/b1sted/latbench/actions/workflows/tests.yml">
        <img src="https://img.shields.io/github/actions/workflow/status/b1sted/latbench/tests.yml?style=flat-square&label=Tests%20and%20Linters" alt="CI Status">
    </a>
    <a href="https://github.com/b1sted/latbench/releases/latest">
        <img src="https://img.shields.io/github/v/release/b1sted/latbench?style=flat-square&label=Release" alt="Release Version">
    </a>
    <a href="https://packages.basted.dev/#repositories">
        <img src="https://img.shields.io/badge/Repo-basted_packages-3B82F6?style=flat-square" alt="basted packages">
    </a>
    <a href="https://github.com/b1sted/homebrew-tap">
        <img src="https://img.shields.io/badge/Homebrew-b1sted%2Ftap-FBB040?style=flat-square&logo=homebrew&logoColor=white" alt="Homebrew Tap">
    </a>
    <a href="#license">
        <img src="https://img.shields.io/badge/License-GPL--3.0-blue?style=flat-square" alt="License" />
    </a>
</p>
<p align="center">
    <a href="#features">Features</a> •
    <a href="#architecture">Architecture</a> •
    <a href="#output">Output</a> •
    <a href="#supported-platforms">Supported Platforms</a> •
    <a href="#installation">Installation</a> •
    <a href="#build-and-run">Build and run</a> •
    <a href="#license">License</a>
</p>
<hr>

Dependency-free latency and microarchitecture benchmarking tool written in strict ISO C99 for Linux, macOS, and Android/Termux.

<br>
<p align="center"><img src="docs/demo.png" alt="latbench demo" width="850"/><br><em>latbench on Arch Linux (AMD Ryzen 7 7840H)</em></p>
<br>

## Features

- **`sys`**: Timer calibration, `pal_now_ns()` call overhead, thermal throttling behaviour under sustained load, and empirical effective core frequency (`sys freq`).
- **`mem`**: Cache capacity (L1d, L2, L3) via the Sattolo single-cycle walk, L1i and µop-cache capacity (`mem l1i`), cache-line boundary estimation from stride latency, L1d associativity from set conflicts, and prefetcher behaviour.
- **`tlb`**: L1 dTLB and L2 STLB capacity over a hardware-aligned page grid, plus first-touch page-fault cost versus a warm second pass.
- **`core`**: ILP with independent ALU/FPU chains on the execution ports, MLP through a parallel pointer chase, unaligned read latency, Store-to-Load Forwarding measured against `8B @ +0`, pure operation latency (`core op`: L1 load-to-use, `imul`, `idiv`, `fdiv`, `fsqrt`), and Reorder Buffer capacity (`core rob`).
- **`branch`**: Predictor history depth, mispredict penalty, Return-Stack Buffer (RSB) capacity (`2..96` frames via piecewise hinge fit), and Indirect Branch / BTB capacity up to 4096 targets with a multi-callsite pressure sweep.
- **`dram`**: Single- and multi-threaded read, write, and copy bandwidth (`--threads`), DRAM row-buffer locality, and pure DRAM latency comparing a 2 MiB THP arena with a 4 KiB page-walk pass.
- **`topo`**: L1 atomics (`fetch_add`, `fence_seq`), the false-sharing (coherence line) boundary, and a core-to-core latency matrix (RTT/2) through CAS and flag ping-pong, using `pal_cpu_list()` and best-of-five batches per pair.
- **`numa`**: Local versus cross-node NUMA memory latency (`numa dist`) and bandwidth (`numa bw`, with `--threads`), implemented directly over Linux syscalls (`mbind`, `set_mempolicy`, `getcpu`) without `libnuma`; skipped gracefully on single-node hosts, restricted containers, and macOS.
- **`os`**: vDSO versus `sys_write` overhead, thread and process context switches (pipes), scheduler wakeup (`mutex+cond`), TLB shootdown (`mprotect`), `fork()`, `SIGUSR1` delivery, `nanosleep` overshoot, scheduler preemption jitter (`os sched`), and, on Linux only, swap-in latency via `/proc/swaps` and `MADV_PAGEOUT` (`os swap`, not part of `auto`).
- **`ipc`**: Uncontended and contended synchronization costs for `pthread_mutex`, POSIX semaphores, and the platform fast path (futex on Linux, `os_unfair_lock` on macOS) in `ipc sync`; pipe latency and throughput for 1 B, 4 KiB, and 64 KiB messages, plus shared-memory/eventfd transport when available, in `ipc msg`.
- **`io`**: Direct and cached 4 KiB random-read latency (`io read`), and `fsync`, `fdatasync`/`F_FULLFSYNC`, and timed 4 KiB `pwrite` durability costs (`io fsync`) on a temporary probe file, with `--io-dir` to select the target filesystem.
- **`auto`**: Runs the full cycle of 33 key probes and prints a single `Passport:` card, a `--csv` table, or a structured `--json` document. Transparent huge pages are enabled automatically when the kernel supports them and neither `--thp` nor `--no-thp` was given. IPC and I/O probes are intentionally excluded from `auto`.
- **Zero bloat**: Clean ISO C99, no external dependencies, and an isolated platform abstraction layer (PAL).

## Architecture

The code is split into a portable engine, benchmark modules, and a thin platform abstraction layer:

```text
include/            Public headers shared across core, bench, and PAL
  pal/              Platform abstraction and compiler primitive interfaces
src/core/           Portable engine: CLI, stats, step detector, TTY plots, main
src/bench/          Benchmark suites (sys, mem, tlb, core, branch, dram, topo, os, ipc, io)
src/platform/       Platform implementations
  pal_posix.c       POSIX.1-2008 fallbacks (threads, pipes, signals, mappings, IPC, I/O probes)
  pal_linux.c       Linux/Android specifics (affinity, THP, /proc, futex, MADV_PAGEOUT)
  pal_macos.c       macOS specifics (mach_absolute_time, QoS, sysctl, unfair locks, POSIX sem)
  pal_internal.h    Private pal_mem and pal_thread layouts shared by the above
tests/              Unit, integration, and optimizer self-tests
```

`src/core/` and `src/bench/` never include OS headers directly: every platform
primitive (timers, memory, threads, atomics, affinity) is reached through
`include/pal/`. See [STYLEGUIDE.md](./STYLEGUIDE.md) for the full layering,
naming, and safety rules.

## Output

A typical `latbench auto` run on an AMD Ryzen 7 7840H under Arch Linux:

```text
Passport:
  CPU/OS
  Arch                 x86_64
  Page size            4 KiB (4096 bytes)
  RAM                  27.1 GiB
  Logical CPUs         16
  Clock est.           4.63 GHz
  Cache/TLB
  L1d est.             ~32 KiB (0.85 ns)
  L1i est.             not detected
  L1d ways             8
  L2/L3 est.           ~1 MiB (2.97 ns) / ~5 MiB (51.90 ns)
  Coherence line       ~64 B
  L1 dTLB est.         ~256 entries (1 MiB)
  Core/Branch
  ALU/FPU ILP          8 chains (3.5x) / 8 chains (7.2x)
  L1 load-to-use       0.84 ns
  ROB est.             ~332 entries
  STLF stall           2.48 ns (8B @ +4)
  RSB est.             ~24 frames
  BTB est.             ~32 targets
  Branch mispredict    ~4.60 ns
  DRAM/Topo
  Read/Write BW        18.39 / 15.88 GiB/s
  RAM lat              154.93 ns
  Row conflict delta   +69.72 ns (+78.2%)
  Core-to-core min/med/max 21 / 26 / 32 ns
  NUMA local/remote    skipped (single node)
  OS
  Syscall              285.92 ns/call
  Ctx thread/proc      3.554 / 4.243 us
  Wakeup               3.534 us
  Shootdown 1T/MT      1.892 / 4.027 us
  Fork                 363.12 us
  Sleep 1us            p50 54.19 us
  Sched jitter         p99.9 19.65 / max 23.96 us (162 preempts)
```

| Metric | Description |
| --- | --- |
| `Arch` | Machine architecture reported by the platform layer. |
| `Page size` | Base virtual-memory page size in bytes, used by the TLB probes. |
| `RAM` | Total physical memory available to the process. |
| `Logical CPUs` | Logical processors visible to the OS. |
| `Clock est.` | Effective core clock frequency from a 1-cycle dependent integer add chain (`sys freq`). |
| `L1d est.` | First-level data cache capacity estimated with a Sattolo cycle walk, with the measured plateau latency (`l1d_ns`). |
| `L1i est.` | First-level instruction cache capacity measured without indirect branches (`mem l1i`), when exposed above prefetch bandwidth. |
| `L1d ways` | L1d associativity inferred from set-conflict strides. |
| `L2/L3 est.` | Upper-level cache capacities from the same latency-plateau walk, with their plateau latencies (`l2_ns`, `l3_ns`). |
| `Coherence line` | Cache-line size derived from false-sharing and stride probes. |
| `L1 dTLB est.` | First-level dTLB entry count and the address range it covers. |
| `ALU/FPU ILP` | Independent chains that saturate the ALU and FPU ports, with speedup versus one chain. |
| `L1 load-to-use` | Pure dependent L1 load-to-use latency (`core op`). |
| `ROB est.` | Reorder buffer capacity estimated from two independent DRAM misses separated by filler instructions (`core rob`). |
| `STLF stall` | Worst partial-overlap store-forwarding delta (`4B @ +1` or `8B @ +4`) relative to the aligned `8B @ +0` baseline. |
| `RSB est.` | Return-Stack Buffer depth in call frames (swept up to 96 frames). |
| `BTB est.` | Indirect-branch target capacity of the branch-target buffer (swept up to 4096 targets). |
| `Branch mispredict` | Penalty of a deliberately mispredicted branch. |
| `Read/Write BW` | Single-thread DRAM read and write bandwidth; `dram bw` also prints multi-threaded figures. |
| `RAM lat` | Pure DRAM latency from the THP pass of `dram lat` (`ram_ns`), or the 4 KiB pass when THP is unavailable. |
| `Row conflict delta` | Extra latency caused by opening a different DRAM row. |
| `Core-to-core` | Minimum, median, and maximum round-trip/2 latency between cores. |
| `NUMA local/remote` | Median local vs. cross-node latency across active NUMA nodes (`skipped` on single-node hosts). |
| `Syscall` | Cost of a minimal `sys_write` call, with vDSO comparison available in `os syscall`. |
| `Ctx thread/proc` | Thread and process context-switch latency over pipes. |
| `Wakeup` | Scheduler wakeup latency through `mutex+cond`. |
| `Shootdown 1T/MT` | TLB shootdown cost for single-threaded and multi-threaded `mprotect`. |
| `Fork` | End-to-end `fork()` latency. |
| `Sleep 1us` | Median `nanosleep` overshoot for a 1 microsecond request. |
| `Sched jitter` | Preemption jitter (`p99.9` and `max` across 100 us windows, plus preemption count) from `os sched`. |

Run `latbench <module> <subtest>` for the full per-probe output, or add
`--csv` or `--json` to `auto` (mutually exclusive) to emit machine-readable
records on `stdout`. Use `auto --out-dir <dir> [--emit text,csv,json]` to write
all selected formats from one measurement run; the files share the same
`run_id`. The passport includes `l1d_ns`, `l1i_ns`, `l2_ns`, `l3_ns`, and `ram_ns`
alongside the capacity, bandwidth, branch, topology, and OS metrics.

### Measurement caveats on mobile and embedded hosts

Some results depend on the host more than on the code. `latbench` marks such
values with `invalid:` or `noisy:` reasons instead of silently reporting a
plausible-looking number, and `auto --json` carries the same flags in its
`quality` object.

- **Heterogeneous Android (big.LITTLE)**: an unpinned `auto` run can migrate
  between cores with different cache sizes and DVFS states. The cache sweep
  then mixes plateaus and may collapse L1d/L2 to a few KiB even on a fast
  phone. Pin the worker to one core before trusting capacity, bandwidth, or
  RAM-latency figures:

  ```bash
  ./latbench auto --cpu 7 --repeat 5
  ```

  The Android quality policy therefore gates only `syscall` and `ctx`; cache,
  RAM, and DRAM metrics stay visible as advisory. Use the same `--cpu` for
  before/after comparisons.
- **Small embedded boards**: on the Luckfox Pico Plus (33 MiB RAM) the default
  arena is smaller than the 8 MiB floor required by `L3`, `ROB`, `RAM lat`, and
  row-conflict probes, so those lines report
  `invalid: arena_too_small`. L1d/L2, TLB, branch, and OS probes remain valid;
  topology probes are skipped on single-CPU boards. Raise `--max-mem` only when
  the board has enough free RAM.
- **x86 advisory metrics**: `L1i` can be `not detected` when a µop cache or
  prefetcher hides the L1i plateau (common on Zen 4), `ROB` can report
  `unsupported (no_rob_cliff)` on cores whose ROB is hard to saturate (for
  example Raptor Lake), and `BTB` can be noisy. These are advisory; the stable
  cache, RAM, and DRAM metrics still gate in the verification harnesses.

## Supported Platforms

`latbench` natively supports the following architectures and operating systems
out of the box:

- **macOS**:
  - Apple Silicon (ARM64) on macOS 11.0+.
  - Intel Modern (x86_64) on macOS 10.9+.
  - Intel Legacy (x86_64) on Mac OS X 10.7+.
- **Linux**: x86_64, ARM64, ARMv7, and RISC-V 64. Standalone archives are
  statically linked through `STATIC=1` and do not depend on the host glibc
  version.
- **Android**: Termux on `aarch64`, `armv7`, and `x86_64`. On big.LITTLE
  phones, pin `auto` with `--cpu` before comparing cache or RAM figures; see
  [measurement caveats](#measurement-caveats-on-mobile-and-embedded-hosts).
- **Embedded**: tested on the Luckfox Pico Plus (ARMv7, uClibc, 33 MiB RAM).
  Probes whose arena floor exceeds the available RAM are reported as invalid
  instead of returning a guessed value.

## Installation

The easiest way to install and keep `latbench` up to date is via the
[basted packages repositories](https://packages.basted.dev/#repositories) or
Homebrew. Standalone packages and archives are also attached to every
[GitHub Release](https://github.com/b1sted/latbench/releases).

### Homebrew (macOS & Linux)

```bash
brew install b1sted/tap/latbench
```

The tap tracks the latest stable release and builds it from source for the
current platform.

### Linux repositories (`apt`, `dnf`, `pacman`)

All Linux repositories carry native builds for `amd64`, `arm64`, `armv7`, and
`riscv64`, signed with the repository key (`packages.basted.dev/gpg.key`).

#### Debian / Ubuntu (`apt`)

Supports Debian 12+, Ubuntu 22.04+, and compatible derivatives:

```bash
curl -fsSL https://packages.basted.dev/gpg.key \
  | sudo gpg --yes --dearmor -o /usr/share/keyrings/basted.gpg

echo "deb [signed-by=/usr/share/keyrings/basted.gpg] \
https://packages.basted.dev/apt stable main" \
  | sudo tee /etc/apt/sources.list.d/basted.list

sudo apt update
sudo apt install latbench
```

#### Fedora / RHEL (`dnf`)

Supports Fedora, RHEL 9+, and compatible rebuilds:

```bash
sudo tee /etc/yum.repos.d/basted.repo >/dev/null <<'EOF'
[basted]
name=basted packages
baseurl=https://packages.basted.dev/rpm
enabled=1
gpgcheck=1
repo_gpgcheck=1
gpgkey=https://packages.basted.dev/gpg.key
EOF

sudo dnf install latbench
```

#### Arch Linux (`pacman`)

```bash
curl -fsSL https://packages.basted.dev/gpg.key \
  | sudo pacman-key --add -
sudo pacman-key --lsign-key 3DFD8F2C2444ED194636CED66F19EE24A4124218

printf '\n[basted]\nSigLevel = Required DatabaseOptional\n%s\n' \
  'Server = https://packages.basted.dev/arch/$arch' \
  | sudo tee -a /etc/pacman.conf >/dev/null

sudo pacman -Syu
sudo pacman -S latbench
```

<details>
<summary>Manual installation from GitHub Release packages (.deb / .rpm / .pkg.tar.zst)</summary>

Download the package for your distribution and architecture from the
[GitHub Releases](https://github.com/b1sted/latbench/releases) page and install
it locally:

```bash
# Debian / Ubuntu
sudo apt install ./latbench_0.4.0_*.deb

# Fedora / RHEL / openSUSE
sudo dnf install ./latbench-0.4.0.*.rpm

# Arch Linux
sudo pacman -U ./latbench-0.4.0-*.pkg.tar.zst
```

</details>

### Android (Termux)

Native Termux builds are available for `aarch64`, `arm`, and `x86_64` via the
Termux repository:

```bash
pkg install gnupg
mkdir -p "$PREFIX/etc/apt/trusted.gpg.d" "$PREFIX/etc/apt/sources.list.d"
curl -fsSL https://packages.basted.dev/gpg.key \
  | gpg --yes --dearmor -o "$PREFIX/etc/apt/trusted.gpg.d/basted.gpg"
echo "deb https://packages.basted.dev/termux stable main" \
  > "$PREFIX/etc/apt/sources.list.d/basted.list"

pkg update
pkg install latbench
```

<details>
<summary>Manual installation from GitHub Release (.deb)</summary>

Termux release files use a `latbench-termux_` filename prefix so they are not
confused with the native Linux packages, while the installed package name is
`latbench`:

```bash
pkg install ./latbench-termux_0.4.0_*.deb
```

</details>

### Prebuilt binaries (`.tar.gz`)

Standalone archives are published for Linux (`amd64`, `arm64`, `armv7`,
`riscv64`, and Luckfox ARM), Android/Termux, and macOS (`arm64`, Intel modern,
and Intel legacy). The Linux archives contain static binaries built with
`STATIC=1`, so they run on any distribution regardless of the glibc version.
Download the archive for your platform, unpack it, and move `latbench` onto
your `PATH`:

```bash
tar -xzf latbench-linux-amd64.tar.gz
sudo install -m 0755 latbench /usr/local/bin/latbench
```

> [!NOTE]
> macOS marks binaries downloaded through a browser as quarantined. Remove the
> attribute before the first run:
>
> ```bash
> xattr -d com.apple.quarantine ./latbench
> ```

### Verification

Release assets use a dedicated release signing subkey
([github.com/b1sted.gpg](https://github.com/b1sted.gpg)), while package
repositories use the package signing subkey
([packages.basted.dev/gpg.key](https://packages.basted.dev/gpg.key)). Verify
downloaded GitHub Release archives with any of the following methods:

```bash
# SHA256 checksums
sha256sum -c SHA256SUMS.txt --ignore-missing

# GPG signature
curl -fsSL https://github.com/b1sted.gpg | gpg --import && \
  gpg --verify SHA256SUMS.txt.asc SHA256SUMS.txt

# GitHub build attestation
gh attestation verify latbench-linux-amd64.tar.gz --repo b1sted/latbench
```

## Build and run

### Compilation from source

Requires a C99 compiler with a POSIX.1-2008 environment and GNU `make`. On
macOS, install the Xcode Command Line Tools. On Android/Termux, only `clang`
and `make` are needed.

```bash
make                # -O2 release binary in build/bin/latbench
make dev            # strict -Werror debug build
make test           # unit tests + -O2 selftest
make leaks          # AddressSanitizer/UBSan run with bounded test buffers
make lint           # style, format, clang-tidy, and cppcheck (when installed)
make STATIC=1       # self-contained static binary (Linux only)
make budget         # resource ceilings: size, stack, RSS, runtime, threads
make stack-usage    # emit -fstack-usage reports for budget.sh
make prof           # -O2 -g profiling binary in build/bin/latbench-prof
```

The reference formatter is **clang-format 18.1.3**. Newer releases (23.x) wrap
the `AUTO_DESC` initializer in `src/core/auto.c` differently from 18.x; that
block is pinned with `clang-format off` and carries a comment explaining why.
With the pin in place, both 18.1.3 and 23.1.5 pass `make format-check`. See
[`tools/README.md`](tools/README.md#clang-format-version) for the details.

Override the version at build time with `make VERSION=<version>`; release
builds derive it from the Git tag.

### Usage

```bash
./build/bin/latbench auto
./build/bin/latbench mem size
./build/bin/latbench --help
```

The full option list:

| Option | Description |
| --- | --- |
| `--cpu <id>` | Pin the worker to logical CPU `<id>`. |
| `--qos <perf\|bg>` | Request `perf` or `bg` QoS (macOS). |
| `--max-mem <MiB>` | Cap the arena size (default: 25% of RAM; `dram bw` caps at 512 MiB and `dram lat` at 256 MiB). |
| `--batch-ms <ms>` | Measurement batch duration (default: 20). |
| `--cool-ms <ms>` | Cool-down between batches (default: 0). |
| `--no-thp` / `--thp` | Avoid or allow transparent huge pages. The standalone default is `--no-thp`; `auto` enables THP when the kernel reports `always` or `madvise` and neither flag was given explicitly. |
| `--dram-scale <n>` | Working-set multiplier over the advisory LLC hint for `dram` and `auto` (default: `4`). |
| `--threads <n>` | Worker threads for `dram bw` and `numa bw` (default: auto, one per available CPU; capped at 64 and by the minimum slice size). |
| `--io-dir <path>` | Directory used for the `io read` and `io fsync` probe files (default: `TMPDIR`, then `/tmp`). |
| `--out-dir <dir>` | `auto` only: write `auto.txt`, `auto.csv`, and `auto.json` from one run into `<dir>`. |
| `--emit <list>` | `auto` only with `--out-dir`: comma-separated `text`, `csv`, `json`, or `all` (default: all). |
| `--repeat <n>` | `auto` only: repeat the full profile `n` times (`1..64`) and aggregate median + min/p10/p50/p90/max uncertainty. |
| `--raw-samples <path>` | `auto` only: write per-repeat metric values as CSV to `<path>`. |
| `--no-timing` | Skip the hardware ratio thresholds in `selftest` (for emulators and very noisy hosts). Only valid for `selftest`. |
| `--write` | Modify words during the memory size walk (dirty write-back). |
| `--long` | Extend the `sys throttle` duration to 10 seconds. |
| `--mode <mode>` | Handoff/switch mode: `cas`/`flag` for `topo pingpong`, `thread`/`proc` for `os ctx`. |
| `--csv` | Emit CSV to `stdout`; diagnostics go to `stderr`. |
| `--json` | Emit JSON to `stdout`; diagnostics go to `stderr` (mutually exclusive with `--csv`). |
| `--quiet` | Suppress informational output. |
| `--no-color` | Disable color output. |
| `-h`, `--help` | Display help and exit. |
| `-V`, `--version` | Output version information and exit. |

`-V` prints the build version and machine architecture:

```bash
./build/bin/latbench -V
# latbench v0.4.0 (x86_64)
```

`make test` runs the unit tests and then executes `./build/bin/latbench selftest`
on the `-O2` binary, verifying that optimizations did not eliminate benchmark
loops or break Sattolo single-cycle integrity. `make leaks` reruns the bounded
tests under AddressSanitizer and UndefinedBehaviorSanitizer.

The `Tests and Linters` GitHub Actions workflow runs `make test`, the QEMU
cross-architecture self-tests, `make leaks`, and `make lint`.

### Verification harnesses

Additional end-to-end harnesses live under `tools/` and write their reports to
the git-ignored `results/` directory:

| Harness | Purpose |
| --- | --- |
| `tools/verify/linux.sh` | `smoke`/`full` Linux verification: build/test matrix, CLI contract, every probe, CPU clusters, NUMA checks, IPC stress, I/O comparison, perf probes/stability, and resource budgets. |
| `tools/verify/macos.sh` | `smoke`/`full` macOS (Apple Silicon) verification with BSD `script` PTY checks, ASan+UBSan, macOS IPC/I/O assertions, stress, perf probes/stability, and resource budgets. |
| `tools/perf/budget.sh` | Deterministic resource ceilings: binary size, stack usage, `auto` RSS/runtime, and DRAM workers. |
| `tools/perf/profile.sh` | Developer-only `perf`/`stat`/Massif profiles for the `-O2 -g` profiling binary. |
| `tools/verify/fake-numa.sh` | Synthetic 2- and 4-node NUMA topologies under QEMU, including seccomp and single-node pinning edges. |
| `tools/verify/riscv64.sh` | Standalone smoke, live-calibration, and full-verification profiles for RISC-V hosts. |
| `tools/luckfox/build.sh` | Static ARMv7/uClibc cross-build bundle for the Luckfox Pico Plus. |
| `tools/luckfox/run-remote.sh` | Upload the bundle and run the complete suite on the board over SSH. |

See [`tools/README.md`](tools/README.md) for requirements and usage.

The host harnesses write a quality policy block to `summary.log`. It counts
`noisy`, `suspect`, and `not_detected` flags, but only gates the metrics that
are expected to be stable on the current architecture: coherence line, L1d,
and L2 on amd64; RAM/DRAM on amd64 and arm64; and syscall/context-switch
latency on arm64. L1i, L3, and ROB are advisory on virtual machines, so an
honest `not_detected` there does not fail CI. A stable metric that is `noisy`
only because the DVFS canary detected `dvfs_drift` is also demoted to advisory
on a virtualized host; other noisy reasons and non-virtualized DVFS drift still
fail. On virtualized arm64, `dram_row` is advisory because the host memory
controller can invert the row-locality delta; `ram` and `dram_bw` still gate.
Virtualized macOS runners go one step further: because the host memory
subsystem and frequency scaling are shared, cache/RAM/DRAM values are advisory
there and only `syscall`/`ctx` gate. This is important because hypervisors can
hide L1i behind a µop cache, report a shared/aggregate L3, turn the ROB cliff
into a gradual noisy slope, or let host frequency scaling distort a stable
metric. See
[`docs/measurement.md`](docs/measurement.md#ci-policy-stable-vs-advisory) for
the full status table and thresholds.

The full profiles and CI `smoke` runs default to `AUTO_REPEATS=5` to reduce
macOS and RISC-V DVFS drift; local `smoke` runs use `1`. Set `AUTO_REPEATS` to
override this, or set `AUTO_COOL_MS` to a positive value to add `--cool-ms`
between runs.

CI is split into two workflows that delegate to the reusable `b1sted/ci`
workflows:

- `Tests and Linters` (`.github/workflows/tests.yml`) runs on push, pull
  request, and manual dispatch. It covers native Linux amd64, Linux arm64,
  Linux riscv64, and macOS arm64 runners (macOS Intel is disabled), plus QEMU
  cross-tests. Each platform runs the fast `smoke` profile.
- `Full Diagnostics` (`.github/workflows/full-diagnostics.yml`) is a manual
  `workflow_dispatch` workflow with per-platform boolean inputs and a
  `timeout_minutes` input (default 45). Each platform runs the `full` profile,
  and `c-verify.yml` publishes `env.txt`, `auto.txt`, `perf-probes.csv`,
  `perf-stability.csv`, and `summary.log` to the job summary and uploads the
  report directory as an artifact.

Both workflows call the same scripts that can be run locally:

```bash
tools/verify/linux.sh smoke
tools/verify/linux.sh full
tools/verify/macos.sh smoke
tools/verify/macos.sh full
```

The `tools/verify/riscv64.sh` script remains available for local RISC-V
verification.

## License

Distributed under the **GNU General Public License v3.0** (GPL-3.0).

You are free to use, study, modify, and redistribute this software under the
terms of the GPL. Any distributed derivative must remain under the same
license and include the source code.

Full text of the license: [LICENSE](./LICENSE).
