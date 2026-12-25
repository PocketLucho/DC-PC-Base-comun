# NAOMI recompilation base: shared part of package_windows.sh / package_linux.sh (sourced).
# Reads the game's game.env and fills the builder templates (base/builder) with its names.
BASE="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
GAME_DIR="$(cd "${1:?usage: $0 <game folder (with game.env)> [outdir]}" && pwd)"
OUT="${2:-$PWD/dist}"
mkdir -p "$OUT"; OUT="$(cd "$OUT" && pwd)"
# shellcheck disable=SC1091
. "$GAME_DIR/game.env"
: "${GAME_ID:?}" "${GAME_TITLE:?}" "${GAME_EXE:?}" "${GAME_PKG:?}" "${GAME_ROM_ZIP:?}" "${GAME_BIOS_ZIP:?}"
GAME_LAUNCHER="${GAME_LAUNCHER:-launcher.sh}"
# games with several titles in one program: "id:romzip id:romzip ..." (one game: its id and ROM);
# id:a.zip,b.zip = either name; id:folder/ = a Dreamcast disc (.chd / .gdi) in that folder
GAME_TITLES="${GAME_TITLES:-$GAME_ID:$GAME_ROM_ZIP}"

# fill <template> <output>: @GAME_*@ -> the game's names
fill() {
	sed -e "s|@GAME_ID@|$GAME_ID|g" -e "s|@GAME_TITLE@|$GAME_TITLE|g" -e "s|@GAME_EXE@|$GAME_EXE|g" \
		-e "s|@GAME_ROM_ZIP@|$GAME_ROM_ZIP|g" -e "s|@GAME_BIOS_ZIP@|$GAME_BIOS_ZIP|g" \
		-e "s|@GAME_LAUNCHER@|$GAME_LAUNCHER|g" -e "s|@GAME_TITLES@|$GAME_TITLES|g" \
		-e "s| La primera vez hace falta la BIOS none en la carpeta 'data'.| Comprueba que la ROM o el disco están completos.|" \
		-e "s| The first time, the BIOS none is needed in the 'data' folder.| Check that the ROM or the disc is complete.|" "$1" > "$2"
}

# package folder: builder (seeds + the headers the game module is compiled with), docs, license,
# empty roms/ and data/ with a note
start_package() {
	PKG="$OUT/$GAME_PKG"
	rm -rf "$PKG"
	mkdir -p "$PKG/builder" "$PKG/roms" "$PKG/data"
	cp "$GAME_DIR"/seeds*.txt "$PKG/builder/"	# seeds.txt, or seeds_<title>.txt per title
	while read -r f; do
		[ -n "$f" ] || continue
		mkdir -p "$PKG/builder/sdk/$(dirname "$f")"
		cp "$BASE/$f" "$PKG/builder/sdk/$f"
	done < "$BASE/builder/sdk_files.txt"
	cp "$BASE/LICENSE" "$PKG/LICENSE.txt"
	# the game's own part (optional): other folders, builder/sdk_<id> for a board with its own engine...
	# shellcheck disable=SC1091
	if [ -f "$GAME_DIR/package.sh" ]; then . "$GAME_DIR/package.sh"; fi
	echo "Copy your $GAME_ROM_ZIP here / Copia aquí tu $GAME_ROM_ZIP" > "$PKG/roms/PUT_${GAME_ROM_ZIP}_HERE.txt"
	[ "$GAME_BIOS_ZIP" = none ] || echo "Copy $GAME_BIOS_ZIP here (first start only) / Copia aquí $GAME_BIOS_ZIP (sólo el primer arranque)" > "$PKG/data/PUT_${GAME_BIOS_ZIP}_HERE.txt"
}
