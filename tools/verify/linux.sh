#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0
#
# Verify latbench on the current Linux host.
#
# Profiles:
#   smoke  Fast gate (~1-3 min): style/format, strict dev build, release build
#          and unit tests, a compact CLI contract, auto in text/CSV/JSON form,
#          and the key probes on the default and an explicit --io-dir.
#   full   Complete diagnostics and profiling: the full build/test matrix
#          (style, lint, -O3, static, Clang, GCC, ASan/UBSan), the full CLI
#          contract and PTY checks, auto formats and edge flags, CPU clusters,
#          every probe in text/CSV/JSON, taskset/NUMA, IPC race stress, a
#          tmpfs-versus-disk I/O comparison, per-probe wall time and peak RSS,
#          five-run stability, a best-effort `perf stat` profile, and resource
#          budgets.
#
# Usage:
#   tools/verify/linux.sh [smoke|full] [--rdir <dir>] [-h|--help]
#
# Environment:
#   RDIR        Report directory (default: results/linux-<host>-<arch>)
#   RUN_LEAKS   Set to 0 to skip ASan/UBSan in the full profile (default: 1)
#   RUN_BUDGET  Set to 0 to skip the resource budget checks (default: 1)
#   RUN_PERF    Set to 0 to skip perf probes, stability, and `perf stat`
#               in the full profile (default: 1)
#   AUTO_REPEATS  auto --repeat count (default: full=5; smoke=5 in CI, else 1)
#   AUTO_COOL_MS  auto --cool-ms value, applied when greater than 0 (default: 0)
#
# Reports are written to $RDIR. The script exits non-zero if any check fails.

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"
cd "$REPO_ROOT"

HOST_TAG="$(hostname -s 2>/dev/null || echo linux)-$(uname -m)"
PROFILE=""
RDIR_ARG=""
RDIR="${RDIR:-results/linux-$HOST_TAG}"
BIN="./build/bin/latbench"
ESC="$(printf '\033')"
FAILS=0
IO_DIR=""

usage() {
    cat <<'EOF'
Usage: tools/verify/linux.sh [smoke|full] [--rdir <dir>] [-h|--help]

Verify latbench on the current Linux host and write reports to results/.

Profiles:
  smoke  Fast gate: style/format, strict dev build, release build and unit
         tests, compact CLI contract, auto text/CSV/JSON, and key probes on
         the default and an explicit --io-dir. (default profile: full)
  full   Complete diagnostics: full build/test matrix, ASan/UBSan, full CLI
         contract and PTY checks, auto edge flags, CPU clusters, all probes,
         structured output, taskset/NUMA, IPC stress, I/O comparison, perf
         probes/stability, perf stat, and resource budgets.

Options:
  --rdir <dir>  Override the report directory.
  -h, --help    Show this help message.

Environment:
  RDIR        Override the report directory.
  RUN_LEAKS   Set to 0 to skip ASan/UBSan in the full profile (default: 1).
  RUN_BUDGET  Set to 0 to skip resource budget checks (default: 1).
  RUN_PERF    Set to 0 to skip perf probes/stability/perf-stat (default: 1).
  AUTO_REPEATS  auto --repeat count (default: full=5; smoke=5 in CI, else 1).
  AUTO_COOL_MS  auto --cool-ms value, applied when greater than 0 (default: 0).
EOF
}

die() {
    echo "error: $*" >&2
    exit 1
}

while [ "$#" -gt 0 ]; do
    case "$1" in
    -h | --help)
        usage
        exit 0
        ;;
    --rdir)
        [ "$#" -ge 2 ] || die "--rdir requires a value"
        RDIR_ARG="$2"
        shift 2
        ;;
    smoke | full)
        [ -z "$PROFILE" ] || die "multiple profiles given: $PROFILE and $1"
        PROFILE="$1"
        shift
        ;;
    *)
        echo "error: unknown argument: $1" >&2
        usage >&2
        exit 2
        ;;
    esac
done

PROFILE="${PROFILE:-full}"
if [ -n "$RDIR_ARG" ]; then
    RDIR="$RDIR_ARG"
fi

ci_auto_repeats=1
case "${CI:-}" in
true | TRUE | 1 | yes | on) ci_auto_repeats=5 ;;
esac
case "$PROFILE" in
full) default_auto_repeats=5 ;;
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

log() { printf '%s\n' "$*" | tee -a "$RDIR/summary.log"; }
rec_fail() {
    log "FAIL: $*"
    FAILS=$((FAILS + 1))
}
step() { printf '\n==> %s\n' "$*"; }

cleanup() {
    if [ -n "$IO_DIR" ]; then
        rm -rf "$IO_DIR"
    fi
    rm -f "$RDIR/p.out" "$RDIR/p.err" "$RDIR/p.json" "$RDIR/p.csv" \
        "$RDIR/perf-probe.out" "$RDIR/perf-probe.err" \
        "$RDIR/stability.out" "$RDIR/stability.err"
}
trap cleanup EXIT

for tool in make python3; do
    command -v "$tool" >/dev/null 2>&1 || die "required tool not found: $tool"
done

ensure_io_dir() {
    mkdir -p "$REPO_ROOT/build"
    IO_DIR="$REPO_ROOT/build/verify-io"
    mkdir -p "$IO_DIR"
}

fs_type_for_dir() {
    local dir=$1

    stat -f -c '%T' "$dir" 2>/dev/null || printf 'unknown\n'
}

collect_residue() {
    local dir=""
    local path=""

    for dir in "$REPO_ROOT" "${TMPDIR:-/tmp}" /tmp "$IO_DIR"; do
        [ -n "$dir" ] || continue
        [ -d "$dir" ] || continue
        for path in "$dir"/.latbench-io-* "$dir"/test_*_capture.*; do
            if [ -e "$path" ]; then
                printf '%s\n' "$path"
            fi
        done
    done | LC_ALL=C sort -u
}

collect_residue >"$RDIR/residue-before.txt"

