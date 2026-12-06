#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0
#
# Regression test for tools/verify/summarize_quality.py.
#
# It checks the stable/advisory split, the noisy/suspect/not_detected counts,
# and the missing-metadata path used by the verification harnesses.  The test
# uses small synthetic auto JSON files, so it does not run any benchmarks.

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
HELPER="$SCRIPT_DIR/summarize_quality.py"
TMP_ROOT="$(mktemp -d "${TMPDIR:-/tmp}/latbench-quality-test.XXXXXX")"
trap 'rm -rf "$TMP_ROOT"' EXIT

python3 - "$TMP_ROOT" <<'PY'
import copy
import json
import pathlib
import sys

root = pathlib.Path(sys.argv[1])
base = {
    "passport": {
        "cache_tlb": {"coherence_line_bytes": 64},
        "os": {"syscall_ns": 250.0, "ctx_thread_us": 3.0, "ctx_proc_us": 4.0},
    },
    "measurement": {"drift_warnings": 0, "virtualized": True},
    "quality": {
        "l1d": {"status": "ok", "reason": "measured"},
        "l1i": {"status": "not_detected", "reason": "flat_or_noisy"},
        "l2": {"status": "ok", "reason": "measured"},
        "l3": {"status": "noisy", "reason": "dvfs_drift"},
        "ram": {"status": "ok", "reason": "measured"},
        "dram_bw": {"status": "ok", "reason": "measured"},
        "dram_row": {"status": "ok", "reason": "measured"},
        "rob": {"status": "suspect", "reason": "differs_gt_2x"},
        "rsb": {"status": "ok", "reason": "measured"},
        "btb": {"status": "ok", "reason": "measured"},
    },
}


def write(name, data):
    (root / name).write_text(json.dumps(data), encoding="utf-8")


write("base.json", base)

arm64 = copy.deepcopy(base)
arm64["quality"]["l1d"] = {"status": "noisy", "reason": "dvfs_drift"}
arm64["quality"]["l2"] = {"status": "suspect", "reason": "differs_gt_2x_L2_hint"}
write("arm64-advisory.json", arm64)

stable_failure = copy.deepcopy(base)
stable_failure["measurement"]["virtualized"] = False
stable_failure["quality"]["l1d"] = {"status": "noisy", "reason": "dvfs_drift"}
write("stable-failure.json", stable_failure)

virtualized_dvfs = copy.deepcopy(base)
virtualized_dvfs["measurement"]["drift_warnings"] = 1
virtualized_dvfs["quality"]["dram_bw"] = {
    "status": "noisy",
    "reason": "dvfs_drift",
}
write("virtualized-dvfs.json", virtualized_dvfs)

virtualized_dvfs_no_warning = copy.deepcopy(base)
virtualized_dvfs_no_warning["quality"]["dram_bw"] = {
    "status": "noisy",
    "reason": "dvfs_drift",
}
write("virtualized-dvfs-no-warning.json", virtualized_dvfs_no_warning)

virtualized_dvfs_high_spread = copy.deepcopy(virtualized_dvfs)
virtualized_dvfs_high_spread["quality"]["dram_bw"] = {
    "status": "noisy",
    "reason": "high_run_spread",
}
write("virtualized-dvfs-high-spread.json", virtualized_dvfs_high_spread)

macos_bare_spread = copy.deepcopy(virtualized_dvfs_high_spread)
macos_bare_spread["measurement"]["virtualized"] = False
write("macos-bare-spread.json", macos_bare_spread)

macos_ram_spread = copy.deepcopy(virtualized_dvfs_high_spread)
macos_ram_spread["quality"]["dram_bw"] = {"status": "ok", "reason": "measured"}
macos_ram_spread["quality"]["ram"] = {
    "status": "noisy",
    "reason": "high_run_spread",
}
write("macos-ram-spread.json", macos_ram_spread)

arm64_virtualized_row = copy.deepcopy(base)
arm64_virtualized_row["quality"]["dram_row"] = {
    "status": "no_signal",
    "reason": "non_positive_delta",
}
write("arm64-virtualized-row.json", arm64_virtualized_row)

arm64_bare_row = copy.deepcopy(arm64_virtualized_row)
arm64_bare_row["measurement"]["virtualized"] = False
write("arm64-bare-row.json", arm64_bare_row)

x86_virtualized_row = copy.deepcopy(arm64_virtualized_row)
write("x86-virtualized-row.json", x86_virtualized_row)

