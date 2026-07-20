#!/usr/bin/env bash
# Builds dwmapi.dll from source. Requires:
#   - Python 3 (already on most systems, or `winget install Python.Python.3.12`)
#   - A MinGW-w64 GCC toolchain, e.g.:
#       winget install --id BrechtSanders.WinLibs.POSIX.UCRT
# Run from Git Bash / WSL / any POSIX-ish shell on Windows.
set -e

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
cd "$HERE"

echo "== Regenerating thunks.S / dwmapi.def / names_generated.inc from this machine's dwmapi.dll =="
python3 gen_thunks.py

GXX="${GXX:-g++}"
echo "== Compiling with $($GXX --version | head -1) =="

"$GXX" -shared -o dwmapi.dll \
    src/proxy.cpp src/thunks.S src/dwmapi.def \
    -static -lkernel32 -luser32 -lpsapi -Wall -O2

echo "== Built: $HERE/dwmapi.dll =="
echo "Copy it into <game install>\\Dakar2Game\\Binaries\\Win64\\dwmapi.dll"
