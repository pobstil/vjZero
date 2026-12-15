#!/bin/sh
set -eu
ROOT=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
CXX=${CXX:-g++}
OUT=${OUT:-"$ROOT/spike"}
"$CXX" -O2 -std=c++17 -Wall -Wextra -pthread -I"$ROOT/src" \
  -o "$OUT" "$ROOT/src/spike.cpp" \
  $(pkg-config --cflags --libs sdl2 glesv2 egl)
printf 'Built %s\n' "$OUT"
