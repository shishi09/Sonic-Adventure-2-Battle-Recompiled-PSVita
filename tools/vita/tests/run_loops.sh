#!/bin/bash
# Wave 75 self-test on the Mac: object / collision loops, light_loops off against on.
# usage: tools/vita/tests/run_loops.sh [runs]
set -e
cd "$(dirname "$0")/../../.."
OUT=build/w75_test
mkdir -p "$OUT"
python3 - "$OUT/loops.inc" <<'PY'
import sys
L = open('src/vita/vita_hle_fast.cpp').read().split('\n')
out = []
for name in ('sa2bColRunAll', 'sa2bDisplaySortedObjects', 'sa2bResetCollisionInfo'):
    i = L.index(f'HLE({name}) {{')
    j = L.index('}', i)
    out += L[i:j + 1]
open(sys.argv[1], 'w').write('\n'.join(out) + '\n')
PY
clang++ -std=gnu++20 -O1 -g -ffp-contract=off -w -Isrc -Ibuild/gen_vita -I"$OUT" -Itools/vita/tests \
    tools/vita/tests/test_loops.cpp -o "$OUT/test_loops"
"$OUT/test_loops" "${1:-20000}"
