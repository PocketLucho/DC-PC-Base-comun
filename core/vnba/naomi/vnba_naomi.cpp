// VIRTUA NBA - RECOMP: own NAOMI ROM board and board registers (phase 2, milestone 5).
// Replaces Flycast's hw/naomi/naomi.cpp and the register / DMA side of its cartridge classes
// when VNBA_OWN_NAOMI is on. Flycast still loads the ROM files (the loader goes in milestone 6);
// this module only takes the loaded ROM image from it.
//
// What a NAOMI with a plain ("M2" type) ROM board has, and what Virtua NBA and the BIOS use:
//   0x5F7000/04  ROM PIO offset (bit 15 of the high half: auto-increment; bit 29: "flat" mode,
//                otherwise the board is in 4 MB mode and address bits 22-26 are shifted up one)
//   0x5F7008     ROM PIO data (16 bits). The BIOS checksums the game through it (~1M reads).
//   0x5F700C/10  ROM DMA offset, 0x5F7014 DMA count (stored only)
//   0x5F703C-4C  DIMM board registers (no DIMM board: fixed values)
//   0x5F7050-74  multiboard / UART (absent: fixed values)
//   0x5F7068     LEDs (ignored)
//   0x5F7078/7C  ROM board ID chip (X76F100) bit-bang
//   G1 DMA       SB_GDSTAR/GDLEN/GDDIR/GDEN/GDST (0x5F7404-18): ROM -> system RAM at the current
//                DMA offset, ~20 MB/s in 1 KB steps, "GD-ROM DMA end" interrupt at the end.
//                The game streams all its data this way (114 transfers in the test session).
//   Main board ID chip (X76F100) through the SH-4 port PDTRA (hw/sh4/modules/bsc.cpp).
//   0x01000000-0x01FFFFFF  G2 external devices: none (the BIOS probes for network/DIMM boards
//                and finds nothing); the printer port answers "ready" as on Flycast.
// The game's profile picks the ROM board (vnba::game::Board): a plain M2 (Virtua NBA, HOTD2), an
// M2 with the 315-5881 decryption chip (PIO reads at 0x4001FFFE, vnba_5881.cpp) or an M1 (DMA from
// an offset without bit 29 is compressed and encrypted, decoded as MAME's naomim1.cpp does).
// No M3 communication board, multiboard or Atomiswave.
//
// Save states keep Flycast's layout (naomi_Serialize and the M2 cartridge part of
// naomi_cart_serialize).
#include "vnba_atomiswave.h"
#include "types.h"
#include "vnba_x76f100.h"
#include "hw/naomi/naomi.h"
#include "hw/naomi/naomi_cart.h"
#ifdef VNBA_OWN_FRONT
#include "vnba/front/vnba_loader.h"
#endif
#include "hw/naomi/naomi_regs.h"
#include "hw/holly/sb.h"
#include "hw/holly/holly_intc.h"
#include "hw/sh4/sh4_mem.h"
#include "hw/sh4/sh4_sched.h"
#include "hw/mem/addrspace.h"
#include "serialize.h"
#include "vnba_5881.h"
#include "vnba/game/vnba_game.h"

#include <algorithm>

namespace vnba::naomi {
namespace {

// a game is loaded
bool haveCartridge()
{
#ifdef VNBA_OWN_FRONT
	return vnba::loader::rom() != nullptr;
#else
	return CurrentCartridge != nullptr;
#endif
}

using vnba::game::Board;
Board boardType() { return vnba::game::profile().board; }

// M1 board: compressed, encrypted DMA (Flycast's M1Cartridge, from MAME naomim1.cpp, BSD-3-Clause)
struct M1Stream
{
	u8 buffer[1024] {};
	u8 dict[111] {}, hist[2] {};
	u64 availVal = 0;
	u32 romCur = 0, bufferSize = 0, availBits = 0;
	bool ended = false, hasHistory = false, active = false;
	const u8 *rom = nullptr;
	u32 romSize = 0;

