#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0
#
# Verify latbench on the current Linux host.
#
# The harness collects machine details, runs the full build/test matrix
# (style, lint, -O3, static, Clang, GCC, ASan/UBSan), exercises the CLI
# contract, and runs every benchmark probe in text, CSV, and JSON form.
# It also covers heterogeneous CPU clusters, taskset pinning, and multi-node
# NUMA checks when the host exposes them.
#
# Usage:
#   tools/verify/linux.sh [-h]
#
# Environment:
#   RDIR        Report directory (default: results/linux-<host>-<arch>)
#   RUN_BUDGET  Set to 0 to skip the resource budget checks (default: 1)
#
# Reports are written to $RDIR. The script exits non-zero if any check fails.

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"
cd "$REPO_ROOT"

HOST_TAG="$(hostname -s 2>/dev/null || echo linux)-$(uname -m)"
RDIR="${RDIR:-results/linux-$HOST_TAG}"
BIN="./build/bin/latbench"
ESC="$(printf '\033')"
FAILS=0

usage() {
    cat <<'EOF'
Usage: tools/verify/linux.sh [-h]

Verify latbench on the current Linux host and write reports to results/.

Options:
  -h, --help  Show this help message.

Environment:
  RDIR        Override the report directory.
  RUN_BUDGET  Set to 0 to skip resource budget checks (default: 1).
EOF
}

case "${1:-}" in
-h | --help)
    usage
    exit 0
    ;;
"") ;;
*)
    echo "error: unknown argument: $1" >&2
    usage >&2
    exit 2
    ;;
esac

mkdir -p "$RDIR"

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

for tool in make python3; do
    command -v "$tool" >/dev/null 2>&1 || die "required tool not found: $tool"
done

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
        echo "=== compilers ==="
        gcc --version 2>/dev/null | head -n 1 || true
        clang --version 2>/dev/null | head -n 1 || true
    } | tee "$RDIR/env.txt"
}

# 2. Run the build and sanitizer matrix. Build failures stop the harness
#    immediately because later checks would be meaningless.
run_build_matrix() {
    step "Style checks and linters"
    make style-check | tee "$RDIR/build.txt"

    if command -v clang-format >/dev/null 2>&1; then
        make format-check | tee -a "$RDIR/build.txt"
    else
        echo "format-check: clang-format not installed, skipping" | tee -a "$RDIR/build.txt"
    fi

    if command -v clang-format >/dev/null 2>&1 &&
        { command -v clang-tidy >/dev/null 2>&1 || command -v cppcheck >/dev/null 2>&1; }; then
        make lint 2>&1 | tee "$RDIR/lint.txt"
    else
        echo "lint: clang-format plus clang-tidy or cppcheck required, skipping" |
            tee -a "$RDIR/build.txt"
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

    step "AddressSanitizer and UndefinedBehaviorSanitizer"
    make leaks 2>&1 | tee "$RDIR/leaks.txt"

    local asan_opts="detect_leaks=1"
    if ASAN_OPTIONS=detect_leaks=1 ./build/bin/latbench-asan -V 2>&1 >/dev/null |
        grep -q "detect_leaks is not supported"; then
        asan_opts="detect_leaks=0"
    fi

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
}

# 3. Validate the CLI contract: successful paths exit 0, invalid usage exits 2
#    with an empty stdout and a non-empty stderr.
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

# 4. Check auto output in all three formats and a few warning/edge flags.
run_auto_formats() {
    step "Auto calibration output"
    "$BIN" auto --no-color 2>&1 | tee "$RDIR/auto.txt"
    "$BIN" auto --csv >"$RDIR/auto.csv" 2>"$RDIR/auto-csv.err"
    "$BIN" auto --json >"$RDIR/auto.json" 2>"$RDIR/auto-json.err"
    python3 -m json.tool "$RDIR/auto.json" >/dev/null || rec_fail "auto.json invalid"
    if grep -q "$ESC" "$RDIR/auto.csv" "$RDIR/auto.json"; then
        rec_fail "ANSI leaked in auto CSV/JSON"
    fi
    if grep -qE 'auto: |Passport:' "$RDIR/auto.csv" "$RDIR/auto.json"; then
        rec_fail "prose leaked in auto CSV/JSON"
    fi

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

# 6. Run every probe in text form and fail on non-zero exits.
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
        elif ! python3 -c 'import json, math, sys
d = json.load(open(sys.argv[1]))
def chk(v):
    if isinstance(v, float) and (math.isnan(v) or math.isinf(v)): raise ValueError("NaN/Inf")
    if isinstance(v, dict): [chk(x) for x in v.values()]
    elif isinstance(v, list): [chk(x) for x in v]
chk(d)' "$RDIR/p.json" 2>/dev/null; then
            rec_fail "JSON invalid: $probe"
        elif grep -q "$ESC" "$RDIR/p.json"; then
            rec_fail "JSON ANSI leak: $probe"
        fi

        rc=0
        # shellcheck disable=SC2086
        "$BIN" $probe $extra --csv >"$RDIR/p.csv" 2>"$RDIR/p.err" || rc=$?
        if [ "$rc" -ne 0 ]; then
            rec_fail "CSV exit=$rc: $probe"
        elif [ ! -s "$RDIR/p.csv" ]; then
            rec_fail "CSV empty: $probe"
        elif grep -q "$ESC" "$RDIR/p.csv"; then
            rec_fail "CSV ANSI leak: $probe"
        fi
    done
}

# 8. Exercise the smallest allowed memory budget and a zero batch duration.
run_edge_flags() {
    step "Boundary flags"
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

# 10. Check deterministic resource ceilings: binary size, worst stack frame,
#     auto RSS/runtime, and the DRAM worker count.
run_resource_budget() {
    step "Resource budgets"
    if [ "${RUN_BUDGET:-1}" = "0" ]; then
        log "NOTE: RUN_BUDGET=0, skipping resource budgets"
        return
    fi
    if ! RDIR="$RDIR/perf" tools/perf/budget.sh 2>&1 | tee "$RDIR/perf-budget.txt"; then
        rec_fail "resource budgets"
    fi
}

run_env_report
run_build_matrix
run_cli_contract
run_auto_formats
run_cluster_checks
run_probes
run_structured_outputs
run_edge_flags
run_taskset_and_numa
run_resource_budget

rm -f "$RDIR/p.out" "$RDIR/p.err" "$RDIR/p.json" "$RDIR/p.csv"
log "Linux verification finished: $FAILS failure(s); reports in $RDIR"
[ "$FAILS" -eq 0 ]
