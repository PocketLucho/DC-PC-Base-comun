// NAOMI recompilation base: the Atomiswave board (Sammy), for games whose profile has
// Board::Atomiswave. From Flycast's hw/naomi/awcartridge.cpp, atomiswave.cpp and the Atomiswave
// controller of hw/maple/maple_devs.cpp (GPL v2, flyinghead and contributors).
//
//  - Cartridge (0x005F7000): EPR / MPR offsets; every 16-bit word read from it, by PIO or by the
//    G1 DMA, is decrypted with the cartridge's key (profile boardKey, 8 bits).
//  - Controls: two standard Sega controllers on Maple buses A and B (the frontend's NAOMI key
//    bits are translated), coins and the board's outputs in the 0x00600000 block.
#include "types.h"
#include "vnba_atomiswave.h"
#include "hw/maple/maple_devs.h"
#include "hw/sh4/sh4_sched.h"
#include "vnba/front/vnba_loader.h"
#include "vnba/game/vnba_game.h"
#include "serialize.h"
#include <algorithm>
#include <cstring>

extern MapleInputState mapleInputState[4];

namespace vnba::aw {
namespace {

// ---- cartridge decryption ----
const u8 kPermutation[4][16] = {
	{14,1,11,15,7,3,8,13,0,4,2,12,6,10,5,9},
	{8,10,1,3,7,4,11,2,5,15,6,0,12,13,9,14},
	{4,5,9,6,1,13,7,11,10,0,14,12,8,15,2,3},
	{12,7,11,2,0,5,15,6,1,8,14,4,9,13,3,10}
};
struct SboxSet { u8 S0[32], S1[16], S2[16], S3[8]; };
const SboxSet kSboxes[4] = {
	{ {11,8,6,25,2,7,23,28,5,10,21,20,1,26,17,19,14,27,22,30,15,4,9,24,31,3,16,12,0,18,29,13},
	  {13,5,9,6,4,2,11,10,12,0,8,1,3,14,15,7}, {1,13,11,3,8,7,9,10,12,15,4,14,0,5,6,2}, {3,0,5,6,2,4,1,7} },
	{ {9,15,28,7,13,24,2,23,21,1,22,16,18,8,17,31,27,6,30,12,4,20,5,19,0,25,3,29,10,14,11,26},
	  {5,2,13,11,8,6,12,1,4,3,0,10,14,15,7,9}, {11,6,10,0,12,1,8,14,2,9,13,3,7,4,15,5}, {1,5,6,2,4,7,3,0} },
	{ {17,25,29,27,5,11,10,21,2,8,13,0,30,3,14,16,22,1,7,15,31,18,4,20,9,19,26,24,23,28,12,6},
	  {15,3,2,11,7,14,6,12,1,13,0,8,9,4,10,5}, {6,12,5,7,4,8,2,3,1,14,13,11,9,10,0,15}, {5,1,0,3,4,6,2,7} },
	{ {7,21,9,20,10,28,31,11,16,15,14,30,27,23,5,25,0,22,24,2,6,17,3,18,4,12,13,19,26,1,29,8},
	  {10,6,5,1,13,0,9,2,15,14,7,11,8,3,12,4}, {8,6,15,13,2,7,1,3,11,0,14,10,4,5,12,9}, {6,5,4,1,0,2,3,7} }
};
const int kXor[16] = { 0x0000, 0, 0x97CF, 0x4BE3, 0x2255, 0x8DD6, 0, 0xC6A2, 0xA1E8, 0xB3BF, 0x3B1A, 0x547A, 0, 0x935F, 0, 0 };

u16 bitswap16(u16 in, const u8 *vec)
{
	u16 r = 0;
	for (int i = 0; i < 16; i++)
		r |= ((in >> vec[i]) & 1) << (15 - i);
	return r;
}

u16 decrypt(u16 cipher, u32 address, u8 key)
{
	const u8 *p = kPermutation[key >> 6];
	const SboxSet& ss = kSboxes[(key >> 4) & 3];
	const u8 textSwap[16] = { p[15], p[14], p[13], p[12], p[11], p[10], p[9], p[8], p[7], p[6], p[5], p[4], p[3], p[2], p[1], p[0] };
	static const u8 addrSwap[16] = { 13,5,2, 14,10,9,4, 15,11,6,1, 12,8,7,3,0 };
	u16 aux = bitswap16(cipher, textSwap) ^ bitswap16((u16)address, addrSwap);
	const u8 b0 = ss.S0[aux & 0x1f], b1 = ss.S1[(aux >> 5) & 0xf], b2 = ss.S2[(aux >> 9) & 0xf], b3 = ss.S3[aux >> 13];
	return ((b3 << 13) | (b2 << 9) | (b1 << 5) | b0) ^ kXor[key & 0xf];
}

struct Cart
{
	u32 mprOffset = 0, mprBank = 0, eprOffset = 0, mprFileOffset = 0;
	u16 mprRecordIndex = 0, mprFirstFileIndex = 0;
	u32 dmaOffset = 0, dmaLimit = 0;
	u16 buf[16] {};