	void reset() { *this = M1Stream(); }
	u32 next32()
	{
		u8 a = 0, b = 0, c = 0, d = 0;
		if (rom && romCur + 4 <= romSize) { a = rom[romCur]; b = rom[romCur + 1]; c = rom[romCur + 2]; d = rom[romCur + 3]; }
		romCur += 4;
		const u32 key = vnba::game::profile().boardKey;
		const u32 swapped = (key >> 24) | ((key >> 8) & 0xFF00) | ((key << 8) & 0xFF0000) | (key << 24);
		return swapped ^ (((b ^ d) << 24) | ((a ^ c) << 16) | (b << 8) | a);
	}
	u32 look(u32 bits)
	{
		if (bits > availBits) {
			availVal = (availVal << 32) | next32();
			availBits += 32;
		}
		return (availVal >> (availBits - bits)) & ((1 << bits) - 1);
	}
	void skip(u32 bits) { availBits -= bits; }
	u32 get(u32 bits) { u32 r = look(bits); skip(bits); return r; }
	// a new DMA offset: from the ROM (bit 29 clear) the stream is compressed
	void start(u32 dmaOffset, const u8 *romPtr, u32 size)
	{
		rom = romPtr; romSize = size;
		romCur = dmaOffset & 0x1fffffff;
		active = (dmaOffset & 0x20000000) == 0 && romCur < romSize;
		if (!active)
			return;
		availVal = 0; availBits = 0;
		ended = false; hasHistory = false; bufferSize = 0;
		for (auto& e : dict)
			e = get(8);
	}
	void put(u8 byte)
	{
		if (dict[0] & 64) {
			if (bufferSize < 2)
				buffer[bufferSize] = hasHistory ? hist[bufferSize] - byte : byte;
			else
				buffer[bufferSize] = buffer[bufferSize - 2] - byte;
		}
		else
			buffer[bufferSize] = byte;
		bufferSize++;
	}
	void fill()
	{
		while (bufferSize < sizeof(buffer) && !ended) {
			switch (look(3)) {
			case 0: case 1: {	// 00+2 - 0000+esc
				skip(2);
				int addr = get(2);
				put(addr ? dict[addr] : get(8));
				break;
			}
			case 2: skip(3); put(dict[get(2) + 4]); break;	// 010+2
			case 3: skip(3); put(dict[get(3) + 8]); break;	// 011+3
			case 4: case 5: skip(2); put(dict[get(5) + 16]); break;	// 10+5
			default: {	// 11+6
				skip(2);
				int addr = get(6) + 48;
				if (addr == 111) ended = true;
				else put(dict[addr]);
				break;
			}
			}
		}
		while (bufferSize < sizeof(buffer))
			buffer[bufferSize++] = 0;
	}
	void advance(u32 size)
	{
		if (size < bufferSize) {
			memmove(buffer, buffer + size, bufferSize - size);
			bufferSize -= size;
		}
		else {
			hist[0] = buffer[bufferSize - 2];
			hist[1] = buffer[bufferSize - 1];
			hasHistory = true;
			bufferSize = 0;
		}
	}
	void serialize(Serializer& ser) const
	{
		ser << buffer; ser << dict; ser << hist; ser << availVal; ser << romCur; ser << bufferSize;
		ser << availBits; ser << ended; ser << hasHistory; ser << active;
	}
	void deserialize(Deserializer& deser)
	{
		deser >> buffer; deser >> dict; deser >> hist; deser >> availVal; deser >> romCur; deser >> bufferSize;
		bufferSize = std::min<u32>(bufferSize, sizeof(buffer));
		deser >> availBits; deser >> ended; deser >> hasHistory; deser >> active;
	}
};
M1Stream m1;

X76F100 mainBoardId;	// on the main board
X76F100 romBoardId;		// on the ROM board

// ROM board registers
struct RomBoard
{
	u32 pioOffset = 0;
	bool pioAutoInc = false;
	u32 dmaOffset = 0;
	u32 dmaCount = 0xffff;
	u8 cryptRam[64 * 1024] {};	// decryption work RAM (only saved, see above)

	const u8 *rom = nullptr;
	u32 romSize = 0;
	const Cartridge *owner = nullptr;

	void reset() {
		pioOffset = 0;
		pioAutoInc = false;
		dmaOffset = 0;
		dmaCount = 0xffff;
		memset(cryptRam, 0, sizeof(cryptRam));
	}

#ifdef VNBA_OWN_FRONT
	// the image loaded by the project's loader (core/vnba/front/vnba_loader.cpp)
	bool bind()
	{
		rom = vnba::loader::rom();
		romSize = rom != nullptr ? vnba::loader::romSize() : 0;
		return rom != nullptr;
	}
#else
	// the image loaded by Flycast's loader for the current game
	bool bind()
	{
		if (CurrentCartridge != owner) {
			owner = CurrentCartridge;
			rom = nullptr;
			romSize = 0;
			if (owner != nullptr) {
				u32 size = owner->getSize();
				rom = (const u8 *)const_cast<Cartridge *>(owner)->GetPtr(0, size);
				romSize = rom != nullptr ? size : 0;
			}
		}
		return rom != nullptr;
	}
#endif

