// VIRTUA NBA - RECOMP: the AICA's sound CPU on the own ARM7 interpreter (phase 2, milestone 4).
//
// Replaces Flycast's ARM7 (core/hw/arm7/arm7.cpp, its recompiler and interpreter) behind the
// same interface (aica::arm), so the AICA, the interrupt glue and the save states are
// unchanged. Timing as Flycast's ARM interpreter: the CPU runs ARM_CYCLES_PER_SAMPLE cycles per
// 44.1 kHz sample, an instruction at a time, taking the FIQ between instructions.
#include "vnba_arm7_core.h"
#include "hw/arm7/arm7.h"
#include "hw/arm7/arm_mem.h"
#include "hw/aica/aica.h"
#include "hw/aica/aica_if.h"
#include <cstring>

namespace aica::arm {

alignas(8) reg_pair arm_Reg[RN_ARM_REG_COUNT];
bool armIrqEnable;
bool armFiqEnable;
int armMode;
bool Arm7Enabled = false;
int arm7ClockTicks;

namespace {

// the sound CPU's view: sound RAM, then the AICA registers (arm_mem.h)
struct AicaBus {
	u32 fetch(u32 addr) { return *(u32 *)&aica_ram[addr & ARAM_MASK]; }
	u8 read8(u32 addr) { return readMem<u8>(addr); }
	u16 read16(u32 addr) { return readMem<u16>(addr); }
	u32 read32(u32 addr) { return readMem<u32>(addr); }
	void write8(u32 addr, u8 v) { writeMem<u8>(addr, v); }
	void write16(u32 addr, u16 v) { writeMem<u16>(addr, v); }
	void write32(u32 addr, u32 v) { writeMem<u32>(addr, v); }
};
AicaBus bus;
vnba::arm7::Core<AicaBus> core(arm_Reg, { &armIrqEnable, &armFiqEnable, &armMode, &Arm7Enabled, &e68k_out }, &bus);

void runCycles(u32 cycles)
{
	if (!Arm7Enabled)
		return;
	arm7ClockTicks -= cycles;
	while (arm7ClockTicks < 0) {
		if (arm_Reg[INTR_PEND].I)
			core.fiq();
		arm7ClockTicks += core.step();
	}
}

} // namespace

void run(u32 samples)
{
	for (u32 i = 0; i < samples; i++) {
		runCycles(ARM_CYCLES_PER_SAMPLE);
		timeStep();
	}
}

// the SH-4 just raised an interrupt for the ARM: let it answer soon
void avoidRaceCondition()
{
	arm7ClockTicks = std::min(arm7ClockTicks, -50);
}

void reset()
{
	INFO_LOG(AICA_ARM, "AICA ARM Reset (VNBA)");
	aica_interr = false;
	aica_reg_L = 0;
	e68k_out = false;
	e68k_reg_L = 0;
	e68k_reg_M = 0;
	Arm7Enabled = false;
	memset(arm_Reg, 0, sizeof(arm_Reg));
	// supervisor mode, IRQ enabled, FIQ disabled, at address 0
	armMode = 0x13;
	arm_Reg[13].I = 0x03007F00;
	arm_Reg[R13_IRQ].I = 0x03007FA0;
	arm_Reg[R13_SVC].I = 0x03007FE0;
	armIrqEnable = true;
	armFiqEnable = false;
	update_armintc();
	arm_Reg[RN_PSR_FLAGS].FLG.NZCV = 0;
	arm_Reg[RN_CPSR].I = 0x40;
	CPUUpdateCPSR();
	arm_Reg[R15_ARM_NEXT].I = 0;
	arm_Reg[15].I = 4;
}

void init() { reset(); }
void term() {}

void enable(bool enabled)
{
	if (!Arm7Enabled && enabled)
		reset();
	Arm7Enabled = enabled;
}

void CPUFiq() { core.fiq(); }
void CPUUpdateCPSR() { core.updateCpsr(); }
void update_armintc() { core.updateInterruptLine(); }

namespace recompiler {
void flush() {}	// no code cache
}

} // namespace aica::arm
