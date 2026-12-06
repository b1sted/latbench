#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0
#
# Verify latbench on a RISC-V 64 Linux host.
#
# Profiles:
#   smoke  Fast check: style, strict build, release build, unit tests, and a
#          small CLI/auto smoke matrix.
#   live   Build and strict tests, environment report, optional ASan/UBSan,
#          optional auto calibration, and optional standalone probes.
#   full   Full build matrix, ASan/UBSan, CLI contract, auto profiles, all
#          probes, CSV/JSON validation, taskset, and boundary flags.
#
# Reports are written to results/riscv64-<profile>/.
#
# Usage:
#   tools/verify/riscv64.sh <profile> [options]
#
# Options:
#   --clang, --no-clang              Run (or skip) the Clang build matrix.
#   --leaks, --no-leaks              Run (or skip) the ASan/UBSan suite.
#   --all-probes, --no-all-probes    Run (or skip) the full probe matrix.
#   --auto, --no-auto                Run (or skip) the auto calibration.
#   --extra, --no-extra              Run (or skip) the standalone probe set.
#   --rdir <dir>                     Override the report directory.
#   -h, --help                       Show this help message.
#
# Environment defaults (used when the matching option is not given):
#   RUN_CLANG, RUN_LEAKS, RUN_ALL_PROBES, RUN_AUTO, RUN_EXTRA, RDIR
#   AUTO_REPEATS (full=5, live=3; smoke=5 in CI, else 1), AUTO_COOL_MS (0)

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"
cd "$REPO_ROOT"

BIN="./build/bin/latbench"
ESC="$(printf '\033')"
FAILS=0

PROFILE=""
RDIR_OPT=""
CLANG=""
LEAKS=""
ALL_PROBES=""
AUTO=""
EXTRA=""

usage() {
    cat <<'EOF'
Usage: tools/verify/riscv64.sh <smoke|live|full> [options]

Run the RISC-V 64 verification profile used by the GitHub workflows.

Profiles:
  smoke  Style, strict build, release build, unit tests, and a quick
         CLI/auto smoke matrix.
  live   Build and strict tests, environment report, optional ASan/UBSan,
         optional auto calibration, and optional standalone probes.
  full   Full build matrix, ASan/UBSan, CLI contract, auto profiles, all
         probes, CSV/JSON validation, taskset, and boundary flags.

Options:
  --clang, --no-clang              Run or skip the Clang build matrix.
  --leaks, --no-leaks              Run or skip the ASan/UBSan suite.
  --all-probes, --no-all-probes    Run or skip the full probe matrix.
  --auto, --no-auto                Run or skip the auto calibration.
  --extra, --no-extra              Run or skip the standalone probe set.
  --rdir <dir>                     Override the report directory.
  -h, --help                       Show this help message.

Environment:
  RUN_CLANG, RUN_LEAKS, RUN_ALL_PROBES, RUN_AUTO, RUN_EXTRA, RDIR
  AUTO_REPEATS (full=5, live=3; smoke=5 in CI, else 1), AUTO_COOL_MS (0)
EOF
}

die() {
    echo "error: $*" >&2
    exit 1
}

bool_or_default() {
    case "${1:-}" in
    "") printf '%s\n' "$2" ;;
    true | TRUE | 1 | yes | on) printf '1\n' ;;
    *) printf '0\n' ;;
    esac
}

step() { printf '\n==> %s\n' "$*"; }

log() { printf '%s\n' "$*" | tee -a "$RDIR/summary.log"; }

rec_fail() {
    log "FAIL: $*"
    FAILS=$((FAILS + 1))
}

PROFILE="${1:-}"
case "$PROFILE" in
-h | --help)
    usage
    exit 0
    ;;
smoke | live | full) shift ;;
*)
    usage >&2
    exit 2
    ;;
esac

while [ "$#" -gt 0 ]; do
    case "$1" in
    --clang) CLANG=1 ;;
    --no-clang) CLANG=0 ;;
    --leaks) LEAKS=1 ;;
    --no-leaks) LEAKS=0 ;;
    --all-probes) ALL_PROBES=1 ;;
    --no-all-probes) ALL_PROBES=0 ;;
    --auto) AUTO=1 ;;
    --no-auto) AUTO=0 ;;
    --extra) EXTRA=1 ;;
    --no-extra) EXTRA=0 ;;
    --rdir)
        [ "$#" -ge 2 ] || die "--rdir requires a value"
        RDIR_OPT="$2"
        shift
        ;;
    -h | --help)
        usage
        exit 0
        ;;
    *) die "unknown argument: $1" ;;
    esac
    shift
