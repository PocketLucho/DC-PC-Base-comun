// Differential fuzzer for the SH-4 instruction semantics (phase 2, milestone 6).
// Built twice by run.sh: with Flycast's handlers (interpr/sh4_opcodes.cpp + sh4_fpu.cpp) and with
// the project's own (core/vnba/cpu/vnba_sh4_isa.cpp). Both builds run the same random cases and
// print one line per case: a digest of the CPU state and of every memory access / side effect.
// run.sh compares the two outputs; "sh4_fuzz <seed> <count> <case>" prints one case in detail.
//
// Each case: random registers (integer, FPU banks, SR/FPSCR mode bits, PC), one random
// instruction; memory reads return a hash of the address, delay slots fetch a random instruction.
#include "types.h"
#include "hw/sh4/sh4_core.h"
#include "hw/sh4/sh4_if.h"
#include "hw/sh4/sh4_mem.h"
#include "hw/sh4/sh4_mmr.h"
#include "hw/sh4/sh4_interpreter.h"
#include "hw/sh4/sh4_interrupts.h"
#include "hw/sh4/sh4_opcode_list.h"
#include "hw/sh4/modules/mmu.h"
#include "hw/sh4/interpr/sh4_opcodes.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

// ---- stubs for what the handlers call ----
void GenericLog(LogTypes::LOG_LEVELS, LogTypes::LOG_TYPE, const char *, int, const char *, ...) {}
void fatal_error(const char *, ...) { printf("FATAL\n"); exit(2); }
void os_DebugBreak() { exit(3); }
namespace debugger {
void subroutineCall() {}
void subroutineReturn() {}
void debugTrap(u32) {}
}

static u64 digest;
static bool verbose;
static void mix(u64 v)
{
	digest = (digest ^ v) * 1099511628211ull;
}
static void event(const char *what, u64 a = 0, u64 b = 0, u64 c = 0)
{
	mix(std::hash<std::string>()(what));
	mix(a); mix(b); mix(c);
	if (verbose)
		printf("  %s %llx %llx %llx\n", what, (unsigned long long)a, (unsigned long long)b, (unsigned long long)c);
}

static u64 hashAddr(u32 a)
{
	u64 h = 0x9e3779b97f4a7c15ull * (a + 0x1234567);
	h ^= h >> 29;
	h *= 0xbf58476d1ce4e5b9ull;
	return h ^ (h >> 32);
}
static u8 DYNACALL rd8(u32 a) { event("r8", a); return (u8)hashAddr(a); }
static u16 DYNACALL rd16(u32 a) { event("r16", a); return (u16)hashAddr(a); }
static u32 DYNACALL rd32(u32 a) { event("r32", a); return (u32)hashAddr(a); }
static u64 DYNACALL rd64(u32 a) { event("r64", a); return hashAddr(a); }
static u16 delayOp;
static int fetches;
// the delay slot instruction, then nops (a branch in a delay slot would recurse forever)
static u16 DYNACALL ird16(u32 a) { event("ifetch", a); return fetches++ == 0 ? delayOp : 0x0009; }
static void DYNACALL wr8(u32 a, u8 v) { event("w8", a, v); }
static void DYNACALL wr16(u32 a, u16 v) { event("w16", a, v); }
static void DYNACALL wr32(u32 a, u32 v) { event("w32", a, v); }
static void DYNACALL wr64(u32 a, u64 v) { event("w64", a, v); }
ReadMem8Func ReadMem8 = rd8;
ReadMem16Func ReadMem16 = rd16;
ReadMem16Func IReadMem16 = ird16;
ReadMem32Func ReadMem32 = rd32;
ReadMem64Func ReadMem64 = rd64;
WriteMem8Func WriteMem8 = wr8;
WriteMem16Func WriteMem16 = wr16;
WriteMem32Func WriteMem32 = wr32;
WriteMem64Func WriteMem64 = wr64;

static u32 intcCalls;
int UpdateSystem_INTC() { event("intc_tick"); return (++intcCalls % 7) == 0; }
int UpdateINTC() { event("update_intc"); return 0; }
bool SRdecode() { event("srdecode", Sh4cntx.sr.status); return (Sh4cntx.sr.status & 1) != 0; }
void Do_Exception(u32 epc, Sh4ExceptionCode code) { event("exception", epc, code); }
static void DYNACALL sqWrite(u32 addr, Sh4Context *) { event("sq", addr); }

