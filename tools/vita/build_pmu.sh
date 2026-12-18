#!/usr/bin/env bash
# Wave 72: builds the performance counter plugin (sa2b_pmu.skprx) and its user bridge
# (sa2b_pmu_user.suprx) into build/vita_pmu/. Runs inside the vitasdk container (build_vita.sh, SA2B_PMU=1).
set -euo pipefail
cd "$(dirname "$0")/../.."
SRC=src/vita/pmu
OUT=build/vita_pmu
if [ -f $OUT/sa2b_pmu.skprx ] && [ -f $OUT/sa2b_pmu_user.suprx ] && \
   [ -z "$(find $SRC tools/vita/build_pmu.sh -newer $OUT/sa2b_pmu_user.suprx -type f)" ]; then
    exit 0
fi
rm -rf "${OUT:?}"
mkdir -p $OUT/stubs
CFLAGS="-Wall -O2 -mthumb -mcpu=cortex-a9 -fno-builtin -nostartfiles -Wno-attribute-alias"

echo "[PMU] kernel plugin"
arm-vita-eabi-gcc $CFLAGS -Wl,-q -nostdlib -o $OUT/sa2b_pmu.elf $SRC/sa2b_pmu_kernel.c \
    -lSceSysmemForDriver_stub -lgcc
vita-elf-create -e $SRC/sa2b_pmu.yml $OUT/sa2b_pmu.elf $OUT/sa2b_pmu.velf
vita-make-fself -c $OUT/sa2b_pmu.velf $OUT/sa2b_pmu.skprx

echo "[PMU] user stubs"
vita-elf-export k $OUT/sa2b_pmu.elf $SRC/sa2b_pmu.yml $OUT/sa2b_pmu_nids.yml
vita-libs-gen $OUT/sa2b_pmu_nids.yml $OUT/stubs
make -s -C $OUT/stubs >/dev/null

echo "[PMU] user bridge"
arm-vita-eabi-gcc $CFLAGS -Wl,-q -nostdlib -e module_start -o $OUT/sa2b_pmu_user.elf $SRC/sa2b_pmu_user.c \
    -L$OUT/stubs -lsa2b_pmu_stub -lgcc
vita-elf-create -n -e $SRC/sa2b_pmu_user.yml $OUT/sa2b_pmu_user.elf $OUT/sa2b_pmu_user.velf
vita-make-fself -c $OUT/sa2b_pmu_user.velf $OUT/sa2b_pmu_user.suprx
ls -l $OUT/sa2b_pmu.skprx $OUT/sa2b_pmu_user.suprx
