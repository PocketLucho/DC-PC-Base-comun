// VIRTUA NBA - RECOMP: own system bus registers and Holly interrupt controller
// (phase 2, milestone 5). Replaces Flycast's hw/holly/sb.cpp and holly_intc.cpp when
// VNBA_OWN_BOARD is on.
//
// System bus (SB) registers, 0x005F6800-0x005F7CFF: a register file where each block (Maple,
// ROM board DMA, G2 DMA, PVR DMA...) installs its own handlers; the rest are plain registers with
// the documented writable bits. The values are kept in sb_regs[] (Flycast's layout, saved as is).
//
// Interrupt controller: three status registers (normal, external, error) and, for each of the
// SH-4 interrupt levels 2, 4 and 6 (IRL 13, 11, 9), three masks. A level is requested while
// (status & mask) is non zero for any of the three. Normal and error bits are cleared by writing
// 1; external ones follow their source. Bits 30-31 of the normal status read as "some external /
// error interrupt pending".
#include "types.h"
#include "hw/holly/sb.h"
#include "hw/holly/holly_intc.h"
#include "hw/sh4/sh4_interrupts.h"
#include "hw/aica/aica_if.h"
#include "hw/maple/maple_if.h"
#ifndef VNBA_OWN_FRONT
#include "hw/gdrom/gdrom_if.h"
#include "hw/modem/modem.h"
#endif
#include "hw/naomi/naomi.h"
#include "hw/pvr/pvr_sb_regs.h"
#ifndef VNBA_OWN_FRONT
#include "hw/bba/bba.h"
#endif
#include "emulator.h"
#include "serialize.h"

u32 sb_regs[0x540];
HollyRegisters hollyRegs;
u32 SB_ISTNRM1;	// second normal status of the NAOMI 2 (unused, saved)

// ---------------------------------------------------------------------------------------------
// Interrupt controller
// ---------------------------------------------------------------------------------------------
namespace {

void updateLevels()
{
	const auto pending = [](u32 nrm, u32 ext, u32 err) {
		return (SB_ISTNRM & nrm) || (SB_ISTEXT & ext) || (SB_ISTERR & err) || (SB_ISTNRM1 & nrm);
	};
	InterruptPend(sh4_IRL_13, pending(SB_IML2NRM, SB_IML2EXT, SB_IML2ERR));
	InterruptPend(sh4_IRL_11, pending(SB_IML4NRM, SB_IML4EXT, SB_IML4ERR));
	InterruptPend(sh4_IRL_9, pending(SB_IML6NRM, SB_IML6EXT, SB_IML6ERR));
}

u32 *statusRegister(HollyInterruptID id)
{
	switch (id >> 8) {
	case 0: return &SB_ISTNRM;
	case 1: return &SB_ISTEXT;
	case 2: return &SB_ISTERR;
	default: return nullptr;
	}
}

u32 readIstnrm(u32)
{
	u32 v = SB_ISTNRM & 0x3FFFFFFF;
	if (SB_ISTEXT)
		v |= 0x40000000;
	if (SB_ISTERR)
		v |= 0x80000000;
	return v;
}

void writeIstnrm(u32, u32 data)
{
	SB_ISTNRM &= ~data;
	updateLevels();
}

void writeIstext(u32, u32) {}	// follows the devices

void writeIsterr(u32, u32 data)
{
	SB_ISTERR &= ~data;
	updateLevels();
}

template<u32 Addr>
void writeMask(u32, u32 data)
{
	SB_REGN_32(Addr) = data;
	updateLevels();
}

// ---------------------------------------------------------------------------------------------
// Other system bus registers
// ---------------------------------------------------------------------------------------------
void writeMustBeZero(u32 addr, u32 data)
{
	if (data != 0)
		INFO_LOG(HOLLY, "VNBA: non-zero write %x to SB register %x", data, addr);
}

void writeG1Unlock(u32, u32) {}	// BIOS writes its unlock code (0x3ff on the NAOMI)

u32 readFfst(u32) { return 0; }	// write FIFOs always empty

void writeSoftReset(u32, u32 data)
{
	if ((u16)data == 0x7611)
		emu.requestReset();
}

template<u32 Addr>
void writeSuspend(u32, u32 data)
{
	SB_REGN_32(Addr) = (SB_REGN_32(Addr) & 0xfffffffe) | (data & 1);
}

} // namespace

