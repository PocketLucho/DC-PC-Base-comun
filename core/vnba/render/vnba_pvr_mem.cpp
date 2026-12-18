// VIRTUA NBA - RECOMP: PowerVR2 video memory and the TA's input ports (phase 2, milestone 6,
// video). Replaces Flycast's hw/pvr/pvr_mem.cpp when VNBA_OWN_VIDEO is on.
//
// VRAM is 8 MB (NAOMI 1: two 4 MB banks). The CPU sees it through two windows (area 1):
//  - 64-bit access: the bytes as the PowerVR's two banks interleave them every 4 bytes. Textures
//    are stored this way.
//  - 32-bit access: each bank linear; address bit 22 picks the bank. Frame buffers and the TA's
//    own structures (object lists, region array) are addressed this way.
// The emulator keeps VRAM in 64-bit order; pvrMap32 converts a 32-bit address.
// Area 4 (store queues and DMA channel 2) feeds the tile accelerator: 0x10000000 polygon data
// (TA input), 0x10800000 the YUV converter (macroblocks to a YUV422 texture), 0x11000000 direct
// texture writes, 64-bit or 32-bit path per SB_LMMODE0/1.
#include "types.h"
#include "hw/pvr/pvr_mem.h"
#include "hw/pvr/pvr_regs.h"
#include "hw/pvr/Renderer_if.h"
#include "hw/pvr/ta.h"
#include "hw/holly/sb.h"
#include "hw/holly/holly_intc.h"
#include "serialize.h"
#include <cstring>

RamRegion vram;

namespace {

constexpr u32 kBankBit = 0x400000;

// 32-bit address -> offset in VRAM (64-bit order)
inline u32 pvrMap32(u32 addr)
{
	const u32 kFixedBits = VRAM_MASK - (kBankBit * 2 - 1) + 3;	// above both banks, and the byte
	constexpr u32 kOffsetBits = (kBankBit - 1) & ~3;
	const u32 bank = (addr & kBankBit) / kBankBit;
	return (addr & kFixedBits) | ((addr & kOffsetBits) * 2) | (bank * 4);
}

// ---- YUV converter ----
// Input: macroblocks of 16x16 pixels in YUV420 (384 bytes: 64 U, 64 V, then four 8x8 Y blocks).
// Output: a YUV422 texture (U Y0 V Y1 per pixel pair) of (u_size+1) x (v_size+1) macroblocks,
// written at TA_YUV_TEX_BASE. An interrupt is raised when the whole texture is converted.
SQBuffer yuvPending[512 / sizeof(SQBuffer)];	// a macroblock received in pieces
u32 yuvDest;
u32 yuvBlocks;		// macroblocks in the texture
u32 yuvX, yuvY;		// position of the next macroblock (pixels)
u32 yuvWidth, yuvHeight;
u32 yuvPendingCount;	// 32-byte units in yuvPending

// one 8x8 Y block with its quarter of U and V
void yuvBlock8x8(const u8 *uv, const u8 *y, u8 *out)
{
	u8 *row0 = out;
	u8 *row1 = out + yuvWidth * 2;
	for (int line = 0; line < 8; line += 2)
	{
		for (int col = 0; col < 8; col += 2)
		{
			const u8 u = uv[0];
			const u8 v = uv[64];
			row0[0] = u; row0[1] = y[0]; row0[2] = v; row0[3] = y[1];
			row1[0] = u; row1[1] = y[8]; row1[2] = v; row1[3] = y[9];
			uv += 1;
			y += 2;
			row0 += 4;
			row1 += 4;
		}
		y += 8;
		uv += 4;
		row0 += yuvWidth * 4 - 16;
		row1 += yuvWidth * 4 - 16;
	}
}

void yuvMacroblock(const u8 *in)
{
	TA_YUV_TEX_CNT++;
	const u8 *uv = in;
	const u8 *y = in + 128;
	u8 *out = &vram[yuvDest];
	yuvBlock8x8(uv + 0, y + 0, out);
	yuvBlock8x8(uv + 4, y + 64, out + 16);
	yuvBlock8x8(uv + 32, y + 128, out + yuvWidth * 16);
	yuvBlock8x8(uv + 36, y + 192, out + yuvWidth * 16 + 16);

	yuvDest += 32;
	yuvX += 16;
	if (yuvX == yuvWidth) {
		yuvDest += 15 * yuvWidth * 2;
		yuvX = 0;
		yuvY += 16;
		if (yuvY == yuvHeight)
			yuvY = 0;
	}
	if (yuvBlocks == TA_YUV_TEX_CNT)
		asic_RaiseInterrupt(holly_YUV_DMA);
}

void yuvData(const SQBuffer *data, u32 count)
{
	if (yuvBlocks == 0) {
		WARN_LOG(PVR, "YUV data before the converter was set up");
		return;
	}
	if (yuvBlocks == TA_YUV_TEX_CNT)	// previous texture done: start again
		YUV_init();
	if (TA_YUV_TEX_CTRL.yuv_form != 0) {
		WARN_LOG(PVR, "YUV422 input macroblocks not supported");
		return;
	}
	constexpr u32 kBlock = 384 / sizeof(SQBuffer);
	while (count != 0)
	{
		if (yuvPendingCount + count >= kBlock)
		{
			const u32 rest = kBlock - yuvPendingCount;
			if (yuvPendingCount == 0)
				yuvMacroblock((const u8 *)data);
			else {
				memcpy(&yuvPending[yuvPendingCount], data, rest * sizeof(SQBuffer));
				yuvMacroblock((const u8 *)yuvPending);
				yuvPendingCount = 0;
			}
			data += rest;
			count -= rest;
		}
		else
		{
			memcpy(&yuvPending[yuvPendingCount], data, count * sizeof(SQBuffer));
			yuvPendingCount += count;
			count = 0;
		}
	}
}

} // namespace