android_mobile = copy.deepcopy(base)
android_mobile["measurement"]["virtualized"] = False
android_mobile["quality"]["dram_bw"] = {"status": "noisy", "reason": "dvfs_drift"}
android_mobile["quality"]["dram_row"] = {"status": "noisy", "reason": "small_delta"}
write("android-mobile.json", android_mobile)

android_syscall_failure = copy.deepcopy(base)
android_syscall_failure["measurement"]["virtualized"] = False
android_syscall_failure["passport"]["os"]["syscall_ns"] = 0.0
write("android-syscall-failure.json", android_syscall_failure)

virtualized_not_detected = copy.deepcopy(virtualized_dvfs)
virtualized_not_detected["quality"]["dram_bw"] = {
    "status": "not_detected",
    "reason": "flat_or_noisy",
}
write("virtualized-not-detected.json", virtualized_not_detected)

virtualized_mixed = copy.deepcopy(virtualized_dvfs)
virtualized_mixed["quality"]["ram"] = {
    "status": "noisy",
    "reason": "high_run_spread",
}
write("virtualized-mixed.json", virtualized_mixed)

nonvirtualized_dvfs = copy.deepcopy(virtualized_dvfs)
nonvirtualized_dvfs["measurement"]["virtualized"] = False
write("nonvirtualized-dvfs.json", nonvirtualized_dvfs)

virtualized_x86_dvfs = copy.deepcopy(virtualized_dvfs)
virtualized_x86_dvfs["quality"]["dram_bw"] = {"status": "ok", "reason": "measured"}
virtualized_x86_dvfs["quality"]["l1d"] = {
    "status": "noisy",
    "reason": "dvfs_drift",
}
write("virtualized-x86-dvfs.json", virtualized_x86_dvfs)

missing_coherence = copy.deepcopy(base)
missing_coherence["passport"]["cache_tlb"]["coherence_line_bytes"] = 0
write("missing-coherence.json", missing_coherence)

missing_quality = copy.deepcopy(base)
del missing_quality["quality"]
write("missing-quality.json", missing_quality)

missing_stable = copy.deepcopy(base)
del missing_stable["quality"]["l1d"]
write("missing-stable.json", missing_stable)

missing_measurement = copy.deepcopy(base)
del missing_measurement["measurement"]
write("missing-measurement.json", missing_measurement)

missing_drift = copy.deepcopy(base)
del missing_drift["measurement"]["drift_warnings"]
write("missing-drift.json", missing_drift)

(root / "invalid.json").write_text("{not json\n", encoding="utf-8")
PY

FAILS=0
fail() {
    printf 'FAIL: %s\n' "$*" >&2
    FAILS=$((FAILS + 1))
}
pass() { printf 'PASS: %s\n' "$*"; }

run_case() {
    local name=$1
    local expected_rc=$2
    local arch=$3
    local fixture=$4
    local profile=${CASE_PROFILE:-full}
    local platform=${CASE_PLATFORM:-linux}
    local output=""
    local rc=0
    local pattern

    shift 4
    set +e
    output="$(python3 "$HELPER" --platform "$platform" --arch "$arch" --profile "$profile" \
        "$TMP_ROOT/$fixture" 2>&1)"
    rc=$?
    set -e

    if [ "$rc" -ne "$expected_rc" ]; then
        fail "$name: exit=$rc (expected $expected_rc)"
        printf '%s\n' "$output" >&2
        return
    fi
    for pattern in "$@"; do
        if ! grep -qF "$pattern" <<<"$output"; then
            fail "$name: missing '$pattern'"
            printf '%s\n' "$output" >&2
            return
        fi
    done
    pass "$name"
}

run_case "advisory-only issues" 0 x86_64 base.json \
    "quality: noisy=1 suspect=1 not_detected=1" \
    "quality: stable metrics ok" \
    "quality: advisory l1i=not_detected (flat_or_noisy)" \
    "l3=noisy (dvfs_drift)" \
    "rob=suspect (differs_gt_2x)"

run_case "arm64 L1d/L2 are advisory" 0 aarch64 arm64-advisory.json \
    "quality: stable metrics ok" \
    "l1d=noisy (dvfs_drift)" \
    "l2=suspect (differs_gt_2x_L2_hint)"

run_case "stable L1d failure" 3 x86_64 stable-failure.json \
    "quality: stable failures l1d=noisy (dvfs_drift)"

run_case "virtualized DVFS noise is demoted" 0 aarch64 virtualized-dvfs.json \
    "quality: dvfs-demoted dram_bw=noisy (dvfs_drift)" \
    "quality: stable metrics ok"

