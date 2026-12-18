// VIRTUA NBA - RECOMP: PowerVR2 registers, its system-bus DMAs and lifecycle (phase 2, milestone 6,
// video). Replaces Flycast's hw/pvr/pvr_regs.cpp, pvr_sb_regs.cpp and pvr.cpp when VNBA_OWN_VIDEO
// is on.
//
// The PowerVR2 core registers live at 0x005F8000 (a 32 KB window: control registers, fog table,
// TA object list pointers, palette RAM). Most are plain storage read by the renderer when a
// frame starts; the writes that do something are handled here:
//   STARTRENDER        renders the display lists the TA built (Renderer_if)
//   TA_LIST_INIT/CONT  start a new TA list (or continue it for another render pass)
//   SOFTRESET          resets the TA input state machine
//   SPG_*, FB_R_CTRL   video timing changed (vnba_spg.cpp)
//   FB_R_SOF1/2        frame buffer shown: the frame is presented
//   FB_W_SOF1          frame buffer the next render writes to
//   TA_YUV_TEX_*       YUV converter setup (vnba_pvr_mem.cpp)
//   palette RAM, PAL_RAM_CTRL, fog table: the renderer's copies are refreshed
// The system-bus side (registers in the Holly block) adds three DMAs: PVR-DMA (system RAM <->
// VRAM through the CPU's DMAC channel 0), channel 2 to the TA (DMAC) and the sort DMA, which
// walks a linked list of TA parameter blocks in system RAM.
// Virtua NBA runs on NAOMI 1: no Elan (NAOMI 2 geometry processor), no second PowerVR.
#include "types.h"
#include "hw/pvr/pvr.h"
#include "hw/pvr/pvr_regs.h"
#include "hw/pvr/pvr_mem.h"
#include "hw/pvr/pvr_sb_regs.h"
#include "hw/pvr/spg.h"
#include "hw/pvr/ta.h"
#include "hw/pvr/ta_ctx.h"
#include "hw/pvr/Renderer_if.h"
#include "hw/holly/holly_intc.h"
#include "hw/holly/sb.h"
#include "hw/sh4/modules/dmac.h"
#include "hw/sh4/sh4_mem.h"
#include "hw/sh4/sh4_mmr.h"
#include "serialize.h"
#include <cstring>

// NAOMI 2's Elan RAM: none (still named by Flycast's lifecycle code until it is replaced)
namespace elan {
u8 *RAM;
u32 ERAM_SIZE;
}

u8 pvr_regs[pvr_RegSize];
bool pal_needs_update = true;	// palette RAM or its format changed since the renderer's copy

// TA input state (vnba_ta_fifo.cpp), saved here
extern u8 ta_fsm[2049];
extern u32 ta_fsm_cl;
extern u32 taRenderPass;

u32 pvr_ReadReg(u32 addr)
{
	return PvrReg(addr, u32);
}

void pvr_WriteReg(u32 paddr, u32 data)
{
	const u32 addr = paddr & pvr_RegMask;
	switch (addr)
	{
	case ID_addr:
	case REVISION_addr:
	case TA_YUV_TEX_CNT_addr:
		return;		// read only

	case STARTRENDER_addr:
		rend_start_render();
		YUV_init();
		return;

	case TA_LIST_INIT_addr:
		if (data >> 31) {
			ta_vtx_ListInit(false);
			TA_NEXT_OPB = TA_NEXT_OPB_INIT;
			TA_ITP_CURRENT = TA_ISP_BASE;
		}
		return;

	case SOFTRESET_addr:
		if (data & 1)
			ta_vtx_SoftReset();
		return;

	case TA_LIST_CONT_addr:
		ta_vtx_ListInit(true);
		break;

	case SPG_CONTROL_addr:
	case SPG_LOAD_addr:
		if (PvrReg(addr, u32) != data) {
			PvrReg(addr, u32) = data;
			CalculateSync();
		}
		return;

	case FB_R_CTRL_addr: {
		const bool clockChanged = (PvrReg(addr, u32) ^ data) & (1 << 23);	// vclk_div
		PvrReg(addr, u32) = data;
		if (clockChanged)
			CalculateSync();
		return;
	}

	case FB_R_SIZE_addr:
		if (PvrReg(addr, u32) != data) {
			PvrReg(addr, u32) = data;
			fb_dirty = false;
			check_framebuffer_write();
		}
		return;

	case TA_YUV_TEX_BASE_addr:
		PvrReg(addr, u32) = data & 0x00FFFFF8;
		YUV_init();
		return;

	case TA_YUV_TEX_CTRL_addr:
		PvrReg(addr, u32) = data;
		YUV_init();
		return;

	case FB_R_SOF1_addr:
	case FB_R_SOF2_addr:
		data &= 0x00fffffc;
		rend_swap_frame(data);
		break;

	case FB_W_SOF1_addr:
		data &= 0x01fffffc;
		rend_set_fb_write_addr(data);
		break;

	case FB_W_SOF2_addr:
		data &= 0x01fffffc;
		break;

	case SPG_HBLANK_INT_addr:
		data &= 0x03FF33FF;
		if (data != SPG_HBLANK_INT.full) {
			SPG_HBLANK_INT.full = data;
			rescheduleSPG();
		}
		return;

	case PAL_RAM_CTRL_addr:
		pal_needs_update = pal_needs_update || ((data ^ PAL_RAM_CTRL) & 3) != 0;
		break;

	default:
		if (addr >= PALETTE_RAM_START_addr && PvrReg(addr, u32) != data)
			pal_needs_update = true;
		else if (addr >= FOG_TABLE_START_addr && addr <= FOG_TABLE_END_addr && PvrReg(addr, u32) != data)
			rend_updateFogTable();
		break;
	}
	PvrReg(addr, u32) = data;
}

