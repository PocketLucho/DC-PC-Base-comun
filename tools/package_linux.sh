#!/bin/bash
# NAOMI recompilation base: the distributable Linux x86_64 package of a game: the program (with
# the emulated NAOMI inside; no game code) + the builder that turns each user's own ROM into
# lib<id>_game.so. Nothing derived from the game is included.
#
#   base/tools/package_linux.sh <game folder> [outdir]   -> <outdir>/<GAME_PKG>-linux-x64.tar.gz
# Build dependencies (Ubuntu): build-essential cmake ninja-build libsdl2-dev libudev-dev libpulse-dev
#   libasound2-dev libgl-dev zlib1g-dev  (libsdl2-dev only to pull SDL's X11/Wayland headers)
set -e
. "$(dirname "$0")/package_common.sh"

BUILD="${BUILD_DIR:-$PWD/build-linux-$GAME_ID}"
cmake -S "$BASE/program" -B "$BUILD" -G Ninja -DCMAKE_BUILD_TYPE=Release -DVNBA_VERSION="${VNBA_VERSION:-}" \
	-DNAOMI_GAME_DIR="$GAME_DIR" -DCMAKE_EXE_LINKER_FLAGS="-static-libstdc++ -static-libgcc"
ninja -C "$BUILD"
EXE="$BUILD/$GAME_EXE"

# Portability check: the binary may only depend on libraries every desktop Linux has
# (SteamOS, Arch, Fedora, Debian...). SDL is linked statically; OpenGL/Vulkan/audio are loaded at run time.
ALLOWED='^(linux-vdso|libc|libm|libdl|libpthread|librt|libgcc_s|libstdc\+\+|libz|libzstd|libGL|libOpenGL|libGLX|libEGL|libudev|libpulse|libasound|libpng16|ld-linux-x86-64)\.so'
BAD=$(objdump -p "$EXE" | awk '/NEEDED/{print $2}' | grep -Ev "$ALLOWED" || true)
objdump -p "$EXE" | awk '/NEEDED/{print "  needs " $2}'
if [ -n "$BAD" ]; then echo "ERROR: non-portable dependencies: $BAD"; exit 1; fi
GLIBC=$(objdump -T "$EXE" | grep -o 'GLIBC_[0-9.]*' | sort -uV | tail -1)
echo "  highest glibc symbol: $GLIBC"

start_package
cp "$EXE" "$PKG/$GAME_EXE"
strip "$PKG/$GAME_EXE"
fill "$BASE/builder/build_game.sh" "$PKG/build_game.sh"
fill "$BASE/builder/launcher.sh" "$PKG/$GAME_LAUNCHER"
chmod +x "$PKG/build_game.sh" "$PKG/$GAME_LAUNCHER" "$PKG/$GAME_EXE"
cp "$GAME_DIR/docs/LEEME-linux.txt" "$GAME_DIR/docs/README-linux.txt" "$PKG/"
(cd "$OUT" && rm -f "$GAME_PKG-linux-x64.tar.gz" && tar -czf "$GAME_PKG-linux-x64.tar.gz" "$GAME_PKG")
echo "Package: $OUT/$GAME_PKG-linux-x64.tar.gz"
