#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0
#
# Verify latbench NUMA handling on hosts that expose fewer than two NUMA nodes.
#
# The harness boots a minimal Alpine LTS initramfs under QEMU with synthetic
# NUMA topologies (2 nodes, 4 nodes, sparse IDs, and a CPU-less node). It runs
# the NUMA tests and probes, validates JSON on the host, and checks graceful
# skipping when mbind/set_mempolicy are denied by seccomp or the process is
# pinned to a single node.
#
# Usage:
#   tools/verify/fake-numa.sh [-h]
#   tools/verify/fake-numa.sh --host
#
# --host runs the same checks directly on a host or VM that already exposes at
# least two active NUMA nodes. Without it, the QEMU fake-NUMA scenarios run.
#
# Environment:
#   ALPINE_NETBOOT_URL  Alpine netboot base URL
#   RDIR                Report directory (default: results/fake-numa)
#   CACHE_DIR           Kernel cache (default: results/.cache/numa-qemu)

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"
cd "$REPO_ROOT"

RDIR="${RDIR:-results/fake-numa}"
CACHE_DIR="${CACHE_DIR:-results/.cache/numa-qemu}"
BIN="./build/bin/latbench"
HELPER_SRC="$SCRIPT_DIR/numa-init.c"
JOBS="$(nproc 2>/dev/null || getconf _NPROCESSORS_ONLN 2>/dev/null || echo 1)"

usage() {
    cat <<'EOF'
Usage: tools/verify/fake-numa.sh [-h] [--host]

Verify NUMA handling with synthetic QEMU topologies.

Options:
  --host      Run against a host or VM that already exposes >= 2 NUMA nodes.
  -h, --help  Show this help message.

Environment:
  ALPINE_NETBOOT_URL  Override the Alpine netboot kernel URL.
  RDIR                Override the report directory.
  CACHE_DIR           Override the kernel cache directory.
EOF
}

case "${1:-}" in
-h | --help)
    usage
    exit 0
    ;;
--host) MODE="host" ;;
"") MODE="qemu" ;;
*)
    echo "error: unknown argument: $1" >&2
    usage >&2
    exit 2
    ;;
esac

if [ "$#" -gt 1 ]; then
    echo "error: unexpected extra arguments" >&2
    usage >&2
    exit 2
fi

mkdir -p "$RDIR"

step() { printf '\n==> %s\n' "$*"; }
die() {
    echo "error: $*" >&2
    exit 1
}

count_numa_nodes() {
    if [ ! -d /sys/devices/system/node ]; then
        echo 0
        return
    fi
    find /sys/devices/system/node -maxdepth 1 -name 'node[0-9]*' 2>/dev/null | wc -l
}

# Host mode: use the machine's real NUMA topology. This is useful on large
# servers and VMs where fake NUMA is unnecessary.
run_host_mode() {
    local node_count n0_cpus

    step "Building and testing latbench on the host"
    make clean && make && make test

    node_count="$(count_numa_nodes)"
    if [ "$node_count" -lt 2 ]; then
        die "host exposes only $node_count NUMA node(s); run without --host for QEMU fake NUMA"
    fi

    step "Running NUMA checks on the host"
    {
        echo "=== Host NUMA topology ==="
        cat /sys/devices/system/node/online
        "$BIN" numa dist --no-color
        "$BIN" numa dist --csv
        "$BIN" numa dist --json | python3 -m json.tool
        "$BIN" numa bw --no-color
        "$BIN" numa bw --threads 1 --no-color
        "$BIN" numa bw --threads 999 --max-mem 8 --no-color 2>&1
        "$BIN" numa bw --thp --max-mem 8 --no-color
        "$BIN" numa bw --csv
        "$BIN" numa bw --json | python3 -m json.tool
        "$BIN" auto --no-color 2>&1
        "$BIN" auto --csv
        "$BIN" auto --json | python3 -m json.tool
        if [ -r /sys/devices/system/node/node0/cpulist ] && command -v taskset >/dev/null 2>&1; then
            n0_cpus="$(cat /sys/devices/system/node/node0/cpulist)"
            echo "=== Constrained to node0 ($n0_cpus) ==="
            taskset -c "$n0_cpus" "$BIN" numa dist --no-color
            taskset -c "$n0_cpus" "$BIN" numa bw --no-color
        fi
    } 2>&1 | tee "$RDIR/host-numa.log"

    step "Host NUMA verification passed"
    echo "Log: $RDIR/host-numa.log"
}

