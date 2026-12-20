#!/bin/bash
# Wave 97 test on the Mac: short pixel shaders against the general ones, screen share of triangles.
set -e
cd "$(dirname "$0")/../../.."
OUT=build/w97_test; mkdir -p "$OUT"
python3 tools/vita/tests/gen_w97.py "$OUT/w97_shaders.inc"
clang++ -std=gnu++20 -O2 -w ${SAN:-} -Isrc -I"$OUT" tools/vita/tests/test_w97.cpp -o "$OUT/t"
"$OUT/t"