u32 CCN[18];
TLB_Entry UTLB[64];
bool UTLB_Sync(u32 i) { event("utlb", i, UTLB[i].Data.reg_data, UTLB[i].Address.reg_data); return true; }

// p_sh4rcb: defined in sh4_core_regs.cpp

// ---- the handler table (same construction as Flycast's BuildOpcodeTables) ----
#define Mask_n_m 0xF00F
#define Mask_n_m_imm4 0xF000
#define Mask_n 0xF0FF
#define Mask_none 0xFFFF
#define Mask_imm8 0xFF00
#define Mask_n_imm8 0xF000
#define Mask_n_ml3bit 0xF08F
#define Mask_nh3bit 0xF1FF
#define Mask_nh2bit 0xF3FF
struct Entry { u32 mask, key; OpCallFP *fn; u32 type; };
static const Entry entries[] = {
#include "optable.inc"
};
static OpCallFP *table[0x10000];
static u32 types[0x10000];
static bool known[0x10000];

// ---- the interpreter pieces the branch handlers use (Flycast's logic) ----
Sh4Interpreter *Sh4Interpreter::Instance;
static void executeOpcode(Sh4Context *ctx, u16 op)
{
	if (ctx->sr.FD == 1 && (types[op] & UsesFPU))
		throw SH4ThrownException(ctx->pc - 2, Sh4Ex_FpuDisabled);
	table[op](ctx, op);
}
static u16 readNextOp(Sh4Context *ctx)
{
	const u32 a = ctx->pc;
	if (a & 1)
		throw SH4ThrownException(a, Sh4Ex_AddressErrorRead);
	ctx->pc = a + 2;
	return IReadMem16(a);
}
void Sh4Interpreter::ExecuteDelayslot()
{
	try {
		executeOpcode(&Sh4cntx, readNextOp(&Sh4cntx));
	} catch (SH4ThrownException& ex) {
		AdjustDelaySlotException(ex);
		throw ex;
	}
}
void Sh4Interpreter::ExecuteDelayslot_RTE()
{
	const u16 op = readNextOp(&Sh4cntx);
	Sh4cntx.sr.setFull(Sh4cntx.ssr);
	executeOpcode(&Sh4cntx, op);
}

// ---- random state ----
static u64 rngState;
static u64 rnd()
{
	rngState ^= rngState << 13;
	rngState ^= rngState >> 7;
	rngState ^= rngState << 17;
	return rngState;
}
static float rndFloat()
{
	static const float special[] = { 0.f, -0.f, 1.f, -1.f, 0.5f, 2.f, 1e30f, -1e30f, 1e-40f, 3.4e38f,
		2147483520.f, 2147483648.f, -2147483648.f, -2147483904.f, 65536.f, 1.5f, -2.5f };
	switch (rnd() % 4) {
	case 0: return special[rnd() % (sizeof(special) / sizeof(special[0]))];
	case 1: { u32 v = (u32)rnd(); float f; memcpy(&f, &v, 4); return f; }	// any bits (NaN, inf, denormals)
	default: return (float)((s32)rnd() % 100000) / (float)(1 + rnd() % 1000);
	}
}

static void digestState(Sh4Context *c)
{
	for (u32 v : c->r) mix(v);
	for (u32 v : c->r_bank) mix(v);
	for (int i = 0; i < 16; i++) { mix(c->fr_hex(i)); }
	for (float f : c->xf) { u32 v; memcpy(&v, &f, 4); mix(v); }
	mix(c->pc); mix(c->pr); mix(c->gbr); mix(c->vbr); mix(c->ssr); mix(c->spc); mix(c->sgr); mix(c->dbr);
	mix(c->mac.full); mix(c->fpul); mix(c->sr.getFull()); mix(c->fpscr.full);
	mix(c->old_sr.status); mix(c->old_fpscr.full);
	for (u32 v : CCN) mix(v);
	if (verbose) {
		printf("  pc=%08x pr=%08x sr=%08x fpscr=%08x mac=%016llx fpul=%08x\n", c->pc, c->pr, c->sr.getFull(),
				c->fpscr.full, (unsigned long long)c->mac.full, c->fpul);
		for (int i = 0; i < 16; i++) printf("  r%d=%08x fr%d=%08x\n", i, c->r[i], i, c->fr_hex(i));
	}
}

