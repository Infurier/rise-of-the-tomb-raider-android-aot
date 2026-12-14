#!/bin/sh
# Fetch the pinned third-party sources used by the build into third_party/ (never committed):
#   - DXVK v3.2.1 (zlib, Direct3D 11 -> Vulkan), pinned 83247ae, recursive
#   - SDL 3.2.12 (zlib, Android window/input/gamepad/audio)
#   - libadrenotools (BSD-2-Clause, custom Vulkan driver loader)
#   - Mesa Turnip v26.0.0-R8 GMEM (MIT, Adreno 6xx/7xx Vulkan driver)
set -e
ROOT=$(cd "$(dirname "$0")/.." && pwd)
TP=$ROOT/third_party

DXVK_REPO=https://github.com/doitsujin/dxvk.git
DXVK_TAG=v3.2.1
DXVK_COMMIT=83247ae03db742faee609d31619a86dcdbfe0a3e

mkdir -p "$TP/dl"
cd "$TP"
get() { [ -s "$2" ] || curl -fsSL -o "$2" "$1"; }

# New directory name on purpose: CI deps restore-keys can restore a
# third_party from the DXVK-Native 1.9 build, and the old fetch only
# checked that .git existed. Verify the exact pinned commit and
# submodule presence every time; reclone anything else.
git config --global --add safe.directory '*' 2>/dev/null || true
if [ ! -d dxvk-3.2.1/.git ] || [ "$(git -C dxvk-3.2.1 rev-parse HEAD 2>/dev/null)" != "$DXVK_COMMIT" ] || [ ! -f dxvk-3.2.1/subprojects/dxbc-spirv/meson.build ]; then
  rm -rf dxvk-3.2.1
  git clone -q --depth 1 --shallow-submodules --branch "$DXVK_TAG" --recurse-submodules "$DXVK_REPO" dxvk-3.2.1
fi
[ "$(git -C dxvk-3.2.1 rev-parse HEAD)" = "$DXVK_COMMIT" ] || { echo "DXVK pin mismatch" >&2; exit 1; }
echo "DXVK $DXVK_TAG $DXVK_COMMIT"

# DXVK native 1.9.2b for libmain19 (System driver backend), as on main.
if [ ! -d dxvk-native/.git ]; then
  git clone -q --depth 1 --branch native-1.9.2b https://github.com/Joshua-Ashton/dxvk-native.git dxvk-native
  echo "dxvk-native native-1.9.2b"
fi

[ -d SDL3-3.2.12 ] || {
  get https://github.com/libsdl-org/SDL/releases/download/release-3.2.12/SDL3-3.2.12.tar.gz dl/SDL3-3.2.12.tar.gz
  tar xzf dl/SDL3-3.2.12.tar.gz
}

if [ ! -d libadrenotools/.git ]; then
  echo "fetch libadrenotools"
  git clone -q --depth 1 --recursive https://github.com/bylaws/libadrenotools.git libadrenotools
fi

if [ ! -f turnip/libvulkan_turnip.so ]; then
  echo "fetch Mesa Turnip v26.0.0-R8 GMEM"
  mkdir -p turnip
  TMPZIP=$(mktemp /tmp/turnip.XXXXXX.zip)
  if curl -fsSL -o "$TMPZIP" "https://github.com/K11MCH1/AdrenoToolsDrivers/releases/download/v26.0.0-rc08/Turnip_v26.0.0_R8_Gmem.zip"; then
    python3 -c 'import zipfile, sys; z=zipfile.ZipFile(sys.argv[1]); n=[x for x in z.namelist() if x.endswith(".so")][0]; open(sys.argv[2],"wb").write(z.read(n))' "$TMPZIP" turnip/libvulkan_turnip.so
  else
    echo "warning: could not fetch Turnip ZIP; building without bundled Turnip"
  fi
  rm -f "$TMPZIP"
fi

if [ ! -f stb/stb_vorbis.c ]; then
  echo "fetch stb_vorbis.c"
  mkdir -p stb
  get https://raw.githubusercontent.com/nothings/stb/master/stb_vorbis.c stb/stb_vorbis.c
fi



echo "third_party ready"
