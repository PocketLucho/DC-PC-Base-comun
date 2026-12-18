#!/bin/bash
# NAOMI recompilation base: the distributable Windows package of a game: the program (with the
# emulated NAOMI inside; no game code) + the builder that turns each user's own ROM into
# <id>_game.dll. Nothing derived from the game is included.
#
#   LLVM_MINGW=/opt/llvm-mingw-20251104-ucrt-ubuntu-22.04-x86_64 base/tools/package_windows.sh <game folder> [outdir]
#   -> <outdir>/<GAME_PKG>-win64.zip   (VNBA_VERSION=<tag> is built into the program)
set -e
. "$(dirname "$0")/package_common.sh"
: "${LLVM_MINGW:?set LLVM_MINGW to the llvm-mingw toolchain folder}"
export LLVM_MINGW

BUILD="${BUILD_DIR:-$PWD/build-win-$GAME_ID}"
cmake -S "$BASE/program" -B "$BUILD" -G Ninja -DCMAKE_BUILD_TYPE=Release -DVNBA_VERSION="${VNBA_VERSION:-}" \
	-DNAOMI_GAME_DIR="$GAME_DIR" -DCMAKE_TOOLCHAIN_FILE="$BASE/tools/mingw-toolchain.cmake"
ninja -C "$BUILD"

start_package
cp "$BUILD/$GAME_EXE.exe" "$PKG/"
for f in CONSTRUIR_JUEGO.bat BUILD_GAME.bat; do fill "$BASE/builder/$f" "$PKG/$f"; done
for f in build_game.ps1 Makefile; do fill "$BASE/builder/$f" "$PKG/builder/$f"; done
cp "$GAME_DIR/docs/LEEME.txt" "$GAME_DIR/docs/README.txt" "$PKG/"
(cd "$OUT" && rm -f "$GAME_PKG-win64.zip" && zip -q -r -9 "$GAME_PKG-win64.zip" "$GAME_PKG")
echo "Package: $OUT/$GAME_PKG-win64.zip"
