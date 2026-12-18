#!/bin/bash
# Wave 73 self-test on the Mac: translated Chunk model draw against the native one.
# usage: tools/vita/tests/run_chunk_draw.sh [runs]
set -e
cd "$(dirname "$0")/../../.."
OUT=build/w73_test
mkdir -p "$OUT"
# Stubs: logged by the test on both sides, not part of this wave (strip emitters, vertex code).
python3 tools/vita/tests/extract_closure.py "$OUT/gen.inc" --roots f_8011D4EC f_800FF010 f_8011C9F8 f_8011D1AC \
    --stubs f_8011D594 f_8011D6A4 f_8011D7B4 f_8011D91C f_8011FEF4 f_8011FFF4 f_80120158 \
            f_8011DA30 f_8011DAF0 f_8011DC10 f_8011DC98
clang++ -std=gnu++20 -O1 -g -ffp-contract=off -w -Isrc -Ibuild/gen_vita -I"$OUT" -Itools/vita/tests \
    tools/vita/tests/test_chunk_draw.cpp -o "$OUT/test_chunk_draw"
"$OUT/test_chunk_draw" "${1:-50000}"