	bool flatMode() const { return (pioOffset & 0x20000000) != 0; }

	// 4 MB mode: the board's 4 MB chips are at 8 MB intervals
	static u32 map4mb(u32 offset) {
		return (offset & 0x103fffff) | ((offset & 0x07c00000) << 1);
	}

	u16 pioRead()
	{
		u32 offset = pioOffset;
		if ((offset & 0x40000000) && boardType() == Board::M2Crypt) {
			if (offset == 0x4001fffe) {	// the decryption chip's output
				cyptoSetKey(vnba::game::profile().boardKey);
				return cryptoDecrypt();
			}
			return 0;
		}
		if (offset & 0x40000000) {
			static bool warned;
			if (!warned) {
				WARN_LOG(NAOMI, "VNBA: ROM decryption port read at %08x (not supported)", offset);
				warned = true;
			}
			return 0;
		}
		if (!flatMode() && boardType() != Board::M1)	// (the M1 board has no 4 MB mode)
			offset = map4mb(offset);
		offset &= 0x1fffffff;
		u16 v = 0xffff;	// past the end of the ROM: open bus
		if (bind() && offset < romSize && offset + 2 <= romSize)
			memcpy(&v, rom + offset, 2);
		return v;
	}

	// Contiguous ROM data at the DMA offset, at most 'size' bytes; size = 0 past the end
	const u8 *dmaPtr(u32& size)
	{
		if (!bind()) {
			size = 0;
			return nullptr;
		}
		u32 offset;
		if (flatMode() || boardType() == Board::M1) {
			offset = dmaOffset & 0x1fffffff;
			if (offset >= romSize) {
				size = 0;
				return nullptr;
			}
			size = std::min(size, romSize - offset);
		}
		else {
			offset = map4mb(dmaOffset);
			size = std::min(std::min(size, 0x400000 - (offset & 0x3fffff)), romSize - offset);
			offset &= 0x1fffffff;
		}
		if (offset >= romSize || offset + size > romSize) {
			size = 0;
			return nullptr;
		}
		return rom + offset;
	}
};
RomBoard board;

} // namespace
} // namespace vnba::naomi

// 315-5881: a ciphered word (vnba_5881.cpp): the decryption work RAM, or the ROM (big endian words)
u16 vnba_5881_read(u32 addr)
{
	using namespace vnba::naomi;
	if ((addr & 0xffff0000) == 0x01000000) {
		const u32 base = 2 * (addr & 0x7fff);
		return board.cryptRam[base + 1] | (board.cryptRam[base] << 8);
	}
	if (!board.bind() || 2 * (u64)addr + 1 >= board.romSize)
		return 0xffff;
	return board.rom[2 * addr + 1] | (board.rom[2 * addr] << 8);
}

