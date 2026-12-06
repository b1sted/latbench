#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0
#
# Developer-only sampling profiles for latbench.
#
# This is not a CI gate. The measured probes intentionally generate cache
# misses and DRAM traffic, so a profile of `auto` is dominated by the workload
# itself. Use it to inspect setup/teardown, statistics, and formatting paths,
# or to understand a specific probe. Never "optimise" a measurement loop just
# because it tops the profile: that changes what latbench measures.
#
# Usage:
#   tools/perf/profile.sh [--perf] [--stat] [--massif] [--all] [-- <probe...>]
#
# Examples:
#   tools/perf/profile.sh
#   tools/perf/profile.sh --stat -- dram bw --threads 4 --max-mem 8
#   tools/perf/profile.sh --massif -- selftest --no-timing
#
# Environment:
#   RDIR  Report directory (default: results/perf-<host>-<arch>)
#
# Reports are written under $RDIR/profiles/. The script exits non-zero if a
# requested profiler is missing or fails.

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"
cd "$REPO_ROOT"

HOST_TAG="$(hostname -s 2>/dev/null || echo host)-$(uname -m)"
RDIR="${RDIR:-results/perf-$HOST_TAG}"
PROFILE_DIR="$RDIR/profiles"
PROF_BIN="./build/bin/latbench-prof"
FAILS=0
SKIPS=0
DO_PERF=0
DO_STAT=0
DO_MASSIF=0
MODE_SET=0
TARGET=()

usage() {
    cat <<'EOF'
Usage: tools/perf/profile.sh [options] [-- <probe...>]

Options:
  -h, --help  Show this help message.
  --perf      Record a sampling profile with `perf record` (default).
  --stat      Print hardware counters with `perf stat`.
  --massif    Record a heap profile with Valgrind Massif.
  --all       Run all available profilers.

The default target is `auto --batch-ms 1 --max-mem 4 --json`.

Environment:
  RDIR        Override the report directory.
EOF
}

step() { printf '\n==> %s\n' "$*"; }
log() { printf '%s\n' "$*"; }
skip() { log "SKIP: $*"; }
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
    --perf)
        DO_PERF=1
        MODE_SET=1
        ;;
    --stat)
        DO_STAT=1
        MODE_SET=1
        ;;
    --massif)
        DO_MASSIF=1
        MODE_SET=1
        ;;
    --all)
        DO_PERF=1
        DO_STAT=1
        DO_MASSIF=1
        MODE_SET=1
        ;;
    --)
        shift
        TARGET=("$@")
        break
        ;;
    *)
        echo "error: unknown argument: $1" >&2
        usage >&2
        exit 2
        ;;
    esac
    shift
done

if [ "$MODE_SET" -eq 0 ]; then
    DO_PERF=1
fi
if [ "${#TARGET[@]}" -eq 0 ]; then
    TARGET=(auto --batch-ms 1 --max-mem 4 --json)
fi

mkdir -p "$PROFILE_DIR"

step "Building profiling binary (-O2 -g -fno-omit-frame-pointer)"
make prof
[ -x "$PROF_BIN" ] || die "profiling binary not found: $PROF_BIN"

run_perf_record() {
    local data="$PROFILE_DIR/perf.data"
    local err_file="$PROFILE_DIR/perf-record.err"

    if ! command -v perf >/dev/null 2>&1; then
        skip "perf not found"
        printf 'SKIP: perf not found\n' >"$PROFILE_DIR/perf-report.txt"
        return 2
    fi
    rm -f "$data"
    log "perf record -> $data"
    if ! perf record --call-graph fp -o "$data" -- \
        "$PROF_BIN" "${TARGET[@]}" \
        >"$PROFILE_DIR/perf-record.out" 2>"$err_file"; then
        if grep -qiE 'permission|paranoid|not permitted|not supported|no supported events|unable to find pmu|bad event or pmu|event syntax error|no PMU|sys_perf_event_open|cannot find metric|failure to read' \
            "$err_file"; then
            log "hint: check kernel.perf_event_paranoid (try 1) or run with more privileges"
            printf 'SKIP: perf record unavailable on this host\n' \
                >"$PROFILE_DIR/perf-report.txt"
            return 2
        fi
        log "perf record failed; see $err_file"
        return 1
    fi
    perf report --stdio --no-children -i "$data" \
        >"$PROFILE_DIR/perf-report.txt" 2>&1 || true
    log "perf report -> $PROFILE_DIR/perf-report.txt"
}