done

case "$PROFILE" in
smoke)
    default_clang=0
    default_leaks=0
    default_all_probes=0
    default_auto=0
    default_extra=0
    default_rdir="results/riscv64-smoke"
    ;;
live)
    default_clang=0
    default_leaks=0
    default_all_probes=0
    default_auto=1
    default_extra=0
    default_rdir="results/riscv64-live"
    ;;
full)
    default_clang=1
    default_leaks=1
    default_all_probes=1
    default_auto=0
    default_extra=0
    default_rdir="results/riscv64-full"
    ;;
esac

CLANG="${CLANG:-$(bool_or_default "${RUN_CLANG:-}" "$default_clang")}"
LEAKS="${LEAKS:-$(bool_or_default "${RUN_LEAKS:-}" "$default_leaks")}"
ALL_PROBES="${ALL_PROBES:-$(bool_or_default "${RUN_ALL_PROBES:-}" "$default_all_probes")}"
AUTO="${AUTO:-$(bool_or_default "${RUN_AUTO:-}" "$default_auto")}"
EXTRA="${EXTRA:-$(bool_or_default "${RUN_EXTRA:-}" "$default_extra")}"
RDIR="${RDIR_OPT:-${RDIR:-$default_rdir}}"

ci_auto_repeats=1
case "${CI:-}" in
true | TRUE | 1 | yes | on) ci_auto_repeats=5 ;;
esac
case "$PROFILE" in
full) default_auto_repeats=5 ;;
live) default_auto_repeats=3 ;;
smoke) default_auto_repeats=$ci_auto_repeats ;;
*) default_auto_repeats=1 ;;
esac
AUTO_REPEATS="${AUTO_REPEATS:-$default_auto_repeats}"
AUTO_COOL_MS="${AUTO_COOL_MS:-0}"
case "$AUTO_REPEATS" in
'' | *[!0-9]*) die "AUTO_REPEATS must be an integer in 1..64" ;;
esac
[ "$AUTO_REPEATS" -ge 1 ] && [ "$AUTO_REPEATS" -le 64 ] ||
    die "AUTO_REPEATS must be in 1..64 (got $AUTO_REPEATS)"
case "$AUTO_COOL_MS" in
'' | *[!0-9]*) die "AUTO_COOL_MS must be a non-negative integer" ;;
esac
AUTO_REPEAT_ARGS=(--repeat "$AUTO_REPEATS")
if [ "$AUTO_COOL_MS" -gt 0 ]; then
    AUTO_REPEAT_ARGS+=(--cool-ms "$AUTO_COOL_MS")
fi

mkdir -p "$RDIR"
: >"$RDIR/summary.log"

require_tools() {
    local tool
    for tool in "$@"; do
        command -v "$tool" >/dev/null 2>&1 || die "required tool not found: $tool"
    done
}

collect_env() {
    step "Collecting host environment"
    {
        echo "=== uname ==="
        uname -a
        echo "=== compiler ==="
        cc --version 2>/dev/null || echo "cc: not installed"
        clang --version 2>/dev/null || echo "clang: not installed"
        python3 --version 2>/dev/null || echo "python3: not installed"
        echo "=== lscpu ==="
        lscpu || true
        echo "=== /proc/cpuinfo ==="
        cat /proc/cpuinfo || true
        echo "=== sysfs caches (cpu0) ==="
        for idx in /sys/devices/system/cpu/cpu0/cache/index*; do
            [ -d "$idx" ] || continue
            echo "-- $(basename "$idx") --"
            for f in level type size coherency_line_size ways_of_associativity number_of_sets; do
                [ -r "$idx/$f" ] && echo "$f: $(cat "$idx/$f")"
            done
        done
        echo "=== THP ==="
        cat /sys/kernel/mm/transparent_hugepage/enabled 2>/dev/null || echo "thp: unavailable"
        echo "=== NUMA online ==="
        cat /sys/devices/system/node/online 2>/dev/null || echo "numa: unavailable"
        echo "=== /proc/swaps ==="
        cat /proc/swaps 2>/dev/null || echo "swaps: unavailable"
        echo "=== memory ==="
        free -h || true
    } | tee "$RDIR/env.txt"
}

