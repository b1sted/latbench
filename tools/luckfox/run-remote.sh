#!/usr/bin/env sh
# SPDX-License-Identifier: GPL-3.0
#
# Verify a latbench bundle on a Luckfox Pico Plus over SSH.
#
# The harness opens one multiplexed SSH connection, uploads the bundle produced
# by tools/luckfox/build.sh, and runs:
#   - the board environment report
#   - every unit test and both selftest variants
#   - the CLI contract (exit codes, stdout/stderr routing)
#   - auto in text, CSV, and JSON form
#   - every probe in text form
#   - every subtest in CSV and JSON form
#   - the --max-mem 1 and --batch-ms 0 boundary cases
#
# Reports are written to results/luckfox on the host; the remote scratch
# directory is removed on exit.
#
# Usage:
#   tools/luckfox/run-remote.sh [user@host]
#
# Environment:
#   TARGET          SSH target (default: root@172.32.0.93)
#   BUNDLE          Local bundle directory (default: results/luckfox-bundle)
#   RDIR            Report directory (default: results/luckfox)
#   RWORK           Remote scratch directory (default: /userdata/lb_run)
#   SSH_PORT        SSH port (optional)
#   CONTROL_PERSIST SSH control socket lifetime in seconds (default: 300)

set -eu

SCRIPT_DIR=$(CDPATH='' cd "$(dirname "$0")" && pwd)
REPO_ROOT=$(CDPATH='' cd "$SCRIPT_DIR/../.." && pwd)
cd "$REPO_ROOT"

TARGET="${TARGET:-root@172.32.0.93}"
BUNDLE="${BUNDLE:-results/luckfox-bundle}"
RDIR="${RDIR:-results/luckfox}"
RWORK="${RWORK:-/userdata/lb_run}"
SSH_PORT="${SSH_PORT:-}"
CONTROL_PERSIST="${CONTROL_PERSIST:-300}"
SOCK="/tmp/ssh-luckfox-$$"
ESC="$(printf '\033')"
FAILS=0
CHANNEL_OPEN=0

usage() {
    cat <<'EOF'
Usage: tools/luckfox/run-remote.sh [-h] [user@host]

Upload the Luckfox bundle and run the full verification suite over SSH.

Options:
  -h, --help  Show this help message.

Environment:
  TARGET          SSH target (default: root@172.32.0.93).
  BUNDLE          Local bundle directory (default: results/luckfox-bundle).
  RDIR            Report directory (default: results/luckfox).
  RWORK           Remote scratch directory (default: /userdata/lb_run).
  SSH_PORT        SSH port.
  CONTROL_PERSIST SSH control socket lifetime in seconds.
EOF
}

case "${1:-}" in
-h | --help)
    usage
    exit 0
    ;;
"") ;;
-*)
    echo "error: unknown option: $1" >&2
    usage >&2
    exit 2
    ;;
*) TARGET="$1" ;;
esac

if [ "$#" -gt 1 ]; then
    echo "error: unexpected extra arguments" >&2
    usage >&2
    exit 2
fi

log() { printf '%s\n' "$*" | tee -a "$RDIR/summary.log"; }
rec_fail() {
    log "FAIL: $*"
    FAILS=$((FAILS + 1))
}
step() { printf '\n==> %s\n' "$*"; }
die() {
    echo "error: $*" >&2
    exit 1
}

# Expand the literal $RWORK placeholder used in probe lists for the remote shell.
expand_rwork() {
    case "$1" in
    *'$RWORK'*)
        printf '%s%s%s\n' "${1%%\$RWORK*}" "$RWORK" "${1#*\$RWORK}"
        ;;
    *) printf '%s\n' "$1" ;;
    esac
}

ssh_cmd() {
    if [ -n "$SSH_PORT" ]; then
        ssh -p "$SSH_PORT" "$@"
    else
        ssh "$@"
    fi
}

scp_cmd() {
    if [ -n "$SSH_PORT" ]; then
        scp -P "$SSH_PORT" "$@"
    else
        scp "$@"
    fi
}

remote() { ssh_cmd -n -S "$SOCK" "$TARGET" "$@"; }
copy_to_remote() { scp_cmd -o ControlPath="$SOCK" "$1" "$TARGET:$2" >/dev/null; }

cleanup() {
    if [ "$CHANNEL_OPEN" -eq 1 ]; then
        remote "rm -rf '$RWORK'" >/dev/null 2>&1 || true
        ssh_cmd -S "$SOCK" -O exit "$TARGET" >/dev/null 2>&1 || true
    fi
    rm -f "$SOCK"
}
trap cleanup EXIT

open_channel() {
    step "Connecting to $TARGET"
    ssh_cmd -M -f -N -o ControlPersist="$CONTROL_PERSIST" -S "$SOCK" "$TARGET"
    CHANNEL_OPEN=1
    remote "rm -rf /tmp/luckfox-bundle '$RWORK' && mkdir -p '$RWORK'"
}