# 1. Record the machine environment: CPU topology, caches, hybrid clusters,
#    THP/NUMA state, swap, and compiler versions.
run_env_report() {
    step "Collecting host environment"
    {
        echo "=== textfetch ==="
        if command -v textfetch >/dev/null 2>&1; then
            textfetch --no-color 2>/dev/null || textfetch || true
        else
            echo "textfetch: not installed"
        fi
        echo "=== uname ==="
        uname -a
        echo "=== lscpu ==="
        lscpu || true
        echo "=== sysfs caches (cpu0) ==="
        for idx in /sys/devices/system/cpu/cpu0/cache/index*; do
            [ -d "$idx" ] || continue
            echo "-- $(basename "$idx") --"
            for f in level type size coherency_line_size ways_of_associativity number_of_sets shared_cpu_list; do
                [ -r "$idx/$f" ] && echo "$f: $(cat "$idx/$f")"
            done
        done
        echo "=== hybrid / cpufreq ==="
        [ -r /sys/devices/cpu_core/cpus ] && echo "intel cpu_core: $(cat /sys/devices/cpu_core/cpus)"
        [ -r /sys/devices/cpu_atom/cpus ] && echo "intel cpu_atom: $(cat /sys/devices/cpu_atom/cpus)"
        for p in /sys/devices/system/cpu/cpufreq/policy*; do
            [ -d "$p" ] || continue
            echo "$(basename "$p"): cpus=$(cat "$p/related_cpus" 2>/dev/null || true) min=$(cat "$p/cpuinfo_min_freq" 2>/dev/null || true) max=$(cat "$p/cpuinfo_max_freq" 2>/dev/null || true) gov=$(cat "$p/scaling_governor" 2>/dev/null || true)"
        done
        echo "=== THP / NUMA / Swap ==="
        cat /sys/kernel/mm/transparent_hugepage/enabled 2>/dev/null || echo "thp: unavailable"
        cat /sys/devices/system/node/online 2>/dev/null || echo "numa: unavailable"
        command -v numactl >/dev/null 2>&1 && numactl -H || true
        cat /proc/swaps 2>/dev/null || echo "swaps: unavailable"
        free -h || true
        echo "=== filesystems ==="
        df -h 2>/dev/null || true
        echo "-- working tree --"
        echo "repo_root=$REPO_ROOT"
        echo "fs_type=$(fs_type_for_dir "$REPO_ROOT")"
        echo "=== compilers ==="
        gcc --version 2>/dev/null | head -n 1 || true
        clang --version 2>/dev/null | head -n 1 || true
        python3 --version 2>/dev/null || true
    } | tee "$RDIR/env.txt"
}

validate_json_file() {
    local file=$1
    local label=$2

    if [ ! -s "$file" ]; then
        rec_fail "JSON empty: $label"
        return
    fi
    if grep -q "$ESC" "$file"; then
        rec_fail "JSON ANSI leak: $label"
    fi
    if ! python3 - "$file" <<'PY'
import json
import math
import sys


def reject_constant(value):
    raise ValueError("non-finite JSON constant: " + value)


path = sys.argv[1]
try:
    with open(path, encoding="utf-8") as handle:
        data = json.load(handle, parse_constant=reject_constant)
except Exception as exc:  # noqa: BLE001 - report any parse failure
    print("invalid JSON: %s" % (exc,), file=sys.stderr)
    sys.exit(1)


def walk(value):
    if isinstance(value, float) and not math.isfinite(value):
        raise ValueError("NaN/Inf in JSON")
    if isinstance(value, dict):
        for item in value.values():
            walk(item)
    elif isinstance(value, list):
        for item in value:
            walk(item)


try:
    walk(data)
except Exception as exc:  # noqa: BLE001 - report any numeric failure
    print(str(exc), file=sys.stderr)
    sys.exit(1)
PY
    then
        rec_fail "JSON invalid: $label"
    fi
}

validate_csv_file() {
    local file=$1
    local label=$2

    if [ ! -s "$file" ]; then
        rec_fail "CSV empty: $label"
        return
    fi
    if grep -q "$ESC" "$file"; then
        rec_fail "CSV ANSI leak: $label"
    fi
}

# 2a. Smoke build: style/format plus the strict dev and release builds.
run_smoke_build() {
    step "Style checks and formatting"
    make style-check 2>&1 | tee "$RDIR/build.txt"
    log "PASS: style-check"
    if command -v clang-format >/dev/null 2>&1; then
        make format-check 2>&1 | tee -a "$RDIR/build.txt"
        log "PASS: format-check"
    else
        log "SKIP: format-check (clang-format not installed)"
    fi

    step "Strict dev build and tests"
    make clean
    CC="${CC:-cc}" make dev 2>&1 | tee "$RDIR/test-dev.txt"
    make 2>&1 | tee -a "$RDIR/test-dev.txt"
    make test 2>&1 | tee -a "$RDIR/test-dev.txt"
}

# 2b. Full build and sanitizer matrix. Build failures stop the harness
#     immediately because later checks would be meaningless.
run_build_matrix() {
    step "Style checks and linters"
    make style-check | tee "$RDIR/build.txt"
    log "PASS: style-check"

    if command -v clang-format >/dev/null 2>&1; then
        make format-check | tee -a "$RDIR/build.txt"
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

    step "Optimized -O3 sanity build"
    make clean
    make CFLAGS="-O3"
    ./build/bin/latbench selftest 2>&1 | tee "$RDIR/selftest-o3.txt"

    step "Static build"
    make clean
    make STATIC=1
    if command -v file >/dev/null 2>&1; then
        file ./build/bin/latbench | tee "$RDIR/static.txt"
    else
        : >"$RDIR/static.txt"
    fi
    ./build/bin/latbench -V >>"$RDIR/static.txt"
    ./build/bin/latbench selftest >>"$RDIR/static.txt"

    if command -v clang >/dev/null 2>&1; then
        step "Clang strict build and tests"
        make clean && CC=clang make dev && CC=clang make test 2>&1 | tee "$RDIR/test-clang.txt"
    fi

    step "GCC strict build, release -O2 build, and tests"
    make clean && make dev && make && make test 2>&1 | tee "$RDIR/test-gcc.txt"

    if [ "${RUN_LEAKS:-1}" = "0" ]; then
        log "NOTE: RUN_LEAKS=0, skipping ASan/UBSan"
        return
    fi

    step "AddressSanitizer and UndefinedBehaviorSanitizer"
    make leaks 2>&1 | tee "$RDIR/leaks.txt"

    local asan_opts="detect_leaks=1"
    if ASAN_OPTIONS=detect_leaks=1 ./build/bin/latbench-asan -V 2>&1 >/dev/null |
        grep -q "detect_leaks is not supported"; then
        asan_opts="detect_leaks=0"
    fi

    ensure_io_dir

    if ! ASAN_OPTIONS="$asan_opts" UBSAN_OPTIONS="print_stacktrace=1:halt_on_error=1" \
        ./build/bin/latbench-asan selftest --no-timing; then
        rec_fail "ASan/UBSan selftest"
    fi
    if ! ASAN_OPTIONS="$asan_opts" UBSAN_OPTIONS="print_stacktrace=1:halt_on_error=1" \
        ./build/bin/latbench-asan auto --batch-ms 1 --max-mem 4 --json >/dev/null; then
        rec_fail "ASan/UBSan auto JSON"
    fi
    if ! ASAN_OPTIONS="$asan_opts" UBSAN_OPTIONS="print_stacktrace=1:halt_on_error=1" \
        ./build/bin/latbench-asan auto --batch-ms 1 --max-mem 1 --csv >/dev/null; then
        rec_fail "ASan/UBSan auto CSV"
    fi
    if ! ASAN_OPTIONS="$asan_opts" UBSAN_OPTIONS="print_stacktrace=1:halt_on_error=1" \
        ./build/bin/latbench-asan ipc sync --batch-ms 1 >/dev/null; then
        rec_fail "ASan/UBSan ipc sync"
    fi
    if ! ASAN_OPTIONS="$asan_opts" UBSAN_OPTIONS="print_stacktrace=1:halt_on_error=1" \
        ./build/bin/latbench-asan ipc msg --batch-ms 1 >/dev/null; then
        rec_fail "ASan/UBSan ipc msg"
    fi
    if ! ASAN_OPTIONS="$asan_opts" UBSAN_OPTIONS="print_stacktrace=1:halt_on_error=1" \
        ./build/bin/latbench-asan io read --batch-ms 1 --io-dir "$IO_DIR" >/dev/null; then
        rec_fail "ASan/UBSan io read"
    fi
    if ! ASAN_OPTIONS="$asan_opts" UBSAN_OPTIONS="print_stacktrace=1:halt_on_error=1" \
        ./build/bin/latbench-asan io fsync --batch-ms 1 --io-dir "$IO_DIR" >/dev/null; then
        rec_fail "ASan/UBSan io fsync"
    fi
}

