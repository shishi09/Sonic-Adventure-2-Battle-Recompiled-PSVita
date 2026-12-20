#!/usr/bin/env bash
set -euo pipefail

CXX="arm-vita-eabi-g++"
# Wave 64: SA2B_PLAY=1 builds the play variant: every file with -DSA2B_PLAY_BUILD (generated code: no
# profiler tags, no call-site LR; runtime: modules_play/, boot_play.log, no [top10]/[incl]) into
# build/vita_obj_play and build/sa2b_vita_play.vpk, title ID SA2BVITA2 so both bubbles coexist.
OBJ=build/vita_obj; VPKDIR=build/vita_vpk; VPK=build/sa2b_vita.vpk
TITLE_ID=SA2BVITA1; TITLE="Sonic Adventure 2 Battle"; PLAYDEF=""
if [ "${SA2B_PLAY:-0}" = 1 ]; then
    OBJ=build/vita_obj_play; VPKDIR=build/vita_vpk_play; VPK=build/sa2b_vita_play.vpk
    TITLE_ID=SA2BVITA2; TITLE="Sonic Adventure 2 Battle"; PLAYDEF="-DSA2B_PLAY_BUILD=1"
fi
COMMON_FLAGS="-std=gnu++20 -mthumb -mcpu=cortex-a9 -mtune=cortex-a9 -mfpu=neon -mfloat-abi=hard -O2 -fno-math-errno -fno-trapping-math -g0 $PLAYDEF -Isrc -Ibuild/gen_vita"
RT_FLAGS="$COMMON_FLAGS -fno-rtti"
FAST_FLAGS="-std=gnu++20 -mthumb -mcpu=cortex-a9 -mtune=cortex-a9 -mfpu=neon -mfloat-abi=hard -O3 -fno-math-errno -fno-trapping-math -fno-signed-zeros -freciprocal-math -funroll-loops -g0 $PLAYDEF -Isrc -Ibuild/gen_vita -fno-rtti -ffunction-sections"
DOL_FLAGS="-std=gnu++20 -mthumb -mcpu=cortex-a9 -mtune=cortex-a9 -mfpu=neon -mfloat-abi=hard -O3 -fno-math-errno -fno-trapping-math -fno-signed-zeros -fno-rounding-math -fassociative-math -freciprocal-math -g0 -Isrc -Ibuild/gen_vita -ffreestanding -fno-exceptions -fno-rtti -fno-threadsafe-statics -fwrapv-pointer -DSA2B_GAME_DLL $PLAYDEF"

mkdir -p $OBJ/rt $OBJ/vita $OBJ/dol $VPKDIR/sce_sys

# An object older than one of its headers must be rebuilt: in Wave 96 the menu kept the old layout of
# VitaConfig and saved shifted settings. No header list = built before Wave 98 = rebuilt once.
up_to_date() {
    local src="$1" obj="$2" dep="$3" h
    [ -f "$obj" ] && [ "$obj" -nt "$src" ] || return 1
    [ -n "$dep" ] || return 0
    [ -f "$dep" ] || return 1
    for h in $(sed -e 's/^[^ ]*: *//' -e 's/\\$//' "$dep"); do
        [ -f "$h" ] && [ ! "$h" -nt "$obj" ] || return 1
    done
}

compile_with_retry() {
    local flags="$1"
    local src="$2"
    local obj="$3"
    local dep="${4:-}"  # Wave 98: list of the headers the object was built from (runtime and Vita files)
    if up_to_date "$src" "$obj" "$dep"; then
        return 0
    fi
    [ -z "$dep" ] || flags="$flags -MMD -MF $dep"
    for attempt in 1 2 3 4 5; do
        echo "[CC] $src -> $obj (try $attempt)"
        rc=0
        $CXX $flags -c "$src" -o "$obj" || rc=$?
        if [ "$rc" -eq 0 ]; then
            return 0
        fi
        if [ "$rc" -ne 139 ] && [ "$rc" -ne 4 ]; then
            echo "[ERR] Compile failed on $src (rc=$rc)"
            exit "$rc"
        fi
        echo "[WARN] Transient QEMU crash ($rc) on $src, retrying..."
    done
    echo "[ERR] Failed after 5 retries on $src"
    exit 1
}

# 0. Wave 68: 500 MHz kernel plugin + user bridge (build/vita_oc/, packed at the VPK root).
# Wave 71: off by default (PSVshell owns 500 MHz). SA2B_BUILTIN_OC=1 builds and packs it again (also
# set kBuiltinOc = true in src/vita/vita_oc.cpp); the eboot is then unsafe, which taiHEN requires.
SA2B_BUILTIN_OC=${SA2B_BUILTIN_OC:-0}
OC_PACK=()
FSELF_SAFE=(-s)
if [ "$SA2B_BUILTIN_OC" = "1" ]; then
    bash tools/vita/build_oc.sh
    OC_PACK=(-a build/vita_oc/sa2b_oc.skprx=sa2b_oc.skprx -a build/vita_oc/sa2b_oc_user.suprx=sa2b_oc_user.suprx)
    FSELF_SAFE=()
