// NAOMI recompilation base: the Dreamcast console, for games whose profile has Board::Dreamcast
// (see vnba_dc.cpp and vnba_dc_maple.cpp).
#pragma once
#include "types.h"
#include <string>

class Serializer;
class Deserializer;

namespace vnba::dc {

// ---- the disc and the BIOS ----
void load(const std::string& path);	// opens the disc image, prepares the BIOS and the console's flash
void unload();						// (saves the flash)
void saveFlash();
u16 readPdtra();					// SH-4 port A: the video cable
bool bootHook(u32 pc);				// true once per boot, when the game's program starts
void bootRearm();
bool bootPending();
void serialize(Serializer& ser);
void deserialize(Deserializer& deser);

// the disc's product number ("T23001D 50"), for the save files' names
const std::string& product();

// ---- Maple: a controller with a memory card on bus A ----
int mapleDma(u32 bus, const u32 *in, u32 inLen, u32 *out);	// Maple frame, -1 = no device
void mapleLoad();
void mapleUnload();
void mapleSerialize(Serializer& ser);
void mapleDeserialize(Deserializer& deser);

} // namespace vnba::dc
