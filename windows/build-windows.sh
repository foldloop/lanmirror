#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(cd "${SCRIPT_DIR}/.." && pwd)"
SRC_DIR="${SCRIPT_DIR}/src"
OUT_DIR="${ROOT_DIR}/dist"
OUT_EXE="${OUT_DIR}/lanmirror.exe"

CXX="${MINGW_CXX:-}"
if [[ -z "${CXX}" ]]; then
    if command -v x86_64-w64-mingw32-g++ >/dev/null 2>&1; then
        CXX="x86_64-w64-mingw32-g++"
    elif [[ -x "${ROOT_DIR}/tools/llvm-mingw/bin/x86_64-w64-mingw32-g++" ]]; then
        CXX="${ROOT_DIR}/tools/llvm-mingw/bin/x86_64-w64-mingw32-g++"
    else
        CXX="x86_64-w64-mingw32-g++"
    fi
fi

if ! command -v "${CXX}" >/dev/null 2>&1; then
    echo "Error: cross-compiler '${CXX}' not found in PATH." >&2
    echo "Install mingw-w64 (e.g. 'sudo apt install g++-mingw-w64-x86-64' on Debian/Ubuntu)" >&2
    echo "or set MINGW_CXX to your mingw-w64 g++ binary." >&2
    exit 1
fi

mkdir -p "${OUT_DIR}"

echo "Building ${OUT_EXE} with ${CXX}..."
"${CXX}" \
    -O2 -std=c++17 -Wall -Wextra \
    -D_WIN32_WINNT=0x0A00 -DWINVER=0x0A00 \
    -mwindows -static \
    "${SRC_DIR}/main.cpp" \
    "${SRC_DIR}/net.cpp" \
    "${SRC_DIR}/audio.cpp" \
    "${SRC_DIR}/mdns.cpp" \
    "${SRC_DIR}/decoder.cpp" \
    "${SRC_DIR}/renderer.cpp" \
    -o "${OUT_EXE}" \
    -lws2_32 -lmfplat -lmf -lmfuuid -ld3d11 -ldxgi -luser32 -lgdi32 -lole32 -luuid -lwinhttp -lshell32

echo "Built: ${OUT_EXE}"
