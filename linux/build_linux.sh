#!/usr/bin/env bash
set -euo pipefail

LINUX_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(cd "$LINUX_DIR/.." && pwd)"
DIST_DIR="$LINUX_DIR/dist"
JOBS="$(nproc 2>/dev/null || echo 4)"

if [[ "${1:-}" == "--clean" ]]; then
    echo "[build_linux] Cleaning build directories..."
    rm -rf "$LINUX_DIR/build_cmake" "$LINUX_DIR/build" "$DIST_DIR/libopenmw_dlss_fsr.so"
fi

mkdir -p "$DIST_DIR/shaders"

if command -v cmake >/dev/null 2>&1 && [[ "${OPENMW_FORCE_MAKE:-0}" != "1" ]]; then
    echo "[build_linux] Building with CMake (${JOBS} jobs)..."
    cmake -S "$LINUX_DIR" -B "$LINUX_DIR/build_cmake" -DCMAKE_BUILD_TYPE=Release
    cmake --build "$LINUX_DIR/build_cmake" -j "$JOBS"
    cp -f "$ROOT_DIR/shaders/omw_dlss_fsr.omwfx" "$DIST_DIR/shaders/omw_dlss_fsr.omwfx"
    cp -f "$LINUX_DIR/run_openmw_dlss_fsr.sh" "$DIST_DIR/run_openmw_dlss_fsr.sh"
    chmod 755 "$DIST_DIR/run_openmw_dlss_fsr.sh"
else
    echo "[build_linux] Building with Make (${JOBS} jobs)..."
    make -C "$LINUX_DIR" -j "$JOBS" dist test
fi

echo "[build_linux] Build complete:"
ls -lh "$DIST_DIR/libopenmw_dlss_fsr.so" "$DIST_DIR/shaders/omw_dlss_fsr.omwfx" "$DIST_DIR/run_openmw_dlss_fsr.sh"
ldd "$DIST_DIR/libopenmw_dlss_fsr.so"
