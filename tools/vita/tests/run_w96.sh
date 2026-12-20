#!/bin/bash
# Wave 96 test on the Mac: geometry of King Boom Boo's shadow, then lit meshes coloured by the CPU and
# merged (merge_lit = 1) against the GPU-lit draws (merge_lit = 0), triangle by triangle.
set -e
cd "$(dirname "$0")/../../.."
OUT=build/w96_test; mkdir -p "$OUT"
clang++ -std=gnu++20 -O1 -g -Wall ${SAN:-} -Isrc tools/vita/tests/test_w96.cpp -o "$OUT/t"
"$OUT/t"
[ -e build/w77_test/shim/malloc.h ] || tools/vita/tests/run_tex_order.sh > /dev/null
clang++ -std=gnu++20 -O1 -g -w ${SAN:-} -D__vita__ -DSA2B_VITA -Ibuild/w77_test/shim -Isrc -Ibuild/gen_vita \
    "-DVITA_GX_SRC=\"$PWD/src/vita/vita_gx.cpp\"" tools/vita/tests/test_w91.cpp -Wl,-undefined,dynamic_lookup -o "$OUT/gx"
check() {  # one seed, its own files: the seeds run side by side
    local o="$OUT/s$1"
    W96_LIT=0 W96_PIC="$o.0" "$OUT/gx" "$2" $1 0 > /dev/null 2>&1
    for mode in 0 2; do
        W96_LIT=1 W96_PIC="$o.1" "$OUT/gx" "$2" $1 $mode > /dev/null 2>&1
        python3 tools/vita/tests/compare_w96.py "$o.0" "$o.1"
    done
    rm -f "$o.0" "$o.1"
}
pids=()
for seed in 1 2 3 4; do check $seed "${1:-150}" & pids+=($!); done
for p in "${pids[@]}"; do wait "$p"; done
echo "W96 ALL OK"
