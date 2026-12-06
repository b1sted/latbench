#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0
#
# Verify latbench on macOS (Apple Silicon arm64; Intel x86_64 also works).
#
# Profiles:
#   smoke  Fast gate: style, strict Clang dev build, release build and unit
#          tests, a compact CLI contract, auto text/CSV/JSON, and the key IPC
#          and I/O probes on the default and an explicit --io-dir.
#   full   Complete diagnostics: -O3 selftest, strict Clang and release test
#          matrix, ASan+UBSan (LeakSanitizer is unavailable on macOS), full CLI
#          contract and BSD `script` PTY checks, auto formats and QoS/edge
#          flags, every probe in text/CSV/JSON form, macOS-specific
#          os_unfair_lock/dispatch_sem/F_NOCACHE/F_FULLFSYNC assertions, IPC
#          stress, per-probe wall time and peak RSS, five-run stability, and
#          resource budgets.
#
# Usage:
#   tools/verify/macos.sh [smoke|full] [--rdir <dir>] [-h|--help]
#
# Environment:
#   RDIR        Report directory (default: results/macos-<host>-<arch>)
#   RUN_LEAKS   Set to 0 to skip ASan+UBSan in the full profile (default: 1)
#   RUN_BUDGET  Set to 0 to skip the resource budget checks (default: 1)
#   RUN_PERF    Set to 0 to skip perf probes and stability (default: 1)
#   AUTO_REPEATS  auto --repeat count (default: full=5; smoke=5 in CI, else 1)
#   AUTO_COOL_MS  auto --cool-ms value, applied when greater than 0 (default: 0)
#
# Only built-in macOS tools are used: clang, make, python3, and script.
# STATIC=1 and taskset are Linux-only and are never attempted.
#
# Reports are written to $RDIR. The script exits non-zero if any check fails.

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"
cd "$REPO_ROOT"

HOST_TAG="$(hostname -s 2>/dev/null || echo mac)-$(uname -m)"
PROFILE=""
RDIR_ARG=""
RDIR="${RDIR:-results/macos-$HOST_TAG}"
BIN="./build/bin/latbench"
ASAN_BIN="./build/bin/latbench-asan"
ESC="$(printf '\033')"
FAILS=0
IO_DIR=""

usage() {
    cat <<'EOF'
Usage: tools/verify/macos.sh [smoke|full] [--rdir <dir>] [-h|--help]

Verify latbench on macOS and write reports to results/.

Profiles:
  smoke  Fast gate: style, strict Clang dev build, release build and unit
         tests, compact CLI contract, auto text/CSV/JSON, and key IPC/I/O
         probes on the default and an explicit --io-dir. (default: full)
  full   Complete diagnostics: -O3 selftest, Clang/release test matrix,
         ASan+UBSan, full CLI contract and PTY checks, auto QoS/edge flags,
         all probes and structured outputs, macOS-specific IPC/I/O checks,
         stress, perf probes/stability, and resource budgets.

Options:
  --rdir <dir>  Override the report directory.
  -h, --help    Show this help message.

Environment:
  RDIR        Override the report directory.
  RUN_LEAKS   Set to 0 to skip ASan+UBSan in the full profile (default: 1).
  RUN_BUDGET  Set to 0 to skip resource budget checks (default: 1).
  RUN_PERF    Set to 0 to skip perf probes and stability (default: 1).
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

[ "$(uname -s)" = "Darwin" ] || die "this script is for macOS (Darwin)"

for tool in make python3 clang; do
    command -v "$tool" >/dev/null 2>&1 || die "required tool not found: $tool"
done

# Homebrew LLVM's clang-tidy needs the macOS SDK when it is not the Xcode
# toolchain; exporting SDKROOT keeps lint and the Clang build consistent.
if command -v xcrun >/dev/null 2>&1; then
    sdkroot="$(xcrun --show-sdk-path 2>/dev/null || true)"
    if [ -n "$sdkroot" ]; then
        export SDKROOT="$sdkroot"
    fi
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
        "$RDIR/stability.out" "$RDIR/stability.err" \
        "$RDIR/asan.out" "$RDIR/asan.err"
}
trap cleanup EXIT

