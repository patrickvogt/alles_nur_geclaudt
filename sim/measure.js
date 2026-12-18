// Runs the VR4300 simulation for every component and estimates N64 frame rates.
// usage: node measure.js <vr4300sim> <bench.bin> <cpu_instrs.gb>
const { execFileSync } = require('child_process');
const [sim, bin, rom] = process.argv.slice(2);
const P = s => Object.fromEntries(s.trim().split(' ').map(t => t.split('=')).map(([k, v]) => [k, +v.split(',')[0]]));
const run = (mode, n, withRom) => P(execFileSync(sim, [bin, String(mode), String(n)].concat(withRom ? [rom] : []), { encoding: 'utf8' }));
function perFrame(mode, n1, n2, withRom) {
  const a = run(mode, n1, withRom), b = run(mode, n2, withRom), o = {};
  for (const k of ['insn', 'cycles', 'imiss', 'dmiss', 'dwb']) o[k] = (b[k] - a[k]) / (n2 - n1);
  return o;
}
const cpu = perFrame(1, 60, 360, true), full = perFrame(2, 60, 360, true), fullSkip = perFrame(9, 60, 360, true);
const scr = perFrame(8, 10, 70, true);   // drawing the ROM's own screen
const rbg = perFrame(4, 10, 70), rw = perFrame(3, 10, 70), rc = perFrame(5, 10, 70);
// the same scenes drawn by the RDP: the CPU only makes the commands
const sub = (a, b) => Object.fromEntries(Object.keys(a).map(k => [k, a[k] - b[k]]));
const rdp = m => sub(perFrame(10 + m, 10, 70), perFrame(20 + m, 10, 70));
const dbg = rdp(4), dw = rdp(3), dc = rdp(5);
const apu = perFrame(6, 10, 70), pr = perFrame(7, 10, 70);

// miss penalties in CPU cycles [D-miss, dirty writeback, I-miss]
const S = { optimistic: [25, 15, 35], medium: [40, 25, 50], pessimistic: [55, 35, 70] };
const C = (o, [d, w, i]) => o.cycles + o.dmiss * d + o.dwb * w + o.imiss * i;
// a drawn frame costs more than its drawing: the PPU needs an event per line
const drawExtra = s => Math.max(0, C(full, s) - C(fullSkip, s) - C(scr, s));
const HZ = 93.75e6, BUS = 0.95;   // ~5% lost to RCP bus traffic (VI/AI DMA)
// main.c renders straight into the VI framebuffer: no copy (set WITH_COPY=1 for the old path)
const presentCost = process.env.WITH_COPY ? pr : { cycles: 0, dmiss: 0, dwb: 0, imiss: 0 };

console.log('Cost per GB frame (million cycles, medium assumption):');
for (const [n, o] of Object.entries({ 'CPU 100% busy': cpu, 'Render BG only': rbg, 'Render worst DMG': rw, 'Render worst GBC': rc, 'RDP, BG only': dbg, 'RDP, worst DMG': dw, 'RDP, worst GBC': dc, 'Audio': apu, 'Present (copy)': pr }))
  console.log('  ' + n.padEnd(16), (C(o, S.medium) / 1e6).toFixed(3).padStart(6), ` (insn ${(o.insn / 1e6).toFixed(3)}M, D-miss ${Math.round(o.dmiss)})`);
console.log('  ' + 'Drawn frame +'.padEnd(16), (drawExtra(S.medium) / 1e6).toFixed(3).padStart(6), ' (PPU events, at 100% CPU)');
// scenarios: [CPU busy fraction (x2 for double speed), render workload]
const scenarios = (bg, worst, worstGbc) => ({
  'Worst case: cpu_instrs (100% CPU)': [1.0, bg],
  'Game, CPU 30%, simple graphics': [0.3, bg],
  'Game, CPU 50%, heavy graphics': [0.5, worst],
  'GBC game, CPU 50%, heavy graphics': [0.5, worstGbc],
  'GBC Double Speed, CPU 50%': [1.0, worstGbc],
});
const MAX_SKIP = 8;   // MAX_FRAMES_PER_PICTURE in main.c
for (const [renderer, sc] of [['RDP', scenarios(dbg, dw, dc)], ['CPU', scenarios(rbg, rw, rc)]]) {
console.log(`\n=== Renderer: ${renderer} ===`);
const GBFPS = 59.73;
console.log('\nWithout frame skipping (every frame drawn), frames/s:');
console.log('Scenario                              opt.  medium  pess.   (target 59.7)');
for (const [n, [busy, rend]] of Object.entries(sc))
  console.log(n.padEnd(36), ...Object.values(S).map(s => (HZ * BUS / (busy * C(cpu, s) + C(rend, s) + busy * drawExtra(s) + C(apu, s) + C(presentCost, s))).toFixed(1).padStart(6)));

console.log('\nWith adaptive frame skipping as in main.c (medium assumption):');
console.log('Scenario                              game speed  displayed frames/s');
for (const [n, [busy, rend]] of Object.entries(sc)) {
  const s = S.medium, B = HZ * BUS;
  const logic = busy * C(cpu, s) + C(apu, s), draw = C(rend, s) + busy * drawExtra(s) + C(presentCost, s);
  let speed, shown;
  if (GBFPS * logic + GBFPS * draw <= B) { speed = 1; shown = GBFPS; }
  else if (GBFPS * logic + GBFPS / MAX_SKIP * draw <= B) { speed = 1; shown = (B - GBFPS * logic) / draw; }
  else { const f = B / (logic + draw / MAX_SKIP); speed = f / GBFPS; shown = f / MAX_SKIP; }
  console.log(n.padEnd(36), (Math.min(speed, 1) * 100).toFixed(0).padStart(6) + ' %', shown.toFixed(0).padStart(14));
}
}