run_build_matrix() {
    step "Running style, lint, -O3, static, Clang, and GCC checks"
    make style-check 2>&1 | tee "$RDIR/build.txt"
    log "PASS: style-check"

    if command -v clang-format >/dev/null 2>&1; then
        make format-check 2>&1 | tee -a "$RDIR/build.txt"
        log "PASS: format-check"
    else
        log "SKIP: format-check (clang-format not installed)"
    fi
    if command -v clang-format >/dev/null 2>&1 &&
        { command -v clang-tidy >/dev/null 2>&1 || command -v cppcheck >/dev/null 2>&1; }; then
        make lint 2>&1 | tee "$RDIR/lint.txt"
        log "PASS: lint"
    else
        log "SKIP: lint (clang-format plus clang-tidy or cppcheck required)"
    fi

    make clean
    make CFLAGS="-O3"
    ./build/bin/latbench selftest 2>&1 | tee "$RDIR/selftest-o3.txt"

    make clean
    make STATIC=1
    if command -v file >/dev/null 2>&1; then
        file ./build/bin/latbench | tee "$RDIR/static.txt"
    else
        : >"$RDIR/static.txt"
    fi
    ./build/bin/latbench -V >>"$RDIR/static.txt"
    ./build/bin/latbench selftest >>"$RDIR/static.txt"

    if [ "$CLANG" -eq 1 ]; then
        if command -v clang >/dev/null 2>&1; then
            make clean
            CC=clang make dev
            CC=clang make test 2>&1 | tee "$RDIR/test-clang.txt"
            log "PASS: Clang build and tests"
        else
            log "SKIP: Clang matrix (clang not installed)"
        fi
    fi

    make clean
    make dev
    make
    make test 2>&1 | tee "$RDIR/test-gcc.txt"
}

run_leaks() {
    step "Running ASan and UBSan"
    make leaks 2>&1 | tee "$RDIR/leaks.txt"

    local asan_opts="detect_leaks=1"
    local probe_err=""
    probe_err="$(ASAN_OPTIONS=detect_leaks=1 ./build/bin/latbench-asan -V 2>&1 >/dev/null || true)"
    case "$probe_err" in
    *"detect_leaks is not supported"*)
        echo "LeakSanitizer unsupported on this host; using detect_leaks=0"
        asan_opts="detect_leaks=0"
        ;;
    esac

    export ASAN_OPTIONS="$asan_opts"
    export UBSAN_OPTIONS="print_stacktrace=1:halt_on_error=1"

    ./build/bin/latbench-asan selftest --no-timing
    ./build/bin/latbench-asan sys info --no-color
    ./build/bin/latbench-asan auto --batch-ms 1 --max-mem 4 --json >/dev/null
    ./build/bin/latbench-asan auto --batch-ms 1 --max-mem 1 --csv >/dev/null
}