void asic_RaiseInterrupt(HollyInterruptID id)
{
	if (u32 *st = statusRegister(id))
		*st |= 1 << (u8)id;
	updateLevels();
}

void asic_RaiseInterruptBothCLX(HollyInterruptID id)
{
	if ((id >> 8) == 0)
		SB_ISTNRM1 |= 1 << (u8)id;
	asic_RaiseInterrupt(id);
}

void asic_CancelInterrupt(HollyInterruptID id)
{
	if (u32 *st = statusRegister(id))
		*st &= ~(1 << (u8)id);
	updateLevels();
}

void asic_reg_Init() {}
void asic_reg_Term() {}

void asic_reg_Reset(bool hard)
{
	if (!hard)
		return;
	hollyRegs.setHandlers<SB_ISTNRM_addr>(readIstnrm, writeIstnrm);
	hollyRegs.setWriteHandler<SB_ISTEXT_addr>(writeIstext);
	hollyRegs.setWriteHandler<SB_ISTERR_addr>(writeIsterr);
	hollyRegs.setWriteHandler<SB_IML2NRM_addr>(writeMask<SB_IML2NRM_addr>);
	hollyRegs.setWriteHandler<SB_IML4NRM_addr>(writeMask<SB_IML4NRM_addr>);
	hollyRegs.setWriteHandler<SB_IML6NRM_addr>(writeMask<SB_IML6NRM_addr>);
	hollyRegs.setWriteHandler<SB_IML2EXT_addr>(writeMask<SB_IML2EXT_addr>);
	hollyRegs.setWriteHandler<SB_IML4EXT_addr>(writeMask<SB_IML4EXT_addr>);
	hollyRegs.setWriteHandler<SB_IML6EXT_addr>(writeMask<SB_IML6EXT_addr>);
	hollyRegs.setWriteHandler<SB_IML2ERR_addr>(writeMask<SB_IML2ERR_addr>);
	hollyRegs.setWriteHandler<SB_IML4ERR_addr>(writeMask<SB_IML4ERR_addr>);
	hollyRegs.setWriteHandler<SB_IML6ERR_addr>(writeMask<SB_IML6ERR_addr>);
}

u32 sb_ReadMem(u32 addr)
{
	return hollyRegs.read<u32>(addr);
}

void sb_WriteMem(u32 addr, u32 data)
{
	hollyRegs.write<u32>(addr, data);
}

