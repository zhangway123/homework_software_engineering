#!/bin/sh
# GCC -fanalyzer over every TU; logs per file.
set -u
cd "$(dirname "$0")/../../.." || exit 1
OUT=review/static_analysis/raw/gcc_analyzer
mkdir -p "$OUT/obj"
files=$(find src -name '*.cpp' | sort)
printf '%s\n' "$files" | xargs -P 4 -I{} sh -c '
  f="$1"
  name=$(printf "%s" "$f" | tr "/" "_")
  /d/msys64/mingw64/bin/g++.exe -std=c++17 -Wall -Wextra -fanalyzer -Isrc -c "$f" -o "'"$OUT"'/obj/$name.o" > "'"$OUT"'/$name.log" 2>&1
  echo "[gcc-analyzer] $f rc=$?"
' _ {}
