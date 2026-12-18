// VIRTUA NBA - RECOMP: block analysis for the interpreter fallback (phase 2, milestone 6).
//
// Code with no precompiled block (most of the BIOS, a few game paths) is interpreted one
// "block" at a time and charged the block's cycle cost up front, exactly as the recompiled code
// is, so that timers, interrupts and DMA see the same timing. A block is the stretch of code the
// recompiler would compile as one unit, so this reproduces its rules:
//   - the block ends after a branch (and its delay slot), an RTE, TRAPA, SLEEP, an illegal
//     instruction, a write to SR (LDC ... SR: interrupts may become due) or to FPSCR (the FPU mode
//     the code was compiled for changes), or an instruction the recompiler leaves to the
//     interpreter that changes PC or FPSCR;
//   - or, not in a delay slot, once it has 224 cycles (half a timeslice) or 500 internal
//     operations of the recompiler: each instruction is worth the number of operations the
//     recompiler emits for it (see opCount);
//   - a DIV0U / DIV0S followed by the 32-step "ROTCL / DIV1" division sequence counts as one
//     instruction of 130 bytes (the recompiler replaces it with a single division);
//   - cycles: the interpreter's per-instruction cost (vnba_sh4_cpu.cpp) summed over the block,
//     scaled to the 200 MHz clock, at least 1.
// VNBA_BLOCK_VERIFY=1 also runs the recompiler's own decoder on every block and reports
// differences (while that decoder is still compiled in, for the builder).
#include "types.h"
#include "vnba_block.h"
#include "hw/sh4/sh4_core.h"
#include "hw/sh4/sh4_mem.h"
#include "hw/sh4/sh4_cycles.h"
#include "hw/sh4/sh4_interrupts.h"
#include "hw/sh4/sh4_opcode_list.h"
#include "hw/sh4/sh4_interpreter.h"
#include "hw/sh4/modules/mmu.h"
#include "cfg/option.h"
#include <cmath>

namespace vnba::sh4 {
namespace {

constexpr u32 kMaxOps = 500;				// recompiler operations per block
constexpr u32 kMaxCycles = SH4_TIMESLICE / 2;

enum class Next { Op, DelaySlot, End };

struct Decoder
{
	u32 pc;
	bool delaySlot = false;
	bool double64 = false;	// FPSCR.PR
	bool move64 = false;	// FPSCR.SZ
	Next next = Next::Op;
	Next afterDelay = Next::End;
	BlockEnd end = BlockEnd::Interrupt;
	u32 jump = BlockInfo::kNoAddress;
	u32 nextAddr = BlockInfo::kNoAddress;
	u32 ops = 0;
	u32 cycles = 0;
	bool hasFpu = false;
	Sh4Cycles counter;	// ratio 1, as the recompiler's decoder

	// the block ends at the instruction at pc (or before it: limit); dst: static target
	void finish(BlockEnd type, bool withDelaySlot, u32 dst = BlockInfo::kNoAddress) {
		end = type;
		jump = dst;
		if (type != BlockEnd::StaticCall && type != BlockEnd::StaticJump)
			nextAddr = pc + 2 + (withDelaySlot ? 2 : 0);
		next = withDelaySlot ? Next::DelaySlot : Next::End;
		afterDelay = Next::End;
	}

	// general register named by an operand form, or -1
	static int generalRegister(DecParam p, u32 op) {
		switch (p) {
		case PRM_R0: return 0;
		case PRM_RN: case PRM_RN_D4_x1: case PRM_RN_D4_x2: case PRM_RN_D4_x4: case PRM_RN_R0:
			return (op >> 8) & 0xf;
		case PRM_RM: case PRM_RM_D4_x1: case PRM_RM_D4_x2: case PRM_RM_D4_x4: case PRM_RM_R0:
			return (op >> 4) & 0xf;
		default: return -1;
		}
	}

	// the 32 x (ROTCL Rq ; DIV1 Rd,Rn) division sequence after a DIV0
	static bool divisionSequence(u32 at, int r1, int r2, int r3)
	{
		u32 match = 1;
		for (int i = 0; i < 32; i++)
		{
			u16 o = IReadMem16(at);
			at += 2;
			if ((o & 0xF0FF) != 0x4024)	// rotcl
				break;
			const int n = (o >> 8) & 0xf;
			if (r1 == -1) r1 = n;
			else if (r1 != n) break;
			match++;
			o = IReadMem16(at);
			at += 2;
			if ((o & 0xF00F) != 0x3004)	// div1
				break;
			const int dm = (o >> 4) & 0xf, dn = (o >> 8) & 0xf;
			if (r2 == -1) r2 = dm;
			else if (r2 != dm) break;
			if (r2 == r1) break;
			if (r3 == -1) r3 = dn;
			else if (r3 != dn) break;
			if (r3 == r1) break;
			match++;
		}
		return match == 65;
	}

