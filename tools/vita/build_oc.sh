#!/usr/bin/env bash
# Wave 68: builds the 500 MHz kernel plugin (sa2b_oc.skprx) and its user bridge (sa2b_oc_user.suprx)
# into build/vita_oc/. Runs inside the vitasdk container (called by build_vita.sh).
set -euo pipefail
cd "$(dirname "$0")/../.."
SRC=src/vita/oc
OUT=build/vita_oc
if [ -f $OUT/sa2b_oc.skprx ] && [ -f $OUT/sa2b_oc_user.suprx ] && \
   [ -z "$(find $SRC tools/vita/build_oc.sh -newer $OUT/sa2b_oc_user.suprx -type f)" ]; then
    exit 0
fi
rm -rf "${OUT:?}"
mkdir -p $OUT/stubs
CFLAGS="-Wall -O2 -mthumb -mcpu=cortex-a9 -fno-builtin -nostartfiles -Wno-attribute-alias"

echo "[OC] kernel plugin"
arm-vita-eabi-gcc $CFLAGS -Wl,-q -nostdlib -o $OUT/sa2b_oc.elf $SRC/sa2b_oc_kernel.c \
    -ltaihenForKernel_stub -ltaihenModuleUtils_stub -lScePowerForDriver_stub -lgcc
vita-elf-create -e $SRC/sa2b_oc.yml $OUT/sa2b_oc.elf $OUT/sa2b_oc.velf
vita-make-fself -c $OUT/sa2b_oc.velf $OUT/sa2b_oc.skprx

echo "[OC] user stubs"
vita-elf-export k $OUT/sa2b_oc.elf $SRC/sa2b_oc.yml $OUT/sa2b_oc_nids.yml
vita-libs-gen $OUT/sa2b_oc_nids.yml $OUT/stubs
make -s -C $OUT/stubs >/dev/null

echo "[OC] user bridge"
arm-vita-eabi-gcc $CFLAGS -Wl,-q -nostdlib -e module_start -o $OUT/sa2b_oc_user.elf $SRC/sa2b_oc_user.c \
    -L$OUT/stubs -lsa2b_oc_stub -lgcc
vita-elf-create -n -e $SRC/sa2b_oc_user.yml $OUT/sa2b_oc_user.elf $OUT/sa2b_oc_user.velf
vita-make-fself -c $OUT/sa2b_oc_user.velf $OUT/sa2b_oc_user.suprx
ls -l $OUT/sa2b_oc.skprx $OUT/sa2b_oc_user.suprx