namespace vnba::naomi {
namespace {

// M3 communication board registers 0x5F7018-28: no board. Values of an idle board.
u16 commCtrl = 0xC000;

// printer on the G2 external bus (status only)
u32 printerStatus = 0xf;

// cartridge -> system RAM DMA
int dmaSched = -1;
constexpr int kDmaCyclesPerByte = 10;	// ~20 MB/s

int dmaStep(int, int, int, void *)
{
	u32 dst = SB_GDSTARD;
	u32 len = std::min<int>(((SB_GDLEN + 31) & ~31) - SB_GDLEND, 1024);
	SB_GDLEND += len;
	while (len > 0) {
		u32 piece = len;
		if (m1.active) {	// M1: decoded data, the offset stays where the stream began
			m1.fill();
			piece = std::min<u32>(piece, sizeof(m1.buffer));
			WriteMemBlock_nommu_ptr(dst, (u32 *)m1.buffer, piece);
			m1.advance(piece);
			len -= piece;
			dst += piece;
			continue;
		}
		const bool aw = boardType() == Board::Atomiswave;	// decrypted, 32 bytes at a time
		const u8 *src = aw ? vnba::aw::cartDmaPtr(piece) : board.dmaPtr(piece);
		if (piece == 0) {
			INFO_LOG(NAOMI, "VNBA: cartridge DMA past the end of the ROM");
			for (u32 i = 0; i < len; i += 8, dst += 8)
				addrspace::write64(dst, 0);
			break;
		}
		WriteMemBlock_nommu_ptr(dst, (u32 *)src, piece);
		if (aw)
			vnba::aw::cartAdvance(piece);
		else
			board.dmaOffset += piece;
		len -= piece;
		dst += piece;
	}
	SB_GDSTARD = dst;
	if (SB_GDLEN <= SB_GDLEND) {
		SB_GDST = 0;
		asic_RaiseInterrupt(holly_GDROM_DMA);
		return 0;
	}
	return std::min<int>(SB_GDLEN - SB_GDLEND, 1024) * kDmaCyclesPerByte;
}

void writeGdst(u32, u32 data)
{
	if ((data & 1) == 0 || SB_GDST == 1)
		return;
	if (SB_GDEN == 0) {
		INFO_LOG(NAOMI, "VNBA: cartridge DMA started while disabled");
		return;
	}
	if (!haveCartridge()) {
		SB_GDSTARD = SB_GDSTAR + SB_GDLEN;
		SB_GDLEND = SB_GDLEN;
		asic_RaiseInterrupt(holly_GDROM_DMA);
		return;
	}
	if (SB_GDDIR != 1)
		WARN_LOG(NAOMI, "VNBA: cartridge DMA towards the cartridge");
	SB_GDST = 1;
	SB_GDSTARD = SB_GDSTAR & 0x1FFFFFE0;
	SB_GDLEND = 0;
	sh4_sched_request(dmaSched, std::min<int>(SB_GDLEN, 1024) * kDmaCyclesPerByte);
}

void writeGden(u32, u32 data)
{
	SB_GDEN = data & 1;
	if (SB_GDEN == 0 && SB_GDST == 1) {
		SB_GDST = 0;
		sh4_sched_request(dmaSched, -1);
	}
}

// Contents of both ID chips: response to reset, passwords, then the protected data
// (blank serial number)
const u8 kIdChipImage[0x84] = {
	0x19, 0x00, 0xaa, 0x55,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	0x69, 0x79, 0x68, 0x6b, 0x74, 0x6d, 0x68, 0x6d,
	0xa1, 0x09, ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ',
	' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ',  ' ', ' ', ' ', ' ',
	'0', '0', '0', '0', '0', '0', '0', '0', '0', '0', '0', '0', '0', '0', '0', '0'
};

} // namespace

// naomi_cart_serialize / naomi_cart_deserialize: the cartridge part (M1: its stream first)
void serializeCart(Serializer& ser)
{
	if (boardType() == Board::Atomiswave) {
		vnba::aw::serialize(ser);
		return;
	}
	if (boardType() == Board::M1)
		m1.serialize(ser);
	ser << board.cryptRam;
	ser << board.pioOffset;
	ser << board.pioAutoInc;
	ser << board.dmaOffset;
	ser << board.dmaCount;
}

void deserializeCart(Deserializer& deser)
{
	if (boardType() == Board::Atomiswave) {
		vnba::aw::deserialize(deser);
		return;
	}
	if (boardType() == Board::M1) {
		m1.deserialize(deser);
		board.bind();
		m1.rom = board.rom; m1.romSize = board.romSize;
	}
	deser >> board.cryptRam;
	deser >> board.pioOffset;
	deser >> board.pioAutoInc;
	deser >> board.dmaOffset;
	deser >> board.dmaCount;
}

} // namespace vnba::naomi

using namespace vnba::naomi;

// Main board ID chip on the SH-4 port: bit 2 clock, bit 3 data, bit 4 reset, bit 5 chip select
void NaomiBoardIDWrite(const u16 data)
{
	mainBoardId.writeCS(data & 0x20);
	mainBoardId.writeRST(data & 0x10);
	mainBoardId.writeSCL(data & 4);
	mainBoardId.writeSDA(data & 8);
}

u16 NaomiBoardIDRead()
{
	// bit 0 set: the chip is an X76F100 (not an AT93C46); bit 3: its data line
	return (mainBoardId.readSDA() << 3) | 1;
}

