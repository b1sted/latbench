#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0
#
# Regression test for the perf-stat classification in profile.sh.
#
# The test builds a throwaway repository tree with fake `make` and `perf`
# commands, so it never touches the real build directory or the host PMU. It
# checks that PMU/topdown failures become SKIP reports instead of failures and
# that a successful perf stat containing only "<not supported>" counters is
# treated as unsupported.

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
TMP_ROOT="$(mktemp -d "${TMPDIR:-/tmp}/latbench-profile-test.XXXXXX")"
trap 'rm -rf "$TMP_ROOT"' EXIT

FAKE_BIN="$TMP_ROOT/bin"
FAKE_REPO="$TMP_ROOT/repo"
mkdir -p "$FAKE_BIN" "$FAKE_REPO/tools/perf"
cp "$SCRIPT_DIR/profile.sh" "$FAKE_REPO/tools/perf/profile.sh"
chmod +x "$FAKE_REPO/tools/perf/profile.sh"

# A fake build that only creates the executable profile.sh expects.
cat >"$FAKE_BIN/make" <<'EOF'
#!/usr/bin/env bash
set -euo pipefail
mkdir -p build/bin
cat >build/bin/latbench-prof <<'INNER'
#!/usr/bin/env bash
exit 0
INNER
chmod +x build/bin/latbench-prof
EOF

# A fake perf that replays a fixture and exits with the requested status.
cat >"$FAKE_BIN/perf" <<'EOF'
#!/usr/bin/env bash
set -euo pipefail
cat "${LB_PERF_FIXTURE:?LB_PERF_FIXTURE is not set}" >&2
exit "${LB_PERF_STATUS:-1}"
EOF

chmod +x "$FAKE_BIN/make" "$FAKE_BIN/perf"

FAILS=0
fail() {
    printf 'FAIL: %s\n' "$*" >&2
    FAILS=$((FAILS + 1))
}
pass() { printf 'PASS: %s\n' "$*"; }

run_case() {
    local name=$1
    local status=$2
    local fixture_text=$3
    local expected_report=$4
    local expected_skips=$5
    local fixture="$TMP_ROOT/$name.fixture"
    local rdir="$TMP_ROOT/$name-rdir"
    local report="$rdir/profiles/perf-stat.txt"
    local output=""
    local rc=0

    printf '%s\n' "$fixture_text" >"$fixture"

    set +e
    output="$(
        cd "$FAKE_REPO" &&
            PATH="$FAKE_BIN:$PATH" \
                LB_PERF_FIXTURE="$fixture" \
                LB_PERF_STATUS="$status" \
                RDIR="$rdir" \
                ./tools/perf/profile.sh --stat -- auto --batch-ms 1 --max-mem 4 --json 2>&1
    )"
    rc=$?
    set -e

    if [ "$rc" -ne 0 ]; then
        fail "$name: profile.sh exit=$rc"
        printf '%s\n' "$output" >&2
        return
    fi
    if [ ! -s "$report" ]; then
        fail "$name: perf-stat.txt is missing or empty"
        return
    fi
    if ! grep -qF "$expected_report" "$report"; then
        fail "$name: expected '$expected_report' in perf-stat.txt"
        cat "$report" >&2
        return
    fi
    if ! grep -qE "0 failure\\(s\\), $expected_skips skipped" <<<"$output"; then
        fail "$name: unexpected summary"
        printf '%s\n' "$output" >&2
        return
    fi
    pass "$name"
}

run_perf_record_case() {
    local name=$1
    local status=$2
    local fixture_text=$3
    local expected_report=$4
    local fixture="$TMP_ROOT/$name.fixture"
    local rdir="$TMP_ROOT/$name-rdir"
    local report="$rdir/profiles/perf-report.txt"
    local output=""
    local rc=0

    printf '%s\n' "$fixture_text" >"$fixture"

    set +e
    output="$(
        cd "$FAKE_REPO" &&
            PATH="$FAKE_BIN:$PATH" \
                LB_PERF_FIXTURE="$fixture" \
                LB_PERF_STATUS="$status" \
                RDIR="$rdir" \
                ./tools/perf/profile.sh --perf -- auto --batch-ms 1 --max-mem 4 --json 2>&1
    )"
    rc=$?
    set -e

    if [ "$rc" -ne 0 ]; then
        fail "$name: profile.sh exit=$rc"
        printf '%s\n' "$output" >&2
        return
    fi
    if [ ! -s "$report" ]; then
        fail "$name: perf-report.txt is missing or empty"
        return
    fi
    if ! grep -qF "$expected_report" "$report"; then
        fail "$name: expected '$expected_report' in perf-report.txt"
        cat "$report" >&2
        return
    fi
    if ! grep -qE "0 failure\\(s\\), 1 skipped" <<<"$output"; then
        fail "$name: unexpected summary"
        printf '%s\n' "$output" >&2
        return
    fi
    pass "$name"
}

run_case "topdown-error" 1 \
    'Error:
Failed to read topdown.slots: No supported events found' \
    'SKIP: perf stat unavailable on this host' 1

run_case "missing-pmu" 1 \
    'Error:
Unable to find PMU.' \
    'SKIP: perf stat unavailable on this host' 1

run_case "not-supported-counters" 0 \
    ' Performance counter stats for '"'"'./build/bin/latbench-prof'"'"':

       <not supported>      cpu-cycles:u
       <not supported>      instructions:u

       0.031932000 seconds time elapsed' \
    'SKIP: perf stat unsupported on this host' 1

run_case "numeric-counters" 0 \
    ' Performance counter stats for '"'"'./build/bin/latbench-prof'"'"':

         1,234,567      cycles
           123,456      instructions

       0.031932000 seconds time elapsed' \
    '1,234,567      cycles' 0

run_perf_record_case "perf-record-permission" 1 \
    'perf_event_open: Permission denied' \
    'SKIP: perf record unavailable on this host'

if [ "$FAILS" -ne 0 ]; then
    printf 'test_profile: %d failure(s)\n' "$FAILS" >&2
    exit 1
fi

printf 'test_profile: all checks passed\n'
