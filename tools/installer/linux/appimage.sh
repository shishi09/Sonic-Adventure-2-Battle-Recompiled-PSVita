#!/bin/bash
# One file that runs on most 64-bit PCs, from the folder made by package.sh linux:
#   appimage.sh <AppDir> <runtime-x86_64 (github.com/AppImage/type2-runtime)> <out.AppImage>
set -euo pipefail
TMP=$(mktemp)
rm -f "$TMP"
mksquashfs "$1" "$TMP" -root-owned -noappend -comp zstd -Xcompression-level 19 -b 1M -mkfs-time 0 -all-time 0 -no-xattrs -quiet -no-progress
cat "$2" "$TMP" > "$3"
chmod +x "$3"
rm -f "$TMP"