// ROM board ID chip: bit 0 data, bit 1 clock, bit 2 chip select, bit 3 reset
void NaomiGameIDWrite(const u16 data)
{
	romBoardId.writeCS(data & 4);
	romBoardId.writeRST(data & 8);
	romBoardId.writeSCL(data & 2);
	romBoardId.writeSDA(data & 1);
}

u16 NaomiGameIDRead()
{
	return romBoardId.readSDA() << 15;
}

void setGameSerialId(const u8 *data)
{
	romBoardId.setImage(data);
}

const u8 *getGameSerialId()
{
	return romBoardId.data();
}

u32 ReadMem_naomi(u32 address, u32 size)
{
	if (!haveCartridge())
		return 0xffff;
	if (boardType() == Board::Atomiswave)
		return vnba::aw::cartRead(address);
	switch (address)
	{
	case NAOMI_COMM_CTRL_addr:
		return commCtrl;
	case NAOMI_COMM_OFFSET_addr:
	case NAOMI_COMM_DATA_addr:
	case NAOMI_COMM_STATUS1_addr:
	case NAOMI_COMM_STATUS2_addr:
		return 0;

	case NAOMI_DIMM_COMMAND:
	case NAOMI_DIMM_OFFSETL:
	case NAOMI_DIMM_PARAMETERL:
	case NAOMI_DIMM_PARAMETERH:
		return 0xffff;
	case NAOMI_DIMM_STATUS:
		return 0x7fff;

	case NAOMI_ROM_OFFSETH_addr:
		return board.pioOffset >> 16 | (board.pioAutoInc << 15);
	case NAOMI_ROM_OFFSETL_addr:
		return board.pioOffset & 0xffff;
	case NAOMI_ROM_DATA_addr:
	{
		const u16 v = board.pioRead();
		if (board.pioAutoInc)
			board.pioOffset += 2;
		return v;
	}
	case NAOMI_DMA_OFFSETH_addr:
		return board.dmaOffset >> 16;
	case NAOMI_DMA_OFFSETL_addr:
		return board.dmaOffset & 0xffff;
	case NAOMI_DMA_COUNT_addr:
		return (u16)board.dmaCount;

	case NAOMI_BOARDID_WRITE_addr:
		return 1;
	case NAOMI_BOARDID_READ_addr:
		return NaomiGameIDRead();

	case NAOMI_MBOARD_OFFSET_addr:
	case NAOMI_MBOARD_DATA_addr:
		return 1;
	default:
		DEBUG_LOG(NAOMI, "VNBA: unknown ROM board register read %08x", address);
		return 0xffff;
	}
}

void WriteMem_naomi(u32 address, u32 data, u32 size)
{
	if (!haveCartridge())
		return;
	if (boardType() == Board::Atomiswave) {
		vnba::aw::cartWrite(address, data);
		return;
	}
	switch (address)
	{
	case NAOMI_COMM_CTRL_addr:
		commCtrl = (u16)data;
		return;

	case NAOMI_ROM_OFFSETH_addr:
		board.pioAutoInc = (data & 0x8000) != 0;
		board.pioOffset = (board.pioOffset & 0x0000ffff) | ((data << 16) & 0x7fff0000);
		return;
	case NAOMI_ROM_OFFSETL_addr:
		board.pioOffset = (board.pioOffset & 0xffff0000) | data;
		return;
	case NAOMI_ROM_DATA_addr:
		// a write only matters for the decryption chip: its work RAM and registers
		if (board.pioOffset & 0x40000000) {
			if (board.pioOffset & 0x00020000) {
				const u32 o = board.pioOffset & (sizeof(board.cryptRam) - 1);
				board.cryptRam[o] = data;
				board.cryptRam[(o + 1) & (sizeof(board.cryptRam) - 1)] = data >> 8;
			}
			else if (boardType() == Board::M2Crypt) {
				switch (board.pioOffset & 0x1ffff) {
				case 0x1fff8: cyptoSetLowAddr((u16)data); break;
				case 0x1fffa: cyptoSetHighAddr((u16)data); break;
				case 0x1fffc: cyptoSetSubkey((u16)data); break;
				}
			}
		}
		if (board.pioAutoInc)
			board.pioOffset += 2;
		return;
	case NAOMI_DMA_OFFSETH_addr:
		board.dmaOffset = (board.dmaOffset & 0x0000ffff) | ((data & 0x7fff) << 16);
		if (boardType() == Board::M1 && board.bind()) m1.start(board.dmaOffset, board.rom, board.romSize);
		return;
	case NAOMI_DMA_OFFSETL_addr:
		board.dmaOffset = (board.dmaOffset & 0xffff0000) | data;
		if (boardType() == Board::M1 && board.bind()) m1.start(board.dmaOffset, board.rom, board.romSize);
		return;
	case NAOMI_DMA_COUNT_addr:
		board.dmaCount = data;
		return;

	case NAOMI_BOARDID_WRITE_addr:
		NaomiGameIDWrite((u16)data);
		return;

	case NAOMI_LED_addr:
	case NAOMI_BOARDID_READ_addr:
	case NAOMI_DIMM_COMMAND:
	case NAOMI_DIMM_OFFSETL:
	case NAOMI_DIMM_PARAMETERL:
	case NAOMI_DIMM_PARAMETERH:
	case NAOMI_DIMM_STATUS:
	case NAOMI_COMM_OFFSET_addr:
	case NAOMI_COMM_DATA_addr:
	case NAOMI_COMM_STATUS1_addr:
	case NAOMI_COMM_STATUS2_addr:
	case NAOMI_MBOARD_OFFSET_addr:
	case NAOMI_MBOARD_DATA_addr:
	case NAOMI_MBOARD_STATUS_addr:
		return;
	default:
		DEBUG_LOG(NAOMI, "VNBA: unknown ROM board register write %08x = %x", address, data);
		return;
	}
}

