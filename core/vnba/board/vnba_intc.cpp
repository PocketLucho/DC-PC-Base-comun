// VIRTUA NBA - RECOMP: own SH-4 interrupt controller (phase 2, milestone 2).
// Replaces Flycast's sh4_interrupts.cpp + modules/intc.cpp when VNBA_OWN_BOARD is on.
//
// Model: every interrupt source has a "pending" and an "enabled" bit, and a priority level
// read from the IPR registers (IRL 9/11/13 have the fixed levels 13/11/9... encoded as 0x0246).
// The CPU takes the most urgent source whose level is above SR.IMASK, unless SR.BL is set.
// Among sources with the same level, the one with the higher source number goes first.
//
// Sh4cntx.interrupt_pend only has to be non-zero when an interrupt can be taken: the AOT
// code, the interpreter and the dynarec test it and then call UpdateINTC().
//
// Save states keep the layout of Flycast's tables, so existing states and boot snapshots load.
#include "types.h"
#include "hw/sh4/sh4_interrupts.h"
#include "hw/sh4/sh4_core.h"
#include "hw/sh4/sh4_mmr.h"
#include "hw/sh4/modules/modules.h"
#include "debug/gdb_server.h"
#include "serialize.h"
#include <cassert>

INTCRegisters intc;

namespace {

// Exception code and priority field of every source (order of InterruptID)
struct Source { Sh4ExceptionCode code; int ipr; int shift; };	// ipr: -1 fixed IRL, 0 IPRA, 1 IPRB, 2 IPRC
constexpr Source kSources[sh4_INT_ID_COUNT] = {
	{ Sh4Ex_ExtInterrupt9, -1, 0 }, { Sh4Ex_ExtInterruptB, -1, 4 }, { Sh4Ex_ExtInterruptD, -1, 8 },
	{ Sh4Ex_HUDI, 2, 0 }, { Sh4Ex_GPIO, 2, 12 },
	{ Sh4Ex_DMAC_DTME0, 2, 8 }, { Sh4Ex_DMAC_DTME1, 2, 8 }, { Sh4Ex_DMAC_DTME2, 2, 8 }, { Sh4Ex_DMAC_DTME3, 2, 8 }, { Sh4Ex_DMAC_DMAE, 2, 8 },
	{ Sh4Ex_TMU0, 0, 12 }, { Sh4Ex_TMU1, 0, 8 }, { Sh4Ex_TMU2, 0, 4 }, { Sh4Ex_TMU2_TICPI2, 0, 4 },
	{ Sh4Ex_RTC_ATI, 0, 0 }, { Sh4Ex_RTC_PRI, 0, 0 }, { Sh4Ex_RTC_CUI, 0, 0 },
	{ Sh4Ex_SCI_ERI, 1, 4 }, { Sh4Ex_SCI_RXI, 1, 4 }, { Sh4Ex_SCI_TXI, 1, 4 }, { Sh4Ex_SCI_TEI, 1, 4 },
	{ Sh4Ex_SCIF_ERI, 2, 4 }, { Sh4Ex_SCIF_RXI, 2, 4 }, { Sh4Ex_SCIF_BRI, 2, 4 }, { Sh4Ex_SCIF_TXI, 2, 4 },
	{ Sh4Ex_WDT, 1, 12 }, { Sh4Ex_REF_RCMI, 1, 8 }, { Sh4Ex_REF_ROVI, 0, 8 },
};
constexpr u16 kIrlLevels = 0x0246;	// IRL9 = 6, IRL11 = 4, IRL13 = 2 (as the Holly wires them)

u32 pending;		// bit = InterruptID
u32 enabled = ~0u;	// bit = InterruptID
u8 level[sh4_INT_ID_COUNT];
int best = -1;		// source to take next, -1 = none

int levelOf(int src)
{
	const Source& s = kSources[src];
	const u16 reg = s.ipr < 0 ? kIrlLevels : s.ipr == 0 ? INTC_IPRA.reg_data : s.ipr == 1 ? INTC_IPRB.reg_data : INTC_IPRC.reg_data;
	return (reg >> s.shift) & 0xf;
}

void readLevels()
{
	for (int i = 0; i < sh4_INT_ID_COUNT; i++)
		level[i] = (u8)levelOf(i);
}

// Which source would be taken now, and publish it to the CPU core
void evaluate()
{
	best = -1;
	if (!Sh4cntx.sr.BL) {
		const int imask = Sh4cntx.sr.IMASK;
		int bestLevel = imask;
		for (u32 req = pending & enabled; req != 0; req &= req - 1) {
			const int src = __builtin_ctz(req);
			// strictly above IMASK; same level: the higher source number wins
			if (level[src] > bestLevel || (level[src] == bestLevel && best >= 0 && src > best)) {
				bestLevel = level[src];
				best = src;
			}
		}
	}
	Sh4cntx.interrupt_pend = best >= 0 ? 1u << best : 0;
}

void takeInterrupt(Sh4ExceptionCode code)
{
	CCN_INTEVT = code;
	Sh4cntx.ssr = Sh4cntx.sr.getFull();
	Sh4cntx.spc = Sh4cntx.pc;
	Sh4cntx.sgr = Sh4cntx.r[15];
	Sh4cntx.sr.BL = 1;
	Sh4cntx.sr.MD = 1;
	Sh4cntx.sr.RB = 1;
	UpdateSR();	// also re-evaluates (BL is set now: nothing more is taken)
	Sh4cntx.pc = Sh4cntx.vbr + 0x600;
	debugger::subroutineCall();
}

// ---- Flycast's sorted-table representation, only for save states
struct SortedTables {
	Sh4ExceptionCode envId[32] {};
	u32 bit[32] {};
	u32 levelBit[16] {};
};
SortedTables sortedTables()
{
	SortedTables t;
	int n = 0;
	for (int lv = 0; lv < 16; lv++) {
		for (int src = 0; src < sh4_INT_ID_COUNT; src++)
			if (level[src] == lv) {
				t.envId[n] = kSources[src].code;
				t.bit[src] = 1u << n;
				n++;
			}
		t.levelBit[lv] = (1u << n) - 1;
	}
	return t;
}

template<int Ipr>
void writeIpr(u32, u16 data)
{
	u16& reg = Ipr == 0 ? INTC_IPRA.reg_data : Ipr == 1 ? INTC_IPRB.reg_data : INTC_IPRC.reg_data;
	if (reg == data)
		return;
	reg = data;
	readLevels();
	evaluate();
}
u16 readIprd(u32) { return 0; }

} // namespace

