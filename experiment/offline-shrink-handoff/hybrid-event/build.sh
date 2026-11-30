#!/bin/bash
set -euo pipefail
cd "$(dirname "$0")/.."
BASE=$PWD
export PYTHONPATH="$BASE/deps/py" PATH="$BASE/deps/py/bin:$PATH"
export PKG_CONFIG_PATH="$BASE/deps/prefix/lib/pkgconfig${PKG_CONFIG_PATH:+:$PKG_CONFIG_PATH}"
cmake -S hybrid-event -B hybrid-event/build -G Ninja \
 -DCMAKE_BUILD_TYPE=Release -DCMAKE_PREFIX_PATH="$BASE/deps/prefix" \
 -DZYX_BOOST_HEADER_DIR="$BASE/deps/sysroot/usr/include" \
 -DZYX_BUILD_APPS=OFF -DZYX_BUILD_TESTS=OFF -DZYX_BUILD_SHARED_LIBRARY=OFF \
 -DZYX_BUILD_STATIC_LIBRARY=OFF -DZYX_ENABLE_COVERAGE=OFF \
 -DZYX_INSTALL_PKGCONFIG=OFF
cmake --build hybrid-event/build --target zyx_scan_convert hybrid_seed hybrid_census hybrid_move hybrid_guarded guard_pressure -j"${ZYX_JOBS:-5}"
