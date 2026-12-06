#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0
"""Summarize `latbench auto` quality flags for the verification harnesses.

The full verification profile gates only the metrics that are expected to be
stable on the current architecture.  Everything else is reported as advisory:
the counts still appear in summary.log, but a noisy/suspect/not_detected flag
does not fail CI.  This is what keeps L1i, L3, and ROB failures on virtualized
runners from turning an honest quality flag into a false CI failure.

Stable metrics are still gated on virtualized runners, with two narrow
exceptions.  First, when the DVFS canary itself reports drift, a ``noisy``
metric with the ``dvfs_drift`` reason is demoted to an advisory line.  Host
frequency scaling is outside the guest's control, so failing the whole run
would not say anything about latbench.  Second, virtualized macOS runners
share the host memory subsystem and gate only the OS-level metrics; cache,
RAM, and DRAM values are reported as advisory there.  Android/Termux uses the
same narrow policy explicitly through ``--platform android`` because phone
DVFS and thermal throttling make cache/RAM/DRAM values unstable; bare-metal
arm64 Linux keeps the stricter default.  All demotions are printed explicitly
and never hide other noisy reasons such as ``high_run_spread`` or
``unstable_across_repeats``.

Exit codes:
    0  valid JSON and no stable-metric failures
    1  invalid auto JSON
    2  missing quality/measurement metadata
    3  at least one stable metric is not ok
"""

import argparse
import json
import sys
from collections import Counter

# Stable metrics are deliberately narrow and architecture-specific.  The
# probes listed here are the ones that remain meaningful on shared CI runners.
STABLE_METRICS = {
    "x86_64": frozenset({"coherence_line", "l1d", "l2", "ram", "dram_bw", "dram_row"}),
    "aarch64": frozenset({"ram", "dram_bw", "dram_row", "syscall", "ctx"}),
    "riscv64": frozenset(),
}

# A virtualized macOS guest runs on a shared Apple Silicon host.  The host
# memory subsystem, its bandwidth, and its frequency scaling are outside the
# guest's control, so gating cache/RAM/DRAM values there only produces flaky
# CI failures.  Keep the OS-level metrics gated; report the rest as advisory.
MACOS_VIRTUALIZED_STABLE = frozenset({"syscall", "ctx"})

# Row-buffer locality is not reliably observable from a virtualized arm64
# guest: the host memory controller and page mapping can invert the delta.
# Keep RAM and bandwidth gated, but report dram_row as advisory there.
AARCH64_VIRTUALIZED_STABLE = frozenset({"ram", "dram_bw", "syscall", "ctx"})

# Android phones are bare metal, but their DVFS and thermal throttling are
# outside the benchmark's control. A phone can drop 90% of its clock between
# repeats, and some mobile memory controllers hide row-buffer locality
# entirely. Keep only the OS-level metrics gated; cache/RAM/DRAM values stay
# visible as advisory. This mirrors the virtualized macOS policy and is
# selected explicitly with --platform android, so bare-metal arm64 servers
# keep the stricter policy above.
ANDROID_STABLE = frozenset({"syscall", "ctx"})

KNOWN_METRICS = (
    "l1d",
    "l1i",
    "l2",
    "l3",
    "ram",
    "dram_bw",
    "dram_row",
    "rob",
    "rsb",
    "btb",
    "coherence_line",
    "syscall",
    "ctx",
)

# Metrics that are not part of the quality object but are derived from the
# passport.  They are only added to the summary when the platform policy makes
# them stable.
PSEUDO_METRICS = ("coherence_line", "syscall", "ctx")

OK_STATUSES = frozenset({"ok", "unset"})


def normalize_arch(arch):
    value = (arch or "").strip().lower()
    if value in ("x86_64", "amd64", "x64"):
        return "x86_64"
    if value in ("aarch64", "arm64", "armv8", "armv8l"):
        return "aarch64"
    if value in ("riscv64", "riscv"):
        return "riscv64"
    return value or "unknown"


def stable_metrics(platform, arch, virtualized):
    """Return the metrics that the full profile should gate."""
    normalized = normalize_arch(arch)
    if platform == "android":
        return ANDROID_STABLE
    if platform == "macos" and virtualized:
        return MACOS_VIRTUALIZED_STABLE
    if normalized == "aarch64" and virtualized:
        return AARCH64_VIRTUALIZED_STABLE
    return STABLE_METRICS.get(normalized, frozenset())


def as_number(value):
    try:
        return float(value)
    except (TypeError, ValueError):
        return 0.0


def pseudo_quality(data, metric):
    """Derive a status for a stable passport value that has no quality entry."""
    passport = data.get("passport")
    if not isinstance(passport, dict):
        return "not_detected", "missing_passport"

    if metric == "coherence_line":
        cache_tlb = passport.get("cache_tlb")
        if not isinstance(cache_tlb, dict):
            return "not_detected", "missing_cache_tlb"
        value = as_number(cache_tlb.get("coherence_line_bytes"))
        return ("ok", "measured") if value > 0.0 else ("not_detected", "missing_value")

    if metric == "syscall":
        os_data = passport.get("os")
        if not isinstance(os_data, dict):
            return "not_detected", "missing_os"
        value = as_number(os_data.get("syscall_ns"))
        return ("ok", "measured") if value > 0.0 else ("not_detected", "missing_value")

    if metric == "ctx":
        os_data = passport.get("os")
        if not isinstance(os_data, dict):
            return "not_detected", "missing_os"
        thread_us = as_number(os_data.get("ctx_thread_us"))
        proc_us = as_number(os_data.get("ctx_proc_us"))
        if thread_us > 0.0 or proc_us > 0.0:
            return "ok", "measured"
        return "not_detected", "missing_value"

    return "unset", "unset"


