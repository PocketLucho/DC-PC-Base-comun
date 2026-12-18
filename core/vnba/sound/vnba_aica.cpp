// VIRTUA NBA - RECOMP: the AICA sound chip's registers, timers and interrupts (phase 2,
// milestone 4).
//
// Replaces Flycast's core/hw/aica/aica.cpp, aica_mem.cpp and core/hw/arm7/arm_mem.cpp behind the
// same interfaces: the register file (channels, common registers, DSP), the three 8-bit
// timers, the interrupt controllers towards the sound CPU (FIQ, through the 68000-compatible
// level encoder) and towards the SH-4 (Holly's SPU interrupt), the internal DMA, the per-sample
// tick (sound CPU, timers, channels) and the sound CPU's view of the registers. The game's
// driver uses timer B and its interrupt only (vnba/docs/aica_survey.md); the rest is kept so
// that the behaviour matches the hardware and Flycast's (identical output, checked with
// LR_AUDIO_DUMP).
#include "hw/aica/aica.h"
#include "hw/aica/aica_if.h"
#include "hw/aica/aica_mem.h"
#include "hw/aica/sgc_if.h"
#include "hw/aica/dsp.h"
#include "hw/arm7/arm7.h"
#include "hw/arm7/arm_mem.h"
#include "hw/holly/holly_intc.h"
#include "hw/holly/sb.h"
#include "hw/sh4/sh4_sched.h"
#include "hw/hwreg.h"
#include <cstring>

