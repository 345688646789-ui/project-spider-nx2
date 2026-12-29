#!/usr/bin/env bash
# Clone rexglue-sdk v0.13.1 next to this repository and apply the Project Spider Switch 2 patches.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
SDK="${REXGLUE_SDK_DIR:-$ROOT/../rexglue-sdk}"

if [ ! -d "$SDK/.git" ]; then
  git clone --branch v0.13.1 --recurse-submodules https://github.com/rexglue/rexglue-sdk.git "$SDK"
fi

cd "$SDK"
if [ "$(git describe --tags --exact-match 2>/dev/null || true)" != "v0.13.1" ]; then
  echo "warning: $SDK is not exactly at tag v0.13.1" >&2
fi
git submodule update --init --recursive

git apply --check "$ROOT/patches/0001-rexglue-sdk-v0.13.1-switch2.patch"
git apply "$ROOT/patches/0001-rexglue-sdk-v0.13.1-switch2.patch"
git apply "$ROOT/patches/0005-rexglue-sdk-lsfg-v45-final.patch"
git apply "$ROOT/patches/0006-rexglue-sdk-fsr1-v46.patch"
git apply "$ROOT/patches/0007-rexglue-sdk-audit-v47.patch"
git -C thirdparty/FFmpeg apply "$ROOT/patches/0002-ffmpeg-submodule-switch2.patch"
git -C thirdparty/spdlog apply "$ROOT/patches/0003-spdlog-submodule-switch2.patch"
git apply "$ROOT/patches/0004-renderdoc-header-switch2.patch"
echo "Switch 2 patches applied to $SDK"
