// VIRTUA NBA - RECOMP: SH-4 interpreter core (phase 2, milestone 6, step 2).
// Replaces Flycast's hw/sh4/interpr/sh4_interpreter.cpp, sh4_core_regs.cpp and sh4_cycles.cpp
// when VNBA_OWN_SH4 is on.
//
// The game runs as recompiled blocks (hw/sh4/aot/aot_executor.cpp, which derives from this
// class); this interpreter executes what has no block (a few BIOS paths, code the game writes at
// run time) and the delay slots of interpreted branches. It also owns:
//  - the register bank switch on SR.RB / SR.MD changes (UpdateSR) and the FPU bank switch on
//    FPSCR.FR changes (UpdateFPSCR), with the host's rounding / denormal mode following FPSCR;
//  - the per-timeslice system update (UpdateSystem_INTC): every 448 SH-4 cycles the scheduler
//    runs due events and pending interrupts are taken;
//  - the interpreter's cycle cost per instruction: issue cycles with a simple dual-issue model,
//    plus 2 cycles for the first 3 memory instructions after a reset (Flycast's counter is never
//    cleared otherwise; kept because the game was validated with this timing).
#include "types.h"
#include "hw/sh4/sh4_interpreter.h"
#include "hw/sh4/sh4_opcode_list.h"
#include "hw/sh4/sh4_core.h"
#include "hw/sh4/sh4_interrupts.h"
#include "hw/sh4/sh4_mem.h"
#include "hw/sh4/sh4_sched.h"
#include "hw/sh4/sh4_cache.h"
#include "hw/sh4/sh4_cycles.h"
#include "hw/sh4/modules/mmu.h"
#include "debug/gdb_server.h"
#include <cstdio>
#include <cstdlib>
#include <utility>
#if HOST_CPU != CPU_X86 && HOST_CPU != CPU_X64
#include <cfenv>
#endif

Sh4RCB *p_sh4rcb;
Sh4ICache icache;	// cache arrays (only their memory-mapped view and save state are used)
Sh4OCache ocache;
Sh4Interpreter *Sh4Interpreter::Instance;

// ---------------------------------------------------------------------------------------------
// Register banks and FPU mode
// ---------------------------------------------------------------------------------------------

// SR changed: swap R0-R7 with the other bank when the active bank changes (privileged mode with
// RB=1 uses bank 1). Returns true when an interrupt became acceptable.
bool UpdateSR()
{
	Sh4Context& c = Sh4cntx;
	// old_sr.RB is the bank in use (RB only counts in privileged mode)
	if (c.sr.MD ? c.old_sr.RB != c.sr.RB : c.old_sr.RB != 0)
		std::swap((u32 (&)[8])c.r, c.r_bank);
	c.old_sr.status = c.sr.status;
	c.old_sr.RB &= c.sr.MD;
	return SRdecode();
}

namespace {

u32 hostRounding = 0xff;
u32 hostDenormals = 0xff;

// round to nearest / towards zero, denormals kept / flushed, as FPSCR.RM / FPSCR.DN
void setHostFpuMode(u32 roundToZero, u32 denormalsToZero)
{
	if (hostRounding == roundToZero && hostDenormals == denormalsToZero)
		return;
	hostRounding = roundToZero;
	hostDenormals = denormalsToZero;
#if HOST_CPU == CPU_X86 || HOST_CPU == CPU_X64
	u32 mxcsr = 0x1f80;	// exceptions masked, round to nearest
	if (roundToZero == 1)
		mxcsr |= 3 << 13;
	if (denormalsToZero == 1)
		mxcsr |= 1 << 15;
	asm volatile("ldmxcsr %0" : : "m"(mxcsr));
#else
	std::fesetround(roundToZero == 1 ? FE_TOWARDZERO : FE_TONEAREST);
#endif
}

} // namespace

void DYNACALL Sh4Context::UpdateFPSCR(Sh4Context *ctx)
{
	// the exception cause bits are cleared by the next FPU instruction on the real chip; the
	// FPU instructions here do not set them, so a value written by the program is dropped
	ctx->fpscr.full &= ~0x3f000u;
	if (ctx->fpscr.FR != ctx->old_fpscr.FR)
		std::swap(ctx->xf, ctx->fr);
	ctx->old_fpscr = ctx->fpscr;
	setHostFpuMode(ctx->fpscr.RM, ctx->fpscr.DN);
}

void Sh4Context::restoreHostRoundingMode()
{
	hostRounding = hostDenormals = 0xff;
	setHostFpuMode(fpscr.RM, fpscr.DN);
}

