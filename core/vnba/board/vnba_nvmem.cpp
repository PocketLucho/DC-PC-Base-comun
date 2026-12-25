// VIRTUA NBA - RECOMP: own BIOS ROM and backup RAM of the NAOMI (phase 2, milestone 5).
// Replaces Flycast's hw/flashrom/nvmem.cpp when VNBA_OWN_BOARD is on.
//
//  - BIOS ROM, 0x00000000 (2 MB): filled by the ROM loader (Flycast's for now).
//  - Battery-backed SRAM, 0x00200000 (32 KB): BIOS settings and the game's bookkeeping /
//    high scores. Loaded from <save dir>/<game>.nvmem at start, written back by saveFiles()
//    when the game is closed.
// Save states: the SRAM contents (the ROM is not saved), as Flycast.
#include "types.h"
#include "hw/flashrom/nvmem.h"
#include "oslib/oslib.h"
#include "oslib/storage.h"
#include "stdclass.h"
#include "serialize.h"
#include "vnba/dc/vnba_dc.h"
#include <nowide/cstdio.hpp>
#include <memory>
#include <vector>

extern bool bios_loaded;

namespace nvmem
{
namespace {

std::vector<u8> bios;
std::vector<u8> sram;

// Atomiswave: the BIOS is a 128 KB AMD-style flash. The lower half (boot code) is write protected,
// the upper half holds the board settings; sector SA3 (0x1A000-0x1BFFF) is protected too.
enum FlashState { FS_Normal, FS_Id1, FS_Id2, FS_Program, FS_Erase1, FS_Erase2, FS_Erase3, FS_Select };
FlashState flashState = FS_Normal;
bool awFlash() { return settings.platform.isAtomiswave(); }
std::string biosFlashPath() { return hostfs::getArcadeFlashPath() + ".nvmem2"; }

void awFlashWrite(u32 addr, u8 val)
{
	const u32 size = (u32)bios.size(), protect = size / 2;
	addr &= size - 1;
	const u32 a12 = addr & 0xfff, a16 = addr & 0xffff;
	switch (flashState) {
	case FS_Normal:
		if (val == 0xaa && (a12 == 0x555 || a12 == 0xaaa))
			flashState = FS_Id1;
		break;
	case FS_Id1:
		flashState = val == 0x55 && (a16 == 0x02aa || a16 == 0x2aaa || a12 == 0x555) ? FS_Id2 : FS_Normal;
		break;
	case FS_Id2:
		if (val == 0x80 && (a16 == 0x0555 || a16 == 0x5555 || a12 == 0xaaa)) flashState = FS_Erase1;
		else if (val == 0xa0 && (a16 == 0x0555 || a16 == 0x5555 || a12 == 0xaaa)) flashState = FS_Program;
		else if (val == 0x90 && a16 == 0x5555) flashState = FS_Select;
		else flashState = FS_Normal;
		break;
	case FS_Program:
		if ((addr & 0x1e000) != 0x1a000 && addr >= protect)
			bios[addr] &= val;
		flashState = FS_Normal;
		break;
	case FS_Erase1:
		flashState = val == 0xaa && (a12 == 0x555 || a12 == 0xaaa) ? FS_Erase2 : FS_Normal;
		break;
	case FS_Erase2:
		flashState = val == 0x55 && (a16 == 0x02aa || a16 == 0x2aaa || a12 == 0x555) ? FS_Erase3 : FS_Normal;
		break;
	case FS_Erase3:
		if (val == 0x10 && (a12 == 0x555 || a12 == 0xaaa)) {	// chip erase (protected parts kept)
			std::vector<u8> keep(bios.begin() + 0x1a000, bios.begin() + 0x1c000);
			memset(&bios[protect], 0xff, size - protect);
			memcpy(&bios[0x1a000], keep.data(), keep.size());
		}
		else if (val == 0x30 && addr >= protect) {	// sector erase
			const u32 sa = addr & ~0x1fffu;
			const u32 start = sa >= 0x1c000 ? 0x1c000 : sa >= 0x1a000 ? 0 : sa >= 0x18000 ? 0x18000 : sa >= 0x10000 ? 0x10000 : 0;
			const u32 len = sa >= 0x1c000 ? 0x4000 : sa >= 0x1a000 ? 0 : sa >= 0x18000 ? 0x2000 : sa >= 0x10000 ? 0x8000 : 0;
			if (len != 0)
				memset(&bios[start], 0xff, len);
		}
		flashState = FS_Normal;
		break;
	case FS_Select:
		flashState = FS_Normal;
		break;
	}
}

template<typename Mem>
u32 readLE(const Mem& m, u32 addr, u32 size)
{
	const u32 mask = (u32)m.size() - 1;	// power of two
	u32 v = 0;
	for (u32 i = 0; i < size; i++)
		v |= m[(addr + i) & mask] << (i * 8);
	return v;
}

std::string sramPath()
{
	return hostfs::getArcadeFlashPath() + ".nvmem";
}

bool loadSram()
{
	const std::string path = sramPath();
	if (FILE *f = nowide::fopen(path.c_str(), "rb")) {
		const bool ok = std::fread(sram.data(), 1, sram.size(), f) == sram.size();
		std::fclose(f);
		if (ok) {
			INFO_LOG(FLASHROM, "VNBA: backup RAM loaded from %s", path.c_str());
			return true;
		}
	}
	// (Flycast bundles default contents for some other games; none for Virtua NBA)
	INFO_LOG(FLASHROM, "VNBA: no backup RAM file yet, it will be created");
	return false;
}

} // namespace

void init()
{
	bios.assign(settings.platform.bios_size, 0);
	sram.assign(settings.platform.flash_size, 0);
}

void term()
{
	bios.clear();
	sram.clear();
}

void reset() { flashState = FS_Normal; }

void serialize(Serializer& ser)
{
	ser.serialize(sram.data(), sram.size());
	if (awFlash()) {	// the board settings in the BIOS flash's upper half
		ser.serialize(&bios[bios.size() / 2], bios.size() / 2);
		ser << flashState;
	}
}

void deserialize(Deserializer& deser)
{
	deser.deserialize(sram.data(), sram.size());
	if (awFlash()) {
		deser.deserialize(&bios[bios.size() / 2], bios.size() / 2);
		deser >> flashState;
	}
}

u32 readFlash(u32 addr, u32 size)
{
	return readLE(sram, addr, size);
}

void writeFlash(u32 addr, u32 data, u32 size)
{
	addr &= (u32)sram.size() - 1;
	switch (size) {
	case 1: sram[addr] = (u8)data; break;
	case 2: memcpy(&sram[addr], &data, 2); break;
	case 4: memcpy(&sram[addr], &data, 4); break;
	default: break;
	}
}

u8 *getFlashData()
{
	return sram.data();
}

u32 readBios(u32 addr, u32 size)
{
	if (awFlash() && flashState == FS_Select) {	// autoselect: manufacturer / device / protection
		flashState = FS_Normal;
		switch (addr & 0x43) {
		case 0: return 4;
		case 1: return 0xb0;
		case 2: return (addr & 0x1e000) == 0x1a000;
		default: return 0;
		}
	}
	return readLE(bios, addr, size);
}

void writeAWBios(u32 addr, u32 data, u32 size)	// Atomiswave only
{
	if (size == 1 && awFlash())
		awFlashWrite(addr, (u8)data);
}

u8 *getBiosData()
{
	return bios.data();
}

bool loadFiles()
{
	loadSram();
	if (awFlash()) {	// the board settings the player's BIOS flash keeps
		if (FILE *f = nowide::fopen(biosFlashPath().c_str(), "rb")) {
			std::vector<u8> upper(bios.size() / 2);
			if (std::fread(upper.data(), 1, upper.size(), f) == upper.size())
				memcpy(&bios[bios.size() / 2], upper.data(), upper.size());
			std::fclose(f);
		}
	}
	return true;	// the BIOS is loaded with the game
}

void saveFiles()
{
	if (settings.platform.isConsole()) {	// the Dreamcast's flash
		vnba::dc::saveFlash();
		return;
	}
	const std::string path = sramPath();
	FILE *f = nowide::fopen(path.c_str(), "wb");
	if (f == nullptr) {
		ERROR_LOG(FLASHROM, "VNBA: cannot save the backup RAM to %s", path.c_str());
		return;
	}
	if (std::fwrite(sram.data(), 1, sram.size(), f) != sram.size())
		ERROR_LOG(FLASHROM, "VNBA: backup RAM file %s truncated", path.c_str());
	std::fclose(f);
	if (awFlash())
		if (FILE *b = nowide::fopen(biosFlashPath().c_str(), "wb")) {
			std::fwrite(&bios[bios.size() / 2], 1, bios.size() / 2, b);
			std::fclose(b);
		}
}

bool loadHle()
{
	loadSram();
	return true;
}

} // namespace nvmem
