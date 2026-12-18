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

// one file of a MAME ROM set, at 'offset' in the cartridge image
struct RomFile { const char *name; uint32_t offset, length, crc; };
struct RomSet { const char *name, *title; const RomFile *files; int count; };
// a BIOS image for a region (config::Region: 0 Japan, 1 USA, 2 Export, 3 Korea); the first one
// found is used
struct BiosFile { int region; const char *name; uint32_t crc; };
// BIOS ROM ranges the game still reads after its entry point (kept in the boot snapshot)
struct BiosWindow { uint32_t start, size; };
// a built-in cheat: 'value' written at 'addr' (offset in main RAM) every frame; with
// whileNonZero only while the current value is not 0 (a running clock, for example)
struct Cheat { const char *es, *en; uint32_t addr; uint32_t value; int size; bool whileNonZero; };
// the game's inputs on the JVS I/O board: a NAOMI key bit and its name ("" = no name)
struct Button { uint32_t naomiKey; const char *name; };

enum class Widescreen { Off, Cull, Stretch };

struct Profile
{
	// ---- names ----
	const char *id;				// file prefix: <id>_game.dll / lib<id>_game.so, data/<id>_boot_<region>.state
	const char *title;			// window and message boxes ("VIRTUA NBA - RECOMP")
	const char *libraryName;	// libretro / Vulkan application name ("Virtua NBA Recomp")
	const char *menuTitle[2];	// launcher title: big first line, second line
	int menuEmblem;				// drawn after the second line: 0 none, 1 basketball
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
};

const Profile& profile();

// the standard NAOMI BIOS revisions (naomi.zip), for games that boot with it
extern const BiosFile kNaomiBios[];
extern const int kNaomiBiosCount;
constexpr uint32_t kNaomiBiosSize = 0x200000;

} // namespace vnba::game