int main(int argc, char **argv)
{
	const u64 seed = argc > 1 ? strtoull(argv[1], nullptr, 0) : 1;
	const u64 count = argc > 2 ? strtoull(argv[2], nullptr, 0) : 100000;
	const long long only = argc > 3 ? atoll(argv[3]) : -1;
	verbose = only >= 0;

	for (u32 op = 0; op < 0x10000; op++)
		table[op] = iNotImplemented;
	for (const Entry& e : entries)
		for (u32 op = 0; op < 0x10000; op++)
			if ((op & e.mask) == e.key) {
				table[op] = e.fn;
				types[op] = e.type;
				known[op] = true;
			}

	p_sh4rcb = (Sh4RCB *)aligned_alloc(4096, sizeof(Sh4RCB));
	memset(p_sh4rcb, 0, sizeof(Sh4RCB));
	Sh4Context *ctx = &p_sh4rcb->cntx;
	ctx->doSqWrite = sqWrite;
	// only its non-virtual delay slot functions are called (defined above): no object needed
	alignas(16) static u8 interpStorage[sizeof(Sh4Interpreter)];
	Sh4Interpreter::Instance = reinterpret_cast<Sh4Interpreter *>(interpStorage);

	rngState = seed * 0x2545F4914F6CDD1Dull + 1;
	for (u64 i = 0; i < count; i++)
	{
		// random state
		for (u32& v : ctx->r) v = (u32)rnd();
		if (rnd() % 4 == 0)	// small values, common for shifts and divisions
			for (u32& v : ctx->r) v = (u32)(rnd() % 64) - 32;
		for (u32& v : ctx->r_bank) v = (u32)rnd();
		for (float& f : ctx->fr) f = rndFloat();
		for (float& f : ctx->xf) f = rndFloat();
		ctx->pc = (u32)rnd() & ~1u;
		ctx->pr = (u32)rnd(); ctx->gbr = (u32)rnd(); ctx->vbr = (u32)rnd(); ctx->ssr = (u32)rnd();
		ctx->spc = (u32)rnd(); ctx->sgr = (u32)rnd(); ctx->dbr = (u32)rnd();
		ctx->mac.full = rnd(); ctx->fpul = (u32)rnd();
		if (rnd() % 3 == 0) { float f = rndFloat(); memcpy(&ctx->fpul, &f, 4); }
		ctx->sr.setFull((u32)rnd() & 0x700083f3);
		ctx->old_sr.status = ctx->sr.status;
		ctx->old_sr.RB &= ctx->sr.MD;
		ctx->fpscr.full = (u32)rnd() & 0x003c0003;
		ctx->fpscr.full &= ~2u;	// rounding: nearest (0) or towards zero (1)
		ctx->old_fpscr = ctx->fpscr;
		for (u32& v : CCN) v = (u32)rnd();
		u16 op;
		do op = (u16)rnd(); while (!known[op] && rnd() % 8 != 0);
		do delayOp = (u16)rnd(); while (!known[delayOp] && rnd() % 8 != 0);
		// saturating multiply-accumulate is not implemented by either: keep S clear for them
		if ((op & 0xf00f) == 0x400f || (op & 0xf00f) == 0x000f || (delayOp & 0xf00f) == 0x400f || (delayOp & 0xf00f) == 0x000f)
			ctx->sr.S = 0;
		intcCalls = 0;
		fetches = 0;
		ctx->restoreHostRoundingMode();

		if (only >= 0 && (long long)i != only)
			continue;
		digest = 14695981039346656037ull;
		if (verbose)
			printf("case %llu op %04x delay %04x\n", (unsigned long long)i, op, delayOp);
		ctx->pc += 2;	// the interpreter has already fetched the instruction
		try {
			executeOpcode(ctx, op);
		} catch (const SH4ThrownException& ex) {
			event("throw", ex.epc, ex.expEvn);
		}
		digestState(ctx);
		printf("%llu %04x %016llx\n", (unsigned long long)i, op, (unsigned long long)digest);
	}
	return 0;
}
