#!/bin/bash
# @GAME_TITLE@ : builder (Linux / SteamOS)
# Generates the recompiled game code from YOUR ROM and compiles it into lib<id>_game.so (one per
# game of this program whose ROM is in 'roms': lib@GAME_ID@_game.so for a single game).
# Genera el código recompilado del juego a partir de TU ROM y lo compila en lib<id>_game.so (uno por
# cada juego de este programa cuya ROM esté en 'roms').
#
# Nothing has to be installed: if the system has no C++ compiler (SteamOS, for example) a portable
# one (Zig, ~45 MB) is downloaded once into builder/tools. No root/sudo needed.
# No hace falta instalar nada: si el sistema no tiene compilador de C++ (por ejemplo SteamOS) se
# descarga una vez uno portátil (Zig, ~45 MB) en builder/tools. No hace falta root/sudo.
#
#   ./build_game.sh                 generate + compile
#   ./build_game.sh --compile-only  compile the sources already in builder/gen (testing; first game)
# Env: CXX=<compiler> forces a compiler; VNBA_USE_ZIG=1 forces the portable compiler.
set -e
cd "$(dirname "$(readlink -f "$0")")"
say() { printf '\n\033[36m== %s\033[0m\n   %s\n' "$1" "$2"; }
fail() { printf '\n\033[31mERROR: %s\n       %s\033[0m\n' "$1" "$2"; pause_exit 1; }
pause_exit() {
	# When started by double-click there is no terminal to read the message: wait for a key.
	if [ -t 0 ] && [ -z "$VNBA_NO_PAUSE" ]; then read -r -p "Pulsa Enter / Press Enter " _ || true; fi
	exit "$1"
}

ZIG_VER=0.13.0
ZIG_NAME="zig-linux-x86_64-$ZIG_VER"
ZIG_URL="https://ziglang.org/download/$ZIG_VER/$ZIG_NAME.tar.xz"
ZIG_SHA256=d45312e61ebcc48032b77bc4cf7fd6915c11fa16e4aad116b66c9468211230ea
ZIG_DIR="builder/tools/$ZIG_NAME"

COMPILE_ONLY=0
[ "$1" = "--compile-only" ] && COMPILE_ONLY=1

say "@GAME_TITLE@: construcción del código del juego" "@GAME_TITLE@: building the game code"
[ "$(uname -m)" = "x86_64" ] || fail "Sólo x86_64." "x86_64 only."

# ---------------------------------------------------------------- compiler
download() {	# url file
	if command -v curl >/dev/null; then curl -fL --retry 3 -o "$2" "$1"
	elif command -v wget >/dev/null; then wget -O "$2" "$1"
	else return 1; fi
}
get_zig() {
	if [ ! -x "$ZIG_DIR/zig" ]; then
		say "No hay compilador de C++: descargando Zig $ZIG_VER (una sola vez, ~45 MB)..." \
			"No C++ compiler found: downloading Zig $ZIG_VER (only once, ~45 MB)..."
		mkdir -p builder/tools
		local t="builder/tools/$ZIG_NAME.tar.xz"
		download "$ZIG_URL" "$t" || fail "No se pudo descargar $ZIG_URL (¿hay conexión a internet?)" \
			"Could not download $ZIG_URL (internet connection?)"
		local h; h=$(sha256sum "$t" | cut -d' ' -f1)
		if [ "$h" != "$ZIG_SHA256" ]; then rm -f "$t"; fail "El archivo descargado no es válido (sha256 $h)." \
			"The downloaded file is not valid (sha256 $h)."; fi
		tar -xJf "$t" -C builder/tools || fail "No se pudo descomprimir Zig." "Could not extract Zig."
		rm -f "$t"
	fi
	export ZIG_GLOBAL_CACHE_DIR="$PWD/builder/tools/zig-cache" ZIG_LOCAL_CACHE_DIR="$PWD/builder/tools/zig-cache"
	# glibc 2.28 baseline: the module then loads on any distribution from 2018 onwards
	CXXCMD=("$PWD/$ZIG_DIR/zig" c++ -target x86_64-linux-gnu.2.28)
	LINKFLAGS=(-shared -Wl,-Bsymbolic -Wl,-z,defs -s)
}
works() {	# test that the compiler really builds a shared library
	local d; d=$(mktemp -d)
	printf 'extern "C" int f(){return 1;}\n' > "$d/t.cpp"
	"$@" -fPIC -shared -o "$d/t.so" "$d/t.cpp" >/dev/null 2>&1; local r=$?
	rm -rf "$d"; return $r
}
if [ -n "$VNBA_USE_ZIG" ]; then get_zig
elif [ -n "$CXX" ]; then CXXCMD=($CXX); LINKFLAGS=(-shared -Wl,-Bsymbolic -Wl,--no-undefined -s)
elif command -v g++ >/dev/null && works g++; then CXXCMD=(g++); LINKFLAGS=(-shared -Wl,-Bsymbolic -Wl,--no-undefined -s)
elif command -v clang++ >/dev/null && works clang++; then CXXCMD=(clang++); LINKFLAGS=(-shared -Wl,-Bsymbolic -Wl,--no-undefined -s)
else get_zig
fi
works "${CXXCMD[@]}" || fail "El compilador no funciona: ${CXXCMD[*]}" "The compiler does not work: ${CXXCMD[*]}"

