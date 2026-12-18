#!/bin/bash
# Wave 91 test on the Mac: cached vertices copied by a second thread, same frames byte for byte.
# usage: tools/vita/tests/run_w91.sh [frames] [vita_gx.cpp of an older version to compare with]
# SAN="-fsanitize=thread" or "-fsanitize=address,undefined" adds a checker.
set -e
cd "$(dirname "$0")/../../.."
OUT=build/w91_test
mkdir -p "$OUT"
[ -e build/w77_test/shim/malloc.h ] || tools/vita/tests/run_tex_order.sh > /dev/null
build() {
    clang++ -std=gnu++20 -O1 -g -w ${SAN:-} -D__vita__ -DSA2B_VITA -Ibuild/w77_test/shim -Isrc -Ibuild/gen_vita \
        "-DVITA_GX_SRC=\"$1\"" tools/vita/tests/test_w91.cpp -Wl,-undefined,dynamic_lookup -o "$2"
}
build "$PWD/src/vita/vita_gx.cpp" "$OUT/new"
[ -n "$2" ] && build "$2" "$OUT/old"
for seed in 1 2 3; do
    "$OUT/new" "${1:-300}" $seed 0 > "$OUT/m0.txt"
    [ -n "$2" ] && { "$OUT/old" "${1:-300}" $seed 0 > "$OUT/old.txt"; cmp "$OUT/old.txt" "$OUT/m0.txt"; }
    for mode in 1 2; do
        "$OUT/new" "${1:-300}" $seed $mode > "$OUT/m$mode.txt"
        cmp "$OUT/m0.txt" "$OUT/m$mode.txt"
    done
done
echo "W91 ALL OK"
