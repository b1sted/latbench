#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0
#
# Check latbench's deterministic resource budgets.
#
# The measured probes are intentionally heavy: they generate cache misses,
# DRAM traffic, and CPU load. These checks therefore cover the harness, not
# the workload: release binary size, worst stack frame, peak RSS and wall time
# of the compact `auto` profile, and the DRAM worker count.
#
# Usage:
#   tools/perf/budget.sh [-h] [--clean] [--static] [--full]
#
# Environment:
#   RDIR    Report directory (default: results/perf-<host>-<arch>)
#   LIMITS  Budget file (default: tools/perf/limits.env)
#
# Reports are written to $RDIR. The script exits non-zero if a budget fails.

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"
cd "$REPO_ROOT"

HOST_TAG="$(hostname -s 2>/dev/null || echo host)-$(uname -m)"
RDIR="${RDIR:-results/perf-$HOST_TAG}"
LIMITS="${LIMITS:-$SCRIPT_DIR/limits.env}"
BIN="./build/bin/latbench"
FAILS=0
CLEAN=0
STATIC=0
FULL=0

usage() {
    cat <<'EOF'
Usage: tools/perf/budget.sh [-h] [--clean] [--static] [--full]

Check release binary size, stack usage, auto RSS/runtime, and thread limits.

Options:
  -h, --help  Show this help message.
  --clean     Run `make clean` before building.
  --static    Also build STATIC=1 and check the static binary size.
  --full      Also run `auto --max-mem 0` and check runtime and 25% RAM cap.

Environment:
  RDIR        Override the report directory.
  LIMITS      Override the budget file.
EOF
}

while [ "$#" -gt 0 ]; do
    case "$1" in
    -h | --help)
        usage
        exit 0
        ;;
    --clean)
        CLEAN=1
        ;;
    --static)
        STATIC=1
        ;;
    --full)
        FULL=1
        ;;
    *)
        echo "error: unknown argument: $1" >&2
        usage >&2
        exit 2
        ;;
    esac
    shift
done

log() { printf '%s\n' "$*" | tee -a "$RDIR/summary.log"; }
rec_fail() {
    log "FAIL: $*"
    FAILS=$((FAILS + 1))
}
step() { printf '\n==> %s\n' "$*"; }
skip() { log "SKIP: $*"; }
die() {
    echo "error: $*" >&2
    exit 1
}

[ -r "$LIMITS" ] || die "budget file not found: $LIMITS"
# shellcheck disable=SC1090
. "$LIMITS"

for var in \
    LB_BIN_MAX_BYTES LB_STATIC_MAX_BYTES LB_STACK_MAX_BYTES LB_RSS_MAX_KIB \
    LB_AUTO_MAX_SECONDS LB_THREADS_MAX LB_AUTO_MAX_MEM_MB LB_AUTO_BATCH_MS \
    LB_DRAM_MAX_MEM_MB LB_DRAM_THREADS; do
    [ -n "${!var:-}" ] || die "missing $var in $LIMITS"
done

mkdir -p "$RDIR"
: >"$RDIR/summary.log"

step "Environment"
{
    uname -a
    echo "compiler=${CC:-cc}"
    "${CC:-cc}" --version 2>/dev/null | sed -n '1p' || true
    echo "cpus=$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo unknown)"
} >"$RDIR/env.txt" 2>&1

check_le() {
    local label=$1 value=$2 limit=$3 unit=$4

    if [ "$value" -le "$limit" ]; then
        log "PASS: $label = $value $unit <= $limit"
    else
        rec_fail "$label = $value $unit > $limit"
    fi
}

stat_value() {
    sed -n "s/^$1=//p" "$2"
}