run_cli_contract() {
    step "Checking the CLI contract and PTY color states"
    local log_file="$RDIR/cli-checks.txt"
    local cli_err="$RDIR/cli.err"
    : >"$log_file"
    local cli_fails=0

    record_fail() {
        echo "FAIL: $*" | tee -a "$log_file"
        cli_fails=$((cli_fails + 1))
    }

    check_ok0() {
        local rc=0
        "$@" >/dev/null 2>"$cli_err" || rc=$?
        if [ "$rc" -ne 0 ]; then
            record_fail "expected exit 0, got $rc: $*"
            cat "$cli_err" >>"$log_file"
        fi
    }

    check_fail2() {
        local rc=0
        local out=""
        out="$("$@" 2>"$cli_err")" || rc=$?
        if [ "$rc" -ne 2 ]; then
            record_fail "expected exit 2, got $rc: $*"
        fi
        if [ -n "$out" ]; then
            record_fail "stdout not empty on CLI error: $*"
        fi
        if [ ! -s "$cli_err" ]; then
            record_fail "stderr empty on CLI error: $*"
        fi
    }

    "$BIN" -V >>"$log_file"
    check_ok0 "$BIN"
    check_ok0 "$BIN" -h
    check_ok0 "$BIN" --help --no-color
    check_ok0 "$BIN" --no-color --help
    check_ok0 "$BIN" --version
    check_ok0 "$BIN" auto --help
    check_ok0 "$BIN" selftest --help
    for mod in sys mem tlb core branch dram topo os numa ipc io; do
        check_ok0 "$BIN" "$mod"
        check_ok0 "$BIN" "$mod" --help
    done

    local out_help_csv=""
    out_help_csv="$("$BIN" --help --csv 2>"$RDIR/help.err" || true)"
    if [ -n "$out_help_csv" ] || [ ! -s "$RDIR/help.err" ]; then
        record_fail "--help --csv did not route help to stderr"
    fi
    rm -f "$RDIR/help.err"

    check_fail2 "$BIN" --unknown-flag
    check_fail2 "$BIN" nonexistent_module
    check_fail2 "$BIN" sys nonexistent_subtest
    check_fail2 "$BIN" sys info extra_arg
    check_fail2 "$BIN" --cpu
    check_fail2 "$BIN" --qos
    check_fail2 "$BIN" --max-mem
    check_fail2 "$BIN" --batch-ms
    check_fail2 "$BIN" --cool-ms
    check_fail2 "$BIN" --threads
    check_fail2 "$BIN" --mode
    check_fail2 "$BIN" sys info --cpu -1
    check_fail2 "$BIN" sys info --cpu abc
    check_fail2 "$BIN" sys info --cpu 2147483648
    check_fail2 "$BIN" sys info --qos invalid
    check_fail2 "$BIN" sys info --qos ""
    check_fail2 "$BIN" sys info --max-mem -1
    check_fail2 "$BIN" sys info --max-mem abc
    check_fail2 "$BIN" sys info --max-mem 4294967296
    check_fail2 "$BIN" sys info --batch-ms abc
    check_fail2 "$BIN" sys info --cool-ms abc
    check_fail2 "$BIN" dram bw --threads 0
    check_fail2 "$BIN" dram bw --threads abc
    check_fail2 "$BIN" dram bw --threads 4294967296
    check_fail2 "$BIN" auto --csv --json
    check_fail2 "$BIN" auto --json --csv
    check_fail2 "$BIN" mem size --csv --json
    check_fail2 "$BIN" auto --mode cas
    check_fail2 "$BIN" selftest --mode flag
    check_fail2 "$BIN" mem size --mode flag
    check_fail2 "$BIN" topo pingpong --mode thread
    check_fail2 "$BIN" os ctx --mode cas
    check_fail2 "$BIN" os ctx --mode invalid
    check_fail2 "$BIN" mem size --threads 2
    check_fail2 "$BIN" dram lat --threads 2
    check_fail2 "$BIN" numa dist --threads 2
    check_fail2 "$BIN" os ctx --threads 2
    check_fail2 "$BIN" auto --threads 2
    check_fail2 "$BIN" selftest --threads 2
    check_fail2 "$BIN" sys info --no-timing
    check_fail2 "$BIN" auto --no-timing
    check_fail2 "$BIN" auto extra_subtest
    check_fail2 "$BIN" selftest extra_subtest
    check_fail2 "$BIN" mem size --io-dir /tmp
    check_fail2 "$BIN" io read --io-dir
    check_fail2 "$BIN" auto --io-dir /tmp
    check_fail2 "$BIN" io read --io-dir ""
    rm -f "$cli_err"

    if command -v script >/dev/null 2>&1; then
        script -q -c "$BIN sys info" /dev/null >"$RDIR/tty_default.out"
        script -q -c "$BIN sys info --no-color" /dev/null >"$RDIR/tty_nocolor.out"
        script -q -c "NO_COLOR=1 $BIN sys info" /dev/null >"$RDIR/tty_env_nocolor.out"
        script -q -c "NO_COLOR='' $BIN sys info" /dev/null >"$RDIR/tty_env_empty.out"
        if grep -q "$ESC" "$RDIR/tty_nocolor.out"; then
            record_fail "--no-color emitted ANSI escapes in PTY"
        fi
        if grep -q "$ESC" "$RDIR/tty_env_nocolor.out"; then
            record_fail "NO_COLOR=1 emitted ANSI escapes in PTY"
        fi
        echo "PTY ANSI present: default=$(grep -c "$ESC" "$RDIR/tty_default.out" || true), NO_COLOR=''=$(grep -c "$ESC" "$RDIR/tty_env_empty.out" || true)" |
            tee -a "$log_file"
        rm -f "$RDIR/tty_"*.out
    else
        echo "script not installed, skipping PTY checks" | tee -a "$log_file"
    fi

    if [ "$cli_fails" -ne 0 ]; then
        echo "error: CLI contract failed ($cli_fails checks)" >&2
        FAILS=$((FAILS + cli_fails))
        exit 1
    fi
    echo "CLI contract: ALL OK" | tee -a "$log_file"
}

