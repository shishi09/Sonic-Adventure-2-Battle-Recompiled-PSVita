#!/bin/bash
# Wave 77 self-test on the Mac: the real vita_gx.cpp against a model of the GL textures (test_tex_order.cpp).
# usage: tools/vita/tests/run_tex_order.sh [vita_gx.cpp to test]
# The Vita headers come from build/vita_sysroot (see HANDOFF_VITA.md, build pipeline).
set -e
cd "$(dirname "$0")/../../.."
OUT=build/w77_test
INC="$PWD/build/vita_sysroot/include"
mkdir -p "$OUT/shim"
for n in psp2 psp2common vitasdk vitaGL.h vitashark.h; do
    [ -e "$INC/$n" ] && ln -sfn "$INC/$n" "$OUT/shim/$n"
done
cat > "$OUT/shim/malloc.h" <<'H'
#pragma once
#include <malloc/malloc.h>
#include <stdlib.h>
struct mallinfo { int uordblks, fordblks; };
inline struct mallinfo mallinfo() { return {}; }
inline void* memalign(size_t a, size_t n) { void* p = nullptr; return posix_memalign(&p, a, n) ? nullptr : p; }
H
SRC="${1:-src/vita/vita_gx.cpp}"
case "$SRC" in /*) ;; *) SRC="$PWD/$SRC" ;; esac
# Core 2 side only: the GL and system calls of the other cores stay undefined and are never reached.
clang++ -std=gnu++20 -O1 -g -w ${SAN:-} -D__vita__ -DSA2B_VITA -I"$OUT/shim" -Isrc -Ibuild/gen_vita \
    "-DVITA_GX_SRC=\"$SRC\"" tools/vita/tests/test_tex_order.cpp -Wl,-undefined,dynamic_lookup -o "$OUT/test_tex_order"
"$OUT/test_tex_order"
