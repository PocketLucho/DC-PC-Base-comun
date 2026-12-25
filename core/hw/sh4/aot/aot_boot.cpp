// BIOS-free boot for the NAOMI recompilations (entry point and BIOS windows: the game's profile).
//
// The NAOMI BIOS only has to run once: when the game reaches its entry point (gamePC,
// 0x0C020500) the complete machine state is captured into a boot snapshot. Later launches
// restore that snapshot instead of running the BIOS, so naomi.zip is no longer needed.
//
// After the entry point the game never executes BIOS ROM code; it only reads a table of
// pointers to BIOS service routines (resident in RAM, so part of the snapshot) at BIOS
// offset 0x60000, plus a few identification bytes. Those windows are stored in the snapshot.
//
// Environment:
//   VNBA_BOOT_SNAPSHOT=path   snapshot file (default: <data dir>/vnba_boot.state)
//   VNBA_BIOS_BOOT=1          ignore the snapshot and boot through the BIOS
#include "aot_boot.h"
#include "vnba/game/vnba_game.h"
#include "vnba/dc/vnba_dc.h"
#include "types.h"
#include "serialize.h"
#include "stdclass.h"
#include <zlib.h>
#include <nowide/cstdio.hpp>
#include "hw/flashrom/nvmem.h"
#include "hw/sh4/sh4_mmr.h"
#include "hw/sh4/sh4_if.h"
#include "hw/sh4/modules/mmu.h"
#include "hw/mem/addrspace.h"
#include "cfg/option.h"
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <string>
#include <vector>
#include <iterator>
#include <cmath>

// Dreamcast games start from their disc in an instant: no boot snapshot
static bool consoleGame() { return vnba::game::profile().board == vnba::game::Board::Dreamcast; }

namespace {

constexpr u32 MAGIC = 0x544F4256;	// "VBOT"
constexpr u32 FORMAT = 2;
using Window = vnba::game::BiosWindow;
// BIOS ROM ranges the game reads after its entry point (the game's profile)
struct Windows {
	const Window *begin() const { return vnba::game::profile().biosWindows; }
	const Window *end() const { return begin() + vnba::game::profile().biosWindowCount; }
	size_t size() const { return vnba::game::profile().biosWindowCount; }
};
constexpr Windows BIOS_WINDOWS{};
u32 windowBytes()
{
	u32 n = 0;
	for (const Window& w : BIOS_WINDOWS)
		n += w.size;
	return n;
}
#define GAME_ENTRY (vnba::game::profile().entry)

struct Header {
	u32 magic;
	u32 format;
	u32 entry;
	u32 biosWindows;
	u32 biosWindowBytes;
	u32 stateSize;
	u32 compressedSize;
};

bool checked, available, captured, restored;
std::string path;

// config::Region for NAOMI: 0 Japan, 1 USA, 2 Export, 3 Korea
int regionIndex(int region)
{
	return region >= 0 && region <= 3 ? region : 1;
}

std::string regionSnapshotPath(int region)
{
	static const char * const names[] { "jp", "us", "ex", "kr" };
	return get_writable_data_path(std::string(vnba::game::profile().id) + "_boot_" + names[regionIndex(region)] + ".state");
}

// snapshot made by earlier versions (USA BIOS)
std::string legacySnapshotPath()
{
	return get_writable_data_path(std::string(vnba::game::profile().id) + "_boot.state");
}

bool validSnapshot(const std::string& file)
{
	FILE *f = nowide::fopen(file.c_str(), "rb");
	if (f == nullptr)
		return false;
	Header h{};
	bool ok = fread(&h, sizeof(h), 1, f) == 1 && h.magic == MAGIC && h.format == FORMAT && h.entry == GAME_ENTRY;
	fclose(f);
	return ok;
}

void init()
{
	if (checked)
		return;
	checked = true;
	if (consoleGame())
		return;
	if (const char *p = getenv("VNBA_BOOT_SNAPSHOT"))
		path = p;
	else
	{
		// One snapshot per BIOS region: the game shows region specific screens and texts
		path = regionSnapshotPath(config::Region);
		if (!validSnapshot(path) && regionIndex(config::Region) == 1 && validSnapshot(legacySnapshotPath()))
			path = legacySnapshotPath();	// snapshot made by earlier versions (USA BIOS)
	}
	if (getenv("VNBA_BIOS_BOOT") != nullptr)
		return;
	available = validSnapshot(path);
	INFO_LOG(BOOT, "VNBA boot snapshot %s: %s", path.c_str(), available ? "found" : "not found");
}

} // namespace

