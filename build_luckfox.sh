#!/usr/bin/env sh
set -eu

CROSS_CC="/home/basted/src/SDKs/luckfox-pico/bin/arm-rockchip830-linux-uclibcgnueabihf-gcc"
CROSS_STRIP="${CROSS_STRIP:-${CROSS_CC%-gcc}-strip}"
OUT_DIR="results/luckfox-bundle"

rm -rf "$OUT_DIR"
mkdir -p "$OUT_DIR/tests"

SEC_CFLAGS="-ffunction-sections -fdata-sections"
SEC_LDFLAGS="-static -Wl,--gc-sections"

# 1. Проверка строгого -Werror под armhf
make clean
make CC="$CROSS_CC" dev

# 2. Отдельный -O3 бинарник для проверки selftest на плате
make clean
make CC="$CROSS_CC" CFLAGS="-O3 $SEC_CFLAGS" LDFLAGS="$SEC_LDFLAGS" build/bin/latbench
cp build/bin/latbench "$OUT_DIR/latbench-o3"

# 3. Основная -O2 статическая сборка + все 8 юнит-тестов
make clean
make CC="$CROSS_CC" CFLAGS="$SEC_CFLAGS" STATIC=1 LDFLAGS="$SEC_LDFLAGS" -j"$(nproc)" \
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

# Стрип отладочных/символьных таблиц
if command -v "$CROSS_STRIP" >/dev/null 2>&1; then
  "$CROSS_STRIP" -s "$OUT_DIR/latbench" "$OUT_DIR/latbench-o3" "$OUT_DIR/tests/"*
fi

ls -lh "$OUT_DIR/latbench" "$OUT_DIR/tests/"
