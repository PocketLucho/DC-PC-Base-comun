#!/bin/sh
# Differential fuzzer for the own SH-4 instruction semantics:
#   vnba/tools/sh4_fuzz/run.sh [cases] [seed]
# Builds the driver with Flycast's handlers and with the project's own, runs both and compares.
set -e
HERE=$(cd "$(dirname "$0")" && pwd)
CORE=$HERE/../../core
REF=$HERE/../flycast_ref	# Flycast's interpreter: the reference
OUT=${TMPDIR:-/tmp}/vnba_sh4_fuzz
mkdir -p "$OUT"
python3 "$HERE/extract_table.py" "$CORE/hw/sh4/sh4_opcode_list.cpp" "$OUT/optable.inc"
FLAGS="-O2 -std=c++17 -w -I$REF -I$CORE -I$CORE/hw/sh4 -I$CORE/hw/sh4/interpr -I$CORE/deps -I$CORE/deps/nowide/include -I$OUT"
COMMON="$HERE/sh4_fuzz.cpp $REF/hw/sh4/sh4_core_regs.cpp $REF/hw/sh4/sh4_rom.cpp"
c++ $FLAGS $COMMON "$REF/hw/sh4/interpr/sh4_opcodes.cpp" "$REF/hw/sh4/interpr/sh4_fpu.cpp" -o "$OUT/ref"
c++ $FLAGS $COMMON "$CORE/vnba/cpu/vnba_sh4_isa.cpp" -o "$OUT/own"
N=${1:-200000}
SEED=${2:-1}
"$OUT/ref" $SEED $N > "$OUT/ref.txt"
"$OUT/own" $SEED $N > "$OUT/own.txt"
if cmp -s "$OUT/ref.txt" "$OUT/own.txt"; then
	echo "OK: $N cases identical"
else
	echo "DIFFERENCES: $(diff "$OUT/ref.txt" "$OUT/own.txt" | grep -c '^<') cases"
	diff "$OUT/ref.txt" "$OUT/own.txt" | head -20
	exit 1
fi
