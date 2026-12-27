#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# One-click build & test script for virtio-kbase (host or Android ARM64 NDK).
#
# Usage:
#   ./build.sh                  # Native build + run offline unit tests
#   ./build.sh --android        # Cross-compile static lib for Android aarch64 (NDK)
#   ./build.sh --prefix DIR     # Install into DIR after building
#   ./build.sh --clean          # Remove build directories and rebuild
set -euo pipefail

SCRIPT_DIR="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd -P)"
MODE="native"
PREFIX=""
CLEAN=0
JOBS="${JOBS:-$(nproc 2>/dev/null || echo 4)}"
API_LEVEL="${ANDROID_API_LEVEL:-36}"

while (($#)); do
  case "$1" in
    --android) MODE="android" ;;
    --native)  MODE="native" ;;
    --prefix)  PREFIX="${2:?missing path}"; shift ;;
    --jobs|-j) JOBS="${2:?missing count}"; shift ;;
    -j[0-9]*)  JOBS="${1#-j}" ;;
    --clean)   CLEAN=1 ;;
    -h|--help)
      sed -n '2,9p' "$0" | sed 's/^# \{0,1\}//'
      exit 0
      ;;
    *) echo "Unknown option: $1" >&2; exit 2 ;;
  esac
  shift
done

if [[ "$MODE" == "native" ]]; then
  BDIR="$SCRIPT_DIR/build"
  [[ "$CLEAN" == 1 ]] && rm -rf "$BDIR"
  if [[ ! -f "$BDIR/build.ninja" ]]; then
    MESON_ARGS=(--buildtype=release)
    [[ -n "$PREFIX" ]] && MESON_ARGS+=(--prefix "$PREFIX")
    meson setup "$BDIR" "$SCRIPT_DIR" "${MESON_ARGS[@]}"
  fi
  ninja -C "$BDIR" -j"$JOBS"
  meson test -C "$BDIR" --suite offline --print-errorlogs
  if [[ -n "$PREFIX" ]]; then
    meson install -C "$BDIR"
  fi
  echo "OK: $BDIR/libvirtio_kbase.a"
else
  NDK="${ANDROID_NDK_ROOT:-}"
  if [[ -z "$NDK" && -d "${ANDROID_HOME:-$HOME/Android/Sdk}/ndk/30.0.15729638" ]]; then
    NDK="${ANDROID_HOME:-$HOME/Android/Sdk}/ndk/30.0.15729638"
  fi
  if [[ -z "$NDK" && -d "$HOME/android-ndk-r30-beta2" ]]; then
    NDK="$HOME/android-ndk-r30-beta2"
  fi
  case "$(uname -s | tr '[:upper:]' '[:lower:]')" in
    linux)  HOST_TAG="linux-x86_64" ;;
    darwin) HOST_TAG="darwin-x86_64" ;;
    *) echo "Unsupported host OS" >&2; exit 1 ;;
  esac
  TC="$NDK/toolchains/llvm/prebuilt/$HOST_TAG"
  CC="$TC/bin/aarch64-linux-android${API_LEVEL}-clang"
  if [[ ! -x "$CC" ]]; then
    echo "Android NDK clang not found: $CC (set ANDROID_NDK_ROOT or ANDROID_HOME)" >&2
    exit 1
  fi
  BDIR="$SCRIPT_DIR/build-android"
  [[ "$CLEAN" == 1 ]] && rm -rf "$BDIR"
  mkdir -p "$BDIR"
  CROSS="$BDIR/android-arm64.cross"
  cat > "$CROSS" <<EOF
[binaries]
c = '$CC'
ar = '$TC/bin/llvm-ar'
strip = '$TC/bin/llvm-strip'
[built-in options]
c_args = ['-O3','-DNDEBUG','-flto=thin','-ffunction-sections','-fdata-sections','-fomit-frame-pointer','-fPIC']
c_link_args = ['-flto=thin','-Wl,--gc-sections']
[host_machine]
system = 'linux'
cpu_family = 'aarch64'
cpu = 'aarch64'
endian = 'little'
EOF
  if [[ ! -f "$BDIR/build.ninja" ]]; then
    MESON_ARGS=(--cross-file "$CROSS" --libdir lib -Doptimization=3 -Ddebug=false)
    [[ -n "$PREFIX" ]] && MESON_ARGS+=(--prefix "$PREFIX")
    meson setup "$BDIR" "$SCRIPT_DIR" "${MESON_ARGS[@]}"
  fi
  ninja -C "$BDIR" -j"$JOBS"
  if [[ -n "$PREFIX" ]]; then
    meson install -C "$BDIR"
  fi
  echo "OK: $BDIR/libvirtio_kbase.a"
fi