# ---------------------------------------------------------------- the games
TITLES=(@GAME_TITLES@)	# id:romzip[,romzip2...], or id:folder/ for a Dreamcast disc (.chd / .gdi)
have_rom() {	# romzip[,...] or folder/
	local z
	for z in ${1//,/ }; do
		if [ "${z%/}" != "$z" ]; then
			[ -n "$(find "$z" roms . -maxdepth 1 \( -iname '*.chd' -o -iname '*.gdi' \) -print -quit 2>/dev/null)" ] && return 0
		elif [ -f "roms/$z" ] || [ -f "$z" ]; then return 0; fi
	done
	return 1
}
build_title() {	# id romzip
	local id="$1" zip="$2" seeds=builder/seeds.txt sdk
	[ -f "builder/seeds_$id.txt" ] && seeds="builder/seeds_$id.txt"
	if [ $COMPILE_ONLY = 0 ]; then
		chmod +x @GAME_EXE@ 2>/dev/null || true
		say "$id: generando el código C++ a partir de tu ROM (unos minutos)..." "$id: generating C++ code from your ROM (a few minutes)..."
		rm -rf builder/gen builder/obj && mkdir -p builder/gen
		VNBA_TITLE="$id" VNBA_AOT=1 VNBA_GENERATE=builder/gen VNBA_AOT_STATIC="$seeds" ./@GAME_EXE@ || true
		[ -f builder/gen/aot_gen_table.cpp ] || fail "La generación ha fallado. La primera vez hace falta la BIOS @GAME_BIOS_ZIP@ en la carpeta 'data'." \
			"Generation failed. The first time, the BIOS @GAME_BIOS_ZIP@ is needed in the 'data' folder."
	fi
	[ -f builder/gen/aot_gen_table.cpp ] || fail "No hay código generado en builder/gen." "No generated code in builder/gen."

	# compile (no make needed)
	JOBS=$(nproc 2>/dev/null || echo 4)
	say "$id: compilando con ${CXXCMD[0]##*/} ($JOBS núcleos, unos minutos)..." "$id: compiling with ${CXXCMD[0]##*/} ($JOBS cores, a few minutes)..."
	rm -rf builder/obj && mkdir -p builder/obj
	CXXFLAGS=(-std=c++17 -O2 -fPIC -fno-strict-aliasing -ffp-contract=off -fvisibility=hidden -w -DNDEBUG)
	if [ -d "builder/sdk_$id" ]; then	# a board with its own engine: its headers and its part of the module
		CXXFLAGS+=("-Ibuilder/sdk_$id"); sdk=("builder/sdk_$id"/*.cpp)
	else
		CXXFLAGS+=(-Ibuilder/sdk/core -Ibuilder/sdk/core/deps -Ibuilder/sdk/core/deps/nowide/include); sdk=(builder/sdk/core/hw/sh4/aot/aot_dll_shim.cpp)
	fi
	export VNBA_CC_CMD
	VNBA_CC_CMD=$(printf '%q ' "${CXXCMD[@]}" "${CXXFLAGS[@]}")
	SRCS=(builder/gen/aot_gen_*.cpp "${sdk[@]}")
	printf '%s\0' "${SRCS[@]}" | xargs -0 -n1 -P"$JOBS" bash -c '
		o="builder/obj/$(basename "${1%.cpp}").o"
		eval "$VNBA_CC_CMD -c \"\$1\" -o \"\$o\"" || { echo "FAILED: $1" >&2; exit 255; }
		echo "  ok  $(basename "$1")"' _ \
		|| fail "La compilación ha fallado (mira los mensajes de arriba)." "Compilation failed (see the messages above)."
	"${CXXCMD[@]}" "${LINKFLAGS[@]}" -o "lib${id}_game.so" builder/obj/*.o -lm \
		|| fail "El enlazado ha fallado." "Linking failed."
	rm -rf builder/gen builder/obj	# generated sources contain code derived from the game
}
built=0
for t in "${TITLES[@]}"; do
	id="${t%%:*}"; zip="${t#*:}"
	if [ $COMPILE_ONLY = 0 ] && ! have_rom "$zip"; then
		[ ${#TITLES[@]} -gt 1 ] && echo "   (no está $zip: $id no se construye / $zip is not there: $id is skipped)"
		continue
	fi
	build_title "$id" "$zip"
	built=$((built + 1))
	[ $COMPILE_ONLY = 1 ] && break
done
[ $built -gt 0 ] || fail "No se encuentra roms/@GAME_ROM_ZIP@. Copia tu romset en la carpeta 'roms'." \
	"roms/@GAME_ROM_ZIP@ not found. Copy your romset to the 'roms' folder."

say "¡Listo! Ya puedes ejecutar ./@GAME_LAUNCHER@ (o ./@GAME_EXE@)" "Done! You can now run ./@GAME_LAUNCHER@ (or ./@GAME_EXE@)"
pause_exit 0
