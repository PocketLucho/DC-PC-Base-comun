// VIRTUA NBA - RECOMP: own interface between the system bus and the sound chip
// (phase 2, milestone 5). Replaces Flycast's hw/aica/aica_if.cpp when VNBA_OWN_SOUND_CHIP is on.
//
//  - Sound RAM (8 MB on a NAOMI) as seen by the SH-4; the game writes its samples and the ARM7
//    program straight into it (no DMA).
//  - 0x00702C00: ARM reset (bit 0, the ARM runs while it is 0) and VREG (video output setting).
//  - 0x00710000: real time clock, seconds since 1/1/1950 in two 16-bit halves, writable after
//    setting the enable register; ticks once per emulated second. VNBA_FIXED_RTC=1 starts it at
//    1/1/1970 for reproducible runs.
//  - G2 bus DMA channels (sound chip and three external devices): the BIOS and the game only
//    disable them, but they are complete (transfers done at once; the sound one signals its end
//    after the time the 16-bit 25 MHz bus would take).
//  - The sound part of save states (layout unchanged).
#include "types.h"
#include "hw/aica/aica_if.h"
#include "hw/aica/aica.h"
#include "hw/aica/aica_mem.h"
#include "hw/aica/sgc_if.h"
#include "hw/aica/dsp.h"
#include "hw/arm7/arm7.h"
#include "hw/arm7/arm_mem.h"
#include "hw/holly/sb.h"
#include "hw/holly/holly_intc.h"
#include "hw/sh4/sh4_mem.h"
#include "hw/sh4/sh4_sched.h"
#include "hw/sh4/dyna/blockmanager.h"
#include "profiler/dc_profiler.h"
#include "cfg/option.h"
#include "serialize.h"
#include <ctime>
#include <cstdlib>

