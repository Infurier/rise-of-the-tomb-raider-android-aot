#!/bin/sh
# Fetch DXVK-Native source, pinned. Never committed (third_party/
# is gitignored); the Android build cross-compiles it for ARM64.
#
# Pin: doitsujin/dxvk v2.6.2
#   commit 9d6f54a1ade20d1d27dd421024717a636f3d8c68
#   (verified via GitHub API 2026-12-13; v2.6.2 is the last 2.6.x
#   with the SDL2/SDL3 native WSI backends and Vulkan 1.3 floor
#   the Adreno 825 + Turnip stack meets comfortably. Newer DXVK
#   raises Vulkan feature requirements — bump only with a device
#   test, never silently.)
set -eu

DXVK_TAG="v2.6.2"
DXVK_COMMIT="9d6f54a1ade20d1d27dd421024717a636f3d8c68"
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
