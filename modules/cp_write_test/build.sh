#!/usr/bin/env bash
# Build cp_write_test.so for the ILCE-7CM2 (A7 C II).
#
#   PILOT_SYSROOT=/path/to/a7c2-sysroot bash modules/cp_write_test/build.sh
#
# This module performs the first real CP write.  Deploy it only once, with the
# repaired form-0 patch on the camera, then remove it from modules.txt.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
MODULE_DIR="$ROOT/modules/cp_write_test"
BUILD_DIR="$ROOT/build"
MODEL="${PILOT_MODEL:-a7c2}"

if [ "$MODEL" = "a7c2" ]; then
    MODEL_FLAGS=(-DPILOT_MODEL_A7C2)
    MODEL_SYMBOL=pilot_module_model_a7c2
elif [ "$MODEL" = "a6700" ]; then
    MODEL_FLAGS=(-DPILOT_MODEL_A6700)
    MODEL_SYMBOL=pilot_module_model_a6700
else
    echo "unknown PILOT_MODEL=$MODEL (expected a7c2 or a6700)" >&2
    exit 1
fi

LOCAL_SYSROOT="$ROOT/../work/pilot-a7c2/sysroot"
SYSROOT="${PILOT_SYSROOT:-}"
if [ -z "$SYSROOT" ] && [ -d "$LOCAL_SYSROOT/usr/include" ]; then
    SYSROOT="$LOCAL_SYSROOT"
fi
[ -n "$SYSROOT" ] || { echo "set PILOT_SYSROOT to a camera sysroot" >&2; exit 1; }

if [ -n "${PILOT_CC:-}" ]; then
    CC="$PILOT_CC"
elif command -v aarch64-linux-gnu-gcc-11 >/dev/null 2>&1; then
    CC=aarch64-linux-gnu-gcc-11
else
    CC=aarch64-linux-gnu-gcc
fi

OUT="${1:-$BUILD_DIR/cp_write_test.so}"
TMP="$(mktemp -d /tmp/pilot-cp-write-test.XXXXXX)"
trap 'rm -rf "$TMP"' EXIT

SYS_INC=""
[ -d "$SYSROOT/usr/include" ] && SYS_INC="$SYSROOT/usr/include"
SYS_LIB=""
if [ -d "$SYSROOT/lib" ]; then
    SYS_LIB="$SYSROOT/lib"
elif [ -d "$SYSROOT/usr/lib" ]; then
    SYS_LIB="$SYSROOT/usr/lib"
fi

echo "model:    $MODEL"
echo "sysroot:  $SYSROOT"
echo "compiler: $CC"

OBJ="$TMP/pilot_cp_write_test.o"
INC_FLAGS=()
[ -n "$SYS_INC" ] && INC_FLAGS=(-I "$SYS_INC")
LIB_FLAGS=()
[ -n "$SYS_LIB" ] && LIB_FLAGS=(-L "$SYS_LIB")

"$CC" -std=c11 -O2 -march=armv8-a -mno-outline-atomics \
    -fno-stack-protector -fPIC -fvisibility=hidden -Wall -Wextra -Werror \
    "${MODEL_FLAGS[@]}" "${INC_FLAGS[@]}" -I "$ROOT/patch" \
    -c "$MODULE_DIR/pilot_cp_write_test.c" -o "$OBJ"

mkdir -p "$(dirname "$OUT")"
"$CC" -shared -nostdlib -Wl,-soname,cp_write_test.so \
    -Wl,--no-undefined -Wl,--no-as-needed -Wl,--build-id=none \
    "${LIB_FLAGS[@]}" -o "$OUT" "$OBJ" -l:libc.so.6 -lgcc

readelf -h "$OUT" | grep -q AArch64
for symbol in pilot_module_init "$MODEL_SYMBOL"; do
    readelf --dyn-syms -W "$OUT" | grep -qF "$symbol" || {
        echo "missing dynamic symbol: $symbol" >&2
        exit 1
    }
done
if readelf --dyn-syms -W "$OUT" | grep -q '__isoc23_'; then
    echo "$OUT links against glibc 2.38+ headers, not the camera sysroot" >&2
    exit 1
fi

echo "built: $OUT"
stat -c '%n %s bytes' "$OUT"
sha256sum "$OUT"
