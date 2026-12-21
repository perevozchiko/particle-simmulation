// Runs the simulation headless and prints timings and particle counts.
import { readFile } from 'node:fs/promises';
const bytes = await readFile(new URL('../web/sim.wasm', import.meta.url));
const { instance } = await WebAssembly.instantiate(bytes, {});
const e = instance.exports;
const [w, h] = (process.argv[2] || '640x360').split('x').map(Number);
const packed = e.init(w, h, 12345);
console.log('grid', packed >> 16, packed & 0xffff);
const names = ['empty','stone','wood','plant','sand','ash','powder','oil','water','lava','fire','smoke','steam','ember','gravel'];
function census() {
  const W = packed >> 16, H = packed & 0xffff, c = new Array(15).fill(0);
  for (let y = 0; y < H; y++) for (let x = 0; x < W; x++) c[e.cellAt(x, y)]++;
  return names.map((n, i) => `${n}:${c[i]}`).filter((s) => !s.endsWith(':0')).join(' ');
}
e.render();
console.log('frame 0 particles', e.particles(), census());
let simT = 0, renT = 0;
for (let f = 1; f <= 1800; f++) {
  let t = performance.now(); e.step(); simT += performance.now() - t;
  t = performance.now(); e.render(); renT += performance.now() - t;
  if (f % 300 === 0) {
    console.log(`frame ${f} particles ${e.particles()} fliers ${e.fliers()} active ${e.activeChunks()}/${e.totalChunks()} sim ${(simT/300).toFixed(2)}ms render ${(renT/300).toFixed(2)}ms`);
    console.log('   ', census());
    simT = renT = 0;
  }
}
// Sand storm on top of the settled scene: the heavy case.
e.storm(4, 220);
simT = 0; let peak = 0;
for (let f = 1; f <= 400; f++) {
  const t = performance.now(); e.step(); const dt = performance.now() - t; simT += dt; peak = Math.max(peak, dt);
  e.render();
}
console.log(`storm: particles ${e.particles()} avg ${(simT/400).toFixed(2)}ms peak ${peak.toFixed(2)}ms`);
if (e.particles() < 100000) { console.error('FAIL: fewer than 100,000 particles'); process.exit(1); }
console.log('OK');