void setDefaultRoundingMode()
{
	setHostFpuMode(0, 0);
}

// ---------------------------------------------------------------------------------------------
// Cycle cost of interpreted instructions
// ---------------------------------------------------------------------------------------------

int Sh4Cycles::countCycles(u16 op)
{
	const sh4_opcodelistentry *desc = OpDesc[op];
	// instruction groups (ex_type) that access memory
	static constexpr bool memoryGroup[45] = {
		false, false, true, true, false, true, true, true, false, false,
		false, false, true, false, false, false, false, true, true, true,
		false, false, true, true, false, true, false, true, false, true,
		false, true, false, true, false, true,
	};
	int cycles = 0;
	if (memoryGroup[desc->ex_type] && ++memOps < 4)
		cycles = mmu_enabled() ? 5 : 2;
	// two instructions of different units issue together (the second is free), except
	// "CO" instructions and two "EX"/"LS"/... of the same unit; two MT always pair
	if (lastUnit == CO || desc->unit == CO || (lastUnit == desc->unit && lastUnit != MT)) {
		lastUnit = desc->unit;
		cycles += desc->IssueCycles;
	}
	else
		lastUnit = CO;
	return cycles * cpuRatio;
}

// External bus access times (in 100 MHz bus cycles) of the NAOMI memory map, used by the cache
// model (sh4_cache.h); the cache is not emulated for this game, so they only matter if the
// program touches the cache arrays.
namespace {
int bySize(u32 size, int s1, int s2, int s4, int s32)
{
	switch (size) {
	case 1: return s1;
	case 2: return s2;
	case 4: return s4;
	default: return s32;
	}
}
}

int Sh4Cycles::readExternalAccessCycles(u32 addr, u32 size)
{
	if ((addr & 0xfc000000) == 0xe0000000)	// store queues
		return 0;
	addr &= 0x1fffffff;
	switch (addr >> 26)
	{
	case 0:
		if (addr < 0x00200000)	// BIOS ROM
			return bySize(size, 44, 63, 99, 618);
		if (addr < 0x00200000 + settings.platform.flash_size)	// SRAM
			return bySize(size, 41, 55, 83, 489);
		addr &= 0x01ffffff;
		if (addr >= 0x005f6800 && addr <= 0x005f69ff) return 5;		// system bus
		if (addr >= 0x005f6c00 && addr <= 0x005f6cff) return 22;	// Maple
		if (addr >= 0x005f7000 && addr <= 0x005f70ff) return 20;	// ROM board
		if (addr >= 0x005f7400 && addr <= 0x005f74ff) return 24;	// G1
		if (addr >= 0x005f7800 && addr <= 0x005f78ff) return 38;	// G2
		if (addr >= 0x005f7c00 && addr <= 0x005f7cff) return 24;	// PVR interface
		if (addr >= 0x005f8000 && addr <= 0x005f9fff) return 34;	// PVR / TA
		if (addr >= 0x00600000 && addr <= 0x006007ff) return 67;
		if (addr >= 0x00700000 && addr <= 0x00ffffff) return 40 * size / 4;	// sound chip
		if (addr >= 0x01000000 && addr <= 0x01ffffff) return bySize(size, 56, 56, 60, 84);
		break;
	case 1: return size == 32 ? 61 : 41;	// video RAM
	case 2: return 60;
	case 3: return 7;						// system RAM
	case 4:
		if (size != 32 && ((addr >= 0x11000000 && addr <= 0x11ffffff) || (addr >= 0x13000000 && addr <= 0x13ffffff)))
			return 61;
		break;
	case 5: return bySize(size, 56, 56, 60, 84);
	case 6: return 60;
	case 7: return 0;
	}
	return 60;
}

