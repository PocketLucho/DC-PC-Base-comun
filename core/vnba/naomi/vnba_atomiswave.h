// NAOMI recompilation base: the Atomiswave board (see vnba_atomiswave.cpp)
#pragma once
#include "types.h"

class Serializer;
class Deserializer;

namespace vnba::aw {

u32 cartRead(u32 address);						// 0x005F7000 block
void cartWrite(u32 address, u32 data);
const u8 *cartDmaPtr(u32& size);				// decrypted data at the DMA offset (at most 32 bytes)
void cartAdvance(u32 size);
u32 ioRead(u32 addr, u32 size);					// 0x00600000 block: coins, Maple devices, outputs
void ioWrite(u32 addr, u32 data, u32 size);
int controllerDma(u32 bus, const u32 *in, u32 inLen, u32 *out);	// Maple frame, -1 = no device
void reset();
void serialize(Serializer& ser);
void deserialize(Deserializer& deser);

} // namespace vnba::aw
