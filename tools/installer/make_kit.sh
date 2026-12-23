#!/bin/bash
# Makes the installer's "kit": everything src/installer/engine.cpp needs that is the same on Windows,
# macOS and Linux. No game code in it: this project's own objects, open source libraries, settings.
#
#   make_kit.sh <sources+build of the release> <VitaSDK with its target libraries> <linker driver> <out>
#
#   1: a checkout with build/vita_obj_play/{rt,vita} built by tools/vita/build_vita.sh (play build)
#   2: a folder with arm-vita-eabi/lib and lib/gcc/arm-vita-eabi/<version> (the SDK those were built with)
#   3: any arm-vita-eabi-g++ (only asked how it would link: -###)
set -euo pipefail
SRC=$1 SDK=$2 GXX=$3 OUT=$4
HERE=$(cd "$(dirname "$0")" && pwd)
VERSION=${VERSION:?game version, e.g. VERSION=1.0}
GCC=$(echo "$SDK"/lib/gcc/arm-vita-eabi/*)
rm -rf "$OUT"; mkdir -p "$OUT"/{cfg,ours,lib,include/runtime,licenses}

# our own code, already compiled (the runtime and the Vita layer)
RT=$(sed -n '/^RT_SRCS/,/)/p' "$SRC/tools/vita/build_vita.sh" | grep -oE '[a-z_0-9]+\.cpp' | sed 's/\.cpp//')
VITA=$(sed -n '/^VITA_SRCS/,/)/p' "$SRC/tools/vita/build_vita.sh" | grep -oE '[a-z_0-9]+\.cpp' | sed 's/\.cpp//')
[ -n "$RT" ] && [ -n "$VITA" ]
OURS=()
for o in $RT; do cp "$SRC/build/vita_obj_play/rt/$o.o" "$OUT/ours/"; OURS+=("ours/$o.o"); done
for o in $VITA; do cp "$SRC/build/vita_obj_play/vita/$o.o" "$OUT/ours/"; OURS+=("ours/$o.o"); done

# how the compiler driver links the program and a module, as plain linker arguments
plain() {  # drops the driver's own paths and the LTO plugin; libraries come from lib/
    python3 -c '
import re, shlex, sys
line = [l for l in sys.stdin if "collect2" in l][-1]
out, skip = [], False
for w in shlex.split(line)[1:]:
    if skip: skip = False; continue
    if w == "-plugin": skip = True; continue
    if w.startswith(("-plugin-opt", "--sysroot", "-L")): continue
    m = re.search(r"/(crt\w*\.o)$", w)
    out.append("lib/" + m.group(1) if m else w)
print("\n".join(["-Llib"] + out))'
}
LIBS=$(sed -n '/-lvitaGL/,/[^\\]$/p' "$SRC/tools/vita/build_vita.sh" | grep -oE '\-l[A-Za-z_+0-9]+' | tr '\n' ' ')
WRAPS=$(grep -oE -- '-Wl,--wrap=[A-Za-z]+' "$SRC/tools/vita/build_vita.sh" | sort -u | tr '\n' ' ')
"$GXX" '-###' -pthread -Wl,-q $WRAPS -Wl,--section-ordering-file=cfg/hot_sections.ld -o @OUT "${OURS[@]}" GAME.o PAD.o $LIBS 2>&1 |
    plain | sed 's/^GAME.o$/@GAME/; s/^PAD.o$/@PAD/' > "$OUT/cfg/eboot.link"
"$GXX" '-###' -Wl,-q -nostdlib -e module_start -o @OUT GAME.o PAD.o -lm -lc -lgcc -lSceLibKernel_stub -lSceKernelThreadMgr_stub -lSceSysmem_stub 2>&1 |
    plain | sed 's/^GAME.o$/@GAME/; s/^PAD.o$/@PAD/' > "$OUT/cfg/module.link"
grep -q '^@GAME$' "$OUT/cfg/eboot.link" && grep -q '^@OUT$' "$OUT/cfg/module.link"

# the libraries those two name, and nothing else of the SDK
take() {
    for d in "$SDK/arm-vita-eabi/lib" "$GCC"; do [ -f "$d/$1" ] && cp "$d/$1" "$OUT/lib/" && return; done
    echo "$1: not in the SDK" >&2; exit 1
}
for l in $(cat "$OUT/cfg/eboot.link" "$OUT/cfg/module.link" | grep -oE '^-l.*' | sort -u | sed 's/^-l//'); do
    take "lib$l.a"
done
for o in $(grep -ohE '^lib/crt\w*\.o' "$OUT/cfg/eboot.link" | sort -u); do
    take "$(basename "$o")"
done

# compiling the game's translated code: the flags of the release build; no system headers needed, and
# no compiler name in the files, so that every system makes the same ones
{
    echo "# main.dol (tools/vita/cc_dol_fs.sh)"
    sed -n '/^exec/,$p' "$SRC/tools/vita/cc_dol_fs.sh" | tr ' \\' '\n\n' | grep -E '^-' | grep -vE '^-(I|isystem|c$|o$)'
    printf '%s\n' -DSA2B_PLAY_BUILD=1 -fno-ident -nostdinc -Iinclude -Igen
} > "$OUT/cfg/compile_dol.args"
{
    echo "# the modules (tools/vita/build_suprx.sh)"
    sed -n 's/^CLANG_FLAGS="\(--target.*\)"$/\1/p' "$SRC/tools/vita/build_suprx.sh" | tr ' ' '\n' | grep -E '^-' | grep -v '^-I'
    printf '%s\n' -DSA2B_PLAY_BUILD=1 -fno-ident -nostdinc -Iinclude -Igen
} > "$OUT/cfg/compile_rel.args"
grep -q -- '-O3' "$OUT/cfg/compile_dol.args" && grep -q -- '-O3' "$OUT/cfg/compile_rel.args"

cp "$SRC"/tools/vita/hot_sections.ld "$SRC"/tools/vita/rel_exports.yml "$SRC"/config/GSNE8P/names.txt "$SRC"/config/GSNE8P/patchpoints.txt \
   "$SRC"/res/vita/sce_sys/livearea/contents/template.xml "$OUT/cfg/"
# the application's identity card (title, id: nothing of the game) as the release build made it: other
# versions of vita-mksfoex write other defaults
unzip -p "$SRC/build/sa2b_vita_play.vpk" sce_sys/param.sfo > "$OUT/cfg/param.sfo"
cp "$SRC"/src/runtime/{ctx,modules,abi,vita_abi}.h "$OUT/include/runtime/"
cp "$HERE"/kit/licenses/* "$OUT/licenses/" 2>/dev/null || true
[ -f "$HERE/kit/expected.txt" ] && cp "$HERE/kit/expected.txt" "$OUT/"
printf 'version=%s\n' "$VERSION" > "$OUT/kit.txt"
du -sh "$OUT"; ls "$OUT/ours" | wc -l; ls "$OUT/lib"