# 3a. Compact CLI contract used by the smoke profile.
run_smoke_cli_contract() {
    step "CLI contract (smoke)"
    local cli_log="$RDIR/cli-checks.txt"
    local out_h=""
    : >"$cli_log"

    check_ok0() {
        local rc=0
        "$@" >/dev/null 2>"$RDIR/cli.err" || rc=$?
        [ "$rc" -eq 0 ] || rec_fail "exit $rc (expected 0): $*"
    }

    check_fail2() {
        local rc=0 out=""
        out="$("$@" 2>"$RDIR/cli.err")" || rc=$?
        [ "$rc" -eq 2 ] || rec_fail "exit $rc (expected 2): $*"
        [ -z "$out" ] || rec_fail "stdout not empty on exit 2: $*"
        [ -s "$RDIR/cli.err" ] || rec_fail "stderr empty on exit 2: $*"
    }

    "$BIN" -V >>"$cli_log"
    check_ok0 "$BIN"
    check_ok0 "$BIN" -h
    check_ok0 "$BIN" --version
    check_ok0 "$BIN" auto --help
    check_ok0 "$BIN" selftest --help
    for mod in sys mem tlb core branch dram topo os numa ipc io; do
        check_ok0 "$BIN" "$mod"
        check_ok0 "$BIN" "$mod" --help
    done

    out_h="$("$BIN" --help --csv 2>"$RDIR/cli.err" || true)"
    [ -z "$out_h" ] && [ -s "$RDIR/cli.err" ] || rec_fail "--help --csv routing"

    for bad in \
        "--unknown-flag" "nonexistent_module" "sys nonexistent_subtest" \
        "--cpu" "--qos" "--max-mem" "--batch-ms" \
        "auto --csv --json" "mem size --csv --json" \
        "auto --mode cas" "auto extra" \
        "io read --io-dir"; do
        # shellcheck disable=SC2086
        check_fail2 "$BIN" $bad
    done
    check_fail2 "$BIN" io read --io-dir ""

    ensure_io_dir
    check_ok0 "$BIN" io read --batch-ms 1 --io-dir "$IO_DIR"
    check_ok0 "$BIN" io fsync --batch-ms 1 --io-dir "$IO_DIR"

    rm -f "$RDIR/cli.err"
}

# 3b. Validate the full CLI contract: successful paths exit 0, invalid usage
#     exits 2 with an empty stdout and a non-empty stderr.
run_cli_contract() {
    step "CLI contract"
    local cli_log="$RDIR/cli-checks.txt"
    : >"$cli_log"

    check_ok0() {
        local rc=0
        "$@" >/dev/null 2>"$RDIR/cli.err" || rc=$?
        [ "$rc" -eq 0 ] || rec_fail "exit $rc (expected 0): $*"
    }

    check_fail2() {
        local rc=0 out=""
        out="$("$@" 2>"$RDIR/cli.err")" || rc=$?
        [ "$rc" -eq 2 ] || rec_fail "exit $rc (expected 2): $*"
        [ -z "$out" ] || rec_fail "stdout not empty on exit 2: $*"
        [ -s "$RDIR/cli.err" ] || rec_fail "stderr empty on exit 2: $*"
    }

    "$BIN" -V >>"$cli_log"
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

    # Output-format flags are mutually exclusive and must not be accepted with
    # --help: stdout stays empty and diagnostics go to stderr.
    local out_h=""
    out_h="$("$BIN" --help --csv 2>"$RDIR/cli.err" || true)"
    [ -z "$out_h" ] && [ -s "$RDIR/cli.err" ] || rec_fail "--help --csv routing"

    for bad in \
        "--unknown-flag" "nonexistent_module" "sys nonexistent_subtest" "sys info extra_arg" \
        "--cpu" "--qos" "--max-mem" "--batch-ms" "--cool-ms" "--threads" "--mode" \
        "sys info --cpu -1" "sys info --cpu abc" "sys info --cpu 2147483648" \
        "sys info --qos invalid" "sys info --max-mem -1" "sys info --max-mem abc" \
        "sys info --max-mem 4294967296" "sys info --batch-ms abc" "sys info --cool-ms abc" \
        "dram bw --threads 0" "dram bw --threads abc" "dram bw --threads 4294967296" \
        "auto --csv --json" "auto --json --csv" "mem size --csv --json" \
        "auto --mode cas" "selftest --mode flag" "mem size --mode flag" \
        "topo pingpong --mode thread" "os ctx --mode cas" "os ctx --mode invalid" \
        "mem size --threads 2" "dram lat --threads 2" "numa dist --threads 2" \
        "os ctx --threads 2" "auto --threads 2" "selftest --threads 2" \
        "sys info --no-timing" "auto --no-timing" "auto extra" "selftest extra" \
        "mem size --io-dir /tmp" "io read --io-dir" "auto --io-dir /tmp"; do
        # shellcheck disable=SC2086
        check_fail2 "$BIN" $bad
    done
    check_fail2 "$BIN" sys info --qos ""
    check_fail2 "$BIN" io read --io-dir ""

    ensure_io_dir
    check_ok0 "$BIN" io read --batch-ms 1 --io-dir "$IO_DIR"
    check_ok0 "$BIN" io fsync --batch-ms 1 --io-dir "$IO_DIR"

    # PTY checks: --no-color and NO_COLOR must suppress ANSI escapes even when
    # stdout is a terminal.
    if command -v script >/dev/null 2>&1; then
        script -q -c "$BIN sys info --no-color" /dev/null >"$RDIR/tty_nc.out"
        script -q -c "NO_COLOR=1 $BIN sys info" /dev/null >"$RDIR/tty_env.out"
        if grep -q "$ESC" "$RDIR/tty_nc.out"; then
            rec_fail "--no-color leaked ANSI in PTY"
        fi
        if grep -q "$ESC" "$RDIR/tty_env.out"; then
            rec_fail "NO_COLOR=1 leaked ANSI in PTY"
        fi
        rm -f "$RDIR/tty_nc.out" "$RDIR/tty_env.out"
    fi
    rm -f "$RDIR/cli.err"
}

