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

// a control the player can reassign (Settings > Controls), for games whose controls are not the
// base's list (four buttons, START, coin, directions, test, service). 'input' is the libretro joypad
// button it drives, or 16-19: the left stick up / down / left / right (from the keyboard);
// key: SDL scancode; pad: SDL gamepad button, 100 + axis for the triggers, -1 none
struct Control { const char *id, *es, *en; int input; int key, pad; };

enum class Widescreen { Off, Cull, Stretch };

// the ROM board: a plain "M2" board (the default), an M2 with the 315-5881 decryption chip (key)
// or an M1 board (compressed and encrypted DMA, key)
enum class Board { M2, M2Crypt, M1, Atomiswave, Dreamcast };

// Board::Dreamcast: the console's settings the game reads (its flash and its video cable)
struct DreamcastSettings {
	int region = 2;			// 0 Japan, 1 USA, 2 Europe
	int language = 1;		// 0 Japanese, 1 English, 2 German, 3 French, 4 Spanish, 5 Italian
	int broadcast = 0;		// 0 NTSC (60 Hz), 1 PAL
	bool vga = true;		// VGA cable: 640x480 progressive (the game must support it)
};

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

struct Machine;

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

	// ---- Dreamcast games (Board::Dreamcast) ----
	// the disc image (.chd / .gdi) is looked for in this folder next to the program, then in 'roms';
	// romZip is the text shown for it ("dreamcast/*.chd"), sets / bios are not used
	const char *discFolder;
	const char *discProduct;	// the product number the profile is for ("T23001D")
	void (*dreamcast)(DreamcastSettings& s);	// before each boot: the console's settings (optional)

	// ---- controls (optional) ----
	const Control *controls;	// instead of the base's list
	int controlCount;
	bool analogSticks;			// the game reads the sticks and triggers as analog values (the left
								// stick then does not press the directions)

	// ---- widescreen (optional) ----
	// for games whose patches fit a 16:9 view into the 640 pixels of the picture (anamorphic), instead of the
	// renderer drawing more at the sides: true while such a view is on screen. The picture is then stretched to
	// 16:9; while it returns false (videos) it is shown 4:3
	bool (*wideNow)();

	// ---- the menus (optional) ----
	const char *boardName;		// launcher: "SEGA NAOMI" if null
	uint32_t hidden;			// rows this game has no use for: Hide* flags

	const char *romZipAlt;		// another name the ROM set may have ("swracer.zip")

	// ---- another board (optional) ----
	const Machine *machine;		// its engine, instead of the runtime (vnba_machine.h)
};
enum : uint32_t {
	HideOnline = 1,			// online play
	HideRegion = 2,			// the cabinet's region
	HideSmooth2d = 4,		// smooth 2D images
	HideDsp = 8,			// the sound chip's effects
};

const Profile& profile();
inline uint32_t gameFpscr() { return profile().fpscrDefault ? profile().fpscrDefault : 0x00040001u; }

// the title being played, for games with several (0 otherwise): set by the program at start
int titleIndex();
void setTitleIndex(int index);

// the menus' language (set by the program), for options that follow it
bool menusInSpanish();
void setMenusInSpanish(bool es);

// the current value of the game's option 'index' (set by the program from its settings)
int option(int index);
void setOption(int index, int value);
// built-in cheat 'index' is on (set by the program), for a Machine: it applies its own cheats
bool cheat(int index);
void setCheat(int index, bool on);

// a byte of the cabinet EEPROM's system (offset 2-17) or game record, in both copies, with the CRC
void eepromWrite(uint8_t *eeprom, uint32_t offset, uint8_t value);

// the standard NAOMI BIOS revisions (naomi.zip), for games that boot with it
extern const BiosFile kNaomiBios[];
extern const int kNaomiBiosCount;
constexpr uint32_t kNaomiBiosSize = 0x200000;

} // namespace vnba::game
