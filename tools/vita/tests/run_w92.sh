#!/bin/bash
# Wave 92 test on the Mac: Circle / Light Dash, and frames read from memory the game has reused.
set -e
cd "$(dirname "$0")/../../.."
OUT=build/w92_test; mkdir -p "$OUT"
[ -e build/w77_test/shim/malloc.h ] || tools/vita/tests/run_tex_order.sh > /dev/null
clang++ -std=gnu++20 -O1 -g -w ${SAN:-} -D__vita__ -DSA2B_VITA -Ibuild/w77_test/shim -Isrc -Ibuild/gen_vita \
    "-DVITA_GX_SRC=\"$PWD/src/vita/vita_gx.cpp\"" tools/vita/tests/test_w92.cpp -Wl,-undefined,dynamic_lookup -o "$OUT/t"
"$OUT/t"
