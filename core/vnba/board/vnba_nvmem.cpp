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
#include <nowide/cstdio.hpp>
#include <memory>
#include <vector>

extern bool bios_loaded;

namespace nvmem
{
namespace {

std::vector<u8> bios;
std::vector<u8> sram;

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

void reset() {}

void serialize(Serializer& ser)
{
	ser.serialize(sram.data(), sram.size());
}

void deserialize(Deserializer& deser)
{
	deser.deserialize(sram.data(), sram.size());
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
	return readLE(bios, addr, size);
}

void writeAWBios(u32, u32, u32) {}	// Atomiswave only

u8 *getBiosData()
{
	return bios.data();
}

bool loadFiles()
{
	loadSram();
	return true;	// the BIOS is loaded with the game
}

void saveFiles()
{
	const std::string path = sramPath();
	FILE *f = nowide::fopen(path.c_str(), "wb");
	if (f == nullptr) {
		ERROR_LOG(FLASHROM, "VNBA: cannot save the backup RAM to %s", path.c_str());
		return;
	}
	if (std::fwrite(sram.data(), 1, sram.size(), f) != sram.size())
		ERROR_LOG(FLASHROM, "VNBA: backup RAM file %s truncated", path.c_str());
	std::fclose(f);
}

bool loadHle()
{
	loadSram();
	return true;
}

} // namespace nvmem
