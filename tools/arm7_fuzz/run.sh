#!/bin/sh
# Differential fuzzer for the own ARM7 core: vnba/tools/arm7_fuzz/run.sh [iterations] [mask:value]
set -e
HERE=$(cd "$(dirname "$0")" && pwd)
CORE=$HERE/../../core
REF=$HERE/../flycast_ref	# Flycast's ARM7 interpreter: the reference
OUT=${TMPDIR:-/tmp}/vnba_arm7_fuzz
mkdir -p "$OUT"
python3 "$HERE/extract_ref.py" "$REF/hw/arm7/arm7.cpp" "$OUT/ref_funcs.inc"
c++ -O2 -std=c++17 -w -I"$REF" -I"$CORE" -I"$CORE/deps" -I"$CORE/deps/nowide/include" -I"$OUT" "$HERE/arm7_fuzz.cpp" -o "$OUT/arm7_fuzz"
"$OUT/arm7_fuzz" "$@"
