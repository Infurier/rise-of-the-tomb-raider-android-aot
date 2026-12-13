#!/bin/sh
# Cross-build DXVK-Native (pinned v2.6.2) for Android ARM64 with
# the ROTTR Android WSI backend (tools/dxvk-android/wsi_android.cpp)
# and stage libdxvk_d3d11.so / libdxvk_dxgi.so into the APK jniLibs.
#
# Usage: sh tools/build_dxvk_android.sh [dxvk_src] [ndk_dir]
# Requires: meson, ninja, glslangValidator on PATH; Android NDK.
# DXVK source is fetched pinned by tools/fetch_dxvk.sh and never
# committed; the WSI patch is applied to the fetched tree only.
set -eu

SRC="${1:-third_party/dxvk}"
NDK="${2:-${ANDROID_NDK_HOME:-${ANDROID_NDK_ROOT:-}}}"
ROOT="$(pwd)"
API=29

if [ -z "$NDK" ] || [ ! -d "$NDK/toolchains/llvm" ]; then
    echo "Android NDK not found (pass as arg 2 or set ANDROID_NDK_HOME)" >&2
    exit 1
fi
test -f "$SRC/meson.build"
sh tools/fetch_dxvk.sh "$SRC"

# --- Apply Android WSI backend to the fetched tree -----------------
mkdir -p "$SRC/src/wsi/android"
cp tools/dxvk-android/wsi_android.cpp "$SRC/src/wsi/android/"

python3 - "$SRC" <<'PY'
import pathlib, sys
src = pathlib.Path(sys.argv[1])

def patch(rel, old, new):
    p = src / rel
    text = p.read_text()
    if new in text:
        return
    if old not in text:
        raise SystemExit(f"DXVK patch anchor missing in {rel}: {old[:60]}")
    p.write_text(text.replace(old, new, 1))

# Root meson: Android WSI define, no SDL requirement, no static
# libstdc++ (NDK clang + libc++_static via cross file instead).
patch("meson.build",
      "  lib_sdl3 = dependency('sdl3', required: get_option('native_sdl3'))",
      "  if host_machine.system() == 'android'\n"
      "    compiler_args += ['-DDXVK_WSI_ANDROID']\n"
      "  endif\n"
      "  lib_sdl3 = dependency('sdl3', required: get_option('native_sdl3'))")
patch("meson.build",
      "  if (not lib_sdl3.found() and not lib_sdl2.found() and not lib_glfw.found())",
      "  if (host_machine.system() != 'android' and not lib_sdl3.found() and not lib_sdl2.found() and not lib_glfw.found())")
patch("meson.build",
      "  link_args += [\n    '-static-libgcc',\n    '-static-libstdc++',\n  ]",
      "  if host_machine.system() != 'android'\n"
      "    link_args += [\n"
      "      '-static-libgcc',\n"
      "      '-static-libstdc++',\n"
      "    ]\n"
      "  endif")

# WSI sources + Android system libraries.
patch("src/wsi/meson.build",
      "  'glfw/wsi_window_glfw.cpp',\n]",
      "  'glfw/wsi_window_glfw.cpp',\n"
      "  'android/wsi_android.cpp',\n]")
patch("src/wsi/meson.build",
      "wsi_lib = static_library('wsi', wsi_src,",
      "if host_machine.system() == 'android'\n"
      "  wsi_deps += [cpp.find_library('android'), cpp.find_library('log')]\n"
      "endif\n\n"
      "wsi_lib = static_library('wsi', wsi_src,")

# Bootstrap registration + default driver on Android.
patch("src/wsi/wsi_platform.h",
      "#if defined(DXVK_WSI_GLFW)\n  extern WsiBootstrap GlfwWSI;\n#endif",
      "#if defined(DXVK_WSI_GLFW)\n  extern WsiBootstrap GlfwWSI;\n#endif\n"
      "#if defined(DXVK_WSI_ANDROID)\n  extern WsiBootstrap AndroidWSI;\n#endif")