ensure_io_dir() {
    mkdir -p "$REPO_ROOT/build"
    IO_DIR="$REPO_ROOT/build/verify-io"
    mkdir -p "$IO_DIR"
}

# Return the filesystem type for a directory. BSD stat does not expose the
# filesystem name, so Darwin parses the mount table.
fs_type_for_dir() {
    local dir=$1
    local dev=""
    local line=""

    dev="$(df -P "$dir" 2>/dev/null | awk 'NR == 2 { print $1 }')"
    if [ -n "$dev" ]; then
        line="$(mount 2>/dev/null | awk -v dev="$dev" '$1 == dev { print; exit }')"
        if [ -n "$line" ]; then
            printf '%s\n' "$line" | awk '{
                for (i = 1; i <= NF; i++) {
                    if ($i ~ /^\(/) {
                        gsub(/[()]/, "", $i);
                        split($i, parts, ",");
                        print parts[1];
                        exit;
                    }
                }
            }'
            return 0
        fi
    fi
    printf 'unknown\n'
}

collect_residue() {
    local dir=""
    local path=""

    for dir in "$REPO_ROOT" "${TMPDIR:-/tmp}" "$IO_DIR"; do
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

sysctl_show() {
    local key=$1
    local value=""

    value="$(sysctl -n "$key" 2>/dev/null || true)"
    if [ -n "$value" ]; then
        printf '%s: %s\n' "$key" "$value"
    fi
}

# 1. Record the macOS environment: hardware, Apple Silicon performance levels,
#    caches, memory, filesystem, compiler, and thermal state.
run_env_report() {
    step "Collecting macOS environment"
    {
        echo "=== uname ==="
        uname -a
        echo "=== sw_vers ==="
        sw_vers || true
        echo "=== hardware ==="
        for key in \
            hw.model machdep.cpu.brand_string hw.ncpu hw.physicalcpu hw.logicalcpu \
            hw.memsize hw.pagesize hw.cachelinesize hw.l1icachesize hw.l1dcachesize \
            hw.l2cachesize hw.l3cachesize hw.optional.arm64 hw.cpufrequency \
            hw.cpufrequency_min hw.cpufrequency_max; do
            sysctl_show "$key"
        done
        echo "=== Apple Silicon performance levels ==="
        for key in \
            hw.perflevel0.physicalcpu hw.perflevel0.logicalcpu hw.perflevel0.l1icachesize \
            hw.perflevel0.l1dcachesize hw.perflevel0.l2cachesize \
            hw.perflevel1.physicalcpu hw.perflevel1.logicalcpu hw.perflevel1.l1icachesize \
            hw.perflevel1.l1dcachesize hw.perflevel1.l2cachesize; do
            sysctl_show "$key"
        done
        echo "=== compilers ==="
        clang --version 2>/dev/null || true
        cc --version 2>/dev/null || true
        echo "=== memory and swap ==="
        vm_stat 2>/dev/null || true
        sysctl -n vm.swapusage 2>/dev/null || true
        echo "=== filesystems ==="
        df -h 2>/dev/null || true
        echo "-- target directory --"
        echo "RDIR=$RDIR"
        df -h "$RDIR" 2>/dev/null || true
        echo "fs_type=$(fs_type_for_dir "$RDIR")"
        echo "-- temporary directory --"
        echo "TMPDIR=${TMPDIR:-/tmp}"
        df -h "${TMPDIR:-/tmp}" 2>/dev/null || true
        echo "fs_type=$(fs_type_for_dir "${TMPDIR:-/tmp}")"
        echo "-- explicit io directory --"
        ensure_io_dir
        echo "IO_DIR=$IO_DIR"
        df -h "$IO_DIR" 2>/dev/null || true
        echo "fs_type=$(fs_type_for_dir "$IO_DIR")"
        echo "=== mounts ==="
        mount 2>/dev/null | sed -n '1,40p' || true
        echo "=== thermal ==="
        pmset -g therm 2>/dev/null || true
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
    local expected="${3:--}"
    local schema="${4:-$label}"

    if [ ! -s "$file" ]; then
        rec_fail "CSV empty: $label"
        return
    fi
    if grep -q "$ESC" "$file"; then
        rec_fail "CSV ANSI leak: $label"
    fi
    if ! python3 - "$file" "$label" "$expected" "$schema" <<'PY'
import csv
import sys

path, label, expected, schema = sys.argv[1], sys.argv[2], sys.argv[3], sys.argv[4]
try:
    with open(path, encoding="utf-8", newline="") as handle:
        rows = list(csv.reader(handle))
except Exception as exc:  # noqa: BLE001 - report any parse failure
    print("invalid CSV %s: %s" % (label, exc), file=sys.stderr)
    sys.exit(1)

if not rows:
    print("empty CSV: %s" % (label,), file=sys.stderr)
    sys.exit(1)

for index, row in enumerate(rows, 1):
    if len(row) < 3 or len(row) > 8:
        print("CSV %s row %d has %d columns" % (label, index, len(row)), file=sys.stderr)
        sys.exit(1)
    if any(cell.strip() == "" for cell in row):
        print("CSV %s row %d has an empty field" % (label, index), file=sys.stderr)
        sys.exit(1)

header_columns = len(rows[0])
if expected != "-":
    want = int(expected)
    for index, row in enumerate(rows, 1):
        if len(row) != want:
            print(
                "CSV %s row %d has %d columns (expected %d)"
                % (label, index, len(row), want),
                file=sys.stderr,
            )
            sys.exit(1)
else:
    # Most probes have one stable schema. sys throttle and branch hist append
    # compact summary rows with fewer columns than the table header.
    for index, row in enumerate(rows, 1):
        columns = len(row)
        if schema == "sys throttle":
            allowed = {header_columns, header_columns - 1}
        elif schema == "branch hist":
            allowed = {header_columns, header_columns - 1, header_columns - 2}
        else:
            allowed = {header_columns}
        if columns not in allowed:
            print(
                "CSV %s row %d has %d columns (header has %d)"
                % (label, index, columns, header_columns),
                file=sys.stderr,
            )
            sys.exit(1)
PY
    then
        rec_fail "CSV invalid: $label"
    fi
}

expected_csv_cols() {
    case "$1" in
    "ipc sync") printf '6\n' ;;
    "ipc msg") printf '7\n' ;;
    "io read" | "io fsync") printf '5\n' ;;
    *) printf '%s\n' '-' ;;
    esac
}

