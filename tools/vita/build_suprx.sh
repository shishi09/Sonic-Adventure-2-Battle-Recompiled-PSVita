#!/usr/bin/env bash
# Fast PS Vita .suprx builder:
#   1. Cross-compiles freestanding REL C++ chunks natively on macOS (Apple Silicon LLVM -> ARMv7 Thumb-2 ELF)
#   2. Links and packs compressed .suprx modules inside VitaSDK Docker
# Usage:
#   bash tools/vita/build_suprx.sh rel_titleD rel_advertiseD rel_eventD rel_stg13D
#   bash tools/vita/build_suprx.sh --all
# Wave 64: SA2B_PLAY=1 builds the play variant (-DSA2B_PLAY_BUILD: no profiler tags, no call-site LR)
# into build/vita_modules_play (deployed to ux0:data/sa2b/modules_play).
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
cd "$ROOT"

CLANG="${VITA_CLANG:-/opt/homebrew/opt/llvm/bin/clang++}"  # any LLVM clang++ with the ARM target
CLANG_FLAGS="--target=armv7a-none-eabihf -mthumb -mcpu=cortex-a9 -mfpu=neon -mfloat-abi=hard -fshort-enums -std=gnu++20 -O3 -fno-trapping-math -fno-signed-zeros -freciprocal-math -fno-slp-vectorize -g0 -ffreestanding -fno-math-errno -fno-exceptions -fno-rtti -fno-threadsafe-statics -fno-unwind-tables -fno-asynchronous-unwind-tables -fwrapv-pointer -Isrc -Ibuild/gen_vita"
MODDIR=build/vita_modules
if [ "${SA2B_PLAY:-0}" = 1 ]; then
    MODDIR=build/vita_modules_play
    CLANG_FLAGS="$CLANG_FLAGS -DSA2B_PLAY_BUILD=1"
fi

mkdir -p "$MODDIR/obj" "$MODDIR/suprx"

MODS=()
if [ "${1:-}" = "--all" ]; then
    while IFS=$'\t' read -r id base chunks; do
        MODS+=("$base")
    done < build/gen_vita/vita_rel_manifest.tsv
else
    MODS=("$@")
fi

if [ "${#MODS[@]}" -eq 0 ]; then
    echo "Usage: $0 <rel_base...> | --all"
    exit 1
fi

# Step 1: Collect all .cpp files for selected modules and compile in parallel natively on macOS
SRCS=()
for base in "${MODS[@]}"; do
    for f in build/gen_vita/"${base}"_*.cpp; do
        [ -f "$f" ] && SRCS+=("$f")
    done
done

echo "[1/2] Compiling ${#SRCS[@]} C++ files across ${#MODS[@]} REL modules (Apple Silicon LLVM)..."
printf '%s\n' "${SRCS[@]}" | xargs -P 8 -n 1 sh -c '
    src="$1"
    obj="'"$MODDIR"'/obj/$(basename "$src" .cpp).o"
    if [ -f "$obj" ] && [ "$obj" -nt "$src" ]; then exit 0; fi
    '"$CLANG"' '"$CLANG_FLAGS"' -c "$src" -o "$obj"
' _

# Step 2: Link each module into .suprx inside a single VitaSDK Docker invocation
echo "[2/2] Linking ${#MODS[@]} .suprx modules with VitaSDK..."
MOD_LIST="$(printf '%s ' "${MODS[@]}")"
docker run --rm --platform linux/amd64 \
    -v "$ROOT:/work" -w /work vitasdk/vitasdk:latest bash -c '
    set -euo pipefail
    for base in '"$MOD_LIST"'; do
        out="'"$MODDIR"'/suprx/${base}.suprx"
        objs=('"$MODDIR"'/obj/"${base}"_*.o)
        if [ -f "$out" ]; then
            stale=0
            for o in "${objs[@]}"; do
                if [ "$o" -nt "$out" ]; then stale=1; break; fi
            done
            if [ "$stale" -eq 0 ]; then continue; fi
        fi
        elf="'"$MODDIR"'/obj/${base}.elf"
        velf="'"$MODDIR"'/obj/${base}.velf"
        padc="'"$MODDIR"'/obj/${base}.pad.c"
        pado="'"$MODDIR"'/obj/${base}.pad.o"
        link_mod() { arm-vita-eabi-gcc -Wl,-q -nostdlib -e module_start "${objs[@]}" "$@" -lm -lc -lgcc -lSceLibKernel_stub -lSceKernelThreadMgr_stub -lSceSysmem_stub -o "$elf"; }
        # Bytes between the end of the code segment and the data segment.
        gap_of() {
            local l
            l=$(arm-vita-eabi-readelf -lW "$elf" | awk "\$1 == \"LOAD\" { print \$3, \$6 }" | head -2 | tr "\n" " ")
            set -- $l
            if [ $# -lt 4 ]; then echo 99999; return; fi
            echo $(( $3 - ($1 + $2) ))
        }
        # Wave 64: vita-elf-create appends SCE data (~150 bytes) at the end of the code segment and
        # segfaults ("segment 1 overlaps") when the code ends just before the data page. Then relink
        # with .rodata padding that pushes the data segment to the next page (as build_vita.sh does).
        fix_gap() {
            local g pad
            g=$(gap_of)
            if [ "$g" -lt 1024 ]; then
                pad=$(( g + 256 ))
                printf "__attribute__((used)) const unsigned char sa2b_module_pad[%d] = {1};\n" "$pad" > "$padc"
                arm-vita-eabi-gcc -c "$padc" -o "$pado" || return 1
                link_mod "$pado" -Wl,--undefined=sa2b_module_pad || return 1
                echo "  [PAD] ${base}: code-data gap $g bytes, relinked with $pad bytes of .rodata (gap now $(gap_of))"
            fi
        }
        ok=0
        for attempt in 1 2 3 4 5; do
            if link_mod && fix_gap && \
               arm-vita-eabi-objcopy -R .note.GNU-stack -R .comment "$elf" && \
               vita-elf-create -n -e tools/vita/rel_exports.yml "$elf" "$velf" && \
               vita-make-fself -c "$velf" "$out"; then
                ok=1
                break
            fi
            echo "  [RETRY $attempt] Transient QEMU failure on ${base}, retrying..."
        done
        if [ "$ok" -ne 1 ]; then
            echo "[ERR] Failed linking ${base}.suprx after 5 attempts"
            exit 1
        fi
        printf "  %-28s %s\n" "${base}.suprx" "$(du -h "$out" | cut -f1)"
    done
'