# QEMU mode: build a static bundle and boot it in a minimal initramfs.
run_qemu_mode() {
    local tool base_url kernel tmp ov mode
    local -a accel_args
    local batch_val

    for tool in qemu-system-x86_64 cpio gzip cc make python3; do
        command -v "$tool" >/dev/null 2>&1 || die "required tool not found: $tool"
    done
    command -v curl >/dev/null 2>&1 || command -v wget >/dev/null 2>&1 ||
        die "curl or wget is required to download the Alpine kernel"

    step "Building static latbench and test binaries"
    make clean
    make STATIC=1 LDFLAGS="-static" -j"$JOBS" \
        build/bin/latbench \
        build/bin/tests/rel/platform/test_pal \
        build/bin/tests/rel/core/test_bench \
        build/bin/tests/rel/core/test_auto

    WORK="$(mktemp -d)"
    trap 'rm -rf "$WORK"' EXIT

    step "Compiling the init helper"
    cc -O2 -Wall -Wextra -static "$HELPER_SRC" -o "$WORK/numa_helper"

    mkdir -p "$CACHE_DIR"
    base_url="${ALPINE_NETBOOT_URL:-https://dl-cdn.alpinelinux.org/alpine/latest-stable/releases/x86_64/netboot}"
    kernel="$CACHE_DIR/vmlinuz-lts"
    if [ ! -s "$kernel" ]; then
        step "Downloading the Alpine LTS kernel"
        tmp="$kernel.tmp"
        if command -v curl >/dev/null 2>&1; then
            curl -fL "$base_url/vmlinuz-lts" -o "$tmp"
        else
            wget -q "$base_url/vmlinuz-lts" -O "$tmp"
        fi
        mv "$tmp" "$kernel"
    fi

    # KVM is much faster; TCG keeps the harness usable on machines without
    # /dev/kvm at the cost of longer batch durations.
    if [ -r /dev/kvm ] && [ -w /dev/kvm ]; then
        accel_args=(-enable-kvm -cpu host)
        batch_val="20"
    else
        echo "warning: /dev/kvm is unavailable, falling back to TCG (slower)" >&2
        accel_args=(-accel tcg)
        batch_val="1"
    fi

    make_initrd() {
        local scenario="$1"
        local rootfs="$WORK/ov-$scenario"

        rm -rf "$rootfs"
        mkdir -p "$rootfs/bin" "$rootfs/etc" "$rootfs/proc" "$rootfs/sys" "$rootfs/dev" "$rootfs/tmp"
        cp "$BIN" "$rootfs/bin/latbench"
        cp build/bin/tests/rel/platform/test_pal "$rootfs/bin/test_pal"
        cp build/bin/tests/rel/core/test_bench "$rootfs/bin/test_bench"
        cp build/bin/tests/rel/core/test_auto "$rootfs/bin/test_auto"
        cp "$WORK/numa_helper" "$rootfs/bin/numa_helper"
        cp "$WORK/numa_helper" "$rootfs/init"
        chmod 755 "$rootfs/bin/"* "$rootfs/init"
        printf '%s\n' "$scenario" >"$rootfs/etc/numa_mode"
        printf '%s\n' "$batch_val" >"$rootfs/etc/batch_ms"

        (cd "$rootfs" && find . | cpio -o -H newc --quiet | gzip -1) >"$WORK/initrd-$scenario.img"
    }

    run_vm() {
        local scenario="$1"
        local logfile="$RDIR/$scenario.log"
        shift

        step "Running QEMU scenario: $scenario"
        make_initrd "$scenario"
        qemu-system-x86_64 \
            "${accel_args[@]}" \
            -display none -serial stdio -monitor none -no-reboot \
            -kernel "$kernel" \
            -initrd "$WORK/initrd-$scenario.img" \
            -append "console=ttyS0 quiet panic=-1" \
            "$@" </dev/null | tr -d '\r' | tee "$logfile"

        if ! grep -q "NUMA_EMU_DONE mode=$scenario fails=0" "$logfile"; then
            die "scenario $scenario did not complete cleanly (see $logfile)"
        fi

        python3 - "$logfile" <<'PY'
import json
import sys

for line in open(sys.argv[1]):
    if line.startswith("JSON_LINE_"):
        payload = line.split("=", 1)[1].strip()
        json.loads(payload)
print("JSON validation OK:", sys.argv[1])
PY
    }

    # Scenario 1: two nodes (node 0: CPUs 0-1, node 1: CPUs 2-3), plus seccomp,
    # single-node pinning, and the smallest memory budget.
    run_vm "2node" \
        -smp 4,sockets=2,cores=2 -m 1G \
        -object memory-backend-ram,size=512M,id=m0 \
        -object memory-backend-ram,size=512M,id=m1 \
        -numa node,nodeid=0,cpus=0-1,memdev=m0 \
        -numa node,nodeid=1,cpus=2-3,memdev=m1 \
        -numa dist,src=0,dst=1,val=25

    # Scenario 2: four nodes with a 4x4 distance matrix (4 local cells and
    # 12 remote cells, so the median path must be chosen correctly).
    run_vm "4node" \
        -smp 4,sockets=4,cores=1 -m 1G \
        -object memory-backend-ram,size=256M,id=m0 \
        -object memory-backend-ram,size=256M,id=m1 \
        -object memory-backend-ram,size=256M,id=m2 \
        -object memory-backend-ram,size=256M,id=m3 \
        -numa node,nodeid=0,cpus=0,memdev=m0 \
        -numa node,nodeid=1,cpus=1,memdev=m1 \
        -numa node,nodeid=2,cpus=2,memdev=m2 \
        -numa node,nodeid=3,cpus=3,memdev=m3 \
        -numa dist,src=0,dst=1,val=15 -numa dist,src=0,dst=2,val=25 -numa dist,src=0,dst=3,val=40 \
        -numa dist,src=1,dst=2,val=20 -numa dist,src=1,dst=3,val=35 \
        -numa dist,src=2,dst=3,val=15

    # Scenario 3: sparse node IDs and a CPU-less node (node 0: CPUs 0-1,
    # node 1: no CPUs, node 2: CPUs 2-3).
    run_vm "sparse_cpuless" \
        -smp 4,sockets=2,cores=2 -m 1536M \
        -object memory-backend-ram,size=512M,id=m0 \
        -object memory-backend-ram,size=512M,id=m1 \
        -object memory-backend-ram,size=512M,id=m2 \
        -numa node,nodeid=0,cpus=0-1,memdev=m0 \
        -numa node,nodeid=1,memdev=m1 \
        -numa node,nodeid=2,cpus=2-3,memdev=m2

    step "All fake-NUMA scenarios passed"
    echo "Logs: $RDIR"
}

if [ "$MODE" = "host" ]; then
    run_host_mode
else
    run_qemu_mode
fi
