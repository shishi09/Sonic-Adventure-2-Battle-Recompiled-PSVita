#!/bin/bash
# Wave 74 self-test on the Mac: translated Ginja model draw against the native one.
# usage: tools/vita/tests/run_ginja_draw.sh [runs]
set -e
cd "$(dirname "$0")/../../.."
OUT=build/w74_test
mkdir -p "$OUT"
# Stubs: display list call (logged on both sides), matrix inverse / product (the Vita hooks' arithmetic).
python3 tools/vita/tests/extract_closure.py "$OUT/gen.inc" --roots f_80121BDC f_800FF010 f_8012232C f_80121D24 f_80121E78 \
    f_801222E8 f_8012213C f_80122268 f_801222A8 f_801223A8 f_801223E8 f_801224E0 \
    --stubs f_80105494 f_800ED484 f_800ED368
clang++ -std=gnu++20 -O1 -g -ffp-contract=off -w -Isrc -Ibuild/gen_vita -I"$OUT" -Itools/vita/tests \
    tools/vita/tests/test_ginja_draw.cpp -o "$OUT/test_ginja_draw"
"$OUT/test_ginja_draw" "${1:-50000}"
