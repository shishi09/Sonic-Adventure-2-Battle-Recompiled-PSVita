#!/bin/bash
# Wave 98 test on the Mac: the game's menu sounds (WAV files in build/w98_test) and config.ini repair.
set -e
cd "$(dirname "$0")/../../.."
OUT=build/w98_test; mkdir -p "$OUT"
INI=build/config_card_wave96.ini; [ -f "$INI" ] || INI=-
clang++ -std=gnu++20 -O1 -g -Wall -Wextra ${SAN:-} -Isrc tools/vita/tests/test_w98.cpp -o "$OUT/t"
"$OUT/t" orig/disc/menu.mlt "$INI" "$OUT" "$@"