summarize_auto_quality() {
    local json_file=$1
    local summary=""
    local rc=0

    [ -s "$json_file" ] || return 0
    if ! command -v python3 >/dev/null 2>&1; then
        log "quality: unavailable (python3 not installed)"
        return 0
    fi
    if summary="$(python3 "$REPO_ROOT/tools/verify/summarize_quality.py" \
        --platform riscv64 --arch "$(uname -m 2>/dev/null || echo riscv64)" \
        --profile "$PROFILE" "$json_file" 2>&1)"; then
        rc=0
    else
        rc=$?
    fi

    if [ -n "$summary" ]; then
        printf '%s\n' "$summary" | tee -a "$RDIR/summary.log"
    fi

    case "$rc" in
    0) ;;
    1) log "quality: unavailable (invalid auto JSON)" ;;
    2)
        if [ "$PROFILE" = "full" ]; then
            rec_fail "auto JSON missing quality/measurement metadata"
        fi
        ;;
    3)
        if [ "$PROFILE" = "full" ]; then
            rec_fail "stable auto quality metrics failed"
        fi
        ;;
    *) log "quality: unavailable (invalid auto JSON)" ;;
    esac
}

run_auto_profiles() {
    step "Running auto profiles"
    local qos_warns
    "$BIN" -V | tee "$RDIR/version.txt"

    "$BIN" auto "${AUTO_REPEAT_ARGS[@]}" --out-dir "$RDIR" --emit text,csv,json \
        --no-color >"$RDIR/auto-stdout.txt" 2>"$RDIR/auto.err"
    rm -f "$RDIR/auto-stdout.txt"

    if ! python3 -m json.tool "$RDIR/auto.json" >/dev/null; then
        rec_fail "auto JSON invalid"
    fi
    if grep -q "$ESC" "$RDIR/auto.csv" "$RDIR/auto.json"; then
        rec_fail "ANSI escape leaked into auto CSV/JSON stdout"
    fi
    if grep -qE 'auto: |Passport:' "$RDIR/auto.csv" "$RDIR/auto.json"; then
        rec_fail "prose leaked into auto CSV/JSON stdout"
    fi
    summarize_auto_quality "$RDIR/auto.json"

    {
        echo "=== auto --qos perf (expect exactly 1 QoS warning on Linux) ==="
        "$BIN" auto --qos perf --batch-ms 1 --max-mem 4 --json >/dev/null 2>"$RDIR/auto-qos.err"
        qos_warns="$(grep -c "QoS request" "$RDIR/auto-qos.err" || true)"
        echo "QoS warnings count: $qos_warns"
        cat "$RDIR/auto-qos.err"
        [ "$qos_warns" -eq 1 ] || exit 1

        echo "=== auto --cpu 0 --no-thp --cool-ms 1 ==="
        "$BIN" auto --cpu 0 --no-thp --batch-ms 1 --cool-ms 1 --max-mem 4 --json |
            python3 -m json.tool >/dev/null

        echo "=== auto --cpu 9999 --thp --max-mem 1 ==="
        "$BIN" auto --cpu 9999 --thp --batch-ms 1 --max-mem 1 --json |
            python3 -m json.tool >/dev/null
    } 2>&1 | tee "$RDIR/auto-edges.txt"
    rm -f "$RDIR/auto-qos.err"
}

