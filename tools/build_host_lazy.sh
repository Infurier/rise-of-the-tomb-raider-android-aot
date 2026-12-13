#!/bin/sh
# Linux x86-64 Lazy JIT host build for Rise of the Tomb Raider.
set -e
ROOT=$(cd "$(dirname "$0")/.." && pwd)
cd "$ROOT"

if [ ! -f jit/target/x86_64-unknown-linux-gnu/release/librottrjit.a ] || [ -n "$FORCE_JIT" ]; then
  echo "== building Rust Cranelift JIT (x86_64-unknown-linux-gnu)"
  (cd jit && cargo build --release --target x86_64-unknown-linux-gnu)
fi

if [ ! -f build/dxvk-host/libhp_dxvk.a ]; then
  echo "== building DXVK Native (host)"
  sh tools/build_dxvk.sh host
fi

mkdir -p build/host-lazy/rt
RT="-O1 -g -DW64_LAZY_JIT=1 -Wall -Wno-unused-function -Wno-unused-variable -fwrapv -fno-strict-aliasing -ffp-contract=off -Iruntime/include -Iruntime/src -Ithird_party/stb"
for f in runtime/src/*.c runtime/include/eh64.c host/main.c; do
  o=build/host-lazy/rt/$(basename "$f" .c).o
  if [ ! -f "$o" ] || [ "$f" -nt "$o" ] || [ runtime/src/w64.h -nt "$o" ] || [ runtime/include/cpu64.h -nt "$o" ]; then
    clang $RT -c "$f" -o "$o"
  fi
done

D=build/dxvk-src
DX="-DDXVK_NATIVE -DDXVK_PLATFORM_LINUX -DNOMINMAX -I$D -I$D/include -I$D/src/util -I$D/include/native -I$D/include/native/windows -I$D/include/native/directx -I$D/generated"
o=build/host-lazy/rt/hp_d3d11.o
if [ ! -f "$o" ] || [ gfx/hp_d3d11.cpp -nt "$o" ]; then
  clang++ -std=c++17 -O1 -g -w $DX -c gfx/hp_d3d11.cpp -o "$o"
fi

clang++ -o build/host-lazy/rottr-lazy build/host-lazy/rt/*.o \
  jit/target/x86_64-unknown-linux-gnu/release/librottrjit.a \
  build/dxvk-host/libhp_dxvk.a \
  -lvulkan -lX11 -lpthread -ldl -lm
ls -lh build/host-lazy/rottr-lazy