// ---- Widescreen ----
// VNBA_WS_MODE=stretch|cull|off, or the product setting: the mode passed to the game's patches
// (vnba::game::Widescreen; games without a native widescreen mode always get Off).
extern u32 aot_hook_pc, aot_hook_pc2;
enum class WsMode { Off, Cull, Stretch };
static WsMode wsMode()
{
	// Evaluated at every boot / reset: the menu changes it and resets the game
	const WsMode m = [] {
		if (!vnba::game::profile().widescreen)
			return WsMode::Off;
		const char *e = getenv("VNBA_WS_MODE");
		if (e == nullptr && getenv("VNBA_NATIVE_WS") != nullptr)
			e = getenv("VNBA_NATIVE_WS")[0] == '0' ? "off" : "stretch";
		if (e != nullptr)
			return strcmp(e, "stretch") == 0 ? WsMode::Stretch : strcmp(e, "cull") == 0 ? WsMode::Cull : WsMode::Off;
#ifdef VNBA_PRODUCT
		// own key: config::Widescreen is overridden while the game runs
		return config::loadBool("vnba", "Widescreen", config::loadBool("config", "rend.WideScreen", true)) ? WsMode::Stretch : WsMode::Off;
#else
		return WsMode::Off;
#endif
	}();
	return m;
}

bool vnba_native_widescreen()
{
	return wsMode() != WsMode::Off;
}

// the game's patches for the selected mode (vnba/game): after every boot and reset
void aot_run_hook(u32 pc, Sh4Context *ctx)
{
	if (vnba::game::profile().runHook)
		vnba::game::profile().runHook(pc, ctx);
}

static void applyGamePatches()
{
	if (vnba::game::profile().applyPatches)
		vnba::game::profile().applyPatches((vnba::game::Widescreen)wsMode());
}

bool aot_boot_snapshot_available()
{
	init();
	return available;
}

// No snapshot for the selected region and no BIOS to create it: boot from another region's
// snapshot instead. Returns false if there is none at all.
bool aot_boot_use_fallback()
{
	init();
	if (available || getenv("VNBA_BOOT_SNAPSHOT") != nullptr)
		return available;
	const std::string candidates[] {
		regionSnapshotPath(1), legacySnapshotPath(), regionSnapshotPath(2), regionSnapshotPath(0), regionSnapshotPath(3)
	};
	for (const std::string& c : candidates)
		if (validSnapshot(c))
		{
			WARN_LOG(BOOT, "VNBA: no boot snapshot for region %d, using %s", (int)config::Region, c.c_str());
			path = c;
			available = true;
			return true;
		}
	return false;
}

// Called before every block dispatch until the snapshot is captured or restored.
// Returns true if the machine state was replaced (the caller must re-read the context).
// After a reset the machine restarts from the BIOS entry point: boot from the snapshot again.
void aot_boot_rearm()
{
	if (consoleGame())
		vnba::dc::bootRearm();
	if (!checked || consoleGame())
		return;
	restored = false;
	if (!available && getenv("VNBA_BIOS_BOOT") == nullptr)
		available = validSnapshot(path);	// captured during this session
}

