#!/bin/sh
# Release build of everything into build/, by CMake (docs/BUILD.md has the rest).
set -e
cd "$(dirname "$0")"
LEAN=OFF SANITIZERS=OFF
for arg in "$@"; do
    case "$arg" in
        --lean) LEAN=ON ;;               # risk and statistics compiled out
        --sanitizers) SANITIZERS=ON ;;   # address and undefined behaviour
        *) echo "usage: $0 [--lean] [--sanitizers]" >&2; exit 1 ;;
    esac
done
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DUSE_LEAN_MODE=$LEAN -DENABLE_SANITIZERS=$SANITIZERS
cmake --build build --parallel
