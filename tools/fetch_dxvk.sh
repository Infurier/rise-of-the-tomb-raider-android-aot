#!/bin/sh
# Fetch DXVK-Native source, pinned. Never committed (third_party/
# is gitignored); the Android build cross-compiles it for ARM64.
#
# Pin: doitsujin/dxvk v3.2.1 (latest stable, 2026-12-08)
#   commit 83247ae03db742faee609d31619a86dcdbfe0a3e
#   (verified via GitHub API 2026-12-13: releases/latest = v3.2.1,
#   annotated tag d0483886 -> commit above. DXVK 3.x exists and
#   keeps the DXVK-Native meson options (native_sdl2/sdl3/glfw/
#   xcb/wayland) + Vulkan 1.3 shader target; 3.0 replaced the
#   shader compiler with dxbc-spirv (submodule), 3.2 adds
#   VK_EXT_present_timing frame pacing. Our Android WSI backend
#   is patched into the fetched tree by build_dxvk_android.sh.
#   Device gate must re-verify device/swapchain/Present on the
#   Adreno 825 after this bump — CI green is not device proof.)
set -eu

DXVK_TAG="v3.2.1"
DXVK_COMMIT="83247ae03db742faee609d31619a86dcdbfe0a3e"
DEST="${1:-third_party/dxvk}"

if [ -f "$DEST/DXVK_PINNED.txt" ] &&
   grep -q "$DXVK_COMMIT" "$DEST/DXVK_PINNED.txt"; then
    echo "DXVK $DXVK_TAG already fetched at $DEST"
    exit 0
fi

rm -rf "$DEST"
git clone --depth 1 --shallow-submodules --branch "$DXVK_TAG" --recurse-submodules \
    https://github.com/doitsujin/dxvk.git "$DEST"

ACTUAL="$(git -C "$DEST" rev-parse HEAD)"
if [ "$ACTUAL" != "$DXVK_COMMIT" ]; then
    echo "DXVK pin mismatch: expected $DXVK_COMMIT got $ACTUAL" >&2
    exit 1
fi
test -f "$DEST/meson.build"
test -f "$DEST/meson_options.txt"
printf 'tag=%s\ncommit=%s\n' "$DXVK_TAG" "$DXVK_COMMIT" \
    > "$DEST/DXVK_PINNED.txt"
echo "DXVK $DXVK_TAG ($DXVK_COMMIT) fetched to $DEST"
