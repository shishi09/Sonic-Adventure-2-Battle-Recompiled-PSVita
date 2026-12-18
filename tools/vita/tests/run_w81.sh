#!/usr/bin/env bash
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/../../.." && pwd)"
OUT="${TMPDIR:-/tmp}/test_w81"
clang++ -std=c++20 -O2 -Wall -Wextra ${SAN:-} -I"$ROOT/src" "$ROOT/tools/vita/tests/test_w81.cpp" -o "$OUT"
"$OUT"
