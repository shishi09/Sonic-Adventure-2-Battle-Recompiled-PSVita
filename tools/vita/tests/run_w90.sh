#!/bin/bash
# Wave 90 Mac test: the game's MPEG-1 decoder against the native slice decoder, on a real cutscene stream.
# usage: tools/vita/tests/run_w90.sh STREAM.m1v [pictures] [picture to save] [start byte] [fast half-pel] [mode]
set -e
cd "$(dirname "$0")/../../.."
OUT=build/w90_test
mkdir -p "$OUT"
ROOTS=$(grep -ho '^void f_[0-9A-F]\{8\}(Ctx& __restrict c) {' build/gen_vita/dol_*.cpp | grep -o 'f_[0-9A-F]*' | \
    awk '$0 >= "f_80144000" && $0 < "f_8015B300"' | sort -u)
python3 tools/vita/tests/extract_closure.py "$OUT/gen.inc" --roots $ROOTS
(echo 'static const struct { u32 addr; GuestFn fn; } kTable[] = {'
 grep -o '^void f_[0-9A-F]\{8\}(Ctx& __restrict c);' "$OUT/gen.inc" | grep -o 'f_[0-9A-F]*' | sort -u | sed 's/f_\(.*\)/{0x\1u, f_\1},/'
 echo '};') > "$OUT/gen_table.inc"
clang++ -std=gnu++20 -O2 -g -ffp-contract=off -w -Isrc -Ibuild/gen_vita -I"$OUT" -Itools/vita/tests \
    tools/vita/tests/test_w90.cpp -o "$OUT/test_w90"
for mode in 1 2 3; do "$OUT/test_w90" "$1" "${2:-100000}" "${3:-0}" "${4:-0}" "${5:-0}" $mode; done
echo "ALL OK"
