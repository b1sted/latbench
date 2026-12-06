#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0
#
# Regression test for `tools/perf/budget.sh --full`.
#
# The test builds a throwaway repository tree with fake `make`, `latbench`, and
# `size` commands.  It verifies that the full profile really runs the
# `auto --max-mem 0` path, checks the 25% RAM cap, and still exits zero when
# every budget is satisfied.  It never runs the real probes.

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
TMP_ROOT="$(mktemp -d "${TMPDIR:-/tmp}/latbench-budget-test.XXXXXX")"
trap 'rm -rf "$TMP_ROOT"' EXIT

FAKE_BIN="$TMP_ROOT/bin"
FAKE_REPO="$TMP_ROOT/repo"
FAKE_LOG="$TMP_ROOT/latbench-invocations.log"
RDIR="$TMP_ROOT/results"

mkdir -p "$FAKE_BIN" "$FAKE_REPO/tools/perf"
cp "$SCRIPT_DIR/budget.sh" "$FAKE_REPO/tools/perf/budget.sh"
cp "$SCRIPT_DIR/limits.env" "$FAKE_REPO/tools/perf/limits.env"
chmod +x "$FAKE_REPO/tools/perf/budget.sh"
: >"$FAKE_LOG"

# Fake build: create a tiny executable and one stack-usage report.
cat >"$FAKE_BIN/make" <<'EOF'
#!/usr/bin/env bash
set -euo pipefail
if [ "${1:-}" = "stack-usage" ]; then
    mkdir -p build/obj/stack
    printf 'fake.c:1:1:fake\t1024\tstatic\n' >build/obj/stack/fake.su
    exit 0
fi
mkdir -p build/bin
cat >build/bin/latbench <<'INNER'
#!/usr/bin/env bash
set -euo pipefail
printf '%s\n' "$*" >>"${LB_FAKE_LOG:?LB_FAKE_LOG is not set}"
case "$*" in
    *"dram bw"*"--json"*)
        printf '{"mt_threads":1}\n'
        ;;
    *"auto"*"--max-mem 0"*"--json"*)
        printf '{"passport":{"cpu_os":{"ram_bytes":8589934592}}}\n'
        ;;
    *"auto"*"--json"*)
        printf '{"passport":{"cpu_os":{"ram_bytes":8589934592}}}\n'
        ;;
    *)
        printf '{}\n'
        ;;
esac
INNER
chmod +x build/bin/latbench
EOF

cat >"$FAKE_BIN/size" <<'EOF'
#!/usr/bin/env bash
printf 'text\tdata\tbss\tdec\thex\tfilename\n'
exit 0
EOF

chmod +x "$FAKE_BIN/make" "$FAKE_BIN/size"

FAILS=0
fail() {
    printf 'FAIL: %s\n' "$*" >&2
    FAILS=$((FAILS + 1))
}
pass() { printf 'PASS: %s\n' "$*"; }

output=""
rc=0
set +e
output="$(
    cd "$FAKE_REPO" &&
        PATH="$FAKE_BIN:$PATH" LB_FAKE_LOG="$FAKE_LOG" RDIR="$RDIR" \
            ./tools/perf/budget.sh --full 2>&1
)"
rc=$?
set -e

if [ "$rc" -ne 0 ]; then
    fail "budget.sh --full exit=$rc"
    printf '%s\n' "$output" >&2
elif ! grep -qF "Full auto runtime and 25% RAM RSS check" <<<"$output"; then
    fail "budget.sh --full did not run the full auto stage"
    printf '%s\n' "$output" >&2
elif ! grep -qF "PASS: full auto wall time" <<<"$output"; then
    fail "budget.sh --full did not report the full auto wall time"
    printf '%s\n' "$output" >&2
elif ! grep -qF "Resource budget check finished: 0 failure(s)" <<<"$output"; then
    fail "budget.sh --full reported failures"
    printf '%s\n' "$output" >&2
elif ! grep -qF -- "auto --batch-ms 1 --max-mem 0 --json" "$FAKE_LOG"; then
    fail "budget.sh --full did not invoke auto --max-mem 0"
    cat "$FAKE_LOG" >&2
else
    pass "budget.sh --full runs the full auto path and passes"
fi

if [ "$FAILS" -ne 0 ]; then
    printf 'test_budget: %d failure(s)\n' "$FAILS" >&2
    exit 1
fi

printf 'test_budget: all checks passed\n'