void HollyRegisters::init()
{
	super::init();
	// channel 2 DMA (TA / textures), sort DMA, misc
	setRW<SB_C2DSTAT_addr, u32, 0x03ffffe0, 0x10000000>();
	setRW<SB_C2DLEN_addr, u32, 0x00ffffe0>();
	setRW<SB_SDSTAW_addr, u32, 0x07ffffe0, 0x08000000>();
	setRW<SB_SDBAAW_addr, u32, 0x07ffffe0, 0x08000000>();
	setRW<SB_SDWLT_addr, u32, 1>();
	setRW<SB_SDLAS_addr, u32, 1>();
	setReadOnly<SB_SDDIV_addr>();
	setRW<SB_DBREQM_addr, u32, 1>();
	setRW<SB_BAVLWC_addr, u32, 0x1f>();
	setRW<SB_C2DPRYC_addr, u32, 0xf>();
	setRW<SB_C2DMAXL_addr, u32, 3>();
	setReadOnly<SB_TFREM_addr>();
	setRW<SB_LMMODE0_addr, u32, 1>();
	setRW<SB_LMMODE1_addr, u32, 1>();
	setReadOnly<SB_FFST_addr>(readFfst);
	setWriteOnly<SB_SFRES_addr>(writeSoftReset);
	setReadOnly<SB_SBREV_addr>();
	setRW<SB_RBSPLT_addr, u32, 0x80000000>();
	// interrupt triggers for the PVR / G2 DMA
	setRW<SB_PDTNRM_addr, u32, 0x003fffff>();
	setRW<SB_PDTEXT_addr, u32, 0xf>();
	setRW<SB_G2DTNRM_addr, u32, 0x003fffff>();
	setRW<SB_G2DTEXT_addr, u32, 0xf>();
	// Maple
	setRW<SB_MDSTAR_addr, u32, 0x1fffffe0>();
	setRW<SB_MDTSEL_addr, u32, 1>();
	setRW<SB_MSYS_addr, u32, 0xffff130f>();
	setReadOnly<SB_MST_addr>();
	setRW<SB_MMSEL_addr, u32, 1>();
	setReadOnly<SB_MTXDAD_addr>();
	setReadOnly<SB_MRXDAD_addr>();
	setReadOnly<SB_MRXDBD_addr>();
	// G1 bus (ROM board DMA, BIOS / flash timings)
	setRW<SB_GDSTAR_addr, u32, 0x1fffffe0>();
	setRW<SB_GDLEN_addr, u32, 0x01ffffff>();
	setRW<SB_GDDIR_addr, u32, 1>();
	setWriteOnly<SB_G1RRC_addr>();
	setWriteOnly<SB_G1RWC_addr>();
	setWriteOnly<SB_G1FRC_addr>();
	setWriteOnly<SB_G1FWC_addr>();
	setWriteOnly<SB_G1CRC_addr>();
	setWriteOnly<SB_G1CWC_addr>();
	setWriteOnly<SB_G1GDRC_addr>();
	setWriteOnly<SB_G1GDWC_addr>();
	setRW<SB_G1SYSM_addr>();
	setWriteOnly<SB_G1CRDYC_addr>();
	setWriteOnly<SB_GDAPRO_addr>();
	setReadOnly<SB_GDSTARD_addr>();
	setReadOnly<SB_GDLEND_addr>();
	// G2 bus DMA
	setRW<SB_ADSTAG_addr, u32, 0x1fffffe0>();
	setRW<SB_ADSTAR_addr, u32, 0x1fffffe0>();
	setRW<SB_ADLEN_addr, u32, 0x81FFFFE0>();
	setRW<SB_ADDIR_addr, u32, 1>();
	setRW<SB_ADTSEL_addr, u32, 7>();
	setRW<SB_ADEN_addr, u32, 1>();
	setWriteHandler<SB_ADSUSP_addr>(writeSuspend<SB_ADSUSP_addr>);
	setRW<SB_E1LEN_addr, u32, 0x81FFFFE0>();
	setRW<SB_E1DIR_addr, u32, 1>();
	setRW<SB_E1TSEL_addr, u32, 7>();
	setRW<SB_E1EN_addr, u32, 1>();
	setWriteHandler<SB_E1SUSP_addr>(writeSuspend<SB_E1SUSP_addr>);
	setRW<SB_E2LEN_addr, u32, 0x81FFFFE0>();
	setRW<SB_E2DIR_addr, u32, 1>();
	setRW<SB_E2TSEL_addr, u32, 7>();
	setRW<SB_E2EN_addr, u32, 1>();
	setWriteHandler<SB_E2SUSP_addr>(writeSuspend<SB_E2SUSP_addr>);
	setRW<SB_DDLEN_addr, u32, 0x81FFFFE0>();
	setRW<SB_DDDIR_addr, u32, 1>();
	setRW<SB_DDTSEL_addr, u32, 7>();
	setRW<SB_DDEN_addr, u32, 1>();
	setWriteHandler<SB_DDSUSP_addr>(writeSuspend<SB_DDSUSP_addr>);
	setReadOnly<SB_G2ID_addr>();
	setRW<SB_G2DSTO_addr>();
	setRW<SB_G2TRTO_addr>();
	setRW<SB_G2MDMTO_addr, u32, 8>();
	setRW<SB_G2MDMW_addr, u32, 8>();
	setReadOnly<SB_ADSTAGD_addr>();
	setReadOnly<SB_ADSTARD_addr>();
	setReadOnly<SB_ADLEND_addr>();
	setReadOnly<SB_E1STAGD_addr>();
	setReadOnly<SB_E1STARD_addr>();
	setReadOnly<SB_E1LEND_addr>();
	setReadOnly<SB_E2STAGD_addr>();
	setReadOnly<SB_E2STARD_addr>();
	setReadOnly<SB_E2LEND_addr>();
	setReadOnly<SB_DDSTAGD_addr>();
	setReadOnly<SB_DDSTARD_addr>();
	setReadOnly<SB_DDLEND_addr>();
	// PVR DMA
	setRW<SB_PDSTAP_addr, u32, 0x1fffffe0>();
	setRW<SB_PDSTAR_addr, u32, 0x1fffffe0>();
	setRW<SB_PDLEN_addr, u32, 0x00ffffe0>();
	setRW<SB_PDDIR_addr, u32, 1>();
	setRW<SB_PDTSEL_addr, u32, 1>();
	setRW<SB_PDEN_addr, u32, 1>();
	setWriteOnly<SB_PDAPRO_addr>();
	setReadOnly<SB_PDSTAPD_addr>();
	setReadOnly<SB_PDSTARD_addr>();
	setReadOnly<SB_PDLEND_addr>();
	// undocumented
	setWriteOnly<0x005f74e4>(writeG1Unlock);
	setWriteOnly<0x005f68a4>(writeMustBeZero);
	setWriteOnly<0x005f68ac>(writeMustBeZero);
	setWriteOnly<0x005f78a0>(writeMustBeZero);
	setWriteOnly<0x005f78a4>(writeMustBeZero);
	setWriteOnly<0x005f78a8>(writeMustBeZero);
	setWriteOnly<0x005f78ac>(writeMustBeZero);
	setWriteOnly<0x005f78b0>(writeMustBeZero);
	setWriteOnly<0x005f78b4>(writeMustBeZero);
	setWriteOnly<0x005f78b8>(writeMustBeZero);
	reset();
}

