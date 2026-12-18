#!/usr/bin/env bash
# Wave 60 differential test of the recompiler's "integer registers as locals" (gpr:: in
# src/recompiler/emit.cpp). Builds the recompiler, generates main.dol twice in test mode (reference
# with the default output, and with SA2B_GPR_LOCALS=1), compiles both for the Mac against tools/vita/gpr_test,
# and runs every function from random states on both. Needs orig/main.dol (the user's own disc).
# Usage (repo root): bash tools/vita/gpr_test/run.sh [seeds=3]
set -euo pipefail
cd "$(dirname "$0")/../../.."
CXX=/opt/homebrew/opt/llvm/bin/clang++
OUT=build/gpr_test
T=tools/vita/gpr_test
mkdir -p "$OUT"
echo "[1/4] recompiler"
$CXX -std=c++20 -O2 -Isrc src/recompiler/{image,analyze,emit,build}.cpp tools/recomp/sa2recompile.cpp -o "$OUT/sa2rc"
echo "[2/4] generating reference and locals trees (test stubs)"
gen() {
    rm -rf "$OUT/$1"
    env SA2B_TEST_STUBS=1 $2 "$OUT/sa2rc" --dol orig/main.dol --rels orig/rel --names config/GSNE8P/names.txt \
        --patches config/GSNE8P/patches.txt --out "$OUT/$1" --vita > "$OUT/$1.log" 2>&1
}
gen old "" &
gen new SA2B_GPR_LOCALS=1 &
wait
grep "\[gpr\]" "$OUT/new.log" || true
awk -F'\t' '!/^#/ { printf "&f_%s,\n", $1 }' "$OUT/new/gpr_abi.tsv" > "$OUT/old/fnlist.inc"
cp "$OUT/old/fnlist.inc" "$OUT/new/fnlist.inc"
echo "[3/4] compiling both sides"
FLAGS="-std=gnu++20 -O1 -fno-strict-aliasing -ffp-contract=off -w -DSA2B_VITA_BUILD -DSA2B_GAME_DLL -DNDEBUG -Isrc"
mkdir -p "$OUT/obj"
ls "$OUT"/old/dol_[0-9]*.cpp "$OUT"/new/dol_[0-9]*.cpp | xargs -P 8 -n 1 sh -c '
    src="$1"; side=$(basename $(dirname "$src")); obj="'"$OUT"'/obj/${side}_$(basename "$src" .cpp).o"
    '"$CXX"' '"$FLAGS"' -Drt=rt_${side} -I$(dirname "$src") -c "$src" -o "$obj"
' _
$CXX $FLAGS -DSIDE=0 -I"$OUT/old" -I"$T" -c "$T/shim.cpp" -o "$OUT/obj/shim_old.o"
$CXX $FLAGS -DSIDE=1 -I"$OUT/new" -I"$T" -c "$T/shim.cpp" -o "$OUT/obj/shim_new.o"
$CXX $FLAGS -O2 -I"$T" -c "$T/main.cpp" -o "$OUT/obj/main.o"
$CXX "$OUT"/obj/*.o -o "$OUT/gpr_test"
echo "[4/4] running"
"$OUT/gpr_test" "$OUT/new/gpr_abi.tsv" "${1:-3}"