# Run a command and record its exit status, wall time, and peak RSS. Python's
# RUSAGE_CHILDREN covers the main process only, which is what a memory budget
# should track; probe children are short-lived by design.
run_measured() {
    local out=$1 err=$2 stats=$3
    shift 3

    python3 - "$out" "$err" "$stats" "$@" <<'PY'
import resource
import subprocess
import sys
import time

out_path, err_path, stats_path = sys.argv[1:4]
cmd = sys.argv[4:]
try:
    with open(out_path, "wb") as out, open(err_path, "wb") as err:
        start = time.monotonic()
        proc = subprocess.run(cmd, stdout=out, stderr=err)
        elapsed = time.monotonic() - start
except OSError as exc:
    print(f"error: cannot run {cmd[0]}: {exc}", file=sys.stderr)
    sys.exit(127)
maxrss = resource.getrusage(resource.RUSAGE_CHILDREN).ru_maxrss
if sys.platform == "darwin":
    maxrss //= 1024
with open(stats_path, "w", encoding="utf-8") as stats:
    stats.write(f"exit={proc.returncode}\n")
    stats.write(f"seconds={elapsed:.3f}\n")
    stats.write(f"maxrss_kib={maxrss}\n")
PY
}

command -v python3 >/dev/null 2>&1 ||
    die "python3 is required to measure peak RSS"

step "Building release binary"
if [ "$CLEAN" -eq 1 ]; then
    make clean
fi
make
[ -x "$BIN" ] || die "release binary not found: $BIN"

step "Binary size"
bin_bytes="$(wc -c <"$BIN" | tr -d '[:space:]')"
{
    echo "path=$BIN"
    echo "bytes=$bin_bytes"
    if command -v size >/dev/null 2>&1; then
        size "$BIN"
    fi
} >"$RDIR/size.txt" 2>&1
check_le "release binary" "$bin_bytes" "$LB_BIN_MAX_BYTES" "bytes"

step "Stack usage"
rm -rf build/obj/stack
if ! make stack-usage >"$RDIR/stack-build.log" 2>&1; then
    rec_fail "stack-usage build failed (see $RDIR/stack-build.log)"
else
    su_files="$(find build/obj/stack -type f -name '*.su' 2>/dev/null | LC_ALL=C sort)"
    if [ -z "$su_files" ]; then
        skip "compiler produced no .su files"
    else
        # shellcheck disable=SC2086
        max_line="$(cat $su_files | awk -F'\t' '
            NF >= 2 {
                size = $2 + 0
                if (size > max) { max = size; where = $1 }
            }
            END { print max + 0, where }
        ')"
        max_bytes="${max_line%% *}"
        max_where="${max_line#* }"
        {
            echo "max_bytes=$max_bytes"
            echo "max_frame=$max_where"
            echo "--- top frames ---"
            # shellcheck disable=SC2086
            cat $su_files | awk -F'\t' 'NF >= 2 { print $2 "\t" $1 }' |
                sort -rn | sed -n '1,20p'
        } >"$RDIR/stack.txt"
        log "max stack frame: $max_bytes bytes ($max_where)"
        check_le "max stack frame" "$max_bytes" "$LB_STACK_MAX_BYTES" "bytes"
    fi
fi

step "Auto runtime and peak RSS"
if ! run_measured "$RDIR/auto.json" "$RDIR/auto.err" "$RDIR/auto.stats" \
    "$BIN" auto --batch-ms "$LB_AUTO_BATCH_MS" --max-mem "$LB_AUTO_MAX_MEM_MB" --json; then
    rec_fail "auto run could not be measured"
else
    auto_exit="$(stat_value exit "$RDIR/auto.stats")"
    auto_seconds="$(stat_value seconds "$RDIR/auto.stats")"
    auto_rss="$(stat_value maxrss_kib "$RDIR/auto.stats")"

    if [ "$auto_exit" -ne 0 ]; then
        rec_fail "auto exit=$auto_exit"
    fi
    if ! python3 -m json.tool "$RDIR/auto.json" >/dev/null 2>&1; then
        rec_fail "auto JSON is invalid"
    fi
    if [ "$auto_rss" -le "$LB_RSS_MAX_KIB" ]; then
        log "PASS: auto peak RSS = $auto_rss KiB <= $LB_RSS_MAX_KIB"
    else
        rec_fail "auto peak RSS = $auto_rss KiB > $LB_RSS_MAX_KIB"
    fi
    if python3 -c 'import sys; sys.exit(0 if float(sys.argv[1]) <= float(sys.argv[2]) else 1)' \
        "$auto_seconds" "$LB_AUTO_MAX_SECONDS"; then
        log "PASS: auto wall time = $auto_seconds s <= $LB_AUTO_MAX_SECONDS"
    else
        rec_fail "auto wall time = $auto_seconds s > $LB_AUTO_MAX_SECONDS"
    fi
