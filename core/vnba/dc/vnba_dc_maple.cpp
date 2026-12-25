// NAOMI recompilation base: the Dreamcast's Maple devices: a standard controller on bus A with a
// memory card (VMU) in its first slot. Device descriptions and answers as Flycast's
// hw/maple/maple_devs.cpp (GPL v2, flyinghead and contributors).
//
// The memory card is a file of 128 KB, <data>/<product>_vmu_save_A1.bin: the same name and format as
// Flycast's per-game cards, so existing saves carry on. The frontend's joypad arrives as NAOMI key
// bits (vnba_libretro.cpp): buttons 1-4 are A, B, X, Y; the sticks and triggers are analog.
#include "vnba_dc.h"
#include "hw/maple/maple_devs.h"
#include "serialize.h"
#include "vnba/front/vnba_front.h"
#include <nowide/cstdio.hpp>
#include <cstring>
#include <ctime>
#include <vector>

extern MapleInputState mapleInputState[4];

namespace vnba::dc {
namespace {

constexpr u32 kCardSize = 128 * 1024, kMainPort = 0x20, kCardPort = 0x01;
std::vector<u8> card;
u8 lcd[192];
std::string cardPath;

void writeCard(u32 offset, u32 size)
{
	FILE *f = nowide::fopen(cardPath.c_str(), "rb+");
	if (f == nullptr) {	// new
		f = nowide::fopen(cardPath.c_str(), "wb");
		offset = 0;
		size = kCardSize;
	}
	if (f == nullptr) {
		WARN_LOG(MAPLE, "VNBA: cannot save the memory card %s", cardPath.c_str());
		return;
	}
	std::fseek(f, offset, SEEK_SET);
	std::fwrite(&card[offset], 1, size, f);
	std::fclose(f);
}

// an empty, formatted card: 200 blocks for saves
void formatCard()
{
	card.assign(kCardSize, 0);
	auto w16 = [](u8 *p, u16 v) { p[0] = (u8)v; p[1] = (u8)(v >> 8); };
	u8 *root = &card[255 * 512], *fat = &card[254 * 512];
	memset(root, 0x55, 16);
	const time_t now = time(nullptr);
	const tm *t = localtime(&now);
	auto bcd = [](int v) { return (u8)((v / 10) << 4 | v % 10); };
	const u8 stamp[8] = { bcd((t->tm_year + 1900) / 100), bcd(t->tm_year % 100), bcd(t->tm_mon + 1), bcd(t->tm_mday),
			bcd(t->tm_hour), bcd(t->tm_min), bcd(t->tm_sec), bcd((t->tm_wday + 6) % 7) };
	memcpy(root + 0x30, stamp, 8);
	static const u16 media[12] = { 255, 0, 255, 254, 1, 253, 13, 0, 200, 31, 0, 0 };	// layout of the card
	for (int i = 0; i < 12; i++)
		w16(root + 0x40 + i * 2, media[i]);
	for (int i = 0; i < 256; i++)
		w16(fat + i * 2, 0xfffc);		// free
	for (int i = 242; i <= 253; i++)	// the directory: a chain down to block 241
		w16(fat + i * 2, (u16)(i - 1));
	w16(fat + 241 * 2, 0xfffa);
	w16(fat + 254 * 2, 0xfffa);
	w16(fat + 255 * 2, 0xfffa);
}

// ---- an answer being written ----
struct Reply
{
	u8 *start, *p;
	explicit Reply(u32 *out) : start((u8 *)out), p((u8 *)out + 4) {}
	void w8(u8 v) { *p++ = v; }
	void w16(u16 v) { memcpy(p, &v, 2); p += 2; }
	void w32(u32 v) { memcpy(p, &v, 4); p += 4; }
	void bytes(const void *d, u32 n) { memcpy(p, d, n); p += n; }
	void text(const char *s, u32 n) { for (u32 i = 0; i < n; i++) w8(*s != 0 ? (u8)*s++ : ' '); }
	int end(u32 code, u32 header, u32 attached)
	{
		while ((p - start) & 3)
			w8(0);
		const u32 n = (u32)(p - start), to = (header >> 16) & 0xff, from = ((header >> 8) & 0xff) | attached;
		const u32 h = code | (to << 8) | (from << 16) | (((n - 4) / 4) << 24);
		memcpy(start, &h, 4);
		return (int)n;
	}
};

constexpr const char *kLicense = "Produced By or Under License From SEGA ENTERPRISES,LTD.";

u16 buttons()
{
	const u32 down = ~mapleInputState[0].kcode;
	static const struct { u32 naomi; u16 dc; } kMap[] = {
		{ NAOMI_BTN0_KEY, 1 << 2 }, { NAOMI_BTN1_KEY, 1 << 1 }, { NAOMI_BTN2_KEY, 1 << 10 }, { NAOMI_BTN3_KEY, 1 << 9 },
		{ NAOMI_START_KEY, 1 << 3 }, { NAOMI_UP_KEY, 1 << 4 }, { NAOMI_DOWN_KEY, 1 << 5 }, { NAOMI_LEFT_KEY, 1 << 6 }, { NAOMI_RIGHT_KEY, 1 << 7 },
	};
	u16 b = 0;
	for (const auto& m : kMap)
		if (down & m.naomi)
			b |= m.dc;
	return (u16)~b;
}

int controller(u32 command, u32 header, Reply& r)
{
	switch (command) {
	case MDC_DeviceRequest: case MDC_AllStatusReq:
		r.w32(MFID_0_Input);
		r.w32(0xfe060f00);	// 4 analog axes, A B X Y Start, directions
		r.w32(0); r.w32(0);
		r.w8(0xff); r.w8(0);
		r.text("Dreamcast Controller", 30);
		r.text(kLicense, 60);
		r.w16(0x01ae); r.w16(0x01f4);
		if (command == MDC_AllStatusReq)
			r.text("Version 1.010,1998/09/28,315-6211-AB   ,Analog Module : The 4th Edition.5/8  +DF", 80);
		return r.end(command == MDC_AllStatusReq ? MDRS_DeviceStatusAll : MDRS_DeviceStatus, header, kCardPort);
	case MDCF_GetCondition: {
		const MapleInputState& in = mapleInputState[0];
		r.w32(MFID_0_Input);
		r.w16(buttons());
		r.w8((u8)(in.halfAxes[PJTI_R] >> 8));
		r.w8((u8)(in.halfAxes[PJTI_L] >> 8));
		r.w8((u8)((in.fullAxes[PJAI_X1] + 0x8000) >> 8));
		r.w8((u8)((in.fullAxes[PJAI_Y1] + 0x8000) >> 8));
		r.w8(0x80); r.w8(0x80);
		return r.end(MDRS_DataTransfer, header, kCardPort);
	}
	case MDC_DeviceReset: case MDC_DeviceKill:
		return r.end(MDRS_DeviceReply, header, kCardPort);
	default:
		return r.end(MDRE_UnknownCmd, header, kCardPort);
	}
}

int memoryCard(u32 command, u32 header, const u32 *in, u32 words, Reply& r)
{
	const u32 function = words > 1 ? in[1] : 0;
	const u32 place = words > 2 ? in[2] : 0;	// partition, phase, block (big endian)
	const u32 block = __builtin_bswap32(place) & 0xffff, phase = (__builtin_bswap32(place) >> 16) & 0xff;
	switch (command) {
	case MDC_DeviceRequest: case MDC_AllStatusReq:
		r.w32(MFID_1_Storage | MFID_2_LCD | MFID_3_Clock);
		r.w32(0x403f7e7e); r.w32(0x00100500); r.w32(0x00410f00);	// clock, screen, storage
		r.w8(0xff); r.w8(0);
		r.text("Visual Memory", 30);
		r.text(kLicense, 60);
		r.w16(0x007c); r.w16(0x0082);
		if (command == MDC_AllStatusReq)
			r.text("Version 1.005,1999/04/15,315-6208-03,SEGA Visual Memory System BIOS Produced by ", 80);
		return r.end(command == MDC_AllStatusReq ? MDRS_DeviceStatusAll : MDRS_DeviceStatus, header, 0);
	case MDCF_GetMediaInfo:
		if (function == MFID_1_Storage) {
			r.w32(function);
			r.bytes(&card[255 * 512 + 0x40], 24);
		}
		else if (function == MFID_2_LCD) {
			r.w32(function);
			r.w8(47); r.w8(31); r.w8(0x10); r.w8(2);	// 48 x 32, one colour
		}
		else
			return r.end(MDRE_UnknownFunction, header, 0);
		return r.end(MDRS_DataTransfer, header, 0);
	case MDCF_BlockRead:
		if (function == MFID_1_Storage) {
			r.w32(function);
			r.w32(place);
			r.bytes(&card[(block & 255) * 512], 512);
		}
		else if (function == MFID_2_LCD) {
			r.w32(function);
			r.w32(place);
			r.bytes(lcd, sizeof(lcd));
		}
		else if (function == MFID_3_Clock) {
			const time_t now = time(nullptr);
			const tm *t = localtime(&now);
			r.w32(function);
			r.w16((u16)(t->tm_year + 1900));
			for (int v : { t->tm_mon + 1, t->tm_mday, t->tm_hour, t->tm_min, t->tm_sec, 0 })
				r.w8((u8)v);
		}
		else
			return r.end(MDRE_UnknownFunction, header, 0);
		return r.end(MDRS_DataTransfer, header, 0);
	case MDCF_BlockWrite: {
		const u32 bytes = words > 3 ? (words - 3) * 4 : 0;
		if (function == MFID_1_Storage) {
			const u32 at = block * 512 + phase * 128;
			if (at + bytes > kCardSize)
				return r.end(MDRE_FileError, header, 0);
			memcpy(&card[at], in + 3, bytes);
			writeCard(at, bytes);
		}
		else if (function == MFID_2_LCD)
			memcpy(lcd, in + 3, std::min<u32>(bytes, sizeof(lcd)));
		else if (function != MFID_3_Clock)
			return r.end(MDRE_UnknownFunction, header, 0);
		return r.end(MDRS_DeviceReply, header, 0);
	}
	case MDCF_GetLastError: case MDCF_SetCondition: case MDC_DeviceReset: case MDC_DeviceKill:
		return r.end(MDRS_DeviceReply, header, 0);
	default:
		return r.end(MDRE_UnknownCmd, header, 0);
	}
}

} // namespace

int mapleDma(u32 bus, const u32 *in, u32 inLen, u32 *out)
{
	if (bus != 0)
		return -1;
	const u32 header = in[0], command = header & 0xff, to = (header >> 8) & 0x3f;
	Reply r(out);
	if ((to & 0x1f) == 0)
		return controller(command, header, r);
	return (to & kCardPort) ? memoryCard(command, header, in, inLen / 4, r) : -1;
}

void mapleLoad()
{
	std::string name = product();
	for (char& c : name)
		if (!isalnum((u8)c))
			c = '_';
	cardPath = vnba::front::dataDir() + name + "_vmu_save_A1.bin";
	card.assign(kCardSize, 0);
	memset(lcd, 0, sizeof(lcd));
	bool ok = false;
	if (FILE *f = nowide::fopen(cardPath.c_str(), "rb")) {
		ok = std::fread(card.data(), 1, card.size(), f) == card.size();
		std::fclose(f);
	}
	bool blank = true;
	for (u8 b : card)
		blank = blank && b == 0;
	if (!ok || blank) {
		formatCard();
		writeCard(0, kCardSize);
	}
}

void mapleUnload() { card.clear(); }

// save states keep the card out: loading an old state must not take saves away from the player's
// card. The game reads the card again when it needs it.
void mapleSerialize(Serializer& ser) { ser << lcd; }
void mapleDeserialize(Deserializer& deser) { deser >> lcd; }

} // namespace vnba::dc