fi

# Wave 98: runtime and Vita files compiled JOBS at a time (3: the big ones need about 1 GB each).
JOBS=${JOBS:-3}
PIDS=()
compile_bg() {
    while [ "$(jobs -rp | wc -l)" -ge "$JOBS" ]; do wait -n 2>/dev/null || sleep 0.1; done  # bash 3.2 (macOS) has no wait -n
    compile_with_retry "$@" &
    PIDS+=("$!")
}
compile_wait() {
    local p failed=0
    for p in ${PIDS[@]+"${PIDS[@]}"}; do wait "$p" || failed=1; done
    PIDS=()
    [ "$failed" = 0 ] || { echo "[ERR] compilation failed, see above" >&2; exit 1; }
}

# 1. Core portable runtime files
RT_SRCS=(
    src/runtime/ax.cpp
    src/runtime/cpu.cpp
    src/runtime/dispatch.cpp
    src/runtime/dsp.cpp
    src/runtime/exi.cpp
    src/runtime/hle.cpp
    src/runtime/hle_dvd.cpp
    src/runtime/hle_hw.cpp
    src/runtime/hle_os.cpp
    src/runtime/memory.cpp
    src/runtime/mmio.cpp
    src/runtime/sched.cpp
)
VITA_SRCS=(
    src/vita/vita_main.cpp
    src/vita/vita_rel_loader.cpp
    src/vita/vita_stubs.cpp
    src/vita/vita_gx.cpp
    src/vita/vita_audio.cpp
    src/vita/vita_hle_fast.cpp
    src/vita/vita_overlay.cpp
    src/vita/vita_event_fix.cpp
    src/vita/vita_event_test.cpp
    src/vita/vita_mpeg_fast.cpp
    src/vita/vita_audio_fast.cpp
    src/vita/vita_oc.cpp
    src/vita/vita_perf.cpp
)

OBJS=()
for s in "${RT_SRCS[@]}"; do
    base="$(basename "$s" .cpp)"
    obj="$OBJ/rt/${base}.o"
    if [ "$base" = "ax" ] || [ "$base" = "cpu" ]; then
        compile_bg "$FAST_FLAGS" "$s" "$obj" "${obj%.o}.d"
    else
        compile_bg "$RT_FLAGS" "$s" "$obj" "${obj%.o}.d"
    fi
    OBJS+=("$obj")
done

for s in "${VITA_SRCS[@]}"; do
    base="$(basename "$s" .cpp)"
    obj="$OBJ/vita/${base}.o"
    if [ "$base" = "vita_gx" ] || [ "$base" = "vita_audio" ] || [ "$base" = "vita_hle_fast" ] || [ "$base" = "vita_mpeg_fast" ]; then
        compile_bg "$FAST_FLAGS" "$s" "$obj" "${obj%.o}.d"
    else
        compile_bg "$RT_FLAGS" "$s" "$obj" "${obj%.o}.d"
    fi
    OBJS+=("$obj")
done
compile_wait

# 2. main.dol chunks (24 files) + tables
for i in $(seq -w 0 23); do
    s="build/gen_vita/dol_${i}.cpp"
    obj="$OBJ/dol/dol_${i}.o"
    compile_with_retry "$DOL_FLAGS" "$s" "$obj"
    OBJS+=("$obj")
done
compile_with_retry "$DOL_FLAGS" "build/gen_vita/dol_table.cpp" "$OBJ/dol/dol_table.o"
compile_with_retry "$DOL_FLAGS" "build/gen_vita/rel_index.cpp" "$OBJ/dol/rel_index.o"
OBJS+=("$OBJ/dol/dol_table.o" "$OBJ/dol/rel_index.o")

