#!/bin/sh
# Builds the freestanding N64 benchmark (bench.bin) and the VR4300 cycle
# simulator that executes it. The benchmark is linked with the ROM build's
# own emulator object (build/gb.o), so it runs exactly the ROM's machine code.
# Normally called through "./build.sh sim", which builds gb.o first.
#   TC      directory with mips64-elf-gcc   (default: $N64_INST/bin)
#   OUT     output directory                (default: ../build/sim)
#   GBO     emulator object                 (default: ../build/gb.o)
#   HOSTCC  C compiler for the simulator    (default: cc)
#   BENCH_CFLAGS  extra flags for the benchmark (e.g. -DANG_AUDIO_RATE=22050)
set -e
cd "$(dirname "$0")"
TC=${TC:-$N64_INST/bin}
OUT=${OUT:-../build/sim}
GBO=${GBO:-../build/gb.o}
HOSTCC=${HOSTCC:-cc}
mkdir -p "$OUT"
"$TC/mips64-elf-gcc" -march=vr4300 -mtune=vr4300 -mabi=o64 -O2 -G0 -DN64 -ffreestanding -fno-pic -mno-abicalls -std=gnu17 -Wall ${BENCH_CFLAGS:-} -c bench_n64.c -o "$OUT/bench.o"
"$TC/mips64-elf-gcc" -march=vr4300 -mabi=o64 -nostdlib -T bench.ld -o "$OUT/bench.elf" "$OUT/bench.o" "$GBO" -lc -lgcc
"$TC/mips64-elf-objcopy" -O binary -j .params -j .text -j .rodata -j .data "$OUT/bench.elf" "$OUT/bench.bin"
"$TC/mips64-elf-nm" -n "$OUT/bench.elf" | grep -i " t " > "$OUT/syms.txt"
"$HOSTCC" -O2 -Wall -o "$OUT/vr4300sim" vr4300sim.c