run_case "virtualized x86 DVFS noise is demoted" 0 x86_64 virtualized-x86-dvfs.json \
    "quality: dvfs-demoted l1d=noisy (dvfs_drift)" \
    "quality: stable metrics ok"

run_case "virtualized DVFS without a warning still fails" 3 aarch64 virtualized-dvfs-no-warning.json \
    "quality: stable failures dram_bw=noisy (dvfs_drift)"

run_case "linux virtualized high run spread still fails" 3 aarch64 virtualized-dvfs-high-spread.json \
    "quality: stable failures dram_bw=noisy (high_run_spread)"

CASE_PLATFORM=macos run_case "virtualized macOS memory noise is advisory" 0 aarch64 virtualized-dvfs-high-spread.json \
    "quality: policy platform=macos arch=aarch64 profile=full virtualized=yes stable=syscall,ctx" \
    "dram_bw=noisy (high_run_spread)" \
    "quality: stable metrics ok"

CASE_PLATFORM=macos run_case "virtualized macOS RAM noise is advisory" 0 aarch64 macos-ram-spread.json \
    "ram=noisy (high_run_spread)" \
    "quality: stable metrics ok"

CASE_PLATFORM=macos run_case "bare-metal macOS still gates memory" 3 aarch64 macos-bare-spread.json \
    "quality: policy platform=macos arch=aarch64 profile=full virtualized=no stable=ram,dram_bw,dram_row,syscall,ctx" \
    "quality: stable failures dram_bw=noisy (high_run_spread)"

CASE_PLATFORM=android run_case "android DVFS and row noise are advisory" 0 aarch64 android-mobile.json \
    "quality: policy platform=android arch=aarch64 profile=full virtualized=no stable=syscall,ctx" \
    "dram_bw=noisy (dvfs_drift)" \
    "dram_row=noisy (small_delta)" \
    "quality: stable metrics ok"

CASE_PLATFORM=android run_case "android syscall failure still gates" 3 aarch64 android-syscall-failure.json \
    "quality: stable failures syscall=not_detected (missing_value)"

run_case "virtualized arm64 row noise is advisory" 0 aarch64 arm64-virtualized-row.json \
    "quality: policy platform=linux arch=aarch64 profile=full virtualized=yes stable=ram,dram_bw,syscall,ctx" \
    "dram_row=no_signal (non_positive_delta)" \
    "quality: stable metrics ok"

run_case "bare-metal arm64 still gates row noise" 3 aarch64 arm64-bare-row.json \
    "quality: policy platform=linux arch=aarch64 profile=full virtualized=no stable=ram,dram_bw,dram_row,syscall,ctx" \
    "quality: stable failures dram_row=no_signal (non_positive_delta)"

run_case "virtualized x86 still gates row noise" 3 x86_64 x86-virtualized-row.json \
    "quality: stable failures dram_row=no_signal (non_positive_delta)"

run_case "virtualized not-detected still fails" 3 aarch64 virtualized-not-detected.json \
    "quality: stable failures dram_bw=not_detected (flat_or_noisy)"

run_case "nonvirtualized DVFS noise still fails" 3 aarch64 nonvirtualized-dvfs.json \
    "quality: stable failures dram_bw=noisy (dvfs_drift)"

run_case "DVFS demotion does not hide other stable failures" 3 aarch64 virtualized-mixed.json \
    "quality: dvfs-demoted dram_bw=noisy (dvfs_drift)" \
    "quality: stable failures ram=noisy (high_run_spread)"

CASE_PROFILE=smoke run_case "smoke does not gate stable issues" 0 x86_64 stable-failure.json \
    "quality: stable issues (not gated) l1d=noisy (dvfs_drift)"

run_case "stable coherence-line failure" 3 x86_64 missing-coherence.json \
    "quality: stable failures coherence_line=not_detected (missing_value)"

run_case "missing quality metadata" 2 x86_64 missing-quality.json \
    "quality: unavailable (missing metadata)"

run_case "missing stable quality entry" 3 x86_64 missing-stable.json \
    "quality: stable failures l1d=not_detected (missing_quality_entry)"

run_case "missing measurement metadata" 2 x86_64 missing-measurement.json \
    "quality: unavailable (missing metadata)"

run_case "missing drift metadata" 2 x86_64 missing-drift.json \
    "quality: unavailable (missing metadata)"

run_case "invalid JSON" 1 x86_64 invalid.json \
    "quality: unavailable (invalid auto JSON)"

if [ "$FAILS" -ne 0 ]; then
    printf 'test_quality_summary: %d failure(s)\n' "$FAILS" >&2
    exit 1
fi

printf 'test_quality_summary: all checks passed\n'