void SetInterruptPend(InterruptID id) { pending |= 1u << id; evaluate(); }
void ResetInterruptPend(InterruptID id) { pending &= ~(1u << id); evaluate(); }
void SetInterruptMask(InterruptID id) { enabled |= 1u << id; evaluate(); }
void ResetInterruptMask(InterruptID id) { enabled &= ~(1u << id); evaluate(); }

void SIIDRebuild()
{
	readLevels();
	evaluate();
}

bool SRdecode()	// SR changed (IMASK / BL)
{
	evaluate();
	return Sh4cntx.interrupt_pend != 0;
}

int UpdateINTC()
{
	if (Sh4cntx.interrupt_pend == 0)
		return 0;
	evaluate();	// cheap, and robust after a state load restored the CPU context
	if (best < 0)
		return 0;
	takeInterrupt(kSources[best].code);
	return 1;
}

void Do_Exception(u32 epc, Sh4ExceptionCode code)
{
	assert((code >= Sh4Ex_TlbMissRead && code <= Sh4Ex_SlotIllegalInstr)
			|| code == Sh4Ex_FpuDisabled || code == Sh4Ex_SlotFpuDisabled || code == Sh4Ex_UserBreak);
	if (Sh4cntx.sr.BL != 0)
		throw FlycastException("Fatal: SH4 exception when blocked");
	CCN_EXPEVT = code;
	Sh4cntx.ssr = Sh4cntx.sr.getFull();
	Sh4cntx.spc = epc;
	Sh4cntx.sgr = Sh4cntx.r[15];
	Sh4cntx.sr.BL = 1;
	Sh4cntx.sr.MD = 1;
	Sh4cntx.sr.RB = 1;
	UpdateSR();
	Sh4cntx.pc = Sh4cntx.vbr + (code == Sh4Ex_TlbMissRead || code == Sh4Ex_TlbMissWrite ? 0x400 : 0x100);
	debugger::subroutineCall();
}

void interrupts_init() {}
void interrupts_term() {}
void interrupts_reset()
{
	pending = 0;
	enabled = ~0u;
	readLevels();
	evaluate();
}

void interrupts_serialize(Serializer& ser)
{
	const SortedTables t = sortedTables();
	u32 vpend = 0, vmask = 0;
	for (int src = 0; src < sh4_INT_ID_COUNT; src++) {
		if (pending & (1u << src)) vpend |= t.bit[src];
		if (enabled & (1u << src)) vmask |= t.bit[src];
	}
	const u32 decoded = Sh4cntx.sr.BL ? 0 : ~t.levelBit[Sh4cntx.sr.IMASK];
	ser << t.envId;
	ser << t.bit;
	ser << t.levelBit;
	ser << vpend;
	ser << vmask;
	ser << decoded;
}

void interrupts_deserialize(Deserializer& deser)
{
	SortedTables t;
	u32 vpend, vmask, decoded;
	deser >> t.envId;
	deser >> t.bit;
	deser >> t.levelBit;
	deser >> vpend;
	deser >> vmask;
	deser >> decoded;
	pending = 0;
	enabled = 0;
	for (int src = 0; src < sh4_INT_ID_COUNT; src++) {
		if (vpend & t.bit[src]) pending |= 1u << src;
		if (vmask & t.bit[src]) enabled |= 1u << src;
		// level from the sorted position (independent of the order the IPR registers are restored in)
		const int pos = t.bit[src] ? __builtin_ctz(t.bit[src]) : 0;
		int lv = 0;
		while (lv < 15 && !(t.levelBit[lv] & (1u << pos))) lv++;
		level[src] = (u8)lv;
	}
	evaluate();
}

// ---------------------------------------------------------------- INTC register bank
void INTCRegisters::init()
{
	super::init();
	setRW<INTC_ICR_addr, u16, 0x4380>();
	setWriteHandler<INTC_IPRA_addr>(writeIpr<0>);
	setWriteHandler<INTC_IPRB_addr>(writeIpr<1>);
	setWriteHandler<INTC_IPRC_addr>(writeIpr<2>);
	setReadOnly<INTC_IPRD_addr>(readIprd);
	interrupts_init();
	reset();
}

void INTCRegisters::reset()
{
	super::reset();
	interrupts_reset();
}

void INTCRegisters::term()
{
	super::term();
	interrupts_term();
}
