#!/bin/bash
# Wave 89 Mac test: the game's MPEG-1 decoder against the native kernels, on a real cutscene stream.
# usage: tools/vita/tests/run_w89.sh STREAM.m1v [pictures] [picture to save] [start byte] [fast half-pel]
set -e
cd "$(dirname "$0")/../../.."
OUT=build/w89_test
mkdir -p "$OUT"
ROOTS=$(grep -ho '^void f_[0-9A-F]\{8\}(Ctx& __restrict c) {' build/gen_vita/dol_*.cpp | grep -o 'f_[0-9A-F]*' | \
    awk '$0 >= "f_80144000" && $0 < "f_8015B300"' | sort -u)
python3 tools/vita/tests/extract_closure.py "$OUT/gen.inc" --roots $ROOTS
(echo 'static const struct { u32 addr; GuestFn fn; } kTable[] = {'
 grep -o '^void f_[0-9A-F]\{8\}(Ctx& __restrict c);' "$OUT/gen.inc" | grep -o 'f_[0-9A-F]*' | sort -u | sed 's/f_\(.*\)/{0x\1u, f_\1},/'
 echo '};') > "$OUT/gen_table.inc"
clang++ -std=gnu++20 -O2 -g -ffp-contract=off -w -Isrc -Ibuild/gen_vita -I"$OUT" -Itools/vita/tests \
    tools/vita/tests/test_w89.cpp -o "$OUT/test_w89"
clang++ -std=gnu++20 -O1 -g -fsanitize=address,undefined -w -Isrc tools/vita/tests/test_w89_yuv.cpp -o "$OUT/test_w89_yuv"
"$OUT/test_w89_yuv"
"$OUT/test_w89" "$@"
echo "ALL OK"
