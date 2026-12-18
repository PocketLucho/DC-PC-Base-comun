// VIRTUA NBA - RECOMP: own SH-4 timer unit (phase 2, milestone 2).
// Replaces Flycast's modules/tmu.cpp when VNBA_OWN_BOARD is on.
//
// Three 32-bit down counters clocked from the peripheral clock (CPU clock / 4) through a
// prescaler of 4..1024. Counters are not ticked: each running channel keeps a "base" so that
//   TCNT = base - (cpu_cycles_now >> shift)
// and an underflow is scheduled with the SH-4 scheduler when TCNT would reach -1. On underflow
// TCR.UNF is set, the TUNI interrupt is requested and TCNT reloads from TCOR.
// The game uses channel 0 (polls TCNT0 for timing); all three are implemented.
// Save states keep Flycast's layout.
#include "types.h"
#include "hw/sh4/sh4_sched.h"
#include "hw/sh4/sh4_interrupts.h"
#include "hw/sh4/sh4_mmr.h"
#include "hw/sh4/modules/modules.h"
#include "serialize.h"
#include <algorithm>

TMURegisters tmu;
int tmu_sched[3];

namespace {

constexpr u16 TCR_UNF = 0x0100;		// underflow flag
constexpr u16 TCR_UNIE = 0x0020;	// underflow interrupt enable
constexpr InterruptID kTuni[3] = { sh4_TMU0_TUNI0, sh4_TMU1_TUNI1, sh4_TMU2_TUNI2 };

struct Channel {
	u32 shift = 0;		// log2(CPU cycles per count)
	u64 running = 0;	// all ones when counting, 0 when stopped (masks the elapsed time)
	u32 mode = 0xffff;	// last prescaler mode applied (TCR & 7)
	s64 base = 0;
};
Channel ch[3];

u64 cyclesNow() { return sh4_sched_now64() + SH4_TIMESLICE - p_sh4rcb->cntx.cycle_counter; }
s64 elapsed(int c) { return (cyclesNow() >> ch[c].shift) & ch[c].running; }
s64 counter(int c) { return ch[c].base - elapsed(c); }

void schedule(int c)
{
	if (ch[c].running) {
		const s64 cycles = std::clamp<s64>(counter(c) << ch[c].shift, 0, SH4_MAIN_CLOCK);
		sh4_sched_request(tmu_sched[c], (int)cycles);
	}
	else
		sh4_sched_request(tmu_sched[c], -1);
}

void setCounter(int c, s64 value)
{
	ch[c].base = value + elapsed(c);
	schedule(c);
}

u32 underflow(int c, s64 value)	// value < 0: how far past zero
{
	TMU_TCR(c) |= TCR_UNF;
	InterruptPend(kTuni[c], true);
	const s64 reloaded = std::max<s64>((s64)TMU_TCOR(c) + value, 0);
	setCounter(c, reloaded);
	return (u32)reloaded;
}

void setRunning(int c, bool on)
{
	const s64 value = counter(c);
	ch[c].running = on ? ~0ull : 0;
	setCounter(c, value);
}

void applyTcr(int c)
{
	InterruptPend(kTuni[c], TMU_TCR(c) & TCR_UNF);
	InterruptMask(kTuni[c], TMU_TCR(c) & TCR_UNIE);
	const u32 mode = TMU_TCR(c) & 7;
	if (mode == ch[c].mode)
		return;
	ch[c].mode = mode;
	const s64 value = counter(c);
	if (mode <= 4)
		ch[c].shift = 2 + 2 * mode + 2;	// P clock = CPU / 4; prescaler 4, 16, 64, 256, 1024
	else
		WARN_LOG(SH4, "TMU%d: unsupported clock source %d", c, mode);	// RTC / external: not wired on NAOMI
	setCounter(c, value);
}

template<int C> u32 readTcnt(u32)
{
	const s64 v = counter(C);
	return v < 0 ? underflow(C, v) : (u32)v;
}
template<int C> void writeTcnt(u32, u32 data) { setCounter(C, data); }
template<int C> void writeTcr(u32, u16 data)
{
	TMU_TCR(C) = data & (C == 2 ? 0x03ff : 0x013f);
	applyTcr(C);
}
void writeTstr(u32, u8 data)
{
	TMU_TSTR = data & 7;
	for (int c = 0; c < 3; c++)
		setRunning(c, data & (1 << c));
}
u32 readTcpr2(u32) { return 0; }	// input capture: not used on NAOMI
void writeTcpr2(u32, u32) {}

int onSchedule(int c, int, int, void *)
{
	if (ch[c].running) {
		const s64 v = counter(c);
		if (v < 0)
			underflow(c, v);
		else
			setCounter(c, v);
	}
	return 0;	// rescheduled by setCounter when needed
}

} // namespace

void TMURegisters::init()
{
	super::init();
	setRW<TMU_TOCR_addr, u8, 1>();
	setWriteHandler<TMU_TSTR_addr>(writeTstr);
	setRW<TMU_TCOR0_addr>();
	setHandlers<TMU_TCNT0_addr>(readTcnt<0>, writeTcnt<0>);
	setWriteHandler<TMU_TCR0_addr>(writeTcr<0>);
	setRW<TMU_TCOR1_addr>();
	setHandlers<TMU_TCNT1_addr>(readTcnt<1>, writeTcnt<1>);
	setWriteHandler<TMU_TCR1_addr>(writeTcr<1>);
	setRW<TMU_TCOR2_addr>();
	setHandlers<TMU_TCNT2_addr>(readTcnt<2>, writeTcnt<2>);
	setWriteHandler<TMU_TCR2_addr>(writeTcr<2>);
	setHandlers<TMU_TCPR2_addr>(readTcpr2, writeTcpr2);
	for (int c = 0; c < 3; c++)
		tmu_sched[c] = sh4_sched_register(c, onSchedule);
	reset();
}

void TMURegisters::reset()
{
	super::reset();
	for (Channel& c : ch)
		c = Channel{};
	TMU_TCOR(0) = TMU_TCOR(1) = TMU_TCOR(2) = 0xffffffff;
	for (int c = 0; c < 3; c++)
		applyTcr(c);
	writeTstr(0, 0);
	for (int c = 0; c < 3; c++)
		setCounter(c, 0xffffffff);
}

void TMURegisters::term()
{
	super::term();
	for (int& id : tmu_sched) {
		sh4_sched_unregister(id);
		id = -1;
	}
}

// Layout: u32 shift[3], u64 mask[3], u32 old_mode[3], s64 base[3], then the 3 scheduler entries
void TMURegisters::serialize(Serializer& ser)
{
	for (const Channel& c : ch) ser << c.shift;
	for (const Channel& c : ch) ser << c.running;
	for (const Channel& c : ch) ser << c.mode;
	for (const Channel& c : ch) ser << c.base;
	for (int id : tmu_sched)
		sh4_sched_serialize(ser, id);
}

void TMURegisters::deserialize(Deserializer& deser)
{
	for (Channel& c : ch) deser >> c.shift;
	deser.skip(sizeof(u32) * 3, Deserializer::V58);
	for (Channel& c : ch) deser >> c.running;
	for (Channel& c : ch) deser >> c.mode;
	deser.skip(sizeof(u32) * 3, Deserializer::V58);
	for (Channel& c : ch) deser >> c.base;
	if (deser.version() >= Deserializer::V58)
		for (int id : tmu_sched)
			sh4_sched_deserialize(deser, id);
}