collect_environment() {
    step "Collecting board environment"
    remote '
        command -v textfetch >/dev/null 2>&1 && (textfetch --no-color 2>/dev/null || textfetch || true)
        uname -a
        cat /proc/cpuinfo || true
        free -m 2>/dev/null || head -n 5 /proc/meminfo
        df -h
        cat /proc/swaps 2>/dev/null || true
    ' >"$RDIR/env.txt" 2>&1 || rec_fail "environment report"
}

run_unit_tests() {
    step "Running unit tests"
    : >"$RDIR/unit-tests.txt"

    found=0
    for t in "$BUNDLE"/tests/test_*; do
        [ -f "$t" ] || continue
        found=1
        name="$(basename "$t")"
        printf '=== RUN %s ===\n' "$name" >>"$RDIR/unit-tests.txt"
        copy_to_remote "$t" "$RWORK/$name"
        remote "cd '$RWORK' && chmod +x './$name' && './$name'; rc=\$?; rm -f './$name' test_*_capture.*; exit \$rc" \
            >>"$RDIR/unit-tests.txt" 2>&1 || rec_fail "unit test $name"
    done

    [ "$found" -eq 1 ] || die "no test binaries found in $BUNDLE/tests"
}

run_selftests() {
    step "Running selftests"
    copy_to_remote "$BUNDLE/latbench-o3" "$RWORK/latbench-o3"
    remote "cd '$RWORK' && chmod +x ./latbench-o3 && ./latbench-o3 selftest; rc=\$?; rm -f ./latbench-o3; exit \$rc" \
        >"$RDIR/selftest-o3.txt" 2>&1 || rec_fail "selftest -O3"

    copy_to_remote "$BUNDLE/latbench" "$RWORK/latbench"
    remote "chmod +x '$RWORK/latbench'"

    remote "'$RWORK/latbench' selftest && '$RWORK/latbench' selftest --no-timing" \
        >"$RDIR/selftest-o2.txt" 2>&1 || rec_fail "selftest -O2"

    remote "'$RWORK/latbench' -V" >"$RDIR/version.txt"
    remote "'$RWORK/latbench' >/dev/null" || rec_fail "bare latbench"

    for mod in sys mem tlb core branch dram topo os numa ipc io; do
        remote "'$RWORK/latbench' '$mod' --help >/dev/null" || rec_fail "help $mod"
    done
}

run_cli_contract() {
    step "Checking the CLI contract"
    while IFS= read -r bad; do
        [ -n "$bad" ] || continue
        rc=0
        out="$(remote "'$RWORK/latbench' $bad" 2>"$RDIR/cli.err")" || rc=$?
        [ "$rc" -eq 2 ] || rec_fail "exit $rc (expected 2): $bad"
        [ -z "$out" ] || rec_fail "stdout not empty on exit 2: $bad"
        [ -s "$RDIR/cli.err" ] || rec_fail "stderr empty on exit 2: $bad"
    done <<'EOF'
--unknown-flag
nonexistent_module
sys info --cpu -1
sys info --qos invalid
auto --csv --json
auto --mode cas
numa dist --threads 2
dram bw --threads 0
sys info --no-timing
mem size --io-dir /tmp
io read --io-dir
auto --io-dir /tmp
io read --io-dir ""
EOF
    rm -f "$RDIR/cli.err"
}

run_auto_formats() {
    step "Running auto in text, CSV, and JSON form"
    remote "'$RWORK/latbench' auto --no-color" >"$RDIR/auto.txt" 2>&1 || rec_fail "auto TTY"
    remote "'$RWORK/latbench' auto --csv" >"$RDIR/auto.csv" 2>"$RDIR/auto-csv.err" || rec_fail "auto CSV"
    remote "'$RWORK/latbench' auto --json" >"$RDIR/auto.json" 2>"$RDIR/auto-json.err" || rec_fail "auto JSON"
    python3 -m json.tool "$RDIR/auto.json" >/dev/null 2>&1 || rec_fail "auto.json invalid"
    if grep -q "$ESC" "$RDIR/auto.csv" "$RDIR/auto.json"; then
        rec_fail "ANSI leaked in auto CSV/JSON"
    fi
}