	void skipDivision()
	{
		verify(!delaySlot);
		for (u32 i = 1; i <= 64; i++)
			cycles += counter.countCycles(IReadMem16(pc + i * 2));
		pc += 128;
	}

	// operations of an instruction described by its decode field; false: left to the interpreter
	bool generic(u32 op)
	{
		const u64 info = OpDesc[op]->decode;
		if (info == 0)
			return false;
		const u32 e = (u32)(info >> 32);
		const DecMode mode = (DecMode)((info >> 24) & 0xff);
		const DecParam d = (DecParam)((info >> 16) & 0xff);
		const DecParam s = (DecParam)((info >> 8) & 0xff);
		if (op >= 0xF000 && double64) {
			// double precision: only fmov, flds/fsts and fneg are compiled
			if (((op & 0xf) < 6 || (op & 0xf) > 0xc) && (op & 0xef) != 0x0d && (op & 0xff) != 0x4d)
				return false;
		}
		switch (mode)
		{
		case DM_ReadSRF: ops += 2; break;
		case DM_WriteTOp: ops += 1; break;
		case DM_DT: ops += 2; break;
		case DM_Shift: ops += e == 1 ? 2 : 1; break;
		case DM_Rot: ops += ((s32)e >= 0 ? e : -e) & 0x1000 ? 1 : 2; break;
		case DM_BinaryOp: case DM_UnaryOp: case DM_fiprOp: case DM_EXTOP: case DM_MUL:
		case DM_ADC: case DM_NEGC:
			ops += 1;
			break;
		case DM_WriteM: ops += (s32)e < 0 ? 2 : 1; break;
		case DM_ReadM: {
			const int rd = generalRegister(d, op), rs = generalRegister(s, op);
			ops += ((s32)e < 0 && !(rd != -1 && rd == rs)) ? 2 : 1;
			break;
		}
		case DM_DIV0:
			if (e == 1) {	// div0u
				if (divisionSequence(pc + 2, -1, -1, -1)) {
					ops += 4;
					skipDivision();
				}
				else
					ops += 2;
			}
			else {			// div0s Rm,Rn
				if (divisionSequence(pc + 2, -1, (op >> 4) & 0xf, (op >> 8) & 0xf)) {
					ops += 8;
					skipDivision();
				}
				else
					ops += 9;
			}
			break;
		default:
			die("VNBA: unknown decode mode");
		}
		return true;
	}

