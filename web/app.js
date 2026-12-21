// Grainfall front end: loads the C++ simulation (sim.wasm), draws its cell
// buffer with WebGL, and turns pointer input into brush strokes.
{
  // Tools have negative ids; materials use the simulation's material ids.
  const METEOR = -1, BOMB = -2, THROW = -3, HOLE = -4, BOLT = -5, ROCKET = -6;
  const MATS = [
    { id: METEOR, name: 'Meteor', color: 'radial-gradient(circle at 40% 40%,#fff6c8,#ff8a2a 55%,#7a1d05)' },
    { id: BOMB,   name: 'Bomb',   color: 'radial-gradient(circle at 35% 35%,#8a8f9c,#1b1d24 70%)' },
    { id: THROW,  name: 'Throw',  color: 'linear-gradient(135deg,#e2b673 0 40%,#2f7fe0 40% 70%,#ff8a2a 70%)' },
    { id: HOLE,   name: 'Black hole', color: 'radial-gradient(circle,#000 35%,#a46bff 55%,#1a0b33 75%)' },
    { id: BOLT,   name: 'Lightning',  color: 'linear-gradient(160deg,#1a2240 0 35%,#e8f0ff 35% 55%,#1a2240 55%)' },
    { id: ROCKET, name: 'Fireworks',  color: 'conic-gradient(#ff4646,#ffe646,#5aff8a,#50aaff,#f05aff,#ff4646)' },
    { id: 4,  name: 'Sand',   color: '#e2b673' },
    { id: 8,  name: 'Water',  color: '#2f7fe0' },
    { id: 10, name: 'Fire',   color: '#ff8a2a' },
    { id: 9,  name: 'Lava',   color: '#ff5a14' },
    { id: 7,  name: 'Oil',    color: '#5a3a6c' },
    { id: 2,  name: 'Wood',   color: '#7a4a2a' },
    { id: 6,  name: 'Powder', color: '#4a464e' },
    { id: 3,  name: 'Plant',  color: '#3aa848' },
    { id: 15, name: 'Acid',   color: '#60ec46' },
    { id: 16, name: 'Ice',    color: '#b0dcf4' },
    { id: 1,  name: 'Stone',  color: '#5a5e68' },
    { id: 0,  name: 'Eraser', color: 'transparent' },
  ];
  const SMALL = Math.min(innerWidth, innerHeight) < 700;
  const TARGET_CELLS = Math.max(60000, Math.min(1000000,
    Number(new URLSearchParams(location.search).get('cells')) || (SMALL ? 300000 : 500000)));
  const STEP_MS = 1000 / 60;

  const $ = (id) => document.getElementById(id);
  const stage = $('stage'), canvas = $('view');
  let sim, W = 0, H = 0, pixView, glowView, GW = 0, GH = 0;
  let current = METEOR, brush = 9, paused = false;
  let draw = null;              // renderer
  let fit = { x: 0, y: 0, w: 1, h: 1 };

  // ---------------------------------------------------------------- toolbar
  const mats = $('mats');
  mats.innerHTML = MATS.map((m, i) =>
    `<button class="mat" type="button" role="radio" data-id="${m.id}" aria-checked="${m.id === current}" title="${m.name} (${(i + 1) % 10})">` +
    `<i style="background:${m.id === 0 ? 'repeating-conic-gradient(#555 0 25%,#222 0 50%) 0/8px 8px' : m.color}"></i>${m.name}</button>`).join('');
  const pick = (id) => {
    current = id;
    for (const b of mats.children) b.setAttribute('aria-checked', String(Number(b.dataset.id) === id));
  };
  mats.addEventListener('click', (e) => {
    const b = e.target.closest('.mat');
    if (b) pick(Number(b.dataset.id));
  });
  $('brush').addEventListener('input', (e) => { brush = Number(e.target.value); });
  const setPaused = (p) => {
    paused = p;
    $('pause').setAttribute('aria-pressed', String(p));
    $('pause').textContent = p ? 'Play' : 'Pause';
  };
  $('pause').addEventListener('click', () => setPaused(!paused));
  $('reset').addEventListener('click', () => sim && sim.reset((Math.random() * 4294967295) >>> 0));
  $('clear').addEventListener('click', () => sim && sim.clear());
  $('storm').addEventListener('click', () => sim && sim.storm(4, 220));
  const about = $('about');
  const toggleAbout = (open) => {
    about.hidden = !open;
    $('info').setAttribute('aria-expanded', String(open));
  };
  $('info').addEventListener('click', () => toggleAbout(about.hidden));
  $('aboutClose').addEventListener('click', () => toggleAbout(false));

  addEventListener('keydown', (e) => {
    if (e.target.tagName === 'INPUT' && e.key !== ' ') return;
    if (e.key >= '0' && e.key <= '9') {
      const i = (Number(e.key) + 9) % 10;
      if (MATS[i]) pick(MATS[i].id);
    } else if (e.key === ' ') { e.preventDefault(); setPaused(!paused); }
    else if (e.key === 'r' || e.key === 'R') $('reset').click();
    else if (e.key === 'c' || e.key === 'C') $('clear').click();
    else if (e.key === 's' || e.key === 'S') $('storm').click();
    else if (e.key === '[') { brush = Math.max(1, brush - 2); $('brush').value = brush; }
    else if (e.key === ']') { brush = Math.min(40, brush + 2); $('brush').value = brush; }
    else if (e.key === 'Escape') toggleAbout(false);
  });

  // ------------------------------------------------------------------ input
  let pointer = null;           // {x, y} in grid cells while drawing
  const toGrid = (e) => {
    const r = canvas.getBoundingClientRect();
    const dpr = canvas.width / r.width;
    const px = (e.clientX - r.left) * dpr, py = (e.clientY - r.top) * dpr;
    return { x: (px - fit.x) / fit.w * W, y: (py - fit.y) / fit.h * H };
  };
  const stroke = (a, b) => {
    const d = Math.hypot(b.x - a.x, b.y - a.y);
    const n = Math.max(1, Math.ceil(d / Math.max(1, brush * 0.5)));
    for (let i = 1; i <= n; i++) {
      const t = i / n;
      sim.paint(Math.round(a.x + (b.x - a.x) * t), Math.round(a.y + (b.y - a.y) * t), brush, current);
    }
  };
  let held = 0, vel = { x: 0, y: 0 }, lastMove = 0;
  const bombRadius = () => Math.round(brush * 1.6 + 8);
  const act = (p) => {        // a press or a held pointer, once per step
    const x = Math.round(p.x), y = Math.round(p.y);
    if (current === METEOR) { if (held === 0) sim.meteor(x, y); }
    else if (current === BOMB) { if (held % 14 === 0) sim.bomb(x, y, bombRadius()); }
    else if (current === THROW) { /* driven by movement */ }
    else if (current === HOLE) sim.blackhole(x, y, Math.round(brush * 3 + 24));
    else if (current === BOLT) { if (held === 0) sim.lightning(x, y); }
    else if (current === ROCKET) { if (held % 24 === 0) sim.firework(x, y); }
    else sim.paint(x, y, brush, current);
    held++;
  };
  canvas.addEventListener('pointerdown', (e) => {
    if (!sim) return;
    canvas.setPointerCapture(e.pointerId);
    pointer = toGrid(e);
    held = 0; vel = { x: 0, y: 0 }; lastMove = performance.now();
    act(pointer);
    $('hint').classList.add('gone');
  });
  canvas.addEventListener('pointermove', (e) => {
    if (!pointer) return;
    const events = e.getCoalescedEvents ? e.getCoalescedEvents() : [e];
    for (const ev of events.length ? events : [e]) {
      const p = toGrid(ev);
      if (current === THROW) {
        const now = performance.now(), dt = Math.max(4, now - lastMove);
        lastMove = now;
        const k = STEP_MS / dt;                     // cells per simulation step
        vel.x = vel.x * 0.5 + (p.x - pointer.x) * k * 0.5;
        vel.y = vel.y * 0.5 + (p.y - pointer.y) * k * 0.5;
        const cl = (v) => Math.max(-13, Math.min(13, v));
        sim.fling(Math.round(p.x), Math.round(p.y), brush, cl(vel.x * 1.4), cl(vel.y * 1.4));
      } else if (current >= 0) stroke(pointer, p);
      pointer = p;
    }
  });
  const end = () => { pointer = null; };
  canvas.addEventListener('pointerup', end);
  canvas.addEventListener('pointercancel', end);

  // -------------------------------------------------------------- rendering
  function makeGL() {
    const gl = canvas.getContext('webgl', { antialias: false, alpha: false, premultipliedAlpha: false });
    if (!gl) return null;
    const vs = `attribute vec2 p; varying vec2 uv;
      void main(){ uv = vec2(p.x * 0.5 + 0.5, 0.5 - p.y * 0.5); gl_Position = vec4(p, 0.0, 1.0); }`;
    const fs = `precision mediump float;
      uniform sampler2D cells, glow; uniform float time; varying vec2 uv;
      float hash(vec2 p){ return fract(sin(dot(p, vec2(12.9898, 78.233))) * 43758.5453); }
      void main(){
        vec4 c = texture2D(cells, uv);
        vec3 g = texture2D(glow, uv).rgb;
        float v = uv.y;
        vec3 bg = mix(vec3(0.020, 0.026, 0.055), vec3(0.075, 0.060, 0.090), v * v);
        bg += vec3(0.010, 0.014, 0.030) * (1.0 - v);
        vec2 cell = floor(gl_FragCoord.xy / 2.0);
        float h = hash(cell);
        if (h > 0.9975) bg += vec3(0.55, 0.6, 0.75) * (0.5 + 0.5 * sin(time * (1.0 + h * 3.0) + h * 60.0)) * (1.0 - v);
        vec3 col = mix(bg, c.rgb, c.a);
        col += g * g * 1.25 + g * 0.35;
        vec2 q = uv - 0.5;
        col *= 1.0 - dot(q, q) * 0.35;
        gl_FragColor = vec4(col, 1.0);
      }`;
    const sh = (type, src) => {
      const s = gl.createShader(type);
      gl.shaderSource(s, src); gl.compileShader(s);
      if (!gl.getShaderParameter(s, gl.COMPILE_STATUS)) throw new Error(gl.getShaderInfoLog(s));
      return s;
    };
    const prog = gl.createProgram();
    gl.attachShader(prog, sh(gl.VERTEX_SHADER, vs));
    gl.attachShader(prog, sh(gl.FRAGMENT_SHADER, fs));
    gl.linkProgram(prog);
    gl.useProgram(prog);
    const buf = gl.createBuffer();
    gl.bindBuffer(gl.ARRAY_BUFFER, buf);
    gl.bufferData(gl.ARRAY_BUFFER, new Float32Array([-1, -1, 1, -1, -1, 1, 1, 1]), gl.STATIC_DRAW);
    const loc = gl.getAttribLocation(prog, 'p');
    gl.enableVertexAttribArray(loc);
    gl.vertexAttribPointer(loc, 2, gl.FLOAT, false, 0, 0);
    const tex = (unit, filter, w, h) => {
      const t = gl.createTexture();
      gl.activeTexture(gl.TEXTURE0 + unit);
      gl.bindTexture(gl.TEXTURE_2D, t);
      gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MIN_FILTER, filter);
      gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MAG_FILTER, filter);
      gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_S, gl.CLAMP_TO_EDGE);
      gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_T, gl.CLAMP_TO_EDGE);
      gl.texImage2D(gl.TEXTURE_2D, 0, gl.RGBA, w, h, 0, gl.RGBA, gl.UNSIGNED_BYTE, null);
      return t;
    };
    tex(0, gl.NEAREST, W, H);
    tex(1, gl.LINEAR, GW, GH);
    gl.uniform1i(gl.getUniformLocation(prog, 'cells'), 0);
    gl.uniform1i(gl.getUniformLocation(prog, 'glow'), 1);
    const timeLoc = gl.getUniformLocation(prog, 'time');
    gl.clearColor(0.02, 0.026, 0.05, 1);
    return () => {
      gl.viewport(0, 0, canvas.width, canvas.height);
      gl.clear(gl.COLOR_BUFFER_BIT);
      gl.viewport(fit.x, canvas.height - fit.y - fit.h, fit.w, fit.h);
      gl.activeTexture(gl.TEXTURE0);
      gl.texSubImage2D(gl.TEXTURE_2D, 0, 0, 0, W, H, gl.RGBA, gl.UNSIGNED_BYTE, pixView);
      gl.activeTexture(gl.TEXTURE1);
      gl.texSubImage2D(gl.TEXTURE_2D, 0, 0, 0, GW, GH, gl.RGBA, gl.UNSIGNED_BYTE, glowView);
      gl.uniform1f(timeLoc, performance.now() / 1000);
      gl.drawArrays(gl.TRIANGLE_STRIP, 0, 4);
    };
  }

  function make2D() {   // fallback without WebGL: no glow, plain colours
    const ctx = canvas.getContext('2d');
    const off = document.createElement('canvas');
    off.width = W; off.height = H;
    const octx = off.getContext('2d');
    const img = octx.createImageData(W, H);
    return () => {
      const d = img.data;
      for (let i = 0; i < W * H * 4; i += 4) {
        const a = pixView[i + 3] / 255;
        d[i] = 6 + (pixView[i] - 6) * a;
        d[i + 1] = 8 + (pixView[i + 1] - 8) * a;
        d[i + 2] = 15 + (pixView[i + 2] - 15) * a;
        d[i + 3] = 255;
      }
      octx.putImageData(img, 0, 0);
      ctx.fillStyle = '#05070d';
      ctx.fillRect(0, 0, canvas.width, canvas.height);
      ctx.imageSmoothingEnabled = false;
      ctx.drawImage(off, fit.x, fit.y, fit.w, fit.h);
    };
  }

  function resize() {
    const r = stage.getBoundingClientRect();
    const dpr = Math.min(2, devicePixelRatio || 1);
    canvas.width = Math.max(1, Math.round(r.width * dpr));
    canvas.height = Math.max(1, Math.round(r.height * dpr));
    if (!W) return;
    const s = Math.min(canvas.width / W, canvas.height / H);
    fit = { w: Math.round(W * s), h: Math.round(H * s) };
    fit.x = Math.floor((canvas.width - fit.w) / 2);
    fit.y = Math.floor((canvas.height - fit.h) / 2);
  }
  new ResizeObserver(resize).observe(stage);

  // ------------------------------------------------------------------- boot
  async function boot() {
    const url = 'sim.wasm';
    let inst;
    try {
      inst = (await WebAssembly.instantiateStreaming(fetch(url), {})).instance;
    } catch {
      const bytes = await (await fetch(url)).arrayBuffer();
      inst = (await WebAssembly.instantiate(bytes, {})).instance;
    }
    sim = inst.exports;
    const r = stage.getBoundingClientRect();
    const aspect = Math.max(0.3, Math.min(3.5, r.width / Math.max(1, r.height)));
    const w = Math.round(Math.sqrt(TARGET_CELLS * aspect));
    const h = Math.round(TARGET_CELLS / w);
    const packed = sim.init(w, h, (Math.random() * 4294967295) >>> 0);
    W = packed >>> 16; H = packed & 0xffff;
    GW = sim.glowWidth(); GH = sim.glowHeight();
    pixView = new Uint8Array(sim.memory.buffer, sim.pixels(), W * H * 4);
    glowView = new Uint8Array(sim.memory.buffer, sim.glow(), GW * GH * 4);
    resize();
    try { draw = makeGL(); } catch (err) { console.warn(err); draw = null; }
    if (!draw) draw = make2D();
    setTimeout(() => $('hint').classList.add('gone'), 9000);
    requestAnimationFrame(loop);
  }

  // ------------------------------------------------------------------- loop
  let last = performance.now(), acc = 0, frames = 0, fpsAt = last, stepAvg = 0;
  function loop(now) {
    acc += Math.min(100, now - last);
    last = now;
    let steps = 0;
    while (acc >= STEP_MS && steps < 3) {
      acc -= STEP_MS;
      if (!paused) {
        if (pointer) act(pointer);
        const t = performance.now();
        sim.step();
        const dt = performance.now() - t;
        stepAvg = stepAvg ? stepAvg * 0.95 + dt * 0.05 : dt;
      }
      steps++;
    }
    if (steps === 3) acc = 0;     // falling behind: drop time instead of spiralling
    sim.render();
    draw();
    frames++;
    if (now - fpsAt >= 500) {
      $('fps').textContent = Math.round(frames * 1000 / (now - fpsAt));
      $('count').textContent = sim.particles().toLocaleString('en-US');
      $('ms').textContent = stepAvg.toFixed(1) + ' ms';
      $('chunks').textContent = `${sim.activeChunks()} / ${sim.totalChunks()}`;
      frames = 0; fpsAt = now;
    }
    requestAnimationFrame(loop);
  }

  boot().catch((err) => {
    console.error(err);
    const el = $('error');
    el.textContent = 'This browser could not start the simulation (WebAssembly is needed).';
    el.hidden = false;
  });
}