void Regs_Reset(bool hard)
{
	if (hard)
		memset(pvr_regs, 0, sizeof(pvr_regs));
	// power-on values
	ID_Reg              = 0x17FD11DB;
	REVISION            = 0x00000011;
	SOFTRESET           = 0x00000007;
	SPG_HBLANK_INT.full = 0x031D0000;
	SPG_VBLANK_INT.full = 0x00150104;
	FPU_PARAM_CFG       = 0x0007DF77;
	HALF_OFFSET         = 0x00000007;
	ISP_FEED_CFG        = 0x00402000;
	SDRAM_REFRESH       = 0x00000020;
	SDRAM_ARB_CFG       = 0x0000001F;
	SDRAM_CFG           = 0x15F28997;
	SPG_HBLANK.full     = 0x007E0345;
	SPG_LOAD.full       = 0x01060359;
	SPG_VBLANK.full     = 0x01500104;
	SPG_WIDTH.full      = 0x07F1933F;
	VO_CONTROL.full     = 0x00000108;
	VO_STARTX.full      = 0x0000009D;
	VO_STARTY.full      = 0x00150015;
	SCALER_CTL.full     = 0x00000400;
	FB_BURSTCTRL        = 0x00090639;
	PT_ALPHA_REF        = 0x000000FF;
}

// ---- system-bus DMAs ----

namespace {

// channel 2 (system RAM -> TA / YUV converter / VRAM): carried out by the DMAC
void writeC2DST(u32, u32 data)
{
	if (data & 1) {
		SB_C2DST = 1;
		DMAC_Ch2St();
	}
}

// PVR-DMA: system RAM <-> VRAM, using DMAC channel 0, done at once
void writePDST(u32, u32 data)
{
	if (!(data & 1))
		return;
	SB_PDST = 1;
	const u32 ram = SB_PDSTAR;
	const u32 vramAddr = SB_PDSTAP;
	const u32 len = SB_PDLEN;
	if ((DMAC_DMAOR.full & DMAOR_MASK) != 0x8201)	// DMAC not enabled
		return;
	if (SB_PDDIR)
		WriteMemBlock_nommu_dma(ram, vramAddr, len);	// VRAM -> RAM
	else
		WriteMemBlock_nommu_dma(vramAddr, ram, len);
	DMAC_SAR(0) = ram + len;
	DMAC_CHCR(0).TE = 1;
	DMAC_DMATCR(0) = 0;
	SB_PDST = 0;
	asic_RaiseInterrupt(holly_PVR_DMA);
}

// next entry of the sort DMA's start-link table (16 or 32-bit entries)
u32 nextStartLink()
{
	const u8 *table = &mem_b[SB_SDSTAW & RAM_MASK];
	const u32 link = SB_SDWLT == 0 ? ((const u16 *)table)[SB_SDDIV] : ((const u32 *)table)[SB_SDDIV];
	SB_SDDIV++;
	return link;
}

// sort DMA: each block holds TA data, its size in 32-byte units at +0x18 and the next link at
// +0x1C (1: next start link, 2: end)
void writeSDST(u32, u32 data)
{
	if (!(data & 1))
		return;
	SB_SDDIV = 0;
	u32 link = nextStartLink();
	while (link != 2)
	{
		if (SB_SDLAS == 1)
			link *= 32;
		else
			link &= ~31;
		const u32 *block = (const u32 *)&mem_b[(SB_SDBAAW + link) & RAM_MASK];
		link = block[0x1C / 4];
		ta_vtx_data((const SQBuffer *)block, block[0x18 / 4]);
		if (link == 1)
			link = nextStartLink();
	}
	SB_SDST = 0;
	SB_SDSTAW += 32;
	asic_RaiseInterrupt(holly_PVR_SortDMA);
}

} // namespace

void pvr_sb_Init()
{
	hollyRegs.setWriteHandler<SB_PDST_addr>(writePDST);
	hollyRegs.setWriteHandler<SB_C2DST_addr>(writeC2DST);
	hollyRegs.setWriteHandler<SB_SDST_addr>(writeSDST);
}

void pvr_sb_Term() {}
void pvr_sb_Reset(bool) {}

// ---- lifecycle and save states ----

namespace pvr {

void init()
{
	spg_Init();
}

void term()
{
	tactx_Term();
	spg_Term();
}

void reset(bool hard)
{
	Regs_Reset(hard);
	spg_Reset(hard);
	if (hard)
		rend_reset();
	tactx_Term();
	if (hard) {
		YUV_reset();
		taRenderPass = 0;
	}
}

// same layout as Flycast's states (the NAOMI 2 Elan part is empty on NAOMI 1)
void serialize(Serializer& ser)
{
	YUV_serialize(ser);
	ser << pvr_regs;
	spg_Serialize(ser);
	rend_serialize(ser);
	ser << ta_fsm[2048];
	ser << ta_fsm_cl;
	ser << taRenderPass;
	SerializeTAContext(ser);
	if (!ser.rollback())
		vram.serialize(ser);
}

void deserialize(Deserializer& deser)
{
	if (deser.version() < Deserializer::V29)
		throw Deserializer::Exception("VNBA: save state too old");
	YUV_deserialize(deser);
	deser >> pvr_regs;
	rend_updateFogTable();
	spg_Deserialize(deser);
	rend_deserialize(deser);
	deser >> ta_fsm[2048];
	deser >> ta_fsm_cl;
	deser >> taRenderPass;
	DeserializeTAContext(deser);
	if (!deser.rollback())
		vram.deserialize(deser);
	pal_needs_update = true;
}

} // namespace pvr
