#!/bin/bash
# Wave 76 self-test on the Mac: guest scheduler with a limited stock of semaphores (test_sched.cpp).
# usage: tools/vita/tests/run_sched.sh [reads] [stock] [sched.cpp to test]
set -e
cd "$(dirname "$0")/../../.."
OUT=build/w76_test
mkdir -p "$OUT"
SRC="${3:-src/runtime/sched.cpp}"
# The Vita path of sched.cpp, without turning the other headers into Vita ones.
sed -e 's/defined(__vita__)/1/' -e '/#include <psp2\//d' "$SRC" > "$OUT/sched_under_test.cpp"
clang++ -std=gnu++20 -O1 -g -w ${SAN:-} -Isrc -I"$OUT" tools/vita/tests/test_sched.cpp -o "$OUT/test_sched"
"$OUT/test_sched" "${1:-2000}" "${2:-2000}"