summarize_auto_quality() {
    local json_file=$1
    local summary=""
    local rc=0

    [ -s "$json_file" ] || return 0
    if summary="$(python3 "$REPO_ROOT/tools/verify/summarize_quality.py" \
        --platform linux --arch "$(uname -m 2>/dev/null || echo unknown)" \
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

# 4a. Smoke auto formats: text, CSV, and JSON with structural validation.
run_smoke_auto_formats() {
    step "Auto calibration output (smoke)"
    "$BIN" auto "${AUTO_REPEAT_ARGS[@]}" --batch-ms 1 --max-mem 4 --out-dir "$RDIR" \
        --emit text,csv,json --no-color --quiet 2>"$RDIR/auto.err"
    validate_json_file "$RDIR/auto.json" "auto JSON"
    validate_csv_file "$RDIR/auto.csv" "auto CSV"
    if grep -qE 'auto: |Passport:' "$RDIR/auto.csv" "$RDIR/auto.json"; then
        rec_fail "prose leaked in auto CSV/JSON"
    fi
    summarize_auto_quality "$RDIR/auto.json"
}

# 4b. Full auto formats and warning/edge flags.
run_auto_formats() {
    step "Auto calibration output"
    "$BIN" auto "${AUTO_REPEAT_ARGS[@]}" --out-dir "$RDIR" --emit text,csv,json \
        --no-color 2>"$RDIR/auto.err" | tee "$RDIR/auto-stdout.txt"
    validate_json_file "$RDIR/auto.json" "auto JSON"
    validate_csv_file "$RDIR/auto.csv" "auto CSV"
    if grep -qE 'auto: |Passport:' "$RDIR/auto.csv" "$RDIR/auto.json"; then
        rec_fail "prose leaked in auto CSV/JSON"
    fi
    summarize_auto_quality "$RDIR/auto.json"
    rm -f "$RDIR/auto-stdout.txt"

    # A QoS request must produce exactly one warning on stderr.
    "$BIN" auto --qos perf --batch-ms 1 --max-mem 4 --json >/dev/null 2>"$RDIR/auto-qos.err"
    [ "$(grep -c "QoS request" "$RDIR/auto-qos.err" || true)" -eq 1 ] ||
        rec_fail "expected 1 QoS warning in auto"
    "$BIN" auto --cpu 9999 --no-thp --batch-ms 1 --cool-ms 1 --max-mem 4 --json |
        python3 -m json.tool >/dev/null
    "$BIN" auto --thp --batch-ms 1 --max-mem 1 --json | python3 -m json.tool >/dev/null
    rm -f "$RDIR/auto-qos.err"
}

# 5. Exercise heterogeneous CPU clusters (Intel P/E cores) or distinct cpufreq
#    policies, then run the frequency-sensitive probes on each cluster.
run_cluster_checks() {
    step "CPU cluster checks"
    local cluster_cpus=()
    local p_cpu e_cpu seen_freqs p f c entry tag cid

    if [ -r /sys/devices/cpu_core/cpus ] && [ -r /sys/devices/cpu_atom/cpus ]; then
        p_cpu="$(cut -d',' -f1 /sys/devices/cpu_core/cpus | cut -d'-' -f1)"
        e_cpu="$(cut -d',' -f1 /sys/devices/cpu_atom/cpus | cut -d'-' -f1)"
        cluster_cpus=("P:$p_cpu" "E:$e_cpu")
    else
        # Group CPUs by their maximum frequency and use the first CPU of each
        # policy as the representative.
        seen_freqs=""
        for p in /sys/devices/system/cpu/cpufreq/policy*; do
            [ -r "$p/cpuinfo_max_freq" ] || continue
            f="$(cat "$p/cpuinfo_max_freq")"
            c="$(awk '{print $1}' "$p/related_cpus")"
            case ",$seen_freqs," in
            *",$f,"*) ;;
            *)
                seen_freqs="$seen_freqs,$f"
                cluster_cpus+=("F${f}:$c")
                ;;
            esac
        done
        [ "${#cluster_cpus[@]}" -gt 0 ] || cluster_cpus=("CPU0:0")
    fi

    for entry in "${cluster_cpus[@]}"; do
        tag="${entry%%:*}"
        cid="${entry#*:}"
        {
            echo "=== Cluster $tag (--cpu $cid) ==="
            "$BIN" auto --cpu "$cid" --no-color 2>&1
            for probe in "sys freq" "mem size" "mem l1i" "core ilp" "core op" "core rob" "branch rsb" "branch btb"; do
                echo "--- $probe --cpu $cid ---"
                # shellcheck disable=SC2086
                "$BIN" $probe --cpu "$cid" --no-color 2>&1
            done
        } >"$RDIR/cluster-${tag}-cpu${cid}.txt" || rec_fail "cluster run $tag (cpu $cid)"
    done
}