run_probes() {
    step "Running all probes, CSV/JSON validation, taskset, and boundary flags"
    local probes=(
        "sys info"
        "sys info --qos perf"
        "sys info --qos bg"
        "sys info --cpu 0"
        "sys info --cpu 9999"
        "sys info --max-mem 0"
        "sys info --max-mem 9999999"
        "sys timer"
        "sys freq"
        "sys throttle"
        "sys throttle --long"
        "mem size"
        "mem size --write"
        "mem size --thp --cool-ms 1 --batch-ms 1 --max-mem 4"
        "mem line"
        "mem assoc"
        "mem prefetch"
        "mem l1i"
        "tlb size"
        "tlb fault"
        "core ilp"
        "core mlp"
        "core align"
        "core stlf"
        "core op"
        "core rob"
        "branch hist"
        "branch rsb"
        "branch btb"
        "dram bw"
        "dram bw --threads 1"
        "dram bw --threads 2"
        "dram bw --max-mem 8 --threads 999"
        "dram row"
        "dram lat"
        "topo atomic"
        "topo falseshare"
        "topo pingpong --mode flag"
        "topo pingpong --mode cas"
        "numa dist"
        "numa bw"
        "numa bw --threads 2"
        "os syscall"
        "os ctx"
        "os ctx --mode thread"
        "os ctx --mode proc"
        "os wakeup"
        "os shootdown"
        "os fork"
        "os sig"
        "os sleep"
        "os swap"
        "os sched"
        "ipc sync"
        "ipc msg"
        "io read"
        "io fsync"
    )
    local subtests=(
        "sys info" "sys timer" "sys freq" "sys throttle"
        "mem size" "mem size --write" "mem line" "mem assoc" "mem prefetch" "mem l1i"
        "tlb size" "tlb fault"
        "core ilp" "core mlp" "core align" "core stlf" "core op" "core rob"
        "branch hist" "branch rsb" "branch btb"
        "dram bw" "dram bw --threads 1" "dram row" "dram lat"
        "topo atomic" "topo falseshare"
        "topo pingpong" "topo pingpong --mode cas"
        "numa dist" "numa bw"
        "os syscall" "os ctx" "os ctx --mode thread" "os ctx --mode proc"
        "os wakeup" "os shootdown" "os fork" "os sig" "os sleep" "os swap" "os sched"
        "ipc sync" "ipc msg" "io read" "io fsync"
    )
    local min_mem_probes=(
        "mem size" "mem line" "mem assoc" "mem prefetch"
        "tlb size" "tlb fault"
        "core mlp" "core rob"
        "dram bw" "dram row" "dram lat"
        "numa dist" "numa bw"
    )
    local probe extra rc avail_cpus

    : >"$RDIR/probes.txt"
    : >"$RDIR/edge-matrix.txt"
    local probe_fails=0
    avail_cpus="$(nproc 2>/dev/null || echo 1)"

    for probe in "${probes[@]}"; do
        echo "=== latbench $probe ===" | tee -a "$RDIR/probes.txt"
        rc=0
        # shellcheck disable=SC2086
        "$BIN" $probe --no-color >"$RDIR/p.out" 2>"$RDIR/p.err" || rc=$?
        cat "$RDIR/p.out" >>"$RDIR/probes.txt"
        if [ -s "$RDIR/p.err" ]; then
            {
                echo "--- stderr ---"
                cat "$RDIR/p.err"
            } >>"$RDIR/probes.txt"
        fi
        if [ "$rc" -ne 0 ]; then
            echo "FAIL (exit $rc): $probe" | tee -a "$RDIR/edge-matrix.txt"
            probe_fails=$((probe_fails + 1))
        fi
    done

    for probe in "${subtests[@]}"; do
        extra="--batch-ms 1 --max-mem 4"
        if [ "$probe" = "sys throttle" ]; then
            extra=""
        fi

        rc=0
        # shellcheck disable=SC2086
        "$BIN" $probe $extra --json >"$RDIR/p.json" 2>"$RDIR/p.err" || rc=$?
        if [ "$rc" -ne 0 ]; then
            echo "FAIL JSON exit=$rc: $probe" | tee -a "$RDIR/edge-matrix.txt"
            probe_fails=$((probe_fails + 1))
        elif ! python3 -c 'import json, math, sys; json.load(open(sys.argv[1]), parse_constant=lambda c: sys.exit("non-finite: " + c), parse_float=lambda s: float(s) if math.isfinite(float(s)) else sys.exit("non-finite: " + s))' "$RDIR/p.json" 2>>"$RDIR/edge-matrix.txt"; then
            echo "FAIL JSON invalid: $probe" | tee -a "$RDIR/edge-matrix.txt"
            cat "$RDIR/p.json" >>"$RDIR/edge-matrix.txt"
            probe_fails=$((probe_fails + 1))
        elif grep -q "$ESC" "$RDIR/p.json"; then
            echo "FAIL JSON ANSI leak: $probe" | tee -a "$RDIR/edge-matrix.txt"
            probe_fails=$((probe_fails + 1))
        fi

        rc=0
        # shellcheck disable=SC2086
        "$BIN" $probe $extra --csv >"$RDIR/p.csv" 2>"$RDIR/p.err" || rc=$?
        if [ "$rc" -ne 0 ]; then
            echo "FAIL CSV exit=$rc: $probe" | tee -a "$RDIR/edge-matrix.txt"
            probe_fails=$((probe_fails + 1))
        elif [ ! -s "$RDIR/p.csv" ]; then
            if [ "$avail_cpus" -lt 2 ]; then
                case "$probe" in
                "topo falseshare" | topo\ pingpong*)
                    echo "NOTE CSV empty on <2 CPU skip: $probe" | tee -a "$RDIR/edge-matrix.txt"
                    ;;
                *)
                    echo "FAIL CSV empty: $probe" | tee -a "$RDIR/edge-matrix.txt"
                    probe_fails=$((probe_fails + 1))
                    ;;
                esac
            else
                echo "FAIL CSV empty: $probe" | tee -a "$RDIR/edge-matrix.txt"
                probe_fails=$((probe_fails + 1))
            fi
        elif grep -q "$ESC" "$RDIR/p.csv"; then
            echo "FAIL CSV ANSI leak: $probe" | tee -a "$RDIR/edge-matrix.txt"
            probe_fails=$((probe_fails + 1))
        fi
    done

    for probe in "${min_mem_probes[@]}"; do
        rc=0
        # shellcheck disable=SC2086
        "$BIN" $probe --max-mem 1 --batch-ms 1 --no-color >"$RDIR/p.out" 2>"$RDIR/p.err" || rc=$?
        echo "max-mem=1 rc=$rc: $probe" >>"$RDIR/edge-matrix.txt"
        if [ "$rc" -ne 0 ]; then
            cat "$RDIR/p.err" >>"$RDIR/edge-matrix.txt"
            probe_fails=$((probe_fails + 1))
        fi
    done

    for probe in "sys freq" "mem size" "mem l1i" "tlb size" "topo falseshare"; do
        rc=0
        # shellcheck disable=SC2086
        "$BIN" $probe --batch-ms 0 --max-mem 4 --no-color >"$RDIR/p.out" 2>"$RDIR/p.err" || rc=$?
        echo "batch-ms=0 rc=$rc: $probe" >>"$RDIR/edge-matrix.txt"
        if [ "$rc" -ne 0 ]; then
            cat "$RDIR/p.err" >>"$RDIR/edge-matrix.txt"
            probe_fails=$((probe_fails + 1))
        fi
    done

    if command -v taskset >/dev/null 2>&1; then
        {
            echo "=== taskset -c 0 (single-CPU cpuset) ==="
            taskset -c 0 "$BIN" topo pingpong --no-color
            taskset -c 0 "$BIN" topo pingpong --json
            taskset -c 0 "$BIN" topo falseshare --no-color 2>&1
            taskset -c 0 "$BIN" numa dist --no-color
            taskset -c 0 "$BIN" numa bw --no-color
            taskset -c 0 "$BIN" dram bw --threads 4 --max-mem 8 --no-color
            taskset -c 0 "$BIN" os shootdown --no-color
            taskset -c 0 "$BIN" auto --batch-ms 1 --max-mem 4 --no-color 2>&1

            if taskset -c 0,2 true 2>/dev/null; then
                echo "=== taskset -c 0,2 (sparse cpuset) ==="
                taskset -c 0,2 "$BIN" topo pingpong --no-color
                taskset -c 0,2 "$BIN" topo falseshare --no-color
                taskset -c 0,2 "$BIN" dram bw --threads 2 --max-mem 8 --no-color
            else
                echo "=== sparse cpuset (0,2) skipped: fewer than 3 CPUs in runner mask ==="
            fi
        } >"$RDIR/taskset.txt" 2>&1 || {
            echo "FAIL taskset edge checks" | tee -a "$RDIR/edge-matrix.txt"
            probe_fails=$((probe_fails + 1))
        }
    else
        echo "taskset not installed, skipping cpuset checks" | tee -a "$RDIR/edge-matrix.txt"
    fi

    rm -f "$RDIR/p.out" "$RDIR/p.err" "$RDIR/p.json" "$RDIR/p.csv"
    echo "Edge matrix failures: $probe_fails" | tee -a "$RDIR/edge-matrix.txt"
    FAILS=$((FAILS + probe_fails))
    [ "$probe_fails" -eq 0 ] || exit 1
}

