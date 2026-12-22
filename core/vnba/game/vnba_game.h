// NAOMI recompilation base: what a game tells the base about itself.
//
// The base (runtime, code generator, program, menus, online play, updater) is the same for every
// NAOMI recompilation; each game supplies one Profile, defined in the game's own sources
// (vnba/game/game.cpp for Virtua NBA) and returned by vnba::game::profile().
// Everything here is data, except the optional widescreen / patch hooks, which run inside the
// runtime with the machine stopped between two blocks.
#pragma once
#include <cstdint>

struct Sh4Context;

namespace vnba::game {

// how a ROM file goes into the cartridge image
enum class RomLoad { Normal, InterleavedWord, Copy };
// one file of a MAME ROM set, at 'offset' in the cartridge image. InterleavedWord: 16-bit words
// every 4 bytes (two chips side by side, the second at offset + 2); Copy: no file, 'length' bytes
// copied from 'source' in the image (after the files before it are loaded)
struct RomFile { const char *name; uint32_t offset, length, crc; RomLoad load; uint32_t source; };
struct RomSet { const char *name, *title; const RomFile *files; int count; };
// a BIOS image for a region (config::Region: 0 Japan, 1 USA, 2 Export, 3 Korea); the first one
// found is used
struct BiosFile { int region; const char *name; uint32_t crc; };
// BIOS ROM ranges the game still reads after its entry point (kept in the boot snapshot)
struct BiosWindow { uint32_t start, size; };
// a built-in cheat: 'value' written at 'addr' (offset in main RAM) every frame; with
// whileNonZero only while the value at 'addr' is not 0 (a running clock, a player in the game...);
// repeat > 1: also at addr + stride, addr + 2 * stride...
struct Cheat { const char *es, *en; uint32_t addr; uint32_t value; int size; bool whileNonZero; int repeat; uint32_t stride; };
// the game's inputs on the JVS I/O board: a NAOMI key bit and its name ("" = no name)
struct Button { uint32_t naomiKey; const char *name; };

enum class Widescreen { Off, Cull, Stretch };

// the ROM board: a plain "M2" board (the default), an M2 with the 315-5881 decryption chip (key)
// or an M1 board (compressed and encrypted DMA, key)
enum class Board { M2, M2Crypt, M1, Atomiswave };

// a game setting of its own, shown in Settings > Game (stored in vnba.ini as game_<key>);
// the game's code reads it with option(index)
struct Option {
	const char *key;
	const char *es, *en;		// label
	const char *const *choicesEs;	// 'count' choices (nullptr: an on / off switch, count 2)
	const char *const *choicesEn;
	int count;
	int defaultValue;
	const char *helpEs, *helpEn;
};

struct Profile
{
	// ---- names ----
	const char *id;				// file prefix: <id>_game.dll / lib<id>_game.so, data/<id>_boot_<region>.state
	const char *title;			// window and message boxes ("VIRTUA NBA - RECOMP")
	const char *libraryName;	// libretro / Vulkan application name ("Virtua NBA Recomp")
	const char *menuTitle[2];	// launcher title: big first line, second line
	int menuEmblem;				// drawn after the second line: 0 none, 1 basketball
	uint32_t menuColors[2];		// title / accent colors 0xRRGGBB (0: the default gold / orange)
	int menuBackdrop;			// launcher background: 0 arena (court and spotlights), 1 night mist
	const char *exeName;		// the program, without extension ("VirtuaNBA-Recompiled")

	// ---- cartridge ----
	const char *romZip;			// roms/<romZip>: the main set; child sets may need it too
	const RomSet *sets;			// the first one is the main set (also used for renamed zips)
	int setCount;
	uint32_t romSize;			// size of the cartridge image
	const char *biosZip;		// "naomi.zip" (data folder, then the game's folder, then the game zips)
	const BiosFile *bios;
	int biosCount;
	uint32_t biosSize;

	// ---- program ----
	uint32_t entry;				// the game's entry point (physical): the boot snapshot is taken there
	uint32_t progStart, progEnd;	// the program image the generator reads (physical)
	const BiosWindow *biosWindows;
	int biosWindowCount;
	const Button *buttons;		// the inputs the I/O board reports
	int buttonCount;
	int lightGuns;				// players with a light gun (0-2): the I/O board reports their
								// screen position as analog channels (x, y per player), out of
								// the screen = button 2; the program aims them with the mouse

	// ---- releases (Settings > System > Updates) ----
	const char *githubRepo;		// "owner/name"
	const char *assetWin;		// release asset names (must not change between versions)
	const char *assetLinux;
	const char *builderWin;		// the builder scripts next to the program
	const char *builderLinux;

	// ---- features ----
	const Cheat *cheats;
	int cheatCount;
	bool widescreen;			// has a native widescreen mode (Settings > Video > Widescreen)
	// after the boot (snapshot restored or taken) and after every reset: the game's patches for
	// the selected widescreen mode. May set aot_hook_pc / aot_hook_pc2 to have runHook called.
	void (*applyPatches)(Widescreen mode);
	void (*runHook)(uint32_t pc, Sh4Context *ctx);
	// once per emulated frame, before it runs (settings the game keeps in RAM, for example)
	void (*frameTick)();
	// before the game reads the cabinet EEPROM (128 bytes) through the MIE: its settings there
	// (free play...), written with eepromWrite
	void (*eepromRead)(uint8_t *eeprom);
	const Option *options;		// Settings > Game
	int optionCount;

	// ---- several games in one program (optional) ----
	// Every title has its own Profile (names, cartridge, program, cheats...; the program, the
	// releases and the builder are shared and come from the first one). titles[0..titleCount-1]
	// lists them all in each of them; profile() returns titles[titleIndex()]. The launcher
	// switches between them (the program starts again with the other title).
	const Profile *const *titles;
	int titleCount;
	const char *titleSubtitle;	// launcher: a line under the title ("Sega / Hitmaker, 1999")

	// ---- ROM board ----
	Board board;
	uint32_t boardKey;			// M2Crypt / M1: the cartridge's key

	// the game reads its renders to texture back from video memory (Flycast's "copy rendered
	// textures to VRAM"): each one is rendered at the native size and written into VRAM
	bool rttToVram;

	// ---- code (optional) ----
	// the address segment the game's code runs in (0 = P0, 0x80000000 = P1...): blocks are keyed by
	// their full address, so the generator emits each one for the segment that is executed
	uint32_t codeSegment;
	// the FPSCR the game runs with (0 = PR=0 SZ=0 RM=1 DN=1, 0x00040001); the generator decodes
	// with it and with its SZ=1 variant
	uint32_t fpscrDefault;
};

const Profile& profile();
inline uint32_t gameFpscr() { return profile().fpscrDefault ? profile().fpscrDefault : 0x00040001u; }

// the title being played, for games with several (0 otherwise): set by the program at start
int titleIndex();
void setTitleIndex(int index);

// the current value of the game's option 'index' (set by the program from its settings)
int option(int index);
void setOption(int index, int value);

// a byte of the cabinet EEPROM's system (offset 2-17) or game record, in both copies, with the CRC
void eepromWrite(uint8_t *eeprom, uint32_t offset, uint8_t value);

// the standard NAOMI BIOS revisions (naomi.zip), for games that boot with it
extern const BiosFile kNaomiBios[];
extern const int kNaomiBiosCount;
constexpr uint32_t kNaomiBiosSize = 0x200000;

} // namespace vnba::game