# 2a. Smoke build: style, strict Clang dev build, release build and tests.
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

    step "Strict Clang dev build and tests"
    make clean >/dev/null
    ensure_io_dir
    CC=clang make dev 2>&1 | tee "$RDIR/test-clang.txt"
    make 2>&1 | tee -a "$RDIR/test-clang.txt"
    make test 2>&1 | tee -a "$RDIR/test-clang.txt"
}

# 2b. Full build and sanitizer matrix. STATIC=1 is deliberately skipped.
run_build_matrix() {
    step "Style checks and linters"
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

    step "Optimized -O3 sanity build"
    make clean >/dev/null
    ensure_io_dir
    make CFLAGS="-O3" 2>&1 | tee -a "$RDIR/build.txt"
    ./build/bin/latbench selftest 2>&1 | tee "$RDIR/selftest-o3.txt"

    step "Clang strict build and tests"
    make clean >/dev/null
    ensure_io_dir
    CC=clang make dev 2>&1 | tee "$RDIR/test-clang.txt"
    CC=clang make test 2>&1 | tee -a "$RDIR/test-clang.txt"

    step "Release -O2 build and tests"
    make clean >/dev/null
    ensure_io_dir
    make 2>&1 | tee "$RDIR/test-release.txt"
    make test 2>&1 | tee -a "$RDIR/test-release.txt"

    log "SKIP: STATIC=1 (unsupported on macOS)"

    if [ "${RUN_LEAKS:-1}" = "0" ]; then
        log "NOTE: RUN_LEAKS=0, skipping ASan/UBSan"
        return
    fi

    step "AddressSanitizer and UndefinedBehaviorSanitizer"
    log "SKIP: LeakSanitizer unavailable on macOS; running ASan+UBSan only"
    if ! make leaks 2>&1 | tee "$RDIR/leaks.txt"; then
        rec_fail "make leaks"
    fi
    run_asan_probes
}