namespace aica
{

RamRegion aica_ram;
int rtc_schid = -1;
int dma_sched_id = -1;	// G2 sound DMA end (the SH-4 scheduler saves it by this name)

namespace {

u32 vreg;
u32 armReset;
u32 rtcWriteEnable;
u32 rtc;

void applyArmReset()
{
	armReset &= 1;
	arm::enable(armReset == 0);
}

int rtcSecond(int, int, int, void *)
{
	rtc++;
	dc_prof_periodical();
#if FEAT_SHREC != DYNAREC_NONE
	bm_Periodical_1s();
#endif
	return SH4_MAIN_CLOCK;
}

// ---- G2 DMA ----

int soundDmaEnd(int, int, int, void *)
{
	const u32 len = SB_ADLEN & 0x7FFFFFFF;
	SB_ADEN = (SB_ADLEN & 0x80000000) ? 0 : 1;	// bit 31: disable after the transfer
	SB_ADSTAR += len;
	SB_ADSTAG += len;
	SB_ADST = 0;
	SB_ADLEN = 0;
	SB_ADSUSP |= 0x10;	// not transferring
	asic_RaiseInterrupt(holly_SPU_DMA);
	return 0;
}

void writeSoundDmaStart(u32, u32 data)
{
	if ((data & 1) == 0 || (SB_ADST & 1) != 0 || SB_ADEN != 1)
		return;
	u32 src = SB_ADSTAR;
	u32 dst = SB_ADSTAG;
	const u32 len = SB_ADLEN & 0x7FFFFFFF;
	if (SB_ADDIR == 1)	// sound RAM -> system memory
		std::swap(src, dst);
	WriteMemBlock_nommu_dma(dst, src, len);
	SB_ADST = 1;
	SB_ADSUSP &= ~0x10;
	const int cycles = len * (SH4_MAIN_CLOCK / 2 / G2_BUS_CLOCK);	// 16 bits at 25 MHz
	if (cycles <= 512)
		soundDmaEnd(0, 0, 0, nullptr);
	else
		sh4_sched_request(dma_sched_id, cycles);
}

u32 readSoundDmaStart(u32)
{
	// Some games start the same transfer twice if they see it finished while its interrupt is
	// still pending: report it busy once in that case (as Flycast does)
	if ((SB_ISTNRM & (1 << (u8)holly_SPU_DMA)) && !(SB_ADST & 2)) {
		SB_ADST |= 2;
		return 1;
	}
	SB_ADST &= ~2;
	return SB_ADST;
}

// external device channels: done at once
template<u32 Enable, u32 Start, u32 Src, u32 Dst, u32 Len, u32 Dir, HollyInterruptID Done>
void writeExtDmaStart(u32, u32 data)
{
	u32& enable = SB_REGN_32(Enable);
	u32& lenReg = SB_REGN_32(Len);
	if (!(data & 1) || enable == 0)
		return;
	u32 src = SB_REGN_32(Src);
	u32 dst = SB_REGN_32(Dst);
	const u32 len = lenReg & 0x7FFFFFFF;
	if (SB_REGN_32(Dir) == 1)
		std::swap(src, dst);
	WriteMemBlock_nommu_dma(dst, src, len);
	enable = (lenReg & 0x80000000) ? 0 : 1;
	SB_REGN_32(Src) += len;
	SB_REGN_32(Dst) += len;
	SB_REGN_32(Start) = 0;
	lenReg = 0;
	asic_RaiseInterrupt(Done);
}

template<u32 Reg>
void writeDmaAddress(u32, u32 data)
{
	SB_REGN_32(Reg) = data & 0x1FFFFFE0;
}

void writeG2apro(u32, u32 data)
{
	if ((data >> 16) == 0x4659)
		SB_G2APRO = data & 0x00007f7f;
}

} // namespace

u32 GetRTC_now()
{
	if (config::GGPOEnable || getenv("VNBA_FIXED_RTC") != nullptr)
		return (20 * 365 + 5) * 24 * 60 * 60;	// 1/1/1970 00:00:00
	// local time, counted from 1/1/1950 (20 years and 5 leap days before the Unix epoch)
	const time_t now = time(nullptr);
	struct tm local = *localtime(&now);
	struct tm utc = *gmtime(&now);
	utc.tm_isdst = -1;
	const time_t offset = mktime(&local) - mktime(&utc);
	return (20 * 365 + 5) * 24 * 60 * 60 + now + offset;
}

template<typename T>
T readRtcReg(u32 addr)
{
	switch (addr & 0xFF)
	{
	case 0: return (T)(rtc >> 16);
	case 4: return (T)(rtc & 0xFFFF);
	case 8: return 0;
	default: return 0;
	}
}
template u8 readRtcReg<>(u32);
template u16 readRtcReg<>(u32);
template u32 readRtcReg<>(u32);

template<typename T>
void writeRtcReg(u32 addr, T data)
{
	switch (addr & 0xFF)
	{
	case 0:	// high half, then writing is disabled again
		if (rtcWriteEnable) {
			rtc = (rtc & 0xFFFF) | ((data & 0xFFFF) << 16);
			rtcWriteEnable = 0;
		}
		break;
	case 4:
		if (rtcWriteEnable)
			rtc = (rtc & 0xFFFF0000) | (data & 0xFFFF);
		break;
	case 8:
		rtcWriteEnable = data & 1;
		break;
	default:
		break;
	}
}
template void writeRtcReg<>(u32, u8);
template void writeRtcReg<>(u32, u16);
template void writeRtcReg<>(u32, u32);

template<typename T>
T readAicaReg(u32 addr)
{
	addr &= 0x7FFF;
	if (sizeof(T) == 1) {
		if (addr == 0x2C00)
			return (T)armReset;
		if (addr == 0x2C01)
			return (T)vreg;
	}
	else if (addr == 0x2C00)
		return (T)((vreg << 8) | armReset);
	if (sizeof(T) == 4)	// 32-bit accesses read the low 16 bits
		return readRegInternal<u16>(addr);
	return readRegInternal<T>(addr);
}
template u8 readAicaReg<>(u32);
template u16 readAicaReg<>(u32);
template u32 readAicaReg<>(u32);

template<typename T>
void writeAicaReg(u32 addr, T data)
{
	addr &= 0x7FFF;
	if (sizeof(T) == 1) {
		if (addr == 0x2C00) {
			armReset = data;
			applyArmReset();
			return;
		}
		if (addr == 0x2C01) {
			vreg = data;
			return;
		}
	}
	else if (addr == 0x2C00) {
		vreg = (data >> 8) & 0xFF;
		armReset = data & 0xFF;
		applyArmReset();
		return;
	}
	if (sizeof(T) == 4)
		writeRegInternal(addr, (u16)data);
	else
		writeRegInternal(addr, data);
}
template void writeAicaReg<>(u32, u8);
template void writeAicaReg<>(u32, u16);
template void writeAicaReg<>(u32, u32);

void initRtc()
{
	rtc = GetRTC_now();
	if (rtc_schid == -1)
		rtc_schid = sh4_sched_register(0, rtcSecond);
}

void resetRtc(bool hard)
{
	if (hard) {
		initRtc();
		sh4_sched_request(rtc_schid, SH4_MAIN_CLOCK);
	}
	vreg = 0;
	armReset = 0;
}

void termRtc()
{
	sh4_sched_unregister(rtc_schid);
	rtc_schid = -1;
}

void sbInit()
{
	hollyRegs.setHandlers<SB_ADST_addr>(readSoundDmaStart, writeSoundDmaStart);
	hollyRegs.setWriteHandler<SB_ADSTAR_addr>(writeDmaAddress<SB_ADSTAR_addr>);
	hollyRegs.setWriteHandler<SB_ADSTAG_addr>(writeDmaAddress<SB_ADSTAG_addr>);
	hollyRegs.setWriteHandler<SB_E1ST_addr>(writeExtDmaStart<SB_E1EN_addr, SB_E1ST_addr, SB_E1STAR_addr,
			SB_E1STAG_addr, SB_E1LEN_addr, SB_E1DIR_addr, holly_EXT_DMA1>);
	hollyRegs.setWriteHandler<SB_E1STAR_addr>(writeDmaAddress<SB_E1STAR_addr>);
	hollyRegs.setWriteHandler<SB_E1STAG_addr>(writeDmaAddress<SB_E1STAG_addr>);
	hollyRegs.setWriteHandler<SB_E2ST_addr>(writeExtDmaStart<SB_E2EN_addr, SB_E2ST_addr, SB_E2STAR_addr,
			SB_E2STAG_addr, SB_E2LEN_addr, SB_E2DIR_addr, holly_EXT_DMA2>);
	hollyRegs.setWriteHandler<SB_E2STAR_addr>(writeDmaAddress<SB_E2STAR_addr>);
	hollyRegs.setWriteHandler<SB_E2STAG_addr>(writeDmaAddress<SB_E2STAG_addr>);
	hollyRegs.setWriteHandler<SB_DDST_addr>(writeExtDmaStart<SB_DDEN_addr, SB_DDST_addr, SB_DDSTAR_addr,
			SB_DDSTAG_addr, SB_DDLEN_addr, SB_DDDIR_addr, holly_DEV_DMA>);
	hollyRegs.setWriteHandler<SB_DDSTAR_addr>(writeDmaAddress<SB_DDSTAR_addr>);
	hollyRegs.setWriteHandler<SB_DDSTAG_addr>(writeDmaAddress<SB_DDSTAG_addr>);
	hollyRegs.setWriteOnly<SB_G2APRO_addr>(writeG2apro);
	dma_sched_id = sh4_sched_register(0, soundDmaEnd);
}

void sbReset(bool hard)
{
	if (hard) {
		SB_ADST = 0;
		SB_G2APRO = 0x7f00;
	}
}

void sbTerm()
{
	sh4_sched_unregister(dma_sched_id);
	dma_sched_id = -1;
}

void serialize(Serializer& ser)
{
	ser << arm::aica_interr;
	ser << arm::aica_reg_L;
	ser << arm::e68k_out;
	ser << arm::e68k_reg_L;
	ser << arm::e68k_reg_M;
	ser.serialize(arm::arm_Reg, arm::RN_ARM_REG_COUNT - 1);
	ser << arm::armIrqEnable;
	ser << arm::armFiqEnable;
	ser << arm::armMode;
	ser << arm::Arm7Enabled;
	ser << arm::arm7ClockTicks;
	dsp::state.serialize(ser);
	for (const auto& t : timers) {
		ser << t.c_step;
		ser << t.m_step;
	}
	if (!ser.rollback())
		aica_ram.serialize(ser);
	ser << vreg;
	ser << armReset;
	ser << rtcWriteEnable;
	ser << rtc;
	ser << aica_reg;
	sgc::serialize(ser);
}

void deserialize(Deserializer& deser)
{
	if (deser.version() < Deserializer::V19)
		throw Deserializer::Exception("VNBA: save state too old");
	deser >> arm::aica_interr;
	deser >> arm::aica_reg_L;
	deser >> arm::e68k_out;
	deser >> arm::e68k_reg_L;
	deser >> arm::e68k_reg_M;
	deser.deserialize(arm::arm_Reg, arm::RN_ARM_REG_COUNT - 1);
	deser >> arm::armIrqEnable;
	deser >> arm::armFiqEnable;
	deser >> arm::armMode;
	deser >> arm::Arm7Enabled;
	deser >> arm::arm7ClockTicks;
	dsp::state.deserialize(deser);
	for (auto& t : timers) {
		deser >> t.c_step;
		deser >> t.m_step;
	}
	if (!deser.rollback())
		aica_ram.deserialize(deser);
	deser >> vreg;
	deser >> armReset;
	deser >> rtcWriteEnable;
	deser >> rtc;
	deser >> aica_reg;
	sgc::deserialize(deser);
}

} // namespace aica