// G2 external devices (0x01000000-0x01FFFFFF)
u32 g2ext_readMem(u32 addr, u32 size)
{
	if (addr == 0x1018000) {	// printer status
		const u32 v = printerStatus;
		printerStatus |= 1;
		return v;
	}
	return 0;
}

void g2ext_writeMem(u32 addr, u32 data, u32 size)
{
	if (addr == 0x1018000)
		printerStatus &= ~1;
}

void naomi_reg_Init()
{
	mainBoardId.setImage(kIdChipImage);
	romBoardId.setImage(kIdChipImage);
	if (dmaSched == -1)
		dmaSched = sh4_sched_register(0, dmaStep);
}

void naomi_reg_Term()
{
	if (dmaSched != -1)
		sh4_sched_unregister(dmaSched);
	dmaSched = -1;
}

void naomi_reg_Reset(bool hard)
{
	hollyRegs.setWriteHandler<SB_GDST_addr>(writeGdst);
	hollyRegs.setWriteHandler<SB_GDEN_addr>(writeGden);
	SB_GDST = 0;
	SB_GDEN = 0;
	sh4_sched_request(dmaSched, -1);
	if (hard)
	{
#ifndef VNBA_OWN_FRONT
		naomi_cart_Close();	// Flycast's loader: frees the ROM, a new game is loaded next
		board.owner = nullptr;
#endif
		board.reset();
		m1.reset();
		cryptoReset();
		vnba::aw::reset();
		commCtrl = 0xC000;
		printerStatus = 0xf;
		mainBoardId.reset();
		romBoardId.reset();
	}
	else
		commCtrl = 0xC000;
}

void naomi_Serialize(Serializer& ser)
{
	mainBoardId.serialize(ser);
	romBoardId.serialize(ser);
	// Atomiswave state in Flycast's layout (unused on a NAOMI): maple devices, 4 coin timers, flag
	ser << (u8)0;
	for (int i = 0; i < 4; i++)
		ser << (u64)0;
	ser << false;
	sh4_sched_serialize(ser, dmaSched);
}

void naomi_Deserialize(Deserializer& deser)
{
	if (deser.version() < Deserializer::V40)
		throw Deserializer::Exception("VNBA: save state too old");
	mainBoardId.deserialize(deser);
	romBoardId.deserialize(deser);
	deser.skip<u8>();
	deser.skip(4 * sizeof(u64));
	deser.skip<bool>();
	// force feedback board state of Flycast versions V27-V50 (not present on this game)
	if (deser.version() >= Deserializer::V27 && deser.version() < Deserializer::V51) {
		deser.skip(4);
		deser.skip<u32>();
	}
	if (deser.version() >= Deserializer::V34 && deser.version() < Deserializer::V51)
		deser.skip<bool>();
	if (deser.version() >= Deserializer::V45)
		sh4_sched_deserialize(deser, dmaSched);
}

// Not on this game
void initDriveSimSerialPipe() {}
void Naomi_setDmaDelay() {}
