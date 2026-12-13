#!/bin/sh
# One-command Dual-Mode Android APK build for Rise of the Tomb Raider (arm64-v8a):
#   Clean-Room Lazy JIT APK (default, zero game files needed):
#     ./build.sh --aot-only
#   Self-Build ARM64 AOT APK (with automatic Lazy-JIT fallback, from your own PC DX11 non-RT copy):
#     ./build.sh --aot "/path/to/Rise of the Tomb Raider" [--caps 0|7] [--tso 3]
#     ./build.sh "/path/to/Rise of the Tomb Raider"
set -e
ROOT=$(cd "$(dirname "$0")" && pwd)
cd "$ROOT"

MODE="aotonly"
GAME=""
EXTRA_AOT_ARGS=""
while [ $# -gt 0 ]; do
  case "$1" in
    --aot-only)
      MODE="aotonly"; shift ;;
    --aot)
      MODE="aot"; GAME=${2:?--aot requires a path to your ROTTR folder, ZIP, or ROTTR.exe}; shift 2 ;;
    --caps|--tso|--limit|--jobs)
      EXTRA_AOT_ARGS="$EXTRA_AOT_ARGS $1 ${2:?$1 requires a value}"; shift 2 ;;
    -h|--help)
      echo "usage: ./build.sh [--aot-only] | [--aot] <ROTTR folder, ZIP, or ROTTR.exe> [--caps 0|7] [--tso 3] [--limit N]"
      exit 0 ;;
    *)
      if [ -z "$GAME" ]; then
        MODE="aot"; GAME="$1"; shift
      else
        echo "unknown argument: $1" >&2; exit 2
      fi ;;
  esac
done

IMAGE=${ROTTR_DOCKER_IMAGE:-rottrrecomp-build:1}
if ! docker image inspect "$IMAGE" >/dev/null 2>&1; then
  echo "== building Docker image $IMAGE"
  docker build -t "$IMAGE" -f docker/Dockerfile docker
fi

if [ "$MODE" = "lazy" ]; then
  exec docker run --rm -v "$ROOT:/w" -w /w \
    -e JOBS="${JOBS:-}" \
    -e FORCE="${FORCE:-}" \
    -e ROTTR_KEYSTORE="${ROTTR_KEYSTORE:-}" \
    -e ROTTR_KEYSTORE_PASSWORD="${ROTTR_KEYSTORE_PASSWORD:-}" \
    -e ROTTR_KEY_ALIAS="${ROTTR_KEY_ALIAS:-}" \
    -e ROTTR_KEY_PASSWORD="${ROTTR_KEY_PASSWORD:-}" \
    -e ROTTR_KEYSTORE_TYPE="${ROTTR_KEYSTORE_TYPE:-}" \
    -e ROTTR_VERSION_CODE="${ROTTR_VERSION_CODE:-}" \
    -e CCACHE_DIR="${CCACHE_DIR:-/w/.ci-cache/ccache}" \
    -e GRADLE_USER_HOME="${GRADLE_USER_HOME:-/w/.ci-cache/gradle}" \
    -e CARGO_INCREMENTAL="${CARGO_INCREMENTAL:-1}" \
    "$IMAGE" sh tools/build.sh --aot-only
fi

[ -e "$GAME" ] || { echo "$GAME does not exist" >&2; exit 2; }
if [ -d "$GAME" ]; then
  MOUNT=$(cd "$GAME" && pwd)
  ARG=/game
else
  MOUNT=$(cd "$(dirname "$GAME")" && pwd)
  ARG="/game/$(basename "$GAME")"
fi

# shellcheck disable=SC2086
exec docker run --rm -v "$ROOT:/w" -v "$MOUNT:/game:ro" -w /w \
  -e JOBS="${JOBS:-}" \
  -e FORCE="${FORCE:-}" \
  -e ROTTR_KEYSTORE="${ROTTR_KEYSTORE:-}" \
  -e ROTTR_KEYSTORE_PASSWORD="${ROTTR_KEYSTORE_PASSWORD:-}" \
  -e ROTTR_KEY_ALIAS="${ROTTR_KEY_ALIAS:-}" \
  -e ROTTR_KEY_PASSWORD="${ROTTR_KEY_PASSWORD:-}" \
  -e ROTTR_KEYSTORE_TYPE="${ROTTR_KEYSTORE_TYPE:-}" \
  -e ROTTR_VERSION_CODE="${ROTTR_VERSION_CODE:-}" \
  -e CCACHE_DIR="${CCACHE_DIR:-/w/.ci-cache/ccache}" \
  -e GRADLE_USER_HOME="${GRADLE_USER_HOME:-/w/.ci-cache/gradle}" \
  -e CARGO_INCREMENTAL="${CARGO_INCREMENTAL:-1}" \
  "$IMAGE" sh tools/build.sh --aot "$ARG" $EXTRA_AOT_ARGS