# 6a. Quick smoke probes on the default I/O directory and on --io-dir.
run_smoke_probes() {
    step "Key probes (smoke)"
    ensure_io_dir
    local probes=(
        "sys info"
        "ipc sync --batch-ms 1"
        "ipc msg --batch-ms 1"
        "io read --batch-ms 1"
        "io fsync --batch-ms 1"
    )
    local probe rc

    : >"$RDIR/probes.txt"
    for probe in "${probes[@]}"; do
        echo "=== latbench $probe ===" >>"$RDIR/probes.txt"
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
        [ "$rc" -eq 0 ] || rec_fail "probe exit=$rc: $probe"
    done

    for sub in read fsync; do
        echo "=== latbench io $sub --io-dir $IO_DIR ===" >>"$RDIR/probes.txt"
        rc=0
        "$BIN" io "$sub" --batch-ms 1 --io-dir "$IO_DIR" --no-color \
            >"$RDIR/p.out" 2>"$RDIR/p.err" || rc=$?
        cat "$RDIR/p.out" >>"$RDIR/probes.txt"
        if [ -s "$RDIR/p.err" ]; then
            {
                echo "--- stderr ---"
                cat "$RDIR/p.err"
            } >>"$RDIR/probes.txt"
        fi
        [ "$rc" -eq 0 ] || rec_fail "probe exit=$rc: io $sub --io-dir"
    done
}

# 6b. Run every probe in text form and fail on non-zero exits.
run_probes() {
    step "Benchmark probes (text)"
    local probes=(
        "sys info" "sys info --qos perf" "sys info --qos bg" "sys info --cpu 0" "sys info --cpu 9999"
        "sys info --max-mem 0" "sys info --max-mem 9999999"
        "sys timer" "sys freq" "sys throttle" "sys throttle --long"
        "mem size" "mem size --write" "mem size --thp --cool-ms 1 --batch-ms 1 --max-mem 4"
        "mem line" "mem assoc" "mem prefetch" "mem l1i"
        "tlb size" "tlb fault"
        "core ilp" "core mlp" "core align" "core stlf" "core op" "core rob"
        "branch hist" "branch rsb" "branch btb"
        "dram bw" "dram bw --threads 1" "dram bw --threads 4" "dram bw --max-mem 8 --threads 999"
        "dram row" "dram lat"
        "topo atomic" "topo falseshare" "topo pingpong --mode flag" "topo pingpong --mode cas"
        "numa dist" "numa bw" "numa bw --threads 2"
        "os syscall" "os ctx" "os ctx --mode thread" "os ctx --mode proc"
        "os wakeup" "os shootdown" "os fork" "os sig" "os sleep" "os swap" "os sched"
        "ipc sync" "ipc msg" "io read" "io fsync"
    )

    : >"$RDIR/probes.txt"
    local probe rc
    for probe in "${probes[@]}"; do
        echo "=== latbench $probe ===" >>"$RDIR/probes.txt"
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
        [ "$rc" -eq 0 ] || rec_fail "probe exit=$rc: $probe"
    done
}

# 7. Validate CSV and JSON output for every subtest, including JSON number
#    sanity (no NaN/Inf) and ANSI/prose leakage.
run_structured_outputs() {
    step "Structured CSV and JSON output"
    local subtests=(
        "sys info" "sys timer" "sys freq" "sys throttle"
        "mem size" "mem size --write" "mem line" "mem assoc" "mem prefetch" "mem l1i"
        "tlb size" "tlb fault"
        "core ilp" "core mlp" "core align" "core stlf" "core op" "core rob"
        "branch hist" "branch rsb" "branch btb"
        "dram bw" "dram bw --threads 1" "dram row" "dram lat"
        "topo atomic" "topo falseshare" "topo pingpong" "topo pingpong --mode cas"
        "numa dist" "numa bw"
        "os syscall" "os ctx" "os ctx --mode thread" "os ctx --mode proc"
        "os wakeup" "os shootdown" "os fork" "os sig" "os sleep" "os swap" "os sched"
        "ipc sync" "ipc msg" "io read" "io fsync"
    )

    local probe extra rc
    for probe in "${subtests[@]}"; do
        extra="--batch-ms 1 --max-mem 4"
        [ "$probe" = "sys throttle" ] && extra=""

        rc=0
        # shellcheck disable=SC2086
        "$BIN" $probe $extra --json >"$RDIR/p.json" 2>"$RDIR/p.err" || rc=$?
        if [ "$rc" -ne 0 ]; then
            rec_fail "JSON exit=$rc: $probe"
        else
            validate_json_file "$RDIR/p.json" "$probe JSON"
        fi

        rc=0
        # shellcheck disable=SC2086
        "$BIN" $probe $extra --csv >"$RDIR/p.csv" 2>"$RDIR/p.err" || rc=$?
        if [ "$rc" -ne 0 ]; then
            rec_fail "CSV exit=$rc: $probe"
        else
            validate_csv_file "$RDIR/p.csv" "$probe CSV"
        fi
    done

    ensure_io_dir
    for sub in read fsync; do
        rc=0
        "$BIN" io "$sub" --batch-ms 1 --max-mem 4 --io-dir "$IO_DIR" --json \
            >"$RDIR/p.json" 2>"$RDIR/p.err" || rc=$?
        if [ "$rc" -ne 0 ]; then
            rec_fail "JSON exit=$rc: io $sub --io-dir"
        else
            validate_json_file "$RDIR/p.json" "io $sub --io-dir JSON"
        fi
        rc=0
        "$BIN" io "$sub" --batch-ms 1 --max-mem 4 --io-dir "$IO_DIR" --csv \
            >"$RDIR/p.csv" 2>"$RDIR/p.err" || rc=$?
        if [ "$rc" -ne 0 ]; then
            rec_fail "CSV exit=$rc: io $sub --io-dir"
        else
            validate_csv_file "$RDIR/p.csv" "io $sub --io-dir CSV"
        fi
    done
}

