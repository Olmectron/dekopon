#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
#
# Configures and builds the Switch 1 version inside the same image as the Switch 2 one
# (it is devkitA64 with libnx and the Switch portlibs, plus the Switch 2 additions):
#
#   docker run --rm -it -v "$PWD:/src" dekopon-switch2 docker/switch1/build.sh
#
# Needs the NXVK driver archives under externals/nxvk/switch/build/cross (see
# .github/workflows/switch1.yml for how CI gets them, or the NXVK repository's README).
# deko3d is the default renderer of this build; Vulkan (NXVK) and software stay in the same NRO.
set -euo pipefail

: "${DEVKITPRO:=/opt/devkitpro}"
BUILD_DIR=${BUILD_DIR:-build/switch1}
cd /src

echo ">>> Submodules ..."
git config --global --add safe.directory /src 2>/dev/null || true
git submodule update --init --recursive

# Local changes to submodules we do not own (shared with the Switch 2 build).
for patch in docker/switch2/patches/dynarmic-*.patch; do
  [ -e "$patch" ] || continue
  if git -C externals/dynarmic apply --reverse --check "/src/$patch" 2>/dev/null; then
    echo ">>> $patch already applied"
  else
    echo ">>> Applying $patch"
    git -C externals/dynarmic apply "/src/$patch"
  fi
done

# deko3d (the default renderer here) compiles its shaders with uam, built into the NRO from source:
# devkitPro/uam v1.1.0, the version devkitPro ships as a tool. Its build makes its parsers with
# bison and flex.
UAM_COMMIT=5a5afc2bae8b55409ab36ba45be63fcb73f68993
if [ ! -f externals/uam/source/compiler_iface.cpp ]; then
  echo ">>> Fetching uam ..."
  rm -rf externals/uam
  git clone -q https://github.com/devkitPro/uam.git externals/uam
  git -C externals/uam checkout -q "$UAM_COMMIT"
fi
if ! command -v bison >/dev/null 2>&1 || ! command -v flex >/dev/null 2>&1; then
  echo ">>> Installing bison and flex ..."
  apt-get update -qq && apt-get install -y -qq --no-install-recommends bison flex >/dev/null
fi
# mesa's tables are generated with python's mako.
if ! python3 -c 'import mako' >/dev/null 2>&1; then
  echo ">>> Installing python3-mako ..."
  apt-get update -qq && apt-get install -y -qq --no-install-recommends python3-mako >/dev/null
fi

CACHE_ARGS=()
if command -v ccache >/dev/null 2>&1; then
  export CCACHE_DIR="${CCACHE_DIR:-/src/.ccache}"
  export CCACHE_MAXSIZE="${CCACHE_MAXSIZE:-3G}"
  CACHE_ARGS=(-DCMAKE_C_COMPILER_LAUNCHER=ccache -DCMAKE_CXX_COMPILER_LAUNCHER=ccache
              -DCITRA_USE_PRECOMPILED_HEADERS=OFF)
  ccache -z >/dev/null
fi

echo ">>> Configuring ($BUILD_DIR) ..."
cmake -S . -B "$BUILD_DIR" \
  -DCMAKE_TOOLCHAIN_FILE="$DEVKITPRO/cmake/Switch.cmake" \
  -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_POLICY_VERSION_MINIMUM=3.5 \
  -DENABLE_LSFG=OFF \
  -DENABLE_ZONE_PROFILER=${DEKOPON_ZONE_PROFILER:-OFF} \
  ${CACHE_ARGS[@]+"${CACHE_ARGS[@]}"} \
  "$@"

echo ">>> Building citra_switch_nro and the game entry template ..."
cmake --build "$BUILD_DIR" --target citra_switch_nro toronja_game_entry_nro -j"$(nproc)" -- -k

if command -v ccache >/dev/null 2>&1; then
  echo ">>> ccache statistics ..."
  ccache -s
fi

echo
NRO="$BUILD_DIR/src/citra_switch/toronja.nro"
if [ -f "$NRO" ]; then
  echo "=== OK: $NRO ==="
  ls -la "$NRO"
else
  echo "=== No NRO produced - the build stopped at an error above. ==="
  exit 1
fi
