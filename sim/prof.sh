#!/bin/sh
# usage: prof.sh <mode> <frames> [rom]  - per-function profile of the simulated N64 code
# Needs "./build.sh sim" first. OUT and TC as in build.sh.
cd "$(dirname "$0")"
OUT=${OUT:-../build/sim}
TC=${TC:-$N64_INST/bin}
PROFILE=$OUT/prof.txt "$OUT/vr4300sim" "$OUT/bench.bin" "$@" >/dev/null
"$TC/mips64-elf-nm" -n "$OUT/bench.elf" | grep -i " t " > "$OUT/syms.txt"
node -e '
const fs=require("fs");const O=process.argv[1];
const syms=fs.readFileSync(O+"/syms.txt","utf8").trim().split("\n").map(l=>{const [a,,n]=l.split(" ");return [parseInt(a,16),n]});
const agg={};let ti=0,tc=0;
for(const l of fs.readFileSync(O+"/prof.txt","utf8").trim().split("\n")){const [a,i,c]=l.split(" ");const ad=parseInt(a,16);let n="?";for(const [sa,sn] of syms){if(sa<=ad)n=sn;else break;}agg[n]=agg[n]||[0,0];agg[n][0]+=+i;agg[n][1]+=+c;ti+=+i;tc+=+c;}
for(const [n,[i,c]] of Object.entries(agg).sort((a,b)=>b[1][1]-a[1][1]).slice(0,10))console.log("  "+n.padEnd(18),(100*i/ti).toFixed(1).padStart(5)+"% instructions",(100*c/tc).toFixed(1).padStart(5)+"% cycles");
' "$OUT"