int Sh4Cycles::writeExternalAccessCycles(u32 addr, u32 size)
{
	if ((addr & 0xfc000000) == 0xe0000000)
		return 0;
	addr &= 0x1fffffff;
	switch (addr >> 26)
	{
	case 0:
		if (addr < 0x00200000)
			return 99;
		if (addr < 0x00200000 + settings.platform.flash_size)
			return 28;
		addr &= 0x01ffffff;
		if (addr >= 0x005f6800 && addr <= 0x005f69ff) return 5;
		if (addr >= 0x005f6c00 && addr <= 0x005f6cff) return 12;
		if (addr >= 0x005f7000 && addr <= 0x005f70ff) return 14;
		if (addr >= 0x005f7400 && addr <= 0x005f74ff) return 12;
		if (addr >= 0x005f7800 && addr <= 0x005f78ff) return 12;
		if (addr >= 0x005f7c00 && addr <= 0x005f7cff) return 12;
		if (addr >= 0x005f8000 && addr <= 0x005f9fff) return 14;
		if (addr >= 0x00600000 && addr <= 0x006007ff) return 44;
		if (addr >= 0x00700000 && addr <= 0x00ffffff) return 12 * size / 4;
		if (addr >= 0x01000000 && addr <= 0x01ffffff) return size == 32 ? 52 : 28;
		break;
	case 1: return size == 32 ? 38 : 12;
	case 2: return 12;
	case 3: return 4;
	case 4:
		if (size != 32) {
			if ((addr >= 0x10000000 && addr <= 0x107fffff) || (addr >= 0x12000000 && addr <= 0x127fffff))
				return 7;
			if ((addr >= 0x10800000 && addr <= 0x10ffffff) || (addr >= 0x12800000 && addr <= 0x12ffffff))
				return 9;
			if ((addr >= 0x11000000 && addr <= 0x11ffffff) || (addr >= 0x13000000 && addr <= 0x13ffffff))
				return 5;
		}
		break;
	case 5: return size == 32 ? 52 : 28;
	case 6: return 14;
	case 7: return 0;
	}
	return 14;
}

// ---------------------------------------------------------------------------------------------
// Interpreter
// ---------------------------------------------------------------------------------------------

void Sh4Interpreter::ExecuteOpcode(u16 op)
{
	if (ctx->sr.FD == 1 && OpDesc[op]->IsFloatingPoint())
		throw SH4ThrownException(ctx->pc - 2, Sh4Ex_FpuDisabled);
	OpPtr[op](ctx, op);
	sh4cycles.executeCycles(op);
}

u16 Sh4Interpreter::ReadNexOp()
{
	const u32 addr = ctx->pc;
	if (!mmu_enabled() && (addr & 1))
		throw SH4ThrownException(addr, Sh4Ex_AddressErrorRead);
	ctx->pc = addr + 2;
	return IReadMem16(addr);
}

void Sh4Interpreter::ExecuteDelayslot()
{
	try {
		ExecuteOpcode(ReadNexOp());
	} catch (SH4ThrownException& ex) {
		AdjustDelaySlotException(ex);	// reported at the branch, as a slot exception
		throw ex;
	} catch (const debugger::Stop& e) {
		ctx->pc -= 2;
		throw e;
	}
}

// RTE's delay slot runs with SR already restored from SSR
void Sh4Interpreter::ExecuteDelayslot_RTE()
{
	try {
		const u16 op = ReadNexOp();
		ctx->sr.setFull(ctx->ssr);
		ExecuteOpcode(op);
	} catch (const SH4ThrownException&) {
		throw FlycastException("Fatal: SH-4 exception in an RTE delay slot");
	} catch (const debugger::Stop& e) {
		ctx->pc -= 2;
		throw e;
	}
}

void Sh4Interpreter::Run()
{
	Instance = this;
	ctx->restoreHostRoundingMode();
	try {
		do {
			try {
				do {
					do
						ExecuteOpcode(ReadNexOp());
					while (ctx->cycle_counter > 0);
					ctx->cycle_counter += SH4_TIMESLICE;
					UpdateSystem_INTC();
				} while (ctx->CpuRunning);
			} catch (const SH4ThrownException& ex) {
				Do_Exception(ex.epc, ex.expEvn);
				sh4cycles.addCycles(5 * CPU_RATIO);	// pipeline drain
			}
		} while (ctx->CpuRunning);
	} catch (const debugger::Stop&) {
	}
	ctx->CpuRunning = false;
	Instance = nullptr;
}

void Sh4Interpreter::Step()
{
	Instance = this;
	ctx->restoreHostRoundingMode();
	try {
		ExecuteOpcode(ReadNexOp());
	} catch (const SH4ThrownException& ex) {
		Do_Exception(ex.epc, ex.expEvn);
		sh4cycles.addCycles(5 * CPU_RATIO);
	} catch (const debugger::Stop&) {
	}
	Instance = nullptr;
}

void Sh4Interpreter::Start()
{
	ctx->CpuRunning = true;
}

void Sh4Interpreter::Stop()
{
	ctx->CpuRunning = false;
	ctx->cycle_counter = 0;
}

bool Sh4Interpreter::IsCpuRunning()
{
	return ctx->CpuRunning;
}

void Sh4Interpreter::Init()
{
	ctx = &p_sh4rcb->cntx;
	memset(ctx, 0, sizeof(*ctx));
	sh4cycles.init(ctx);
	icache.init(ctx);
	ocache.init(ctx);
}

void Sh4Interpreter::Term()
{
	Stop();
}