# 8. Exercise the smallest allowed memory budget and a zero batch duration.
run_edge_flags() {
    step "Boundary flags"
    ensure_io_dir
    local probe rc
    for probe in "mem size" "mem line" "mem assoc" "mem prefetch" "tlb size" "tlb fault" "core mlp" "core rob" "dram bw" "dram row" "dram lat" "numa dist" "numa bw" "io read" "io fsync"; do
        rc=0
        # shellcheck disable=SC2086
        "$BIN" $probe --max-mem 1 --batch-ms 1 --no-color >"$RDIR/p.out" 2>"$RDIR/p.err" || rc=$?
        [ "$rc" -eq 0 ] || rec_fail "max-mem=1 exit=$rc: $probe"
    done
    for probe in "sys freq" "mem size" "mem l1i" "tlb size" "topo falseshare" "io read" "io fsync"; do
        rc=0
        # shellcheck disable=SC2086
        "$BIN" $probe --batch-ms 0 --max-mem 4 --no-color >"$RDIR/p.out" 2>"$RDIR/p.err" || rc=$?
        [ "$rc" -eq 0 ] || rec_fail "batch-ms=0 exit=$rc: $probe"
    done

    for sub in read fsync; do
        rc=0
        "$BIN" io "$sub" --max-mem 1 --batch-ms 1 --io-dir "$IO_DIR" --no-color \
            >"$RDIR/p.out" 2>"$RDIR/p.err" || rc=$?
        [ "$rc" -eq 0 ] || rec_fail "max-mem=1 io $sub --io-dir exit=$rc"
    done
}

# 9. Pin to CPU 0 (and 0,2 when available) and run the multi-node NUMA matrix
#    on hosts that expose at least two active nodes.
run_taskset_and_numa() {
    step "taskset and NUMA checks"
    local node_count n0_cpus

    if ! command -v taskset >/dev/null 2>&1; then
        log "NOTE: taskset not found, skipping CPU pinning checks"
        return
    fi

    {
        echo "=== taskset -c 0 ==="
        taskset -c 0 "$BIN" topo pingpong --no-color
        taskset -c 0 "$BIN" topo pingpong --json
        taskset -c 0 "$BIN" topo falseshare --no-color 2>&1
        taskset -c 0 "$BIN" ipc msg --no-color
        taskset -c 0 "$BIN" numa dist --no-color
        taskset -c 0 "$BIN" numa bw --no-color
        taskset -c 0 "$BIN" dram bw --threads 4 --max-mem 8 --no-color
        taskset -c 0 "$BIN" auto --batch-ms 1 --max-mem 4 --no-color 2>&1

        if taskset -c 0,2 true 2>/dev/null; then
            echo "=== taskset -c 0,2 ==="
            taskset -c 0,2 "$BIN" topo pingpong --no-color
            taskset -c 0,2 "$BIN" topo falseshare --no-color
            taskset -c 0,2 "$BIN" dram bw --threads 2 --max-mem 8 --no-color
        fi

        node_count="$(find /sys/devices/system/node -maxdepth 1 -name 'node[0-9]*' 2>/dev/null | wc -l)"
        if [ "$node_count" -ge 2 ]; then
            echo "=== Active multi-node NUMA checks ($node_count nodes) ==="
            "$BIN" numa dist --no-color
            "$BIN" numa dist --csv
            "$BIN" numa dist --json | python3 -m json.tool
            "$BIN" numa bw --no-color
            "$BIN" numa bw --threads 1 --no-color
            "$BIN" numa bw --threads 999 --max-mem 8 --no-color 2>&1
            "$BIN" numa bw --thp --max-mem 8 --no-color
            "$BIN" numa bw --csv
            "$BIN" numa bw --json | python3 -m json.tool
            if [ -r /sys/devices/system/node/node0/cpulist ]; then
                n0_cpus="$(cat /sys/devices/system/node/node0/cpulist)"
                echo "=== taskset constrained to node0 ($n0_cpus) ==="
                taskset -c "$n0_cpus" "$BIN" numa dist --no-color
                taskset -c "$n0_cpus" "$BIN" numa bw --no-color
            fi
        fi
    } >"$RDIR/taskset_and_numa.txt" 2>&1 || rec_fail "taskset/numa block"
}

# 10. Stress the futex and IPC message paths: 100 ipc sync runs and 20 ipc msg
#     runs with a Python-enforced timeout.
stress_case() {
    local label=$1
    local runs=$2
    local timeout_s=$3

    shift 3
    if ! python3 - "$BIN" "$runs" "$timeout_s" "$@" <<'PY' 2>&1 | tee "$RDIR/stress-$label.txt"
import json
import os
import signal
import subprocess
import sys

binary = sys.argv[1]
runs = int(sys.argv[2])
timeout_s = float(sys.argv[3])
args = sys.argv[4:]


def reject_constant(value):
    raise ValueError("non-finite JSON constant: " + value)


failures = 0
for index in range(1, runs + 1):
    try:
        proc = subprocess.Popen(
            [binary] + args,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            start_new_session=True,
        )
        try:
            out, err = proc.communicate(timeout=timeout_s)
        except subprocess.TimeoutExpired:
            try:
                os.killpg(proc.pid, signal.SIGKILL)
            except ProcessLookupError:
                pass
            out, err = proc.communicate()
            print("TIMEOUT run %d/%d" % (index, runs), flush=True)
            failures += 1
            continue
    except OSError as exc:
        print("cannot run %s: %s" % (binary, exc), flush=True)
        failures += 1
        break

    if proc.returncode != 0:
        print("FAIL run %d/%d exit=%d" % (index, runs, proc.returncode), flush=True)
        if err.strip():
            print(err.strip().splitlines()[-1], flush=True)
        failures += 1
        continue

    try:
        data = json.loads(out, parse_constant=reject_constant)
        if args[:2] == ["ipc", "sync"]:
            if data.get("module") != "ipc" or data.get("subtest") != "sync":
                raise ValueError("unexpected module/subtest")
            for key in ("uncontended", "contended"):
                entries = data.get(key)
                if not isinstance(entries, list) or not entries:
                    raise ValueError("missing " + key)
                for entry in entries:
                    if not isinstance(entry.get("supported"), bool):
                        raise ValueError("bad supported flag")
        else:
            if data.get("module") != "ipc" or data.get("subtest") != "msg":
                raise ValueError("unexpected module/subtest")
            if not isinstance(data.get("shm_skipped"), bool):
                raise ValueError("bad shm_skipped flag")
            entries = data.get("entries")
            if not isinstance(entries, list) or not entries:
                raise ValueError("missing entries")
            for entry in entries:
                if entry.get("status") not in ("ok", "skipped", "unsupported"):
                    raise ValueError("bad channel status")
    except Exception as exc:  # noqa: BLE001 - report any stress failure
        print("BAD JSON run %d/%d: %s" % (index, runs, exc), flush=True)
        failures += 1
        continue

    if index % 10 == 0 or index == runs:
        print("ok %d/%d" % (index, runs), flush=True)

print("stress: %d runs, %d failure(s)" % (runs, failures), flush=True)
sys.exit(1 if failures else 0)
PY
    then
        rec_fail "$label stress"
    fi
}