run_smoke() {
    step "Building and running unit tests"
    make clean
    make style-check 2>&1 | tee "$RDIR/build.txt"
    log "PASS: style-check"
    if command -v clang-format >/dev/null 2>&1; then
        make format-check 2>&1 | tee -a "$RDIR/build.txt"
        log "PASS: format-check"
    else
        log "SKIP: format-check (clang-format not installed)"
    fi
    make dev 2>&1 | tee "$RDIR/test-dev.txt"
    make 2>&1 | tee -a "$RDIR/test-dev.txt"
    make test 2>&1 | tee -a "$RDIR/test-dev.txt"
    log "PASS: dev, release, and unit tests"

    step "Running CLI and auto smoke checks"
    "$BIN" -V
    "$BIN" --help --no-color >/dev/null

    local bad rc out
    for bad in "--csv --json" "auto --mode cas" "numa dist --threads 2"; do
        rc=0
        # shellcheck disable=SC2086
        out="$($BIN $bad 2>"$RDIR/err.txt")" || rc=$?
        [ "$rc" -eq 2 ]
        [ -z "$out" ]
        [ -s "$RDIR/err.txt" ]
    done

    "$BIN" sys info --no-color | tee "$RDIR/sys-info.txt"
    "$BIN" sys timer --no-color | tee "$RDIR/sys-timer.txt"
    "$BIN" auto "${AUTO_REPEAT_ARGS[@]}" --batch-ms 1 --max-mem 4 --out-dir "$RDIR" \
        --emit text,csv,json --no-color --quiet 2>"$RDIR/auto.err"

    grep -q '^module,subtest,metric,value,unit$' "$RDIR/auto.csv"
    grep -q '^auto,passport,freq_ghz,' "$RDIR/auto.csv"
    if grep -q "$ESC" "$RDIR/auto.csv" "$RDIR/auto.json"; then
        rec_fail "ANSI escape leaked into auto CSV/JSON stdout"
    fi
    if grep -qE 'auto: |Passport:' "$RDIR/auto.csv" "$RDIR/auto.json"; then
        rec_fail "prose leaked into auto CSV/JSON stdout"
    fi

    if command -v python3 >/dev/null 2>&1; then
        python3 -m json.tool "$RDIR/auto.json" >/dev/null
    else
        grep -q '^{.*"mode":"auto","passport":{.*}}$' "$RDIR/auto.json"
    fi
    summarize_auto_quality "$RDIR/auto.json"
    rm -f "$RDIR/err.txt"
}

