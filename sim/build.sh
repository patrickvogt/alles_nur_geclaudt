#!/bin/sh
# Builds the freestanding N64 benchmark (bench.bin, runs the real emulator core
# compiled for the VR4300) and the VR4300 cycle simulator that executes it.
# Normally called through "./build.sh sim", which provides the toolchain.
#   TC      directory with mips64-elf-gcc   (default: $N64_INST/bin)
#   OUT     output directory                (default: ../build/sim)
#   HOSTCC  C compiler for the simulator    (default: cc)
set -e
cd "$(dirname "$0")"
TC=${TC:-$N64_INST/bin}
OUT=${OUT:-../build/sim}
HOSTCC=${HOSTCC:-cc}
mkdir -p "$OUT"
"$TC/mips64-elf-gcc" -march=vr4300 -mtune=vr4300 -mabi=o64 -O2 -G0 -DN64 -falign-functions=32 -ffunction-sections -fdata-sections -ffast-math -ftrapping-math -fno-associative-math -ftrivial-auto-var-init=pattern -ffreestanding -fno-pic -mno-abicalls -std=gnu17 -c bench_n64.c -o "$OUT/bench.o"
"$TC/mips64-elf-gcc" -march=vr4300 -mabi=o64 -nostdlib -T bench.ld -o "$OUT/bench.elf" "$OUT/bench.o" -lgcc
"$TC/mips64-elf-objcopy" -O binary -j .params -j .text -j .rodata -j .data "$OUT/bench.elf" "$OUT/bench.bin"
"$HOSTCC" -O2 -Wall -o "$OUT/vr4300sim" vr4300sim.c