	// instructions with their own decoding in the recompiler
	void special(u32 op)
	{
		auto is = [op](u32 mask, u32 key) { return (op & mask) == key; };
		if (is(0xFF00, 0x8B00)) finish(BlockEnd::CondFalse, false, target8(op));					// bf
		else if (is(0xFF00, 0x8F00)) { ops += 1; finish(BlockEnd::CondFalse, true, target8(op)); }	// bf/s
		else if (is(0xFF00, 0x8900)) finish(BlockEnd::CondTrue, false, target8(op));				// bt
		else if (is(0xFF00, 0x8D00)) { ops += 1; finish(BlockEnd::CondTrue, true, target8(op)); }	// bt/s
		else if (is(0xF000, 0xA000)) finish(BlockEnd::StaticJump, true, target12(op));				// bra
		else if (is(0xF000, 0xB000)) { ops += 1; finish(BlockEnd::StaticCall, true, target12(op)); }	// bsr
		else if (is(0xF0FF, 0x0023)) { ops += 1; finish(BlockEnd::DynamicJump, true); }	// braf
		else if (is(0xF0FF, 0x402B)) { ops += 1; finish(BlockEnd::DynamicJump, true); }	// jmp
		else if (is(0xF0FF, 0x0003)) { ops += 2; finish(BlockEnd::DynamicCall, true); }	// bsrf
		else if (is(0xF0FF, 0x400B)) { ops += 2; finish(BlockEnd::DynamicCall, true); }	// jsr
		else if (op == 0x000B) { ops += 1; finish(BlockEnd::DynamicReturn, true); }		// rts
		else if (op == 0x002B) { ops += 4; finish(BlockEnd::DynamicInterrupt, true); }	// rte
		else if (is(0xFF00, 0xC300) || op == 0x001B) { ops += 2; finish(BlockEnd::DynamicJump, false); }	// trapa, sleep
		else if (is(0xF0FF, 0x400E) || is(0xF0FF, 0x4007)) {						// ldc(.l) ...,SR
			ops += is(0xF0FF, 0x400E) ? 3 : 5;
			if (!delaySlot)
				finish(BlockEnd::StaticInterrupt, false, pc + 2);
		}
		else if (is(0xF0FF, 0x406A) || is(0xF0FF, 0x4066)) {						// lds(.l) ...,FPSCR
			ops += is(0xF0FF, 0x406A) ? 2 : 3;
			if (!delaySlot)
				finish(BlockEnd::StaticJump, false, pc + 2);
		}
		else if (is(0xF0FF, 0x4003) || is(0xF0FF, 0x401B)) ops += 4;				// stc.l sr,@-Rn ; tas.b
		else if (op == 0x0009 || op == 0x0000 || is(0xF0FF, 0x0093) || is(0xF0FF, 0x00A3) || is(0xF0FF, 0x00B3))
			;																			// nop, ocbi, ocbp, ocbwb
		else if (op == 0xF3FD) { ops += 1; move64 = !move64; }						// fschg
		else if (op == 0xFBFD) ops += 3;											// frchg
		else if (is(0xF0FF, 0x4024) || is(0xF0FF, 0x4025)) ops += 1;				// rotcl, rotcr
		else { ops += 2; finish(BlockEnd::DynamicJump, false); }					// illegal instruction
	}

	u32 target8(u32 op) const { return pc + (s32)(s8)(op & 0xff) * 2 + 4; }
	u32 target12(u32 op) const { return pc + (((s32)(op << 20)) >> 20) * 2 + 4; }

	bool run(BlockInfo& out)
	{
		counter.reset();
		u32 opcodes = 0;
		for (;;)
		{
			if (next == Next::End)
				break;
			if (next == Next::DelaySlot) {
				next = afterDelay;
				delaySlot = true;
			}
			if ((ops >= kMaxOps || cycles >= kMaxCycles) && !delaySlot) {
				finish(BlockEnd::StaticJump, false, pc);	// the next block starts here
				continue;
			}
			const u32 op = IReadMem16(pc);
			opcodes++;
			cycles += counter.countCycles(op);
			const sh4_opcodelistentry *desc = OpDesc[op];
			if (!hasFpu && desc->IsFloatingPoint()) {
				if (Sh4cntx.sr.FD == 1) {	// the exception handler runs first
					Do_Exception(Sh4cntx.pc, Sh4Ex_FpuDisabled);
					return false;
				}
				hasFpu = true;
			}
			if (delaySlot && desc->SetPC())
				throw FlycastException("Fatal: SH4 branch instruction in delay slot");
			if (desc->rec_oph != nullptr)
				special(op);
			else if (!generic(op)) {
				ops += 1;	// left to the interpreter
				if (desc->SetPC()) {
					ops += 1;
					finish(BlockEnd::DynamicJump, false);
				}
				else if (desc->SetFPSCR() && !delaySlot)
					finish(BlockEnd::StaticJump, false, pc + 2);
			}
			pc += 2;
		}
		out.size = pc - out.pc;
		out.end = end;
		out.jump = jump;
		out.next = nextAddr;
		out.hasFpu = hasFpu;
		const u32 scaled = (u32)std::round(cycles * 200.f / std::max(1.f, (float)config::Sh4Clock));
		out.cycles = std::max(1u, scaled);
		(void)opcodes;
		return true;
	}
};

} // namespace

bool analyzeBlock(u32 pc, const fpscr_t& fpu, BlockInfo& out)
{
	out.pc = pc;
	if (pc & 1) {
		Do_Exception(pc, Sh4Ex_AddressErrorRead);
		return false;
	}
	verify(!mmu_enabled());
	Decoder dec;
	dec.pc = pc;
	dec.double64 = fpu.PR;
	dec.move64 = fpu.SZ;
	try {
		return dec.run(out);
	} catch (const SH4ThrownException& ex) {
		Do_Exception(pc, ex.expEvn);
		return false;
	}
}

} // namespace vnba::sh4