# A successful `perf stat` can still contain only "<not supported>" event
# lines, for example on arm64 hosts without a usable PMU. Ignore the elapsed
# time summary and require at least one numeric counter value.
perf_stat_has_numeric_counter() {
    awk '
        /^[[:space:]]*$/ { next }
        /Performance counter stats/ { next }
        /seconds (time elapsed|user|sys)/ { next }
        /^[[:space:]]*[0-9][0-9,.]*[[:space:]]/ { found = 1; exit }
        END { exit(found ? 0 : 1) }
    ' "$1"
}

# Environment failures are not latbench failures.  Keep this list in sync with
# the errors emitted by older and newer perf versions.  In particular, some
# arm64 guests fail before the target starts with "Cannot find metric or group
# `Default'" even for a plain `perf stat`.
perf_stat_environment_error() {
    grep -qiE 'permission|paranoid|not permitted|not supported|no supported events|unable to find pmu|bad event or pmu|event syntax error|access to performance monitoring|no PMU|sys_perf_event_open|cannot find metric|failure to read' \
        "$1"
}

# Run one perf-stat attempt.  Return 0 when the attempt produced at least one
# numeric counter, 3 when perf succeeded but exposed only unsupported counters,
# and 1 for a hard failure.
perf_stat_attempt() {
    local out=$1

    shift
    if perf stat "$@" -- "$PROF_BIN" "${TARGET[@]}" >/dev/null 2>"$out"; then
        if perf_stat_has_numeric_counter "$out"; then
            return 0
        fi
        return 3
    fi
    return 1
}

run_perf_stat() {
    local out="$PROFILE_DIR/perf-stat.txt"
    local attempts="$PROFILE_DIR/perf-stat-attempts.txt"
    local attempt="$PROFILE_DIR/perf-stat-attempt.txt"
    local tmp="$out.tmp"
    local saw_success=0
    local saw_env_error=0
    local saw_hard_error=0
    local rc=0

    if ! command -v perf >/dev/null 2>&1; then
        skip "perf not found"
        printf 'SKIP: perf not found\n' >"$out"
        return 2
    fi
    log "perf stat -> $out"
    : >"$out"
    : >"$attempts"

    # 1. Rich default counters.  This is the best report when the host exposes
    #    the full PMU, but some virtualized hosts reject the default metric
    #    group before the target even starts.
    rc=0
    perf_stat_attempt "$attempt" -d || rc=$?
    if [ "$rc" -eq 0 ]; then
        cp "$attempt" "$out"
        rm -f "$attempt"
        log "perf stat report -> $out"
        return 0
    fi
    [ "$rc" -eq 3 ] && saw_success=1
    if [ "$rc" -eq 1 ]; then
        if perf_stat_environment_error "$attempt"; then
            saw_env_error=1
        else
            saw_hard_error=1
        fi
    fi
    { echo "==> perf stat -d"; cat "$attempt"; echo; } >>"$attempts"
    if [ "$rc" -eq 1 ]; then
        log "perf stat -d failed, retrying with explicit generic events"
    else
        log "perf stat -d produced no numeric counters, retrying with explicit generic events"
    fi

    # 2. Explicit generic events avoid perf's "Default" metric group, which is
    #    the failure mode on some arm64 guests.  One unsupported event must not
    #    hide the counters that do work.
    rc=0
    perf_stat_attempt "$attempt" \
        -e cycles,instructions,branches,branch-misses,cache-misses || rc=$?
    if [ "$rc" -eq 0 ]; then
        cp "$attempt" "$out"
        rm -f "$attempt"
        log "perf stat report -> $out"
        return 0
    fi
    [ "$rc" -eq 3 ] && saw_success=1
    if [ "$rc" -eq 1 ]; then
        if perf_stat_environment_error "$attempt"; then
            saw_env_error=1
        else
            saw_hard_error=1
        fi
    fi
    { echo "==> perf stat -e cycles,instructions,branches,branch-misses,cache-misses"; cat "$attempt"; echo; } >>"$attempts"
    if [ "$rc" -eq 1 ]; then
        log "perf stat -e generic failed, retrying with -e cycles"
    else
        log "perf stat -e generic produced no numeric counters, retrying with -e cycles"
    fi

    # 3. Minimal fallback: cycles alone is the most widely available counter.
    rc=0
    perf_stat_attempt "$attempt" -e cycles || rc=$?
    if [ "$rc" -eq 0 ]; then
        cp "$attempt" "$out"
        rm -f "$attempt"
        log "perf stat report -> $out"
        return 0
    fi
    [ "$rc" -eq 3 ] && saw_success=1
    if [ "$rc" -eq 1 ]; then
        if perf_stat_environment_error "$attempt"; then
            saw_env_error=1
        else
            saw_hard_error=1
        fi
    fi
    { echo "==> perf stat -e cycles"; cat "$attempt"; echo; } >>"$attempts"

    # No attempt produced numeric counters.  Keep every attempt in the report
    # for diagnosis, then classify the result.  A hard failure in any attempt
    # wins over a skip classification, so a real target crash cannot hide
    # behind a missing metric group or an unsupported counter.
    cat "$attempts" >"$out"
    rm -f "$attempt"
    if [ "$saw_hard_error" -eq 1 ]; then
        log "perf stat failed; see $out"
        return 1
    fi
    if [ "$saw_success" -eq 1 ]; then
        {
            echo "SKIP: perf stat unsupported on this host"
            cat "$out"
        } >"$tmp"
        mv "$tmp" "$out"
        skip "perf stat unsupported (no numeric counters)"
        return 2
    fi
    if [ "$saw_env_error" -eq 1 ]; then
        {
            echo "SKIP: perf stat unavailable on this host"
            cat "$out"
        } >"$tmp"
        mv "$tmp" "$out"
        skip "perf stat unavailable (PMU/permissions)"
        return 2
    fi
    log "perf stat failed; see $out"
    return 1
}