void YUV_init()
{
	yuvX = 0;
	yuvY = 0;
	yuvDest = TA_YUV_TEX_BASE & VRAM_MASK;
	TA_YUV_TEX_CNT = 0;
	yuvBlocks = (TA_YUV_TEX_CTRL.yuv_u_size + 1) * (TA_YUV_TEX_CTRL.yuv_v_size + 1);
	if (TA_YUV_TEX_CTRL.yuv_tex == 1)
		WARN_LOG(PVR, "YUV: single-macroblock textures not supported");
	yuvWidth = (TA_YUV_TEX_CTRL.yuv_u_size + 1) * 16;
	yuvHeight = (TA_YUV_TEX_CTRL.yuv_v_size + 1) * 16;
	yuvPendingCount = 0;
}

void YUV_reset()
{
	memset(yuvPending, 0, sizeof(yuvPending));
	yuvDest = 0;
	yuvBlocks = 0;
	yuvX = yuvY = 0;
	yuvWidth = yuvHeight = 0;
	yuvPendingCount = 0;
}

void YUV_serialize(Serializer& ser)
{
	ser << yuvPending;
	ser << yuvDest;
	ser << yuvBlocks;
	ser << yuvX;
	ser << yuvY;
	ser << yuvWidth;
	ser << yuvHeight;
	ser << yuvPendingCount;
}

void YUV_deserialize(Deserializer& deser)
{
	deser >> yuvPending;
	deser >> yuvDest;
	deser >> yuvBlocks;
	deser >> yuvX;
	deser >> yuvY;
	deser >> yuvWidth;
	deser >> yuvHeight;
	deser >> yuvPendingCount;
}

// ---- 32-bit window ----

template<typename T>
T DYNACALL pvr_read32p(u32 addr)
{
	return *(const T *)&vram[pvrMap32(addr) & ~(sizeof(T) - 1)];
}
template u8 pvr_read32p<u8>(u32);
template u16 pvr_read32p<u16>(u32);
template u32 pvr_read32p<u32>(u32);
template float pvr_read32p<float>(u32);

// Internal: written by the emulator itself (byte writes from the CPU are ignored by the hardware)
template<typename T, bool Internal>
void DYNACALL pvr_write32p(u32 addr, T data)
{
	if constexpr (!Internal && sizeof(T) == 1)
		return;
	addr &= ~(sizeof(T) - 1);
	const u32 offset = addr & VRAM_MASK;
	if (offset >= fb_watch_addr_start && offset < fb_watch_addr_end)
		fb_dirty = true;	// the frame buffer being shown was drawn into
	*(T *)&vram[pvrMap32(addr)] = data;
}
template void pvr_write32p<u8, false>(u32, u8);
template void pvr_write32p<u8, true>(u32, u8);
template void pvr_write32p<u16, false>(u32, u16);
template void pvr_write32p<u16, true>(u32, u16);
template void pvr_write32p<u32, false>(u32, u32);
template void pvr_write32p<u32, true>(u32, u32);

// ---- area 1 (CPU) ----
// "upper": the 0x?5000000 mirror, whose 64/32-bit mode is SB_LMMODE1

template<typename T, bool upper>
T DYNACALL pvr_read_area4(u32 addr)
{
	if ((upper ? SB_LMMODE1 : SB_LMMODE0) == 1)
		return pvr_read32p<T>(addr);
	return *(const T *)&vram[addr & VRAM_MASK];
}
template u8 pvr_read_area4<u8, false>(u32);
template u16 pvr_read_area4<u16, false>(u32);
template u32 pvr_read_area4<u32, false>(u32);
template u8 pvr_read_area4<u8, true>(u32);
template u16 pvr_read_area4<u16, true>(u32);
template u32 pvr_read_area4<u32, true>(u32);

template<typename T, bool upper>
void DYNACALL pvr_write_area4(u32 addr, T data)
{
	if ((upper ? SB_LMMODE1 : SB_LMMODE0) == 1)
		pvr_write32p(addr, data);
	else
		*(T *)&vram[addr & VRAM_MASK] = data;
}
template void pvr_write_area4<u8, false>(u32, u8);
template void pvr_write_area4<u16, false>(u32, u16);
template void pvr_write_area4<u32, false>(u32, u32);
template void pvr_write_area4<u8, true>(u32, u8);
template void pvr_write_area4<u16, true>(u32, u16);
template void pvr_write_area4<u32, true>(u32, u32);

// ---- area 4 (store queues, DMA channel 2) ----

void DYNACALL TAWrite(u32 address, const SQBuffer *data, u32 count)
{
	if ((address & 0x800000) == 0)
		ta_vtx_data(data, count);
	else
		yuvData(data, count);
}

void DYNACALL TAWriteSQ(u32 address, const SQBuffer *sqb)
{
	const u32 target = address & 0x01FFFFE0;
	const SQBuffer *sq = &sqb[(address >> 5) & 1];	// store queue 0 or 1
	if (likely(target < 0x800000))
		ta_vtx_data32(sq);
	else if (likely(target < 0x1000000))
		yuvData(sq, 1);
	else
	{
		const bool path64 = ((address & 0x02000000) ? SB_LMMODE1 : SB_LMMODE0) == 0;
		if (path64)
			*(SQBuffer *)&vram[target & VRAM_MASK] = *sq;
		else
			for (u32 i = 0; i < sizeof(SQBuffer); i += 4)
				pvr_write32p<u32>(target + i, *(const u32 *)&sq->data[i]);
	}
}