run_stress() {
    step "Race and deadlock stress"
    stress_case "ipc-sync" 100 10 ipc sync --batch-ms 1 --json
    stress_case "ipc-msg" 20 10 ipc msg --batch-ms 1 --json
}

# 11. Compare I/O on $TMPDIR and on a real filesystem inside the working tree.
run_io_case() {
    local dir=$1
    local tag=$2
    local rc=0

    rc=0
    "$BIN" io read --batch-ms 1 --io-dir "$dir" --json \
        >"$RDIR/io-read-$tag.json" 2>"$RDIR/io-read-$tag.err" || rc=$?
    [ "$rc" -eq 0 ] || rec_fail "io read $tag JSON exit=$rc"
    echo "--- $tag: io read (JSON) ---"
    cat "$RDIR/io-read-$tag.json"
    if [ -s "$RDIR/io-read-$tag.err" ]; then
        cat "$RDIR/io-read-$tag.err"
    fi

    rc=0
    "$BIN" io fsync --batch-ms 1 --io-dir "$dir" --json \
        >"$RDIR/io-fsync-$tag.json" 2>"$RDIR/io-fsync-$tag.err" || rc=$?
    [ "$rc" -eq 0 ] || rec_fail "io fsync $tag JSON exit=$rc"
    echo "--- $tag: io fsync (JSON) ---"
    cat "$RDIR/io-fsync-$tag.json"
    if [ -s "$RDIR/io-fsync-$tag.err" ]; then
        cat "$RDIR/io-fsync-$tag.err"
    fi
}

print_io_summary() {
    local tag=$1
    local read_json="$RDIR/io-read-$tag.json"
    local fsync_json="$RDIR/io-fsync-$tag.json"

    [ -f "$read_json" ] || return 0
    if ! python3 - "$tag" "$read_json" "$fsync_json" <<'PY'
import json
import sys

tag, read_path, fsync_path = sys.argv[1], sys.argv[2], sys.argv[3]
with open(read_path, encoding="utf-8") as handle:
    read_data = json.load(handle)
fsync_data = {}
if fsync_path:
    try:
        with open(fsync_path, encoding="utf-8") as handle:
            fsync_data = json.load(handle)
    except OSError:
        fsync_data = {}

print(
    "%-8s fs=%-12s read_cached_p50_us=%-10.3f fsync_p50_us=%-10.3f "
    "datasync_p50_us=%-10.3f"
    % (
        tag,
        read_data.get("fs", "unknown"),
        float(read_data.get("cached_p50_us", 0.0)),
        float(fsync_data.get("fsync_p50_us", 0.0)),
        float(fsync_data.get("datasync_p50_us", 0.0)),
    )
)
PY
    then
        rec_fail "io summary $tag"
    fi
}

run_io_comparison() {
    step "TMPDIR versus real-filesystem I/O"
    ensure_io_dir
    local tmp_side="${TMPDIR:-/tmp}"
    [ -d "$tmp_side" ] || tmp_side="/tmp"

    {
        echo "=== I/O comparison: TMPDIR versus real filesystem ==="
        echo "TMPDIR=$tmp_side"
        echo "tmp_fs=$(fs_type_for_dir "$tmp_side")"
        run_io_case "$tmp_side" "tmp"
        echo "REAL_IO_DIR=$IO_DIR"
        echo "real_fs=$(fs_type_for_dir "$IO_DIR")"
        run_io_case "$IO_DIR" "real"

        echo "=== summary ==="
        print_io_summary "tmp"
        print_io_summary "real"
    } >"$RDIR/io-comparison.txt" 2>&1
}

# 12. Measure key probes once (wall time and peak RSS) and run five repetitions
#     of the stability set.
measure_cmd() {
    local out=$1
    local err=$2
    local timeout_s=$3
    local stats=""

    shift 3
    stats="$(python3 - "$out" "$err" "$timeout_s" "$@" <<'PY'
import os
import resource
import signal
import subprocess
import sys
import time

out_path, err_path, timeout_s = sys.argv[1], sys.argv[2], float(sys.argv[3])
cmd = sys.argv[4:]
try:
    with open(out_path, "wb") as out, open(err_path, "wb") as err:
        start = time.monotonic()
        proc = subprocess.Popen(cmd, stdout=out, stderr=err, start_new_session=True)
        timed_out = False
        try:
            rc = proc.wait(timeout=timeout_s)
        except subprocess.TimeoutExpired:
            timed_out = True
            try:
                os.killpg(proc.pid, signal.SIGKILL)
            except ProcessLookupError:
                pass
            rc = proc.wait()
        elapsed = time.monotonic() - start
except OSError as exc:
    print("cannot run %s: %s" % (cmd[0], exc), file=sys.stderr)
    sys.exit(127)

usage = resource.getrusage(resource.RUSAGE_CHILDREN)
maxrss = usage.ru_maxrss
if sys.platform == "darwin":
    maxrss //= 1024
print("%d %.6f %d %d" % (rc, elapsed, maxrss, 1 if timed_out else 0))
PY
)" || return 1

    read -r MEASURE_RC MEASURE_SECONDS MEASURE_RSS MEASURE_TIMEOUT <<<"$stats"
    return 0
}

record_probe() {
    local label=$1

    shift
    if ! measure_cmd "$RDIR/perf-probe.out" "$RDIR/perf-probe.err" 300 "$@"; then
        rec_fail "measurement failed: $label"
        return
    fi

    printf '%s,%s,%.3f,%s\n' "$label" "$MEASURE_RC" "$MEASURE_SECONDS" "$MEASURE_RSS" \
        >>"$RDIR/perf-probes.csv"
    [ "$MEASURE_RC" -eq 0 ] || rec_fail "perf probe exit=$MEASURE_RC: $label"
    [ "$MEASURE_TIMEOUT" -eq 0 ] || rec_fail "perf probe timed out: $label"
}