// Power-on / reset state: PC 0xA0000000, privileged mode with bank 1, interrupts blocked,
// FPSCR 0x00040001 (denormals to zero, round to zero)
void Sh4Interpreter::Reset(bool hard)
{
	ctx = &p_sh4rcb->cntx;
	verify(!ctx->CpuRunning);
	if (hard) {
		sh4cycles.init(ctx);
		icache.init(ctx);
		ocache.init(ctx);
		const int schedNext = ctx->sh4_sched_next;	// owned by the scheduler
		memset(ctx, 0, sizeof(*ctx));
		ctx->sh4_sched_next = schedNext;
	}
	ctx->pc = 0xA0000000;
	memset(ctx->r, 0, sizeof(ctx->r));
	memset(ctx->r_bank, 0, sizeof(ctx->r_bank));
	ctx->gbr = ctx->ssr = ctx->spc = ctx->sgr = ctx->dbr = ctx->vbr = 0;
	ctx->mac.full = ctx->pr = ctx->fpul = 0;
	ctx->sr.setFull(0x700000F0);
	ctx->old_sr.status = ctx->sr.status;
	UpdateSR();
	ctx->fpscr.full = 0x00040001;
	ctx->old_fpscr = ctx->fpscr;
	icache.Reset(hard);
	ocache.Reset(hard);
	sh4cycles.reset();
	ctx->cycle_counter = SH4_TIMESLICE;
}

Sh4Executor *Get_Sh4Interpreter()
{
	return new Sh4Interpreter();
}

// ---------------------------------------------------------------------------------------------
// Once per timeslice: scheduler and interrupts
// ---------------------------------------------------------------------------------------------
namespace {

// Diagnostics (phase 1): VNBA_SLICE_TRACE=<file> logs PC / registers per timeslice,
// VNBA_SLICE_DIGEST=<file> a digest every 4096 timeslices with a RAM hash;
// VNBA_RAM_DUMP_AT=<n> + VNBA_RAM_DUMP_FILE dumps the RAM at timeslice n.
struct SliceTrace
{
	FILE *file = nullptr;
	bool digestMode = false;
	u64 count = 0;
	u32 digest = 2166136261u;
	long long dumpAt = -1;
	u64 slices = 0;

	SliceTrace() {
		if (const char *p = getenv("VNBA_SLICE_TRACE"))
			file = fopen(p, "w");
		else if (const char *p = getenv("VNBA_SLICE_DIGEST")) {
			file = fopen(p, "w");
			digestMode = true;
		}
		if (const char *p = getenv("VNBA_RAM_DUMP_AT"))
			dumpAt = atoll(p);
	}

	void slice()
	{
		if (file != nullptr)
		{
			const Sh4Context& c = Sh4cntx;
			u32 h = 2166136261u;
			for (int i = 0; i < 16; i++)
				h = (h ^ c.r[i]) * 16777619u;
			const u32 vals[] = { c.pc, (u32)c.cycle_counter, (u32)c.sh4_sched_next, h, c.sr.getFull(), c.pr };
			if (!digestMode)
				fprintf(file, "%llu pc=%08x cc=%d sched=%d h=%08x sr=%08x pr=%08x\n", (unsigned long long)count,
						vals[0], (int)vals[1], (int)vals[2], vals[3], vals[4], vals[5]);
			else {
				for (u32 v : vals)
					digest = (digest ^ v) * 16777619u;
				if ((count & 4095) == 4095) {
					u64 rh = 1469598103934665603ull;
					const u64 *ram = (const u64 *)&mem_b[0];
					for (u32 i = 0; i < RAM_SIZE / 8; i++)
						rh = (rh ^ ram[i]) * 1099511628211ull;
					fprintf(file, "%llu regs=%08x ram=%016llx pc=%08x\n", (unsigned long long)count, digest,
							(unsigned long long)rh, c.pc);
					fflush(file);
				}
			}
			count++;
		}
		if (dumpAt >= 0 && (long long)slices++ == dumpAt)
			if (FILE *f = fopen(getenv("VNBA_RAM_DUMP_FILE"), "wb")) {
				fwrite(&mem_b[0], 1, RAM_SIZE, f);
				fclose(f);
			}
	}
};

} // namespace

int UpdateSystem_INTC()
{
	static SliceTrace trace;
	trace.slice();
	Sh4cntx.sh4_sched_next -= SH4_TIMESLICE;
	if (Sh4cntx.sh4_sched_next < 0)
		sh4_sched_tick(SH4_TIMESLICE);
	return Sh4cntx.interrupt_pend ? UpdateINTC() : 0;
}