run_massif() {
    local data="$PROFILE_DIR/massif.out"

    if ! command -v valgrind >/dev/null 2>&1; then
        skip "valgrind not found"
        printf 'SKIP: valgrind not found\n' >"$PROFILE_DIR/massif.txt"
        return 2
    fi
    rm -f "$data"
    log "massif -> $data"
    if ! valgrind --tool=massif --massif-out-file="$data" -- \
        "$PROF_BIN" "${TARGET[@]}" \
        >"$PROFILE_DIR/massif.out.txt" 2>"$PROFILE_DIR/massif.err"; then
        log "massif failed; see $PROFILE_DIR/massif.err"
        return 1
    fi
    if command -v ms_print >/dev/null 2>&1; then
        ms_print "$data" >"$PROFILE_DIR/massif.txt" 2>&1 || true
        log "massif report -> $PROFILE_DIR/massif.txt"
    else
        log "ms_print not found; raw massif data is in $data"
    fi
}

if [ "$DO_PERF" -eq 1 ]; then
    step "Sampling profile"
    rc=0
    run_perf_record || rc=$?
    case "$rc" in
    0) ;;
    2) SKIPS=$((SKIPS + 1)) ;;
    *) FAILS=$((FAILS + 1)) ;;
    esac
fi
if [ "$DO_STAT" -eq 1 ]; then
    step "Hardware counters"
    rc=0
    run_perf_stat || rc=$?
    case "$rc" in
    0) ;;
    2) SKIPS=$((SKIPS + 1)) ;;
    *) FAILS=$((FAILS + 1)) ;;
    esac
fi
if [ "$DO_MASSIF" -eq 1 ]; then
    step "Heap profile"
    rc=0
    run_massif || rc=$?
    case "$rc" in
    0) ;;
    2) SKIPS=$((SKIPS + 1)) ;;
    *) FAILS=$((FAILS + 1)) ;;
    esac
fi

log "Profiling finished: $FAILS failure(s), $SKIPS skipped; reports in $PROFILE_DIR"
[ "$FAILS" -eq 0 ]