patch("src/wsi/wsi_platform.cpp",
      "#if defined(DXVK_WSI_GLFW)\n    &GlfwWSI,\n#endif",
      "#if defined(DXVK_WSI_GLFW)\n    &GlfwWSI,\n#endif\n"
      "#if defined(DXVK_WSI_ANDROID)\n    &AndroidWSI,\n#endif")
patch("src/wsi/wsi_platform.cpp",
      "#if defined(DXVK_WSI_WIN32)\n        hint = \"Win32\";",
      "#if defined(DXVK_WSI_ANDROID)\n        hint = \"Android\";\n"
      "#elif defined(DXVK_WSI_WIN32)\n        hint = \"Win32\";")
patch("src/wsi/wsi_window.h",
      "#if defined(DXVK_WSI_GLFW)\n    // Nothing to store\n#endif",
      "#if defined(DXVK_WSI_GLFW)\n    // Nothing to store\n#endif\n"
      "#if defined(DXVK_WSI_ANDROID)\n    // Nothing to store\n#endif")
print("DXVK Android WSI patch applied")
PY

# --- Meson cross file for NDK clang --------------------------------
TOOLCHAIN="$NDK/toolchains/llvm/prebuilt/linux-x86_64"
CROSS="$(mktemp /tmp/dxvk-android-cross.XXXXXX.txt)"
cat > "$CROSS" <<EOF
[binaries]
c = '$TOOLCHAIN/bin/aarch64-linux-android$API-clang'
cpp = '$TOOLCHAIN/bin/aarch64-linux-android$API-clang++'
ar = '$TOOLCHAIN/bin/llvm-ar'
strip = '$TOOLCHAIN/bin/llvm-strip'
pkgconfig = 'pkg-config'

[host_machine]
system = 'android'
cpu_family = 'aarch64'
cpu = 'aarch64'
endian = 'little'

[built-in options]
cpp_args = ['-stdlib=libc++', '-Wno-unused-command-line-argument']
cpp_link_args = ['-stdlib=libc++', '-static-libstdc++', '-Wl,--no-undefined']
EOF

BUILD="$SRC/build-android-arm64"
rm -rf "$BUILD"
meson setup "$BUILD" "$SRC" \
    --cross-file "$CROSS" \
    --buildtype release \
    -Denable_dxgi=true \
    -Denable_d3d11=true \
    -Denable_d3d8=false \
    -Denable_d3d9=false \
    -Denable_d3d10=false \
    -Dnative_sdl3=disabled \
    -Dnative_sdl2=disabled \
    -Dnative_glfw=disabled
ninja -C "$BUILD"

# --- Stage into APK jniLibs + verify -------------------------------
DEST="$ROOT/app/src/main/jniLibs/arm64-v8a"
mkdir -p "$DEST"
found=0
for lib in libdxvk_d3d11.so libdxvk_dxgi.so; do
    path="$(find "$BUILD" -name "$lib" | head -n 1)"
    if [ -z "$path" ]; then
        echo "DXVK build did not produce $lib" >&2
        find "$BUILD" -name '*.so' >&2
        exit 1
    fi
    cp "$path" "$DEST/$lib"
    found=$((found + 1))
    echo "staged $lib from $path"
done
test "$found" -eq 2
"$TOOLCHAIN/bin/llvm-readelf" -h "$DEST/libdxvk_d3d11.so" | grep -q "AArch64"
"$TOOLCHAIN/bin/llvm-nm" -D "$DEST/libdxvk_d3d11.so" | grep -q " D3D11CreateDevice"
"$TOOLCHAIN/bin/llvm-nm" -D "$DEST/libdxvk_dxgi.so" | grep -q " CreateDXGIFactory"
ls -lh "$DEST"
echo "DXVK-Native Android ARM64 build OK"
