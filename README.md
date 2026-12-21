# Grainfall

**About 250,000 particles of sand, water, fire and lava, simulated in C++ and compiled to WebAssembly.** Open the page, drop a meteor, set off a bomb, fling sand with your mouse or finger. Nothing to install, no server.

Live demo: https://perevozchiko.github.io/particle-simmulation/

## What you can do

- **Meteor:** tap anywhere and a burning rock comes down there, punches through wood and blasts a crater.
- **Bomb:** blow a hole in anything. Strong blasts shatter stone into gravel and throw sand, water and lava through the air.
- **Throw:** drag across loose material to fling it with the speed of your hand.
- **Black hole:** hold it anywhere and everything loose around it is torn out and spirals in.
- **Lightning:** a bolt from the sky to where you tap. It blasts what it hits and boils water.
- **Fireworks:** a rocket rises to where you tap and bursts into hundreds of coloured sparks.
- **Acid** eats through anything, stone slowly; **ice** freezes still water and melts near heat.
- The lava lake erupts every few seconds, boiling off any water on top.
- Draw sand, water, fire, lava, oil, acid, ice, wood, gunpowder, plants and stone, or erase.
- Watch the opening scene: sand blocks crash into a lake, water boils on lava, a wooden hut full of gunpowder burns, and a meteor hits it.
- Press **Sand storm** to pour tens of thousands of extra grains and watch the step time stay low.
- Live counters show frames per second, particle count, milliseconds per simulation step and how many chunks are awake.

Materials react: fire lights wood, oil, plants and gunpowder; water puts fire out and turns to steam; steam cools back into rain; lava sets things alight and hardens into stone under water; plants grow into water.

## How it is built

- **One word per cell.** The world is a grid of 32-bit cells: material, colour shade, life (or fall speed) and a frame tag. Moving a grain is a single swap, and the tag stops a grain from moving twice in one step.
- **Sleeping chunks.** The grid is split into 32×32 chunks. Only chunks where something changed last step, plus their neighbours at the border, are simulated. A settled dune costs nothing.
- **Fall speed.** Grains and drops accelerate in free fall (up to six cells a step) instead of crawling one cell at a time.
- **Flying particles.** Blasts, meteors, eruptions, the black hole, fireworks and the Throw tool lift grains out of the grid into free bodies with velocity and gravity (up to 131,072 at once). They trace their path cell by cell, so they never pass through walls, and drop back into the grid where they land.
- **No runtime.** `src/sim.cpp` is built with plain clang for `wasm32`: no Emscripten, no libc, no allocator, no exceptions. The module is about 60 KB and imports nothing.
- **Light.** Fire, embers, lava, meteors and blast flashes write into a quarter-resolution light map that is blurred in C++ and added in a WebGL shader. Without WebGL the page falls back to a plain 2D canvas.
- **Fixed time step.** The simulation runs at 60 steps a second whatever the display refresh rate.

Typical numbers on a laptop: about 250,000 particles in a 500,000-cell world (300,000 cells on phones), 1 to 4 ms per step.

## Build and run

```sh
bash build.sh                 # src/sim.cpp -> web/sim.wasm (needs clang and lld)
node test/bench.mjs 640x360   # headless run: particle counts and step timings
npx http-server web           # then open http://localhost:8080
```

Add `?cells=1000000` to the page address for a bigger world.

## Files

- `src/sim.cpp`: the simulation, scene generator and renderer into an RGBA buffer
- `web/`: the static site (`index.html`, `app.js`, `style.css`, `sim.wasm`)
- `test/bench.mjs`: headless benchmark and smoke test, run in CI
- `.github/workflows/pages.yml`: builds, tests and publishes `web/` to the `gh-pages` branch

## License

MIT