bool aot_boot_hook(u32 pc)
{
	init();
	if (consoleGame()) {
		if (!vnba::dc::bootHook(pc))
			return false;
		applyGamePatches();
		return true;
	}
	if (available && !restored)
	{
		restored = true;
		FILE *raw = nowide::fopen(path.c_str(), "rb");
		Header h{};
		if (raw == nullptr || fread(&h, sizeof(h), 1, raw) != 1)
		{
			if (raw) fclose(raw);
			throw FlycastException("Cannot read boot snapshot " + path);
		}
		if (h.biosWindows != BIOS_WINDOWS.size() || h.biosWindowBytes != windowBytes())
		{
			fclose(raw);
			throw FlycastException("Incompatible boot snapshot " + path);
		}
		std::vector<u8> window(h.biosWindowBytes);
		std::vector<u8> packed(h.compressedSize);
		std::vector<u8> state(h.stateSize);
		bool ok = fread(window.data(), 1, window.size(), raw) == window.size()
				&& fread(packed.data(), 1, packed.size(), raw) == packed.size();
		fclose(raw);
		uLongf outLen = state.size();
		if (!ok || uncompress(state.data(), &outLen, packed.data(), packed.size()) != Z_OK || outLen != state.size())
			throw FlycastException("Corrupted boot snapshot " + path);

		Deserializer deser(state.data(), state.size());
		dc_deserialize(deser);
		mmu_set_state();
		u8 *bios = nvmem::getBiosData();
		u32 off = 0;
		for (const Window& w : BIOS_WINDOWS)
		{
			memcpy(bios + w.start, window.data() + off, w.size);
			off += w.size;
		}
		NOTICE_LOG(BOOT, "VNBA: booted from snapshot (BIOS-free), pc %08x", Sh4cntx.pc);
		applyGamePatches();
		return true;
	}
	if (!available && !captured && (pc & 0x1FFFFFFF) == GAME_ENTRY)
	{
		captured = true;
		struct PatchAfterCapture { ~PatchAfterCapture() { applyGamePatches(); } } patchAfter;	// keep the snapshot pristine
		Serializer dry;
		dc_serialize(dry);
		std::vector<u8> state(dry.size());
		Serializer ser(state.data(), state.size());
		dc_serialize(ser);

		uLongf packedLen = compressBound(state.size());
		std::vector<u8> packed(packedLen);
		if (compress2(packed.data(), &packedLen, state.data(), state.size(), 6) != Z_OK)
			return false;
		Header h{ MAGIC, FORMAT, GAME_ENTRY, (u32)BIOS_WINDOWS.size(), windowBytes(), (u32)state.size(), (u32)packedLen };
		std::vector<u8> window;
		for (const Window& w : BIOS_WINDOWS)
			window.insert(window.end(), nvmem::getBiosData() + w.start, nvmem::getBiosData() + w.start + w.size);
		FILE *raw = nowide::fopen(path.c_str(), "wb");
		if (raw == nullptr)
		{
			WARN_LOG(BOOT, "VNBA: cannot write boot snapshot %s", path.c_str());
			return false;
		}
		bool ok = fwrite(&h, sizeof(h), 1, raw) == 1
				&& fwrite(window.data(), 1, window.size(), raw) == window.size()
				&& fwrite(packed.data(), 1, packedLen, raw) == packedLen;
		fclose(raw);
		if (!ok)
		{
			WARN_LOG(BOOT, "VNBA: error writing boot snapshot %s", path.c_str());
			remove(path.c_str());
			return false;
		}
		NOTICE_LOG(BOOT, "VNBA: boot snapshot saved to %s (%zu bytes of state, %lu compressed)", path.c_str(), state.size(), (unsigned long)packedLen);
		return true;	// at the game entry point: same moment as a snapshot restore
	}
	return false;
}

bool aot_boot_pending()
{
	init();
	if (consoleGame())
		return vnba::dc::bootPending();
	return available ? !restored : !captured;
}

bool aot_boot_bios_free()
{
	return restored;
}

bool aot_bios_window(u32 addr)
{
	if (consoleGame())
		return true;
	for (const Window& w : BIOS_WINDOWS)
		if (addr >= w.start && addr < w.start + w.size)
			return true;
	return false;
}

// --- Builder without a boot snapshot: BIOS on the dynarec ---------------------------------
bool aot_dynarec_boot_watch;

bool aot_generate_with_dynarec()
{
	static const bool v = [] {
#ifdef VNBA_OWN_FRONT
		return false;	// the builder program generates the game code
#endif
		if (getenv("VNBA_GENERATE") == nullptr || getenv("VNBA_AOT_STATIC") == nullptr || getenv("VNBA_BIOS_BOOT") != nullptr)
			return false;
		std::string file;
		if (const char *p = getenv("VNBA_BOOT_SNAPSHOT"))
			file = p;
		else
		{
			file = regionSnapshotPath(config::Region);
			if (!validSnapshot(file) && regionIndex(config::Region) == 1)
				file = legacySnapshotPath();
		}
		return !validSnapshot(file);
	}();
	aot_dynarec_boot_watch = v;
	return v;
}

// Called by the dynarec when it first reaches the game entry point.
void aot_dynarec_entry_hook(u32 pc)
{
	aot_dynarec_boot_watch = false;
	Sh4cntx.pc = pc;
	if (!aot_boot_hook(pc))
		return;
#ifndef VNBA_OWN_FRONT	// (the project's runtime has no dynarec)
	NOTICE_LOG(BOOT, "VNBA: BIOS boot done on the dynarec, generating the game code");
	void aot_run_generation();
	aot_run_generation();
#endif
}