run_live_extra() {
    step "Running standalone probes"
    local out="$RDIR/extra.txt"
    : >"$out"

    local probe
    for probe in \
        "mem size" \
        "mem line" \
        "core stlf" \
        "branch rsb" \
        "branch btb" \
        "dram lat" \
        "dram bw" \
        "dram bw --threads 2" \
        "dram row" \
        "topo falseshare" \
        "topo pingpong --mode flag" \
        "topo pingpong --mode cas" \
        "os swap"; do
        echo "=== latbench $probe ===" >>"$out"
        # shellcheck disable=SC2086
        "$BIN" $probe --no-color >>"$out" 2>&1
    done

    if command -v taskset >/dev/null 2>&1; then
        echo "=== sparse cpuset (0,2): topo pingpong ===" >>"$out"
        taskset -c 0,2 "$BIN" topo pingpong --no-color >>"$out" 2>&1
    fi
}

run_live() {
    step "Building and running strict tests"
    make clean
    make style-check 2>&1 | tee "$RDIR/build.txt"
    log "PASS: style-check"
    if command -v clang-format >/dev/null 2>&1; then
        make format-check 2>&1 | tee -a "$RDIR/build.txt"
        log "PASS: format-check"
    else
        log "SKIP: format-check (clang-format not installed)"
    fi
    make dev 2>&1 | tee "$RDIR/test-dev.txt"
    make test 2>&1 | tee -a "$RDIR/test-dev.txt"
    log "PASS: strict dev build and tests"
    collect_env

    if [ "$LEAKS" -eq 1 ]; then
        run_leaks
    fi

    if [ "$AUTO" -eq 1 ]; then
        step "Running auto calibration"
        {
            "$BIN" -V
            "$BIN" sys info --no-color
            "$BIN" sys timer --no-color
        } >"$RDIR/live-info.txt" 2>&1
        "$BIN" auto "${AUTO_REPEAT_ARGS[@]}" --out-dir "$RDIR" --emit text,csv,json \
            --no-color >"$RDIR/auto-stdout.txt" 2>"$RDIR/auto.err"
        rm -f "$RDIR/auto-stdout.txt"
        cp "$RDIR/auto.csv" "$RDIR/passport.csv"
        summarize_auto_quality "$RDIR/auto.json"
    fi

    if [ "$EXTRA" -eq 1 ]; then
        run_live_extra
    fi
}

run_full() {
    collect_env
    run_build_matrix
    if [ "$LEAKS" -eq 1 ]; then
        run_leaks
    fi
    run_cli_contract
    run_auto_profiles
    if [ "$ALL_PROBES" -eq 1 ]; then
        run_probes
    fi
}

case "$PROFILE" in
smoke)
    require_tools make
    run_smoke
    ;;
live)
    require_tools make
    run_live
    ;;
full)
    require_tools make python3
    run_full
    ;;
esac

log "RISC-V $PROFILE verification finished ($PROFILE): $FAILS failure(s); reports in $RDIR"
[ "$FAILS" -eq 0 ]