# 3. Link eboot.bin & pack VPK (with vitaGL, SceAudio, and LiveArea assets)
echo "[LD] Linking $VPKDIR/sa2b_vita.elf (${#OBJS[@]} objects)..."
link_elf() {
    # Wave 56: hot functions (profiler data, tools/vita/hot_sections.ld) placed together in .text.
    local ORDER=()
    [ -f tools/vita/hot_sections.ld ] && ORDER=(-Wl,--section-ordering-file=tools/vita/hot_sections.ld)
    # Wave 72: --wrap lets vita_perf.cpp time each GPU scene vitaGL sends.
    $CXX -pthread -Wl,-q -Wl,--wrap=sceGxmEndScene "${ORDER[@]}" -o $VPKDIR/sa2b_vita.elf "${OBJS[@]}" "$@" \
        -lvitaGL -lvitashark -lSceShaccCgExt -lmathneon -ltaihen_stub \
        -lstdc++ -lm \
        -lSceGxm_stub -lSceDisplay_stub -lSceCommonDialog_stub -lSceAppMgr_stub -lSceAppUtil_stub \
        -lSceShaccCg_stub -lSceKernelDmacMgr_stub -lSceRtc_stub -lSceSysmodule_stub \
        -lSceAudio_stub -lSceCtrl_stub -lScePower_stub \
        -lSceSysmem_stub -lSceIofilemgr_stub -lSceKernelThreadMgr_stub \
        -lSceKernelModulemgr_stub -lSceLibKernel_stub -lSceProcessmgr_stub
}
link_elf
# vita-elf-create appends ~3.5 KB of SCE module data at the end of the code segment. When the code
# ends less than a page before the data segment, it fails ("segment 1 overlaps"). Then relink with
# .rodata padding that pushes the end of the code just past the page boundary (gap ~4 KB).
seg_gap() {
    local loads va1 ms1 va2 ms2
    mapfile -t loads < <(arm-vita-eabi-readelf -lW $VPKDIR/sa2b_vita.elf | awk '$1 == "LOAD" { print $3, $6 }')
    read -r va1 ms1 <<< "${loads[0]}"
    read -r va2 ms2 <<< "${loads[1]}"
    echo $(( va2 - (va1 + ms1) ))
}
GAP="$(seg_gap)"
echo "[LD] gap between code and data segments: ${GAP} bytes"
if [ -n "$GAP" ] && [ "$GAP" -lt 4096 ]; then
    PAD=$((GAP + 4096))
    printf '__attribute__((used)) const unsigned char sa2b_segment_pad[%d] = {1};\n' "$PAD" \
        > $OBJ/segment_pad.c
    arm-vita-eabi-gcc -c $OBJ/segment_pad.c -o $OBJ/segment_pad.o
    echo "[LD] relinking with ${PAD} bytes of .rodata padding"
    link_elf $OBJ/segment_pad.o -Wl,--undefined=sa2b_segment_pad
    echo "[LD] new gap: $(seg_gap) bytes"
fi

arm-vita-eabi-size $VPKDIR/sa2b_vita.elf
arm-vita-eabi-strip -g $VPKDIR/sa2b_vita.elf

vita-elf-create $VPKDIR/sa2b_vita.elf $VPKDIR/sa2b_vita.velf
# Wave 69 made the eboot unsafe for the bundled 500 MHz plugin (taiHEN refuses taiLoadStartKernelModule
# to safe apps, 0x90010009). Wave 71: safe again (-s) unless SA2B_BUILTIN_OC=1.
vita-make-fself ${FSELF_SAFE[@]+"${FSELF_SAFE[@]}"} -c $VPKDIR/sa2b_vita.velf $VPKDIR/eboot.bin
vita-mksfoex -s TITLE_ID="$TITLE_ID" "$TITLE" $VPKDIR/sce_sys/param.sfo
# Bubble images: made by tools/vita/mklivearea.py (from the player's disc, never committed).
for f in icon0.png bg.png startup.png; do
    [ -f build/livearea/$f ] || { echo "build/livearea/$f is missing: run python3 tools/vita/mklivearea.py --disc orig/disc" >&2; exit 1; }
done
rm -f $VPK
vita-pack-vpk -s $VPKDIR/sce_sys/param.sfo -b $VPKDIR/eboot.bin \
    -a build/livearea/icon0.png=sce_sys/icon0.png \
    -a build/livearea/bg.png=sce_sys/livearea/contents/bg.png \
    -a build/livearea/startup.png=sce_sys/livearea/contents/startup.png \
    -a res/vita/sce_sys/livearea/contents/template.xml=sce_sys/livearea/contents/template.xml \
    ${OC_PACK[@]+"${OC_PACK[@]}"} \
    $VPK
ls -lh $VPKDIR/eboot.bin $VPK

# Wave 72: SA2B_PMU=1 also packs build/sa2b_vita_pmu.vpk: the same game + the performance counter plugin
# (src/vita/pmu/, measurement only). taiHEN only lets an unsafe app load a kernel plugin, so this VPK
# alone gets an unsafe eboot; it needs "Enable Unsafe Homebrew" on the Vita. Same bubble as the measure VPK.
if [ "${SA2B_PMU:-0}" = 1 ] && [ "${SA2B_PLAY:-0}" != 1 ]; then
    bash tools/vita/build_pmu.sh
    PMU_VPK=build/sa2b_vita_pmu.vpk
    vita-make-fself -c $VPKDIR/sa2b_vita.velf $VPKDIR/eboot_pmu.bin
    rm -f $PMU_VPK
    vita-pack-vpk -s $VPKDIR/sce_sys/param.sfo -b $VPKDIR/eboot_pmu.bin \
        -a build/livearea/icon0.png=sce_sys/icon0.png \
        -a build/livearea/bg.png=sce_sys/livearea/contents/bg.png \
        -a build/livearea/startup.png=sce_sys/livearea/contents/startup.png \
        -a res/vita/sce_sys/livearea/contents/template.xml=sce_sys/livearea/contents/template.xml \
        -a build/vita_pmu/sa2b_pmu.skprx=sa2b_pmu.skprx \
        -a build/vita_pmu/sa2b_pmu_user.suprx=sa2b_pmu_user.suprx \
        $PMU_VPK
    ls -lh $PMU_VPK
fi