namespace aica {

alignas(4) u8 aica_reg[0x8000];
CommonData_struct * const CommonData = (CommonData_struct *)&aica_reg[0x2800];
DSPData_struct * const DSPData = (DSPData_struct *)&aica_reg[0x3000];
InterruptInfo * const SCIEB = (InterruptInfo *)&aica_reg[SCIEB_addr];	// sound CPU: enable,
InterruptInfo * const SCIPD = (InterruptInfo *)&aica_reg[SCIPD_addr];	// pending,
InterruptInfo * const SCIRE = (InterruptInfo *)&aica_reg[SCIRE_addr];	// reset
InterruptInfo * const MCIEB = (InterruptInfo *)&aica_reg[MCIEB_addr];	// main CPU (SH-4)
InterruptInfo * const MCIPD = (InterruptInfo *)&aica_reg[MCIPD_addr];
InterruptInfo * const MCIRE = (InterruptInfo *)&aica_reg[MCIRE_addr];
DSP_OUT_VOL_REG const * const dsp_out_vol = (DSP_OUT_VOL_REG *)&aica_reg[0x2000];
std::deque<u8> midiSendBuffer;
AicaTimer timers[3];		// c_step / m_step: samples to the next count, and per count
int aica_schid = -1;

namespace {

constexpr int AICA_TICK = 4535;	// SH-4 cycles per 44.1 kHz sample
constexpr u32 SH4_IRQ_BIT = 1 << (holly_SPU_IRQ & 31);
void (*midiReceiver)(u8 data);

// --- interrupts ---

// sound CPU: the lowest pending enabled source sets the FIQ level (L, 3 bits from SCILV0-2;
// sources above 7 share bit 7)
void updateArmInterrupts()
{
	const u32 pending = SCIEB->full & SCIPD->full;
	u32 level = 0;
	if (pending) {
		const u32 bit = std::min<u32>(__builtin_ctz(pending), 7);
		level = ((CommonData->SCILV0 >> bit) & 1) | (((CommonData->SCILV1 >> bit) & 1) << 1)
				| (((CommonData->SCILV2 >> bit) & 1) << 2);
	}
	arm::interruptChange(pending, level);
}

// SH-4: Holly's SPU interrupt while any enabled source is pending
bool updateSh4Interrupts()
{
	if (MCIEB->full & MCIPD->full) {
		if ((SB_ISTEXT & SH4_IRQ_BIT) == 0)
			asic_RaiseInterrupt(holly_SPU_IRQ);
		return true;
	}
	if ((SB_ISTEXT & SH4_IRQ_BIT) != 0)
		asic_CancelInterrupt(holly_SPU_IRQ);
	return false;
}

// --- timers A, B, C: an 8-bit count every 2^TxCTL samples; the overflow interrupts ---
u32& timerReg(int i) { return *(u32 *)&aica_reg[TIMER_A + i * 4]; }

void stepTimers()
{
	for (int i = 0; i < 3; i++) {
		AicaTimer& t = timers[i];
		if (--t.c_step != 0)
			continue;
		t.c_step = t.m_step;
		u32& r = timerReg(i);
		const u8 count = (u8)(r + 1);
		r = (r & ~0xffu) | count;
		if (count == 0) {
			const u32 bit = 1 << (6 + i);	// TimerA/B/C
			SCIPD->full |= bit;
			MCIPD->full |= bit;
		}
	}
}
void timerControlWritten(int i)
{
	const u32 step = 1 << ((timerReg(i) >> 8) & 7);
	if (step != timers[i].m_step) {
		timers[i].m_step = step;
		timers[i].c_step = step;
	}
}
void resetTimer(int i)
{
	timers[i].m_step = 1 << ((timerReg(i) >> 8) & 7);
	timers[i].c_step = timers[i].m_step;
}

int sampleTick(int, int, int, void *)
{
	arm::run(1);	// the sound CPU's cycles for one sample, then timeStep()
	return AICA_TICK;
}

// --- internal DMA between sound RAM and the registers (not used by the game) ---
void internalDma()
{
	if (!CommonData->DEXE)
		return;
	const u32 ramAddr = ((CommonData->DMEA_hi << 16) | (CommonData->DMEA_lo << 2)) & ARAM_MASK;
	u32 regAddr = CommonData->DRGA << 2;
	if (CommonData->DGATE) {	// clear
		if (CommonData->DDIR)
			memset(&aica_ram[ramAddr], 0, std::min(CommonData->DLG, ARAM_SIZE - ramAddr) * 4);
		else
			for (u32 i = 0; i < CommonData->DLG; i++, regAddr += 4)
				writeAicaReg(regAddr, (u32)0);
	}
	else {
		const u32 len = std::min(CommonData->DLG, ARAM_SIZE - ramAddr);
		u32 w = ramAddr;
		if (CommonData->DDIR)
			for (u32 i = 0; i < len; i++, w += 4, regAddr += 4)
				*(u32 *)&aica_ram[w] = readAicaReg<u32>(regAddr);
		else
			for (u32 i = 0; i < len; i++, w += 4, regAddr += 4)
				writeAicaReg(regAddr, *(u32 *)&aica_ram[w]);
	}
	CommonData->DEXE = 0;
	MCIPD->DMA_END = 1;
	updateSh4Interrupts();
	SCIPD->DMA_END = 1;
	updateArmInterrupts();
}

void writeCommonReg8(u32 reg, u8 data)
{
	WriteMemArr(aica_reg, reg, data);
	if (reg == 0x2804 || reg == 0x2805) {	// DSP ring buffer
		dsp::state.RBL = (8192 << CommonData->RBL) - 1;
		dsp::state.RBP = (CommonData->RBP * 2048) & ARAM_MASK;
		dsp::state.dirty = true;
	}
	else if (reg == 0x280c) {	// MIDI output
		if (midiReceiver != nullptr)
			midiReceiver(data);
	}
}

} // namespace

// once per 44.1 kHz sample, after the sound CPU's slice
void timeStep()
{
	stepTimers();
	SCIPD->SAMPLE_DONE = 1;
	MCIPD->SAMPLE_DONE = 1;
	sgc::AICA_Sample();
	updateArmInterrupts();
	updateSh4Interrupts();
}

// interrupt, timer and DMA registers
template<typename T>
void writeTimerAndIntReg(u32 reg, T data)
{
	switch (reg) {
	case SCIEB_addr:
		SCIEB->full = data & 0x7ff;
		updateArmInterrupts();
		break;
	case SCIPD_addr:	// only the SCPU bit can be set (by either CPU)
		if (data & (1 << 5)) {
			SCIPD->SCPU = 1;
			updateArmInterrupts();
		}
		break;
	case SCIRE_addr:
		SCIPD->full &= ~data;
		updateArmInterrupts();
		break;
	case MCIEB_addr:
		MCIEB->full = data & 0x7ff;
		if (updateSh4Interrupts())
			arm::avoidRaceCondition();
		break;
	case MCIPD_addr:
		if (data & (1 << 5)) {
			MCIPD->SCPU = 1;
			if (updateSh4Interrupts())
				arm::avoidRaceCondition();
		}
		break;
	case MCIRE_addr:
		MCIPD->full &= ~data;
		updateSh4Interrupts();
		break;
	case TIMER_A: case TIMER_B: case TIMER_C:
		WriteMemArr(aica_reg, reg, data);
		timerControlWritten((reg - TIMER_A) / 4);
		break;
	case 0x288C:	// DEXE, DDIR, DLG
		WriteMemArr(aica_reg, reg, data);
		internalDma();
		break;
	default:
		WriteMemArr(aica_reg, reg, data);
		break;
	}
}
template void writeTimerAndIntReg<>(u32 reg, u8 data);
template void writeTimerAndIntReg<>(u32 reg, u16 data);
template void writeTimerAndIntReg<>(u32 reg, u32 data);

// register reads (both CPUs): the monitor registers are refreshed first; DSP TEMP / MEMS / MIXS
// are kept unpacked by the DSP and read back in halves
template<typename T>
T readRegInternal(u32 addr)
{
	addr &= 0x7FFF;
	if (addr >= 0x2800 && addr < 0x2818)
		sgc::ReadCommonReg(addr, sizeof(T) == 1);
	else if (addr >= 0x4000 && addr < 0x4580) {
		if (addr & 2)
			return 0;
		u32 v;
		if (addr < 0x4500) {	// TEMP / MEMS, 24 bits: low byte at +0, upper 16 at +4
			v = addr < 0x4400 ? dsp::state.TEMP[(addr - 0x4000) / 8] : dsp::state.MEMS[(addr - 0x4400) / 8];
			v = (addr & 4) ? (v >> 8) & 0xffff : v & 0xff;
		}
		else {	// MIXS, 20 bits: low 4 at +0, upper 16 at +4
			v = dsp::state.MIXS[(addr - 0x4500) / 8];
			v = (addr & 4) ? (v >> 4) & 0xffff : v & 0xf;
		}
		if constexpr (sizeof(T) == 1)
			v = (addr & 1) ? v >> 8 : v & 0xff;
		return v;
	}
	return ReadMemArr<T>(aica_reg, addr);
}
template u8 readRegInternal<u8>(u32 addr);
template u16 readRegInternal<u16>(u32 addr);
template u32 readRegInternal<u32>(u32 addr);

template<typename T>
void writeRegInternal(u32 addr, T data)
{
	constexpr size_t sz = sizeof(T);
	addr &= 0x7FFF;
	if (addr < 0x2000) {	// channels
		WriteMemArr(aica_reg, addr, data);
		sgc::WriteChannelReg(addr >> 7, addr & 0x7F, sz);
		return;
	}
	if (addr < 0x2800) {	// DSP output levels
		WriteMemArr(aica_reg, addr, data);
		return;
	}
	if (addr < 0x2818) {	// common registers
		writeCommonReg8(addr, data & 0xFF);
		if constexpr (sz == 2)
			writeCommonReg8(addr + 1, data >> 8);
		return;
	}
	if (addr >= 0x3000) {	// DSP
		if (addr & 2)
			return;
		if (addr >= 0x4000 && addr < 0x4580) {
			if (addr < 0x4500) {	// TEMP / MEMS (24-bit, sign extended)
				s32& v = addr < 0x4400 ? dsp::state.TEMP[(addr - 0x4000) / 8] : dsp::state.MEMS[(addr - 0x4400) / 8];
				if (addr & 4) {
					if constexpr (sz == 1) {
						if (addr & 1) v = (v & 0x0000ffff) | (((s32)data << 24) >> 8);
						else v = (v & 0xffff00ff) | ((data & 0xff) << 8);
					}
					else
						v = (v & 0xff) | (((s32)data << 16) >> 8);
				}
				else if (sz != 1 || (addr & 1) == 0)
					v = (v & ~0xff) | (data & 0xff);
			}
			else {	// MIXS (20-bit)
				s32& v = dsp::state.MIXS[(addr - 0x4500) / 8];
				if (addr & 4) {
					if constexpr (sz == 1) {
						if (addr & 1) v = (v & 0x00000fff) | (((s32)data << 24) >> 12);
						else v = (v & 0xfffff00f) | ((data & 0xff) << 4);
					}
					else
						v = (v & 0xf) | (((s32)data << 16) >> 12);
				}
				else if (sz != 1 || (addr & 1) == 0)
					v = (v & ~0xf) | (data & 0xf);
			}
			return;
		}
		WriteMemArr(aica_reg, addr, data);	// coefficients, addresses, program
		dsp::writeProg(addr);
		if constexpr (sz == 2)
			dsp::writeProg(addr + 1);
		return;
	}
	writeTimerAndIntReg(addr, data);
}
template void writeRegInternal<>(u32 addr, u8 data);
template void writeRegInternal<>(u32 addr, u16 data);
template void writeRegInternal<>(u32 addr, u32 data);

void initMem()
{
	memset(aica_reg, 0, sizeof(aica_reg));
	aica_ram[ARAM_SIZE - 1] = 1;
	aica_ram.zero();
	midiReceiver = nullptr;
}
void termMem() {}
void setMidiReceiver(void (*handler)(u8 data)) { midiReceiver = handler; }

void midiSend(u8 data)
{
	midiSendBuffer.push_back(data);
	SCIPD->MIDI_IN = 1;
	updateArmInterrupts();
	MCIPD->MIDI_IN = 1;
	updateSh4Interrupts();
}

void init()
{
	initMem();
	initRtc();
	sgc::init();
	if (aica_schid == -1)
		aica_schid = sh4_sched_register(0, &sampleTick);
	arm::init();
}

void reset(bool hard)
{
	if (hard) {
		initMem();
		sgc::term();
		sgc::init();
		sh4_sched_request(aica_schid, AICA_TICK);
	}
	for (int i = 0; i < 3; i++)
		resetTimer(i);
	resetRtc(hard);
	arm::reset();
}

void term()
{
	arm::term();
	sgc::term();
	termMem();
	sh4_sched_unregister(aica_schid);
	aica_schid = -1;
}

// --- the sound CPU's side ---
namespace arm {

bool aica_interr;	// an AICA interrupt is pending
u32 aica_reg_L;		// its level
bool e68k_out;		// the level encoder's output (the FIQ pin)
u32 e68k_reg_L;		// the level latched for the CPU to read (REG_L)
u32 e68k_reg_M;

// the 68000-style encoder latches a pending interrupt until the CPU acknowledges it (REG_M)
static void updateEncoder()
{
	if (!e68k_out && aica_interr) {
		e68k_out = true;
		e68k_reg_L = aica_reg_L;
		update_armintc();
	}
}

void interruptChange(u32 bits, u32 L)
{
	aica_interr = bits != 0;
	if (aica_interr)
		aica_reg_L = L;
	updateEncoder();
}

template<typename T>
T readReg(u32 addr)
{
	addr &= 0x7FFF;
	if (addr == REG_L)
		return (T)e68k_reg_L;
	if (addr == REG_M)
		return (T)e68k_reg_M;
	if (sizeof(T) == 4)
		return readRegInternal<u16>(addr);
	return readRegInternal<T>(addr);
}

template<typename T>
void writeReg(u32 addr, T data)
{
	addr &= 0x7FFF;
	if (addr == REG_L)
		return;	// read only
	if (addr == REG_M) {
		if (data & 1) {	// acknowledge
			e68k_out = false;
			updateEncoder();
			update_armintc();
		}
		return;
	}
	if (sizeof(T) == 4)
		writeRegInternal(addr, (u16)data);
	else
		writeRegInternal(addr, data);
}

template u8 readReg<u8>(u32 addr);
template u16 readReg<u16>(u32 addr);
template u32 readReg<u32>(u32 addr);
template void writeReg<>(u32 addr, u8 data);
template void writeReg<>(u32 addr, u16 data);
template void writeReg<>(u32 addr, u32 data);

} // namespace arm
} // namespace aica
