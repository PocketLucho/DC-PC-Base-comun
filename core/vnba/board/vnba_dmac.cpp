// VIRTUA NBA - RECOMP: own SH-4 DMA controller (phase 2, milestone 2).
// Replaces Flycast's modules/dmac.cpp when VNBA_OWN_BOARD is on.
//
// On the NAOMI board the SH-4 DMAC channel 2 is used in DDT mode by the system bus: writing
// SB_C2DST starts a transfer from main RAM to the tile accelerator (polygon lists, the game's
// main use, ~13,000 per minute of attract mode), to texture memory through the 64-bit path, or
// to the 32-bit path. The transfer is done at once and Holly's CH2 DMA-end interrupt is raised.
// Channels 0-3 also support manual (auto-request) transfers, done at once as well.
#include "types.h"
#include "hw/sh4/sh4_mmr.h"
#include "hw/sh4/sh4_mem.h"
#include "hw/sh4/sh4_interrupts.h"
#include "hw/sh4/modules/dmac.h"
#include "hw/holly/sb.h"
#include "hw/holly/holly_intc.h"
#include "hw/pvr/pvr_mem.h"

DMACRegisters dmac;

namespace {

constexpr InterruptID kDmte[4] = { sh4_DMAC_DMTE0, sh4_DMAC_DMTE1, sh4_DMAC_DMTE2, sh4_DMAC_DMTE3 };

// Copy [src, src+len) from main RAM in pieces that do not cross the end of RAM (the address wraps)
template<typename F>
void fromRam(u32 src, u32 len, F&& sink)
{
	while (len > 0) {
		const u32 piece = std::min(len, RAM_SIZE - (src & RAM_MASK));
		sink(src, piece);
		src += piece;
		len -= piece;
	}
}

int step(u32 mode)	// SM / DM field: 0 fixed, 1 increment, 2 decrement
{
	return mode == 1 ? 1 : mode == 2 ? -1 : 0;
}

template<typename T>
void copyUnits(u32& src, u32& dst, u32& count, int srcStep, int dstStep)
{
	for (; count != 0; count--) {
		T v;
		if constexpr (sizeof(T) == 1) { v = addrspace::read8(src); addrspace::write8(dst, v); }
		else if constexpr (sizeof(T) == 2) { v = addrspace::read16(src); addrspace::write16(dst, v); }
		else if constexpr (sizeof(T) == 4) { v = addrspace::read32(src); addrspace::write32(dst, v); }
		else { v = addrspace::read64(src); addrspace::write64(dst, v); }
		src += srcStep * (int)sizeof(T);
		dst += dstStep * (int)sizeof(T);
	}
}

template<u32 Ch>
void writeChcr(u32, u32 data)
{
	DMAC_CHCR(Ch).full = data & (Ch < 2 ? 0xff0ffff7 : 0xff0afff7);
	auto& chcr = DMAC_CHCR(Ch);
	if (chcr.TE != 0 || !chcr.DE || !DMAC_DMAOR.DME)
		return;
	if (chcr.RS == 4) {	// auto request: the whole block now
		u32 src = DMAC_SAR(Ch), dst = DMAC_DAR(Ch), count = DMAC_DMATCR(Ch);
		const int ss = step(chcr.SM), ds = step(chcr.DM);
		switch (chcr.TS) {
		case 0: copyUnits<u64>(src, dst, count, ss, ds); break;
		case 1: copyUnits<u8>(src, dst, count, ss, ds); break;
		case 2: copyUnits<u16>(src, dst, count, ss, ds); break;
		case 4: count *= 8; [[fallthrough]];	// 32-byte blocks = 8 longwords
		default: copyUnits<u32>(src, dst, count, ss, ds); break;
		}
		chcr.TE = 1;
		DMAC_SAR(Ch) = src;
		DMAC_DAR(Ch) = dst;
		DMAC_DMATCR(Ch) = count;
	}
	InterruptPend(kDmte[Ch], chcr.TE);
	InterruptMask(kDmte[Ch], chcr.IE);
}

} // namespace

// SB_C2DST written: channel 2 transfer to the tile accelerator / video memory
void DMAC_Ch2St()
{
	const u32 dmaor = DMAC_DMAOR.full;
	u32 src = DMAC_SAR(2) & 0x1fffffe0;
	u32 dst = SB_C2DSTAT & 0x01ffffe0;
	u32 len = SB_C2DLEN;

	if ((dmaor & DMAOR_MASK) != 0x8201) {
		INFO_LOG(SH4, "DMAC: DMAOR has invalid settings (%X)", dmaor);
		return;
	}
	if ((src >> 26) != 3) {	// must come from main RAM (area 3)
		WARN_LOG(SH4, "DMAC: invalid source address %x dest %x len %x", DMAC_SAR(2), SB_C2DSTAT, SB_C2DLEN);
		DMAC_DMAOR.AE = 1;
		asic_RaiseInterrupt(holly_CH2_DMA);
		return;
	}

	if ((dst & 0x01000000) == 0) {
		// tile accelerator FIFO: 32-byte store-queue sized packets
		fromRam(src, len, [&](u32 s, u32 n) { TAWrite(dst, (SQBuffer *)GetMemPtr(s, n), n / sizeof(SQBuffer)); });
	}
	else {
		const bool path64 = (SB_C2DSTAT & 0x02000000) ? SB_LMMODE1 == 0 : SB_LMMODE0 == 0;
		if (path64) {	// texture memory, 64-bit access
			dst = (dst & 0x00ffffff) | 0xa4000000;
			fromRam(src, len, [&](u32 s, u32 n) { WriteMemBlock_nommu_dma(dst, s, n); dst += n; });
		}
		else {	// 32-bit access
			dst = (dst & 0x00ffffff) | 0xa5000000;
			for (; len > 0; len -= 4, src += 4, dst += 4)
				pvr_write32p<u32>(dst, ReadMem32_nommu(src));
		}
		SB_C2DSTAT = dst;
	}

	DMAC_CHCR(2).TE = 1;
	DMAC_DMATCR(2) = 0;
	SB_C2DST = 0;
	SB_C2DLEN = 0;
	asic_RaiseInterrupt(holly_CH2_DMA);
}

void DMACRegisters::init()
{
	super::init();
	setRW<DMAC_SAR0_addr>(); setRW<DMAC_DAR0_addr>(); setRW<DMAC_DMATCR0_addr, u32, 0x00ffffff>(); setWriteHandler<DMAC_CHCR0_addr>(writeChcr<0>);
	setRW<DMAC_SAR1_addr>(); setRW<DMAC_DAR1_addr>(); setRW<DMAC_DMATCR1_addr, u32, 0x00ffffff>(); setWriteHandler<DMAC_CHCR1_addr>(writeChcr<1>);
	setRW<DMAC_SAR2_addr>(); setRW<DMAC_DAR2_addr>(); setRW<DMAC_DMATCR2_addr, u32, 0x00ffffff>(); setWriteHandler<DMAC_CHCR2_addr>(writeChcr<2>);
	setRW<DMAC_SAR3_addr>(); setRW<DMAC_DAR3_addr>(); setRW<DMAC_DMATCR3_addr, u32, 0x00ffffff>(); setWriteHandler<DMAC_CHCR3_addr>(writeChcr<3>);
	setRW<DMAC_DMAOR_addr, u32, 0x00008307>();
	reset();
}
