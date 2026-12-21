#!/usr/bin/env bash
# Builds web/sim.wasm from src/sim.cpp with plain clang (no Emscripten).
set -euo pipefail
cd "$(dirname "$0")"
clang++ --target=wasm32 -std=c++17 -O3 -flto -nostdlib -ffreestanding \
  -fno-exceptions -fno-rtti -mbulk-memory -msimd128 -Wall -Wextra \
  -Wl,--no-entry -Wl,--lto-O3 -Wl,--strip-all \
  -o web/sim.wasm src/sim.cpp
ls -l web/sim.wasm
