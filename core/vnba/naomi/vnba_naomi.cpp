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
// No M3 communication board, multiboard, Atomiswave or ROM decryption: the BIOS and the game do
// not use them (VNBA_NAOMI_SURVEY). An access to the decryption port is reported once.
//
// Save states keep Flycast's layout (naomi_Serialize and the M2 cartridge part of
// naomi_cart_serialize).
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
		if (offset & 0x40000000) {
			static bool warned;
			if (!warned) {
				WARN_LOG(NAOMI, "VNBA: ROM decryption port read at %08x (not supported)", offset);
				warned = true;
			}
			return 0;
		}
		if (!flatMode())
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
		if (flatMode()) {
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
		const u8 *src = board.dmaPtr(piece);
		if (piece == 0) {
			INFO_LOG(NAOMI, "VNBA: cartridge DMA past the end of the ROM");
			for (u32 i = 0; i < len; i += 8, dst += 8)
				addrspace::write64(dst, 0);
			break;
		}
		WriteMemBlock_nommu_ptr(dst, (u32 *)src, piece);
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

// naomi_cart_serialize / naomi_cart_deserialize: the M2 cartridge part
void serializeCart(Serializer& ser)
{
	ser << board.cryptRam;
	ser << board.pioOffset;
	ser << board.pioAutoInc;
	ser << board.dmaOffset;
	ser << board.dmaCount;
}

void deserializeCart(Deserializer& deser)
{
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
		// a write only matters for the decryption chip (not supported)
		if (board.pioOffset & 0x40000000) {
			if (board.pioOffset & 0x00020000) {
				const u32 o = board.pioOffset & (sizeof(board.cryptRam) - 1);
				board.cryptRam[o] = data;
				board.cryptRam[(o + 1) & (sizeof(board.cryptRam) - 1)] = data >> 8;
			}
		}
		if (board.pioAutoInc)
			board.pioOffset += 2;
		return;
	case NAOMI_DMA_OFFSETH_addr:
		board.dmaOffset = (board.dmaOffset & 0x0000ffff) | ((data & 0x7fff) << 16);
		return;
	case NAOMI_DMA_OFFSETL_addr:
		board.dmaOffset = (board.dmaOffset & 0xffff0000) | data;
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
