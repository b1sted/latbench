#!/usr/bin/env sh
# SPDX-License-Identifier: GPL-3.0
#
# Cross-build a static latbench bundle for the Luckfox Pico Plus.
#
# The bundle contains:
#   latbench       -O2 static release binary
#   latbench-o3    -O3 static binary used for the on-board selftest
#   tests/         release unit-test binaries
#
# The first build is a strict -Werror dev build that catches compiler warnings
# under the ARMv7/uClibc toolchain. The remaining builds produce the binaries
# that tools/luckfox/run-remote.sh uploads to the board.
#
# Usage:
#   tools/luckfox/build.sh [-h]
#
# Environment:
#   CROSS_CC     Cross compiler
#                (default: $HOME/src/SDKs/luckfox-pico/bin/arm-rockchip830-linux-uclibcgnueabihf-gcc)
#   CROSS_STRIP  Cross strip (default: ${CROSS_CC%-gcc}-strip)
#   OUT_DIR      Output directory (default: results/luckfox-bundle)
#   JOBS         Parallel build jobs (default: number of online CPUs)

set -eu

SCRIPT_DIR=$(CDPATH='' cd "$(dirname "$0")" && pwd)
REPO_ROOT=$(CDPATH='' cd "$SCRIPT_DIR/../.." && pwd)
cd "$REPO_ROOT"

CROSS_CC="${CROSS_CC:-${HOME:-}/src/SDKs/luckfox-pico/bin/arm-rockchip830-linux-uclibcgnueabihf-gcc}"
CROSS_STRIP="${CROSS_STRIP:-${CROSS_CC%-gcc}-strip}"
OUT_DIR="${OUT_DIR:-results/luckfox-bundle}"
JOBS="${JOBS:-$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 1)}"

SECTION_CFLAGS="-ffunction-sections -fdata-sections"
STATIC_LDFLAGS="-static -Wl,--gc-sections"

usage() {
    cat <<'EOF'
Usage: tools/luckfox/build.sh [-h]

Cross-build the static Luckfox Pico Plus bundle.

Options:
  -h, --help  Show this help message.

Environment:
  CROSS_CC     Cross compiler path.
  CROSS_STRIP  Cross strip path.
  OUT_DIR      Output directory (default: results/luckfox-bundle).
  JOBS         Parallel build jobs.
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

step() { printf '\n==> %s\n' "$*"; }
die() {
    echo "error: $*" >&2
    exit 1
}

command -v make >/dev/null 2>&1 || die "make not found"
[ -x "$CROSS_CC" ] || die "cross compiler not found or not executable: $CROSS_CC"
[ -n "$JOBS" ] || JOBS=1

step "Preparing $OUT_DIR"
rm -rf "$OUT_DIR"
mkdir -p "$OUT_DIR/tests"

step "Strict ARMv7 dev build (-Werror)"
make clean
make CC="$CROSS_CC" dev

step "Building the -O3 static selftest binary"
make clean
make CC="$CROSS_CC" CFLAGS="-O3 $SECTION_CFLAGS" LDFLAGS="$STATIC_LDFLAGS" build/bin/latbench
cp build/bin/latbench "$OUT_DIR/latbench-o3"

step "Building the -O2 static release binary and unit tests"
make clean
make CC="$CROSS_CC" CFLAGS="$SECTION_CFLAGS" STATIC=1 LDFLAGS="$STATIC_LDFLAGS" -j"$JOBS" \
    build/bin/latbench \
    build/bin/tests/rel/core/test_stats \
    build/bin/tests/rel/core/test_tty \
    build/bin/tests/rel/core/test_util \
    build/bin/tests/rel/core/test_auto \
    build/bin/tests/rel/core/test_cli \
    build/bin/tests/rel/core/test_bench \
    build/bin/tests/rel/core/test_rsb \
    build/bin/tests/rel/platform/test_pal

cp build/bin/latbench "$OUT_DIR/latbench"
cp build/bin/tests/rel/core/test_* build/bin/tests/rel/platform/test_* "$OUT_DIR/tests/"

step "Stripping debug symbols"
if command -v "$CROSS_STRIP" >/dev/null 2>&1; then
    "$CROSS_STRIP" -s "$OUT_DIR/latbench" "$OUT_DIR/latbench-o3" "$OUT_DIR/tests/"*
else
    echo "warning: cross strip not found, keeping symbols: $CROSS_STRIP" >&2
fi

step "Bundle ready"
ls -lh "$OUT_DIR/latbench" "$OUT_DIR/tests/"
echo "Next: tools/luckfox/run-remote.sh [user@host]"
