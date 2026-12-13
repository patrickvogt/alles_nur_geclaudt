#!/bin/sh
# Finds the best GB_OFFSET (see gb.h): the position of gb_t inside its 8 KiB
# D-cache window. For every candidate the benchmark is linked with the ROM's
# build/gb.o and run in the VR4300 simulator; the cost is a typical game frame:
#   0.5 x CPU busy + 1/3 x (DMG sprites + DMG background + GBC worst) + audio
# usage (after "./build.sh sim", needs the N64 toolchain in TC or $N64_INST):
#   sh sim/placement.sh <cpu_instrs.gb> [step]
set -e
cd "$(dirname "$0")"
ROM=$1; STEP=${2:-256}
[ -f "$ROM" ] || { echo "usage: $0 <cpu_instrs.gb> [step]" >&2; exit 1; }
TC=${TC:-$N64_INST/bin}
OUT=${OUT:-../build/sim}
SIM=${SIM:-$OUT/vr4300sim}
# steady-state cost per frame (cycles + miss penalties, medium assumption)
cost() { # bin mode n1 n2 [rom]
    a=$("$SIM" "$1" "$2" "$3" $5); b=$("$SIM" "$1" "$2" "$4" $5)
    echo "$a $b" | awk -v n=$(($4 - $3)) '{
        for (i = 1; i <= NF; i++) { split($i, kv, "="); v[i] = kv[2] + 0 }
        # fields: insn cycles imiss dmiss dwb ... (9 per run)
        c = (v[11] - v[2]) + (v[12] - v[3]) * 50 + (v[13] - v[4]) * 40 + (v[14] - v[5]) * 25
        printf "%d", c / n }'
}
best=; best_off=
printf '%6s %9s %9s %9s %9s %9s %9s\n' offset cpu dmg_spr dmg_bg gbc audio score
off=0
while [ $off -lt 8192 ]; do
    "$TC/mips64-elf-gcc" -march=vr4300 -mtune=vr4300 -mabi=o64 -O2 -G0 -DN64 -DGB_OFFSET=$off -ffreestanding -fno-pic -mno-abicalls -std=gnu17 -c bench_n64.c -o "$OUT/place.o"
    "$TC/mips64-elf-gcc" -march=vr4300 -mabi=o64 -nostdlib -T bench.ld -o "$OUT/place.elf" "$OUT/place.o" ../build/gb.o -lc -lgcc
    "$TC/mips64-elf-objcopy" -O binary -j .params -j .text -j .rodata -j .data "$OUT/place.elf" "$OUT/place.bin"
    c1=$(cost "$OUT/place.bin" 1 30 90 "$ROM"); c3=$(cost "$OUT/place.bin" 3 5 15)
    c4=$(cost "$OUT/place.bin" 4 5 15); c5=$(cost "$OUT/place.bin" 5 5 15); c6=$(cost "$OUT/place.bin" 6 10 30)
    score=$(( c1 / 2 + (c3 + c4 + c5) / 3 + c6 ))
    printf '%6d %9d %9d %9d %9d %9d %9d\n' $off $c1 $c3 $c4 $c5 $c6 $score
    if [ -z "$best" ] || [ $score -lt $best ]; then best=$score; best_off=$off; fi
    off=$((off + STEP))
done
echo "best: GB_OFFSET=$best_off (score $best)"
