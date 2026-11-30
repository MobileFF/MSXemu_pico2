#!/bin/bash
# Build cart_bridge.uf2 (firmware for the second Pico 2 on the
# KZ80-MSXCTRG cartridge board). Usage: bash ./build.sh
#
# The build directory lives outside the repo (CART_BRIDGE_BUILD, default
# ~/projects/cart_bridge_build): this checkout sits on a filesystem that
# cannot execute files, and the SDK runs host tools (picotool, pioasm)
# from the build directory.
set -e
cd "$(dirname "$0")"
SRC="$PWD"
BUILD="${CART_BRIDGE_BUILD:-$HOME/projects/cart_bridge_build}"
export PICO_SDK_PATH="${PICO_SDK_PATH:-$HOME/projects/micropython.msx/lib/pico-sdk}"
# Reuse the picotool the main firmware build already compiled, if any;
# otherwise the SDK downloads and builds its own (slow, first time only).
EXTRA=()
for PT_DIR in "$HOME"/projects/micropython.msx/ports/rp2/build-*/_deps/picotool; do
    if [ -f "$PT_DIR/picotoolConfig.cmake" ] && [ -x "$PT_DIR/picotool" ]; then
        EXTRA+=("-Dpicotool_DIR=$PT_DIR"); break
    fi
done
cmake -S "$SRC" -B "$BUILD" -DPICO_BOARD=pico2 -DCMAKE_BUILD_TYPE=Release "${EXTRA[@]}" >/dev/null
cmake --build "$BUILD" -j"$(nproc)"
cp "$BUILD/cart_bridge.uf2" ../firmware/cart_bridge.uf2
ls -l ../firmware/cart_bridge.uf2
