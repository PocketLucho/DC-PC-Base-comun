// VIRTUA NBA - RECOMP: ROM and BIOS loader (phase 2, milestone 6). See vnba_loader.cpp.
#pragma once
#include "types.h"
#include <string>

namespace vnba::loader {

// Loads a Virtua NBA ROM set (MAME zip: virnba, or the virnbao / virnbap / virnbapa variants,
// which may take files from virnba.zip next to them) and the NAOMI BIOS (naomi.zip in the data
// folder or next to the game) for config::Region. Throws FlycastException with a message for the
// user if something is missing.
void load(const std::string& path, const std::string& dataDir);
void unload();

// the ROM board's contents (0xFF past the loaded files)
const u8 *rom();
u32 romSize();

// the set's short name (virnba...), its title, and the game ID from the ROM header
const std::string& setName();

// NAOMI EEPROM defaults for this game (game ID, cabinet, coin settings) and the region checks,
// applied to the MIE's EEPROM once it exists. Reloads the BIOS if the region has to change.
void configureEeprom(u8 *eeprom);
void eepromSet(u8 *eeprom, u32 offset, u8 value);	// keeps both copies and their CRC

} // namespace vnba::loader