// Blocks are initialised in Flycast's order: when two scheduler events fall on the same cycle,
// the one registered first runs first. The GD-ROM, modem and network adapter are Dreamcast parts:
// the project's runtime (VNBA_OWN_FRONT) does not have them (their events never fire on a NAOMI,
// so the others keep their relative order).
void sb_Init()
{
	hollyRegs.init();
	asic_reg_Init();
#ifndef VNBA_OWN_FRONT
	gdrom_reg_Init();
#endif
	naomi_reg_Init();
	pvr_sb_Init();
	maple_Init();
	aica::sbInit();
#ifndef VNBA_OWN_FRONT
	ModemInit();
#endif
}

void sb_Reset(bool hard)
{
	if (hard) {
		hollyRegs.reset();
		SB_SBREV = 0xB;
		SB_G2ID = 0x12;
		SB_G1SYSM = 1;
		SB_TFREM = 8;
		SB_PDAPRO = 0x7f00;
		SB_GDAPRO = 0x7f00;
	}
	SB_ISTNRM = 0;
	SB_ISTNRM1 = 0;
#ifndef VNBA_OWN_FRONT
	bba_Reset(hard);
	ModemReset();
#endif
	asic_reg_Reset(hard);
	naomi_reg_Reset(hard);
	pvr_sb_Reset(hard);
	maple_Reset(hard);
	aica::sbReset(hard);
}

void sb_Term()
{
#ifndef VNBA_OWN_FRONT
	bba_Term();
	ModemTerm();
#endif
	aica::sbTerm();
	maple_Term();
	pvr_sb_Term();
#ifndef VNBA_OWN_FRONT
	gdrom_reg_Term();
#endif
	naomi_reg_Term();
	asic_reg_Term();
	hollyRegs.term();
}

void sb_serialize(Serializer& ser)
{
	ser << sb_regs;
	ser << SB_ISTNRM1;
}

void sb_deserialize(Deserializer& deser)
{
	if (deser.version() < Deserializer::V33)
		throw Deserializer::Exception("VNBA: save state too old");
	deser >> sb_regs;
	deser >> SB_ISTNRM1;
}