	const u8 *rom() const { return vnba::loader::rom(); }
	u32 romSize() const { return vnba::loader::romSize(); }
	u16 decrypt16(u32 wordAddr) const {
		const u32 n = romSize() / 2;
		if (n == 0)
			return 0;
		u16 c;
		memcpy(&c, rom() + (size_t)(wordAddr % n) * 2, 2);
		return decrypt(c, wordAddr, (u8)vnba::game::profile().boardKey);
	}
	enum Mode { EPR, MPR_RECORD, MPR_FILE };
	void recalc(Mode mode) {
		switch (mode) {
		case EPR:
			dmaOffset = eprOffset * 2;
			dmaLimit = mprOffset;
			break;
		case MPR_RECORD:
			dmaOffset = mprOffset + mprRecordIndex * 0x40;
			dmaLimit = std::min<u32>(0x8000000, romSize());
			break;
		case MPR_FILE: {
			const u32 fd = (mprBank * 0x8000000 + mprOffset + mprFirstFileIndex * 0x40 + 8) / 2;
			dmaOffset = decrypt16(fd) | (decrypt16(fd + 1) << 16);
			dmaOffset = (mprOffset + dmaOffset + mprFileOffset * 2) & 0x7ffffff;
			dmaLimit = std::min<u32>(0x8000000, romSize());
			break;
		}
		}
		if (dmaOffset >= mprOffset) {
			const u32 bankBase = mprBank * 0x8000000;
			dmaOffset += bankBase;
			dmaLimit = std::min(dmaLimit + bankBase, romSize());
		}
	}
	// the MPR offset comes from the cartridge header (the ROM is loaded after the first reset)
	void ensure() {
		if (mprOffset == 0 && romSize() >= 0x5c)
			mprOffset = decrypt16(0x58 / 2) | (decrypt16(0x5a / 2) << 16);
	}
	void reset() {
		eprOffset = mprRecordIndex = mprFirstFileIndex = 0;
		mprFileOffset = mprBank = 0;
		dmaOffset = dmaLimit = 0;
		mprOffset = 0;
		ensure();
	}
};
Cart cart;

// ---- board I/O block (0x00600000) ----
bool ramTestSkipped = false;
u8 mapleDevs = 0;
u64 coinTime[4] {};
u8 digitalOut = 0;

bool coinDown(int slot) { return (mapleInputState[slot].kcode & NAOMI_COIN_KEY) == 0; }

// the frontend's keys (NAOMI layout, active low) -> Atomiswave controller keys (active low)
u32 awKeys(int player)
{
	const u32 down = ~mapleInputState[player].kcode;
	static const struct { u32 naomi, aw; } kMap[] = {
		{ NAOMI_START_KEY, AWAVE_START_KEY }, { NAOMI_SERVICE_KEY, AWAVE_SERVICE_KEY }, { NAOMI_TEST_KEY, AWAVE_TEST_KEY },
		{ NAOMI_UP_KEY, AWAVE_UP_KEY }, { NAOMI_DOWN_KEY, AWAVE_DOWN_KEY }, { NAOMI_LEFT_KEY, AWAVE_LEFT_KEY },
		{ NAOMI_RIGHT_KEY, AWAVE_RIGHT_KEY }, { NAOMI_BTN0_KEY, AWAVE_BTN0_KEY }, { NAOMI_BTN1_KEY, AWAVE_BTN1_KEY },
		{ NAOMI_BTN2_KEY, AWAVE_BTN2_KEY }, { NAOMI_BTN3_KEY, AWAVE_BTN3_KEY }, { NAOMI_BTN4_KEY, AWAVE_BTN4_KEY },
	};
	u32 aw = 0;
	for (const auto& m : kMap)
		if (down & m.naomi)
			aw |= m.aw;
	if ((aw & (AWAVE_UP_KEY | AWAVE_DOWN_KEY)) == (AWAVE_UP_KEY | AWAVE_DOWN_KEY))
		aw &= ~(AWAVE_UP_KEY | AWAVE_DOWN_KEY);
	if ((aw & (AWAVE_LEFT_KEY | AWAVE_RIGHT_KEY)) == (AWAVE_LEFT_KEY | AWAVE_RIGHT_KEY))
		aw &= ~(AWAVE_LEFT_KEY | AWAVE_RIGHT_KEY);
	return ~aw | AWAVE_TRIGGER_KEY;
}

void wstr(u8 *&p, u32 &n, const char *s, u32 len)
{
	const size_t l = strlen(s);
	for (u32 i = 0; i < len; i++)
		p[i] = i < l ? s[i] : ' ';
	p += len; n += len;
}

} // namespace

// ---- cartridge ----
u32 cartRead(u32 address)
{
	cart.ensure();
	if (address != 0x5f7080)
		return 0xffff;
	u32 r = cart.eprOffset & 0x3ffffff;
	if (r >= cart.mprOffset / 2)
		r += cart.mprBank * 0x4000000;
	if ((size_t)r * 2 + 2 > cart.romSize())
		return 0;
	u16 v;
	memcpy(&v, cart.rom() + (size_t)r * 2, 2);	// the PIO port reads the raw ROM (as Flycast)
	return v;
}

void cartWrite(u32 address, u32 data)
{
	cart.ensure();
	switch (address) {
	case 0x5f7004: cart.eprOffset = (cart.eprOffset & 0x0000ffff) | (data << 16); cart.recalc(Cart::EPR); break;
	case 0x5f7000: cart.eprOffset = (cart.eprOffset & 0xffff0000) | (u16)data; cart.recalc(Cart::EPR); break;
	case 0x5f700C: cart.mprRecordIndex = (u16)data; cart.recalc(Cart::MPR_RECORD); break;
	case 0x5f7010: cart.mprFirstFileIndex = (u16)data; cart.recalc(Cart::MPR_FILE); break;
	case 0x5f7018: cart.mprFileOffset = (cart.mprFileOffset & 0x0000ffff) | (data << 16); cart.recalc(Cart::MPR_FILE); break;
	case 0x5f7014: cart.mprFileOffset = (cart.mprFileOffset & 0xffff0000) | (u16)data; cart.recalc(Cart::MPR_FILE); break;
	case 0x5f7080: if (cart.eprOffset == 0x7fffff) cart.mprBank = data & 3; break;
	default: break;
	}
}

const u8 *cartDmaPtr(u32& size)
{
	if (cart.dmaOffset >= cart.dmaLimit) {
		size = 0;
		return nullptr;
	}
	size = std::min(std::min(size, 32u), cart.dmaLimit - cart.dmaOffset) & ~1u;
	const u32 w = cart.dmaOffset / 2;
	for (u32 i = 0; i < size / 2; i++)
		cart.buf[i] = cart.decrypt16(w + i);
	return (const u8 *)cart.buf;
}

void cartAdvance(u32 size) { cart.dmaOffset += size; }

// ---- I/O block ----
u32 ioRead(u32 addr, u32)
{
	switch (addr & 0x7ff) {
	case 0x280: {
		if (!ramTestSkipped) {
			ramTestSkipped = true;
			return 0;
		}
		u8 coins = 0xF;
		const u64 now = sh4_sched_now64();
		for (int slot = 0; slot < 4; slot++) {
			if (coinDown(slot)) {	// a pulse of 1/10 s per press
				if (coinTime[slot] == 0 || now - coinTime[slot] < SH4_MAIN_CLOCK / 10) {
					if (coinTime[slot] == 0)
						coinTime[slot] = now;
					coins &= ~(1 << slot);
				}
			}
			else
				coinTime[slot] = 0;
		}
		return coins;
	}
	case 0x284: return mapleDevs;
	case 0x288: return 0;
	case 0x28c: return digitalOut;
	default: return 0xff;
	}
}

void ioWrite(u32 addr, u32 data, u32)
{
	switch (addr & 0x7ff) {
	case 0x284: mapleDevs = data & 0xF0; break;
	case 0x28c: digitalOut = (u8)data; break;	// lamps
	default: break;
	}
}

// ---- controllers (Maple buses A and B) ----
int controllerDma(u32 bus, const u32 *in, u32 inLen, u32 *out)
{
	if (bus > 1)
		return -1;
	const u32 cmd = in[0] & 0xff;
	u8 *p = (u8 *)out + 4;
	u32 n = 4;
	auto w8 = [&](u8 v) { *p++ = v; n++; };
	auto w16 = [&](u16 v) { memcpy(p, &v, 2); p += 2; n += 2; };
	auto w32 = [&](u32 v) { memcpy(p, &v, 4); p += 4; n += 4; };
	u32 code;
	switch (cmd) {
	case MDC_DeviceRequest:
	case MDC_AllStatusReq:
		w32(MFID_0_Input);
		w32(0xff663f00);	// 6 analog axes, X Y A B C Start, directions
		w32(0); w32(0);
		w8(0xFF); w8(0);
		wstr(p, n, "Dreamcast Controller", 30);
		wstr(p, n, "Produced By or Under License From SEGA ENTERPRISES,LTD.", 60);
		w16(0x01AE); w16(0x01F4);
		if (cmd == MDC_AllStatusReq) {
			const char *extra = "Version 1.010,1998/09/28,315-6211-AB   ,Analog Module : The 4th Edition.5/8  +DF";
			memcpy(p, extra, strlen(extra)); p += strlen(extra); n += (u32)strlen(extra);
			code = MDRS_DeviceStatusAll;
		}
		else
			code = MDRS_DeviceStatus;
		break;
	case MDCF_GetCondition:
		w32(MFID_0_Input);
		w16((u16)awKeys((int)bus));
		for (int axis = 0; axis < 6; axis++) {	// axes 2-5: the analog sticks (none used by digital games)
			u8 v = 0x80;
			if (axis >= 2 && axis <= 3)
				v = (u8)((mapleInputState[bus].fullAxes[axis - 2] + 0x8000) >> 8);
			w8(v);
		}
		code = MDRS_DataTransfer;
		break;
	case MDC_DeviceReset:
	case MDC_DeviceKill:
		code = MDRS_DeviceReply;
		break;
	default:
		code = MDRE_UnknownCmd;
		break;
	}
	while (n & 3)
		w8(0);
	const u32 reci = (in[0] >> 8) & 0xff, sender = (in[0] >> 16) & 0xff;
	out[0] = code | (sender << 8) | (reci << 16) | (((n - 4) / 4) << 24);
	(void)inLen;
	return (int)n;
}

void reset()
{
	cart.reset();
	ramTestSkipped = false;
	mapleDevs = 0;
	digitalOut = 0;
	memset(coinTime, 0, sizeof(coinTime));
}

void serialize(Serializer& ser)
{
	ser << cart.mprOffset << cart.mprBank << cart.eprOffset << cart.mprFileOffset;
	ser << cart.mprRecordIndex << cart.mprFirstFileIndex << cart.dmaOffset << cart.dmaLimit;
	ser << mapleDevs << coinTime << ramTestSkipped << digitalOut;
}

void deserialize(Deserializer& deser)
{
	deser >> cart.mprOffset >> cart.mprBank >> cart.eprOffset >> cart.mprFileOffset;
	deser >> cart.mprRecordIndex >> cart.mprFirstFileIndex >> cart.dmaOffset >> cart.dmaLimit;
	deser >> mapleDevs >> coinTime >> ramTestSkipped >> digitalOut;
}

} // namespace vnba::aw