def format_entry(name, status, reason):
    if reason and reason != status:
        return "%s=%s (%s)" % (name, status, reason)
    return "%s=%s" % (name, status)


def is_virtualized_dvfs_noise(status, reason, virtualized, drift_warnings):
    """Return true when the canary itself says the host clock was unstable.

    A stable metric can be marked ``noisy`` because the DVFS canary detected a
    sustained frequency drop during that probe.  On a virtualized runner that
    is an environment problem, not a regression in latbench: the guest cannot
    control host frequency scaling.  The metric stays in the report as a
    demoted advisory line so the instability is still visible, but it does not
    turn an otherwise healthy run red.  Other noisy reasons (for example
    ``high_run_spread`` or ``unstable_across_repeats``) still gate.
    """
    return (
        virtualized
        and drift_warnings > 0
        and status == "noisy"
        and reason == "dvfs_drift"
    )


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("json_file", help="auto JSON emitted by --out-dir")
    parser.add_argument(
        "--platform", default="unknown", help="linux, macos, android, or riscv64"
    )
    parser.add_argument("--arch", default="unknown", help="uname -m value")
    parser.add_argument("--profile", default="full", help="smoke, live, or full")
    args = parser.parse_args(argv)

    try:
        with open(args.json_file, encoding="utf-8") as handle:
            data = json.load(handle)
    except Exception:  # noqa: BLE001 - any parse failure is reported as unavailable
        print("quality: unavailable (invalid auto JSON)")
        return 1

    quality = data.get("quality")
    measurement = data.get("measurement")
    if (
        not isinstance(quality, dict)
        or not quality
        or not isinstance(measurement, dict)
        or not measurement
        or "drift_warnings" not in measurement
    ):
        print("quality: unavailable (missing metadata)")
        return 2

    drift_warnings = int(as_number(measurement.get("drift_warnings", 0)))
    virtualized = bool(measurement.get("virtualized", False))
    arch = normalize_arch(args.arch)
    stable = set(stable_metrics(args.platform, arch, virtualized))
    entries = {}

    for name, value in quality.items():
        if not isinstance(value, dict) or value.get("status") is None:
            entries[name] = ("missing", "missing_status")
            continue
        entries[name] = (str(value.get("status")), str(value.get("reason") or ""))

    for name in sorted(stable - set(entries) - set(PSEUDO_METRICS)):
        entries[name] = ("not_detected", "missing_quality_entry")

    for name in PSEUDO_METRICS:
        if name in stable:
            entries[name] = pseudo_quality(data, name)

    ordered = [name for name in KNOWN_METRICS if name in entries]
    ordered.extend(name for name in sorted(entries) if name not in ordered)

    counts = Counter(entries[name][0] for name in ordered)

    print(
        "quality: noisy=%d suspect=%d not_detected=%d ok=%d unset=%d other=%d "
        "(drift_warnings=%d)"
        % (
            counts.get("noisy", 0),
            counts.get("suspect", 0),
            counts.get("not_detected", 0),
            counts.get("ok", 0),
            counts.get("unset", 0),
            sum(
                count
                for status, count in counts.items()
                if status not in ("noisy", "suspect", "not_detected", "ok", "unset")
            ),
            drift_warnings,
        )
    )

    advisory = [name for name in ordered if name not in stable]
    print(
        "quality: policy platform=%s arch=%s profile=%s virtualized=%s stable=%s advisory=%s"
        % (
            args.platform,
            arch,
            args.profile,
            "yes" if virtualized else "no",
            ",".join(name for name in ordered if name in stable) or "none",
            ",".join(advisory) or "none",
        )
    )

    advisory_issues = []
    stable_issues = []
    dvfs_demoted = []
    for name in ordered:
        status, reason = entries[name]
        if status in OK_STATUSES:
            continue
        formatted = format_entry(name, status, reason)
        if name in stable:
            if is_virtualized_dvfs_noise(
                status, reason, virtualized, drift_warnings
            ):
                dvfs_demoted.append(formatted)
            else:
                stable_issues.append(formatted)
        else:
            advisory_issues.append(formatted)

    if dvfs_demoted:
        print("quality: dvfs-demoted " + ", ".join(dvfs_demoted))
    if advisory_issues:
        print("quality: advisory " + ", ".join(advisory_issues))
    if stable_issues:
        if args.profile == "full":
            print("quality: stable failures " + ", ".join(stable_issues))
            return 3
        print("quality: stable issues (not gated) " + ", ".join(stable_issues))
        return 0
    print("quality: stable metrics ok")
    return 0


if __name__ == "__main__":
    sys.exit(main())