run_asan_probes() {
    if [ ! -x "$ASAN_BIN" ]; then
        rec_fail "latbench-asan was not built"
        return
    fi

    ensure_io_dir
    : >"$RDIR/asan.txt"

    run_asan_cmd() {
        local name=$1
        shift
        local status=0

        ASAN_OPTIONS="detect_leaks=0" UBSAN_OPTIONS="print_stacktrace=1:halt_on_error=1" \
            "$ASAN_BIN" "$@" >"$RDIR/asan.out" 2>"$RDIR/asan.err" || status=$?
        {
            echo "=== $name (exit $status) ==="
            cat "$RDIR/asan.out"
            if [ -s "$RDIR/asan.err" ]; then
                echo "--- stderr ---"
                cat "$RDIR/asan.err"
            fi
        } >>"$RDIR/asan.txt"
        [ "$status" -eq 0 ] || rec_fail "ASan/UBSan exit=$status: $name"
    }

    run_asan_cmd "selftest --no-timing" selftest --no-timing
    run_asan_cmd "auto JSON" auto --batch-ms 1 --max-mem 4 --json
    run_asan_cmd "auto CSV" auto --batch-ms 1 --max-mem 1 --csv
    run_asan_cmd "ipc sync" ipc sync --batch-ms 1
    run_asan_cmd "ipc msg" ipc msg --batch-ms 1
    run_asan_cmd "io read" io read --batch-ms 1 --io-dir "$IO_DIR"
    run_asan_cmd "io fsync" io fsync --batch-ms 1 --io-dir "$IO_DIR"

    rm -f "$RDIR/asan.out" "$RDIR/asan.err"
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

# 3b. Full CLI contract including the exit-1 runtime I/O errors and PTY checks.
run_cli_contract() {
    step "CLI contract"
    local cli_log="$RDIR/cli-checks.txt"
    local out_h=""
    local bad=""
    local badfile=""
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

    check_fail1() {
        local rc=0 out=""
        out="$("$@" 2>"$RDIR/cli.err")" || rc=$?
        [ "$rc" -eq 1 ] || rec_fail "exit $rc (expected 1): $*"
        [ -z "$out" ] || rec_fail "stdout not empty on exit 1: $*"
        [ -s "$RDIR/cli.err" ] || rec_fail "stderr empty on exit 1: $*"
    }

    "$BIN" -V >>"$cli_log" 2>&1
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
        "mem size --io-dir /tmp" "auto --io-dir /tmp" "sys info --io-dir /tmp" \
        "io read --io-dir" "io fsync --io-dir"; do
        # shellcheck disable=SC2086
        check_fail2 "$BIN" $bad
    done
    check_fail2 "$BIN" sys info --qos ""
    check_fail2 "$BIN" io read --io-dir ""
    check_fail2 "$BIN" io fsync --io-dir ""

    check_fail1 "$BIN" io read --io-dir "$RDIR/does-not-exist-$$"
    check_fail1 "$BIN" io fsync --io-dir "$RDIR/does-not-exist-$$"
    badfile="$RDIR/not-a-directory"
    : >"$badfile"
    check_fail1 "$BIN" io read --io-dir "$badfile"
    rm -f "$badfile"

    # macOS's script(1) has no -c option: the command follows the typescript
    # file. Verify --no-color and NO_COLOR through a real PTY.
    if command -v script >/dev/null 2>&1; then
        script -q /dev/null "$BIN" sys info --no-color >"$RDIR/tty_nc.out" 2>/dev/null || true
        script -q /dev/null env NO_COLOR=1 "$BIN" sys info >"$RDIR/tty_env.out" 2>/dev/null || true
        if grep -q "$ESC" "$RDIR/tty_nc.out"; then
            rec_fail "--no-color leaked ANSI in PTY"
        fi
        if grep -q "$ESC" "$RDIR/tty_env.out"; then
            rec_fail "NO_COLOR=1 leaked ANSI in PTY"
        fi
        rm -f "$RDIR/tty_nc.out" "$RDIR/tty_env.out"
    else
        log "NOTE: script not found, skipping PTY colour checks"
    fi
    rm -f "$RDIR/cli.err"
}

summarize_auto_quality() {
    local json_file=$1
    local summary=""
    local rc=0

    [ -s "$json_file" ] || return 0
    if summary="$(python3 "$REPO_ROOT/tools/verify/summarize_quality.py" \
        --platform macos --arch "$(uname -m 2>/dev/null || echo unknown)" \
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

# 4a. Smoke auto formats.
run_smoke_auto_formats() {
    step "Auto calibration output (smoke)"
    "$BIN" auto "${AUTO_REPEAT_ARGS[@]}" --batch-ms 1 --max-mem 4 --out-dir "$RDIR" \
        --emit text,csv,json --no-color --quiet 2>"$RDIR/auto.err"
    validate_json_file "$RDIR/auto.json" "auto JSON"
    validate_csv_file "$RDIR/auto.csv" "auto CSV" 5 "auto"
    if grep -qE 'auto: |Passport:' "$RDIR/auto.csv" "$RDIR/auto.json"; then
        rec_fail "prose leaked in auto CSV/JSON"
    fi
    summarize_auto_quality "$RDIR/auto.json"
}

# 4b. Full auto formats, QoS requests, and edge flags.
run_auto_formats() {
    step "Auto calibration output"
    "$BIN" auto "${AUTO_REPEAT_ARGS[@]}" --out-dir "$RDIR" --emit text,csv,json \
        --no-color >"$RDIR/auto-stdout.txt" 2>"$RDIR/auto.err"
    validate_json_file "$RDIR/auto.json" "auto JSON"
    validate_csv_file "$RDIR/auto.csv" "auto CSV" 5 "auto"
    summarize_auto_quality "$RDIR/auto.json"
    rm -f "$RDIR/auto-stdout.txt"

    "$BIN" auto --qos perf --batch-ms 1 --max-mem 4 --json \
        >"$RDIR/auto-qos-perf.json" 2>"$RDIR/auto-qos-perf.err"
    validate_json_file "$RDIR/auto-qos-perf.json" "auto --qos perf JSON"
    "$BIN" auto --qos bg --batch-ms 1 --max-mem 4 --json \
        >"$RDIR/auto-qos-bg.json" 2>"$RDIR/auto-qos-bg.err"
    validate_json_file "$RDIR/auto-qos-bg.json" "auto --qos bg JSON"

    "$BIN" auto --cpu 9999 --no-thp --batch-ms 1 --cool-ms 1 --max-mem 4 --json \
        >"$RDIR/auto-cpu-edge.json" 2>"$RDIR/auto-cpu-edge.err"
    validate_json_file "$RDIR/auto-cpu-edge.json" "auto --cpu 9999 JSON"
    "$BIN" auto --thp --batch-ms 1 --max-mem 1 --json \
        >"$RDIR/auto-thp.json" 2>"$RDIR/auto-thp.err"
    validate_json_file "$RDIR/auto-thp.json" "auto --thp JSON"
    "$BIN" auto --no-thp --batch-ms 1 --max-mem 1 --json \
        >"$RDIR/auto-no-thp.json" 2>"$RDIR/auto-no-thp.err"
    validate_json_file "$RDIR/auto-no-thp.json" "auto --no-thp JSON"
}

# 5a. Quick smoke probes on the default I/O directory and on --io-dir.
run_smoke_probes() {
    step "Key probes (smoke)"
    ensure_io_dir
    local probes=(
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

# 5b. Run every probe in text form.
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

# 6. macOS-specific checks: the lock and semaphore backends must be reported,
#    F_FULLFSYNC must be measured, and F_NOCACHE must not abort io read.
run_macos_specific_checks() {
    step "macOS IPC and I/O checks"
    ensure_io_dir
    local rc=0
    local token=""

    rc=0
    "$BIN" ipc sync --batch-ms 1 --no-color >"$RDIR/ipc-sync-macos.txt" 2>&1 || rc=$?
    [ "$rc" -eq 0 ] || rec_fail "ipc sync macOS text exit=$rc"
    for token in os_unfair_lock dispatch_sem "POSIX sem"; do
        grep -q "$token" "$RDIR/ipc-sync-macos.txt" ||
            rec_fail "ipc sync text missing $token"
    done

    rc=0
    "$BIN" ipc msg --batch-ms 1 --no-color >"$RDIR/ipc-msg-macos.txt" 2>&1 || rc=$?
    [ "$rc" -eq 0 ] || rec_fail "ipc msg macOS text exit=$rc"
    if grep -qi 'error' "$RDIR/ipc-msg-macos.txt"; then
        rec_fail "ipc msg macOS text contains an error"
    fi

    rc=0
    "$BIN" io read --batch-ms 1 --io-dir "$IO_DIR" --no-color \
        >"$RDIR/io-read-macos.txt" 2>&1 || rc=$?
    [ "$rc" -eq 0 ] || rec_fail "io read F_NOCACHE exit=$rc"
    grep -q 'direct' "$RDIR/io-read-macos.txt" ||
        rec_fail "io read text missing the direct path"

    rc=0
    "$BIN" io fsync --batch-ms 1 --io-dir "$IO_DIR" --no-color \
        >"$RDIR/io-fsync-macos.txt" 2>&1 || rc=$?
    [ "$rc" -eq 0 ] || rec_fail "io fsync F_FULLFSYNC exit=$rc"
    grep -q 'F_FULLFSYNC' "$RDIR/io-fsync-macos.txt" ||
        rec_fail "io fsync text missing F_FULLFSYNC"
    grep -qE '^[[:space:]]+fsync[[:space:]]' "$RDIR/io-fsync-macos.txt" ||
        rec_fail "io fsync text missing the plain fsync row"

    rc=0
    "$BIN" io read --batch-ms 1 --io-dir "$IO_DIR" --json \
        >"$RDIR/io-read-macos.json" 2>"$RDIR/io-read-macos.err" || rc=$?
    if [ "$rc" -ne 0 ]; then
        rec_fail "io read macOS JSON exit=$rc"
    else
        validate_json_file "$RDIR/io-read-macos.json" "io read macOS JSON"
        if ! python3 - "$RDIR/io-read-macos.json" <<'PY'
import json
import sys

with open(sys.argv[1], encoding="utf-8") as handle:
    data = json.load(handle)
if not data.get("direct_supported", False):
    print("NOTE: F_NOCACHE direct path reported unsupported", file=sys.stderr)
    sys.exit(1)
PY
        then
            rec_fail "io read direct_supported false"
        fi
    fi

    rc=0
    "$BIN" io fsync --batch-ms 1 --io-dir "$IO_DIR" --json \
        >"$RDIR/io-fsync-macos.json" 2>"$RDIR/io-fsync-macos.err" || rc=$?
    if [ "$rc" -ne 0 ]; then
        rec_fail "io fsync macOS JSON exit=$rc"
    else
        validate_json_file "$RDIR/io-fsync-macos.json" "io fsync macOS JSON"
        if ! python3 - "$RDIR/io-fsync-macos.json" <<'PY'
import json
import sys

with open(sys.argv[1], encoding="utf-8") as handle:
    data = json.load(handle)
if not data.get("datasync_supported", False):
    print("NOTE: F_FULLFSYNC reported unsupported", file=sys.stderr)
    sys.exit(1)
PY
        then
            rec_fail "io fsync datasync_supported false"
        fi
    fi
}

# 7. Validate CSV and JSON output for every subtest.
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

    local probe extra rc expected
    for probe in "${subtests[@]}"; do
        extra="--batch-ms 1 --max-mem 4"
        [ "$probe" = "sys throttle" ] && extra=""
        expected="$(expected_csv_cols "$probe")"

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
            validate_csv_file "$RDIR/p.csv" "$probe CSV" "$expected" "$probe"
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
            validate_csv_file "$RDIR/p.csv" "io $sub --io-dir CSV" 5 "io $sub"
        fi
    done
}

# 8. Exercise the smallest allowed memory budget and a zero batch duration.
run_edge_flags() {
    step "Boundary flags"
    ensure_io_dir
    local probes probe rc

    probes=(
        "mem size" "mem line" "mem assoc" "mem prefetch" "tlb size" "tlb fault"
        "core mlp" "core rob" "dram bw" "dram row" "dram lat" "numa dist" "numa bw"
        "io read" "io fsync"
    )
    for probe in "${probes[@]}"; do
        rc=0
        # shellcheck disable=SC2086
        "$BIN" $probe --max-mem 1 --batch-ms 1 --no-color \
            >"$RDIR/p.out" 2>"$RDIR/p.err" || rc=$?
        [ "$rc" -eq 0 ] || rec_fail "max-mem=1 exit=$rc: $probe"
    done

    probes=("sys freq" "mem size" "mem l1i" "tlb size" "topo falseshare" "io read" "io fsync")
    for probe in "${probes[@]}"; do
        rc=0
        # shellcheck disable=SC2086
        "$BIN" $probe --batch-ms 0 --max-mem 4 --no-color \
            >"$RDIR/p.out" 2>"$RDIR/p.err" || rc=$?
        [ "$rc" -eq 0 ] || rec_fail "batch-ms=0 exit=$rc: $probe"
    done

    for sub in read fsync; do
        rc=0
        "$BIN" io "$sub" --max-mem 1 --batch-ms 1 --io-dir "$IO_DIR" --no-color \
            >"$RDIR/p.out" 2>"$RDIR/p.err" || rc=$?
        [ "$rc" -eq 0 ] || rec_fail "max-mem=1 io $sub --io-dir exit=$rc"
    done
}

# 9. Stress the macOS IPC backends: 50 ipc sync runs and 15 ipc msg runs with a
#    Python-enforced 10 s timeout. This catches dispatch_semaphore/sem_open
#    deadlocks and EXC_BREAKPOINT crashes.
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
    stress_case "ipc-sync" 50 10 ipc sync --batch-ms 1 --json
    stress_case "ipc-msg" 15 10 ipc msg --batch-ms 1 --json
}

# 10. Measure key probes once (wall time and peak RSS) and run five repetitions
#     of the stability set. On Darwin ru_maxrss is in bytes.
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

# 11. Resource budgets.
run_budget() {
    if [ "${RUN_BUDGET:-1}" = "0" ]; then
        log "NOTE: RUN_BUDGET=0, skipping tools/perf/budget.sh"
        return
    fi

    step "Resource budgets"
    if ! RDIR="$RDIR/perf" tools/perf/budget.sh --clean 2>&1 |
        tee "$RDIR/perf-budget.txt"; then
        rec_fail "resource budgets"
    fi
}

# 12. Fail if the run left .latbench-io-* or test_*_capture.* files behind.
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
    log "macOS verification profile: smoke"
    run_env_report
    run_smoke_build
    run_smoke_cli_contract
    run_smoke_auto_formats
    run_smoke_probes
    run_residue_check
}

run_full() {
    log "macOS verification profile: full"
    run_env_report
    run_build_matrix
    run_cli_contract
    run_auto_formats
    run_probes
    run_macos_specific_checks
    run_structured_outputs
    run_edge_flags
    run_stress
    run_perf_diagnostics
    run_budget
    run_residue_check
}

case "$PROFILE" in
smoke) run_smoke ;;
full) run_full ;;
*)
    die "unknown profile: $PROFILE"
    ;;
esac

log "macOS verification finished ($PROFILE): $FAILS failure(s); reports in $RDIR"
[ "$FAILS" -eq 0 ]