run_probes() {
    step "Running probes in text form"
    : >"$RDIR/probes.txt"
    while IFS= read -r probe; do
        [ -n "$probe" ] || continue
        probe_cmd="$(expand_rwork "$probe")"
        echo "=== latbench $probe_cmd ===" >>"$RDIR/probes.txt"
        rc=0
        remote "'$RWORK/latbench' $probe_cmd --no-color" >"$RDIR/p.out" 2>"$RDIR/p.err" || rc=$?
        cat "$RDIR/p.out" >>"$RDIR/probes.txt"
        if [ -s "$RDIR/p.err" ]; then
            {
                echo "--- stderr ---"
                cat "$RDIR/p.err"
            } >>"$RDIR/probes.txt"
        fi
        [ "$rc" -eq 0 ] || rec_fail "probe exit=$rc: $probe_cmd"
    done <<'EOF'
sys info
sys info --qos perf
sys info --cpu 0
sys info --cpu 9999
sys timer
sys freq
sys throttle
mem size
mem size --write
mem line
mem assoc
mem prefetch
mem l1i
tlb size
tlb fault
core ilp
core mlp
core align
core stlf
core op
core rob
branch hist
branch rsb
branch btb
dram bw
dram bw --threads 1
dram row
dram lat
topo atomic
topo falseshare
topo pingpong --mode flag
topo pingpong --mode cas
numa dist
numa bw
os syscall
os ctx
os ctx --mode thread
os ctx --mode proc
os wakeup
os shootdown
os fork
os sig
os sleep
os swap
os sched
ipc sync
ipc msg
io read
io fsync
io read --io-dir $RWORK
io fsync --io-dir $RWORK
EOF
}

run_structured_outputs() {
    step "Running probes in CSV and JSON form"
    while IFS= read -r probe; do
        [ -n "$probe" ] || continue
        probe_cmd="$(expand_rwork "$probe")"
        extra="--batch-ms 1 --max-mem 4"
        [ "$probe" = "sys throttle" ] && extra=""

        rc=0
        remote "'$RWORK/latbench' $probe_cmd $extra --json" >"$RDIR/p.json" 2>"$RDIR/p.err" || rc=$?
        [ "$rc" -eq 0 ] || rec_fail "JSON exit=$rc: $probe_cmd"
        python3 -m json.tool "$RDIR/p.json" >/dev/null 2>&1 || rec_fail "JSON invalid: $probe_cmd"
        if grep -q "$ESC" "$RDIR/p.json"; then
            rec_fail "JSON ANSI leak: $probe_cmd"
        fi

        rc=0
        remote "'$RWORK/latbench' $probe_cmd $extra --csv" >"$RDIR/p.csv" 2>"$RDIR/p.err" || rc=$?
        [ "$rc" -eq 0 ] || rec_fail "CSV exit=$rc: $probe_cmd"
        if [ ! -s "$RDIR/p.csv" ]; then
            case "$probe" in
            topo\ falseshare* | topo\ pingpong*)
                log "NOTE: empty CSV on 1-CPU skip (known bench_topo.c behavior): $probe_cmd"
                ;;
            *) rec_fail "CSV empty: $probe_cmd" ;;
            esac
        fi
        if grep -q "$ESC" "$RDIR/p.csv"; then
            rec_fail "CSV ANSI leak: $probe_cmd"
        fi
    done <<'EOF'
sys info
sys timer
sys freq
sys throttle
mem size
mem line
mem assoc
mem prefetch
mem l1i
tlb size
tlb fault
core ilp
core mlp
core align
core stlf
core op
core rob
branch hist
branch rsb
branch btb
dram bw
dram row
dram lat
topo atomic
topo falseshare
topo pingpong
numa dist
numa bw
os syscall
os ctx
os wakeup
os shootdown
os fork
os sig
os sleep
os swap
os sched
ipc sync
ipc msg
io read
io fsync
io read --io-dir $RWORK
io fsync --io-dir $RWORK
EOF
}

run_edge_flags() {
    step "Checking boundary flags"
    for probe in "mem size" "dram bw" "dram lat" "core rob" "tlb fault" "auto"; do
        remote "'$RWORK/latbench' $probe --max-mem 1 --batch-ms 1 --no-color >/dev/null" \
            2>>"$RDIR/edges.err" || rec_fail "max-mem=1: $probe"
    done
    for probe in "sys freq" "mem size" "mem l1i" "tlb size"; do
        remote "'$RWORK/latbench' $probe --batch-ms 0 --max-mem 4 --no-color >/dev/null" \
            2>>"$RDIR/edges.err" || rec_fail "batch-ms=0: $probe"
    done
}

main() {
    mkdir -p "$RDIR"

    [ -d "$BUNDLE" ] || die "bundle directory not found: $BUNDLE"
    [ -x "$BUNDLE/latbench" ] || die "missing executable: $BUNDLE/latbench (run tools/luckfox/build.sh)"
    [ -x "$BUNDLE/latbench-o3" ] || die "missing executable: $BUNDLE/latbench-o3 (run tools/luckfox/build.sh)"
    for tool in ssh scp python3; do
        command -v "$tool" >/dev/null 2>&1 || die "required tool not found: $tool"
    done

    open_channel
    collect_environment
    run_unit_tests
    run_selftests
    run_cli_contract
    run_auto_formats
    run_probes
    run_structured_outputs
    run_edge_flags

    rm -f "$RDIR/p.out" "$RDIR/p.err" "$RDIR/p.json" "$RDIR/p.csv"
    log "Luckfox verification finished: $FAILS failure(s); reports in $RDIR"
    [ "$FAILS" -eq 0 ]
}

main