fi

step "DRAM worker count"
if ! run_measured "$RDIR/dram.json" "$RDIR/dram.err" "$RDIR/dram.stats" \
    "$BIN" dram bw --batch-ms "$LB_AUTO_BATCH_MS" --max-mem "$LB_DRAM_MAX_MEM_MB" \
    --threads "$LB_DRAM_THREADS" --json; then
    rec_fail "dram bw run could not be measured"
else
    dram_exit="$(stat_value exit "$RDIR/dram.stats")"
    if [ "$dram_exit" -ne 0 ]; then
        rec_fail "dram bw exit=$dram_exit"
    fi
    if ! python3 -m json.tool "$RDIR/dram.json" >/dev/null 2>&1; then
        rec_fail "dram bw JSON is invalid"
    else
        dram_threads="$(python3 -c \
            'import json, sys; print(int(json.load(open(sys.argv[1])).get("mt_threads", 0)))' \
            "$RDIR/dram.json")"
        if [ "$dram_threads" -ge 1 ] && [ "$dram_threads" -le "$LB_THREADS_MAX" ]; then
            log "PASS: dram mt_threads = $dram_threads <= $LB_THREADS_MAX"
        else
            rec_fail "dram mt_threads = $dram_threads outside 1..$LB_THREADS_MAX"
        fi
    fi
fi

if [ "$STATIC" -eq 1 ]; then
    step "Static binary size"
    if [ "$(uname -s)" != "Linux" ]; then
        skip "STATIC=1 is supported only on Linux"
    elif ! {
        make clean && make STATIC=1
    }; then
        rec_fail "static build failed"
    else
        static_bytes="$(wc -c <"$BIN" | tr -d '[:space:]')"
        {
            echo "path=$BIN"
            echo "bytes=$static_bytes"
            if command -v size >/dev/null 2>&1; then
                size "$BIN"
            fi
        } >"$RDIR/static-size.txt" 2>&1
        check_le "static binary" "$static_bytes" "$LB_STATIC_MAX_BYTES" "bytes"
        log "NOTE: $BIN is now the static build; run 'make clean && make' to restore"
    fi
fi

if [ "$FULL" -eq 1 ]; then
    step "Full auto runtime and 25% RAM RSS check"
    if ! run_measured "$RDIR/auto-full.json" "$RDIR/auto-full.err" "$RDIR/auto-full.stats" \
        "$BIN" auto --batch-ms "$LB_AUTO_BATCH_MS" --max-mem 0 --json; then
        rec_fail "full auto run could not be measured"
    else
        full_exit="$(stat_value exit "$RDIR/auto-full.stats")"
        full_seconds="$(stat_value seconds "$RDIR/auto-full.stats")"
        full_rss="$(stat_value maxrss_kib "$RDIR/auto-full.stats")"

        if [ "$full_exit" -ne 0 ]; then
            rec_fail "full auto exit=$full_exit"
        fi
        if ! python3 -m json.tool "$RDIR/auto-full.json" >/dev/null 2>&1; then
            rec_fail "full auto JSON is invalid"
        else
            ram_cap_kib="$(python3 - "$RDIR/auto-full.json" <<'PY'
import json, sys
ram_bytes = int(json.load(open(sys.argv[1])).get("passport", {}).get("cpu_os", {}).get("ram_bytes", 0))
print((ram_bytes // 4 + 67108864) // 1024 if ram_bytes > 0 else 0)
PY
)"
            if [ "$ram_cap_kib" -gt 0 ]; then
                check_le "full auto peak RSS" "$full_rss" "$ram_cap_kib" "KiB"
            fi
        fi
        if python3 -c 'import sys; sys.exit(0 if float(sys.argv[1]) <= float(sys.argv[2]) else 1)' \
            "$full_seconds" "$LB_AUTO_MAX_SECONDS"; then
            log "PASS: full auto wall time = $full_seconds s <= $LB_AUTO_MAX_SECONDS"
        else
            rec_fail "full auto wall time = $full_seconds s > $LB_AUTO_MAX_SECONDS"
        fi
    fi
fi

log "Resource budget check finished: $FAILS failure(s); reports in $RDIR"
[ "$FAILS" -eq 0 ]
