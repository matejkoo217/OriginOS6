#!/usr/bin/env bash
# Build the standalone "Move" sub-HAL (sensors.move.so) and move_probe.
set -euo pipefail

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
NDK=${NDK:-/home/jkoo/Android/Sdk/ndk/29.0.14206865}
CXX="$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android33-clang++"
DEVLIB=${MOVE_DEVLIB:-$ROOT/device_libs}
OUT=$ROOT/build
mkdir -p "$OUT"

if [ ! -x "$CXX" ]; then
    echo "clang++ not found at $CXX" >&2
    exit 1
fi
if [ ! -d "$DEVLIB" ]; then
    echo "device_libs not found at $DEVLIB (set MOVE_DEVLIB)" >&2
    exit 1
fi

LIBCXX=${LIBCXX:-$HOME/.cache/light_hal/libcxx/include}
if [ ! -f "$LIBCXX/atomic" ]; then
    echo "Fetching Android 13 libc++ headers into $LIBCXX ..."
    mkdir -p "$(dirname "$LIBCXX")"
    tmp=$(mktemp -d)
    curl -sL "https://android.googlesource.com/platform/external/libcxx/+archive/refs/heads/android13-release/include.tar.gz" \
        -o "$tmp/libcxx.tar.gz"
    mkdir -p "$LIBCXX"
    tar xzf "$tmp/libcxx.tar.gz" -C "$LIBCXX"
    rm -rf "$tmp"
fi

CXXFLAGS=(
    -std=c++17 -O2 -fPIC -fvisibility=hidden -fno-exceptions -fno-rtti
    -nostdinc++ -I"$LIBCXX"
    -Wall -Wextra -Wno-unused-parameter -Wno-return-type-c-linkage
    -Wno-unused-function -Wno-unused-const-variable -Wno-unused-but-set-variable
    -I"$ROOT/include"
)
LDFLAGS=(
    -nostdlib++
    -Wl,-z,max-page-size=4096 -Wl,-z,common-page-size=4096
    -L"$DEVLIB"
)

echo "[1/2] sensors.move.so"
"$CXX" -shared "${CXXFLAGS[@]}" "${LDFLAGS[@]}" \
    -o "$OUT/sensors.move.so" \
    "$ROOT/src/engine.cpp" "$ROOT/src/subhal.cpp" \
    -lc++ -llog -lutils -ldl -lm

echo "[2/2] move_probe"
"$CXX" "${CXXFLAGS[@]}" "${LDFLAGS[@]}" \
    -o "$OUT/move_probe" \
    "$ROOT/src/engine.cpp" "$ROOT/src/test_main.cpp" \
    -lc++ -llog -ldl -lm

ls -l "$OUT/sensors.move.so" "$OUT/move_probe"
readelf -d "$OUT/sensors.move.so" | grep NEEDED || true
