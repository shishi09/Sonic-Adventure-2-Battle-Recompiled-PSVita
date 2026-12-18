#!/bin/bash
# Wave 56: native (Apple clang) compile of one generated DOL file with one section per function,
# so the link can place the hot functions together (tools/vita/hot_sections.ld).
# Wave 59: -fno-slp-vectorize (no NEON vst1 of c.r[3..6] right before calls, read back by ARM loads).
# Wave 64: -fwrapv-pointer (GMem's biased base in runtime/ctx.h is outside the buffer until a MEM1
# address is added). SA2B_PLAY=1: play build (-DSA2B_PLAY_BUILD: no profiler tags, no call-site LR)
# into build/vita_obj_play/dol.
f="$1"; base=$(basename "$f" .cpp)
OBJDIR=build/vita_obj/dol; PLAYDEF=""
if [ "${SA2B_PLAY:-0}" = 1 ]; then OBJDIR=build/vita_obj_play/dol; PLAYDEF="-DSA2B_PLAY_BUILD=1"; mkdir -p "$OBJDIR"; fi
exec "${VITA_CLANG:-/opt/homebrew/opt/llvm/bin/clang++}" --target=armv7a-unknown-none-eabi -mthumb -mcpu=cortex-a9 -mfpu=neon \
  -mfloat-abi=hard -fshort-enums -O3 -fno-math-errno -fno-trapping-math -fno-signed-zeros -freciprocal-math -fno-slp-vectorize -g0 \
  -std=gnu++20 -ffreestanding -fno-exceptions -fno-rtti -fno-threadsafe-statics -ffunction-sections -fwrapv-pointer \
  -D__vita__ -DSA2B_VITA -DSA2B_GAME_DLL -DNDEBUG $PLAYDEF -Isrc -Ibuild/gen_vita \
  -isystem build/vita_sysroot/arm-vita-eabi/include/c++/10.3.0 \
  -isystem build/vita_sysroot/arm-vita-eabi/include/c++/10.3.0/arm-vita-eabi \
  -isystem build/vita_sysroot/arm-vita-eabi/include -c "$f" -o "$OBJDIR/$base.o"