record_stability() {
    local label=$1
    local run=0
    local exits=""
    local secs=""
    local rss=""

    shift
    for run in 1 2 3 4 5; do
        if ! measure_cmd "$RDIR/stability.out" "$RDIR/stability.err" 300 "$@"; then
            rec_fail "stability measurement failed: $label run $run"
            return
        fi
        exits="$exits $MEASURE_RC"
        secs="$secs $MEASURE_SECONDS"
        rss="$rss $MEASURE_RSS"
        [ "$MEASURE_RC" -eq 0 ] || rec_fail "stability exit=$MEASURE_RC: $label run $run"
        [ "$MEASURE_TIMEOUT" -eq 0 ] || rec_fail "stability timeout: $label run $run"
    done

    python3 - "$label" "$exits" "$secs" "$rss" <<'PY' >>"$RDIR/perf-stability.csv"
import statistics
import sys

label = sys.argv[1]
exits = [int(item) for item in sys.argv[2].split()]
secs = [float(item) for item in sys.argv[3].split()]
rss = [int(item) for item in sys.argv[4].split()]
print(
    "%s,wall_seconds,%.3f,%.3f,%.3f,s"
    % (label, min(secs), statistics.median(secs), max(secs))
)
print(
    "%s,maxrss_kib,%d,%.0f,%d,KiB"
    % (label, min(rss), statistics.median(rss), max(rss))
)
PY
}

run_perf_diagnostics() {
    if [ "${RUN_PERF:-1}" = "0" ]; then
        log "SKIP: perf probes and stability (RUN_PERF=0)"
        return
    fi

    step "Performance probes and stability"
    ensure_io_dir
    printf 'probe,rc,wall_seconds,maxrss_kib\n' >"$RDIR/perf-probes.csv"
    printf 'probe,metric,min,p50,max,unit\n' >"$RDIR/perf-stability.csv"

    record_probe "auto" "$BIN" auto --batch-ms 1 --max-mem 4 --json
    record_probe "selftest" "$BIN" selftest --no-timing
    record_probe "sys info" "$BIN" sys info --json
    record_probe "mem size" "$BIN" mem size --batch-ms 1 --max-mem 4 --json
    record_probe "dram bw" "$BIN" dram bw --batch-ms 1 --max-mem 4 --json
    record_probe "ipc sync" "$BIN" ipc sync --batch-ms 1 --json
    record_probe "ipc msg" "$BIN" ipc msg --batch-ms 1 --json
    record_probe "io read" "$BIN" io read --batch-ms 1 --json
    record_probe "io fsync" "$BIN" io fsync --batch-ms 1 --json
    record_probe "io read (real)" "$BIN" io read --batch-ms 1 --io-dir "$IO_DIR" --json
    record_probe "io fsync (real)" "$BIN" io fsync --batch-ms 1 --io-dir "$IO_DIR" --json

    record_stability "auto" "$BIN" auto --batch-ms 1 --max-mem 4 --json
    record_stability "ipc sync" "$BIN" ipc sync --batch-ms 1 --json
    record_stability "ipc msg" "$BIN" ipc msg --batch-ms 1 --json
    record_stability "io read" "$BIN" io read --batch-ms 1 --io-dir "$IO_DIR" --json
    record_stability "io fsync" "$BIN" io fsync --batch-ms 1 --io-dir "$IO_DIR" --json
}

# 13. Best-effort hardware-counter profile. Restricted cloud VMs often forbid
#     PMU access; that is reported as SKIP and never fails the harness.
run_profile_stat() {
    if [ "${RUN_PERF:-1}" = "0" ]; then
        log "perf counters: skipped (RUN_PERF=0)"
        return
    fi

    step "Hardware counter profile"
    local out="$RDIR/perf-stat.txt"
    local log_file="$RDIR/profile-stat.log"

    : >"$out"
    if ! command -v perf >/dev/null 2>&1; then
        echo "SKIP: perf not installed" >"$out"
        log "perf counters: unavailable (perf not installed)"
        return
    fi

    if RDIR="$RDIR" tools/perf/profile.sh --stat -- auto --batch-ms 1 --max-mem 4 --json \
        >"$log_file" 2>&1; then
        if [ -s "$RDIR/profiles/perf-stat.txt" ]; then
            cp "$RDIR/profiles/perf-stat.txt" "$out"
            if grep -q '^SKIP:' "$out"; then
                log "perf counters: unavailable (see $out)"
            else
                log "perf stat report written to $out"
            fi
        else
            echo "SKIP: perf stat produced no report" >"$out"
            log "perf counters: unavailable (empty report)"
        fi
    else
        cat "$log_file" >"$out" 2>/dev/null || true
        rec_fail "perf stat failed (see $out)"
    fi
    rm -f "$log_file"
}

# 14. Check deterministic resource ceilings: binary size, worst stack frame,
#     auto RSS/runtime, and the DRAM worker count.
run_resource_budget() {
    step "Resource budgets"
    if [ "${RUN_BUDGET:-1}" = "0" ]; then
        log "NOTE: RUN_BUDGET=0, skipping resource budgets"
        return
    fi
    if ! RDIR="$RDIR/perf" tools/perf/budget.sh --full 2>&1 | tee "$RDIR/perf-budget.txt"; then
        rec_fail "resource budgets"
    fi
}

# 15. Fail if the run left .latbench-io-* or test_*_capture.* files behind.
run_residue_check() {
    step "Residual file check"
    local new_files=""

    collect_residue >"$RDIR/residue-after.txt"
    new_files="$(comm -13 "$RDIR/residue-before.txt" "$RDIR/residue-after.txt" || true)"
    if [ -n "$new_files" ]; then
        rec_fail "residual files were left behind"
        printf '%s\n' "$new_files" | tee -a "$RDIR/summary.log"
        printf '%s\n' "$new_files" | while IFS= read -r file; do
            if [ -n "$file" ]; then
                rm -f "$file"
            fi
        done
    else
        log "PASS: no new .latbench-io-* or test_*_capture.* files"
    fi
}

run_smoke() {
    log "Linux verification profile: smoke"
    run_env_report
    run_smoke_build
    run_smoke_cli_contract
    run_smoke_auto_formats
    run_smoke_probes
    run_residue_check
}

run_full() {
    log "Linux verification profile: full"
    run_env_report
    run_build_matrix
    run_cli_contract
    run_auto_formats
    run_cluster_checks
    run_probes
    run_structured_outputs
    run_edge_flags
    run_taskset_and_numa
    run_stress
    run_io_comparison
    run_perf_diagnostics
    run_profile_stat
    run_resource_budget
    run_residue_check
}

case "$PROFILE" in
smoke) run_smoke ;;
full) run_full ;;
*)
    die "unknown profile: $PROFILE"
    ;;
esac

log "Linux verification finished ($PROFILE): $FAILS failure(s); reports in $RDIR"
[ "$FAILS" -eq 0 ]
