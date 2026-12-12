// Runs the VR4300 simulation for every component and estimates N64 frame rates.
// usage: node measure.js <sim.exe> <bench.bin> <cpu_instrs.gb>
const { execFileSync } = require('child_process');
const [sim, bin, rom] = process.argv.slice(2);
const P = s => Object.fromEntries(s.trim().split(' ').map(t => t.split('=')).map(([k, v]) => [k, +v.split(',')[0]]));
const run = (mode, n, withRom) => P(execFileSync(sim, [bin, String(mode), String(n)].concat(withRom ? [rom] : []), { encoding: 'utf8' }));
function perFrame(mode, n1, n2, withRom) {
  const a = run(mode, n1, withRom), b = run(mode, n2, withRom), o = {};
  for (const k of ['insn', 'cycles', 'imiss', 'dmiss', 'dwb']) o[k] = (b[k] - a[k]) / (n2 - n1);
  return o;
}
const cpu = perFrame(1, 60, 360, true), full = perFrame(2, 60, 360, true);
const rbg = perFrame(4, 10, 70), rw = perFrame(3, 10, 70), rc = perFrame(5, 10, 70);
const apu = perFrame(6, 10, 70), pr = perFrame(7, 10, 70);

// miss penalties in CPU cycles [D-miss, dirty writeback, I-miss]
const S = { optimistisch: [25, 15, 35], mittel: [40, 25, 50], pessimistisch: [55, 35, 70] };
const C = (o, [d, w, i]) => o.cycles + o.dmiss * d + o.dwb * w + o.imiss * i;
const HZ = 93.75e6, BUS = 0.95;   // ~5% lost to RCP bus traffic (VI/AI DMA)
// main.c renders straight into the VI framebuffer: no copy (set WITH_COPY=1 for the old path)
const presentCost = process.env.WITH_COPY ? pr : { cycles: 0, dmiss: 0, dwb: 0, imiss: 0 };

console.log('Kosten pro GB-Bild (Mio. Takte, mittlere Annahme):');
for (const [n, o] of Object.entries({ 'CPU 100% aktiv': cpu, 'Bild nur BG': rbg, 'Bild worst DMG': rw, 'Bild worst GBC': rc, 'Ton': apu, 'Bildausgabe': pr }))
  console.log('  ' + n.padEnd(16), (C(o, S.mittel) / 1e6).toFixed(3).padStart(6), ` (insn ${(o.insn / 1e6).toFixed(3)}M, D-miss ${Math.round(o.dmiss)})`);
// scenarios: [CPU busy fraction (x2 for double speed), render workload]
const sc = {
  'Worst Case: cpu_instrs (100% CPU)': [1.0, rbg],
  'Spiel, CPU 30%, einfache Grafik': [0.3, rbg],
  'Spiel, CPU 50%, viel Grafik': [0.5, rw],
  'GBC-Spiel, CPU 50%, viel Grafik': [0.5, rc],
  'GBC Double Speed, CPU 50%': [1.0, rc],
};
const GBFPS = 59.73;
console.log('\nOhne Bildauslassung (jedes Bild gezeichnet), Bilder/s:');
console.log('Szenario                              opt.  mittel  pess.   (Ziel 59.7)');
for (const [n, [busy, rend]] of Object.entries(sc))
  console.log(n.padEnd(36), ...Object.values(S).map(s => (HZ * BUS / (busy * C(cpu, s) + C(rend, s) + C(apu, s) + C(presentCost, s))).toFixed(1).padStart(6)));

console.log('\nMit adaptiver Bildauslassung wie in main.c (mittlere Annahme):');
console.log('Szenario                              Spieltempo  angezeigte Bilder/s');
for (const [n, [busy, rend]] of Object.entries(sc)) {
  const s = S.mittel, B = HZ * BUS;
  const logic = busy * C(cpu, s) + C(apu, s), draw = C(rend, s) + C(presentCost, s);
  let speed, shown;
  if (GBFPS * logic + GBFPS * draw <= B) { speed = 1; shown = GBFPS; }
  else if (GBFPS * logic + GBFPS / 4 * draw <= B) { speed = 1; shown = (B - GBFPS * logic) / draw; }
  else { const f = B / (logic + draw / 4); speed = f / GBFPS; shown = f / 4; }
  console.log(n.padEnd(36), (Math.min(speed, 1) * 100).toFixed(0).padStart(6) + ' %', shown.toFixed(0).padStart(14));
}
