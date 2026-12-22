// VIRTUA NBA - RECOMP: the builder's code generator (phase 2, milestone 6, last step). Replaces
// Flycast's decoder + SHIL + SSA + C++ emitter (hw/sh4/dyna, aot_static.cpp) for making the game
// module from the user's ROM.
//
// When the game reaches its entry point (the program is in RAM), the builder:
//  1. finds the code: the entry points listed in vnba_seeds.txt, every 32-bit word of the program
//     that points into it and looks like code (no undefined instruction in what it reaches), and
//     the successors of each block (branch target, fall-through, return address after a call).
//     Code outside the program image (copied to low RAM by the game) only at listed entries.
//  2. cuts it into blocks with the same rules as before (vnba_block.cpp: the recompiler's limits,
//     cycle counts and successors), each block for the FPU modes it may run in (SZ = 0, and SZ = 1
//     when it has FPU instructions);
//  3. writes each block as a C++ function that does what the interpreter would do for it: charge
//     the block's cycles up front, run each instruction through the interpreter's own function for it
//     (OpPtr, passed by the program to the module), and handle the branch at the end (the delay
//     slot inside the block, as the recompiled code always did);
//  4. splits them into 32 files plus the table the program looks blocks up in.
// The executor checks each block against the RAM (hash of its code) before running it, so a
// block is only ever used for the code it was made from.
#include "vnba/gen/vnba_gen_version.h"
#include "vnba/game/vnba_game.h"
#include "types.h"
#include "vnba/cpu/vnba_block.h"
#include "hw/sh4/sh4_if.h"
#include "hw/sh4/sh4_mem.h"
#include "hw/sh4/sh4_opcode_list.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <tuple>
#include <vector>

namespace vnba::gen {
namespace {

using vnba::sh4::BlockEnd;
using vnba::sh4::BlockInfo;

// the program image, loaded verbatim from the ROM (the game's profile)
#define kProgStart (vnba::game::profile().progStart)
#define kProgEnd (vnba::game::profile().progEnd)
constexpr u32 kFpuMask = 0x00180003;	// PR, SZ, RM: what the code of a block depends on

bool inProgram(u32 a)
{
	const u32 p = a & 0x1FFFFFFF;
	return p >= kProgStart && p < kProgEnd && (a & 1) == 0;
}

u32 codeHash(u32 addr, u32 size)
{
	u32 h = 2166136261u;
	for (u32 i = 0; i < size; i += 2) {
		const u16 op = IReadMem16(addr + i);
		h = (h ^ (op & 0xff)) * 16777619u;
		h = (h ^ (op >> 8)) * 16777619u;
	}
	return h;
}

bool analyze(u32 pc, u32 fpscr, BlockInfo& out)
{
	fpscr_t f;
	f.full = fpscr;
	try {
		return vnba::sh4::analyzeBlock(pc, f, out) && out.size != 0;
	} catch (...) {
		return false;
	}
}

std::string hex(u32 v)
{
	char b[16];
	snprintf(b, sizeof(b), "0x%08Xu", v);
	return b;
}

std::string hex4(u32 v)
{
	char b[16];
	snprintf(b, sizeof(b), "0x%04X", v);
	return b;
}

// one instruction through the interpreter's function for it (PC as the interpreter has it:
// the next instruction)
std::string interp(u32 addr, u16 op)
{
	return "\tctx->pc = " + hex(addr + 2) + "; OpPtr[" + hex4(op) + "](ctx, " + hex4(op) + ");\n";
}

// The most frequent instructions written out in C++ instead of a call into the interpreter, with
// exactly the interpreter's semantics (core/hw/sh4/interpr/sh4_opcodes.cpp, sh4_fpu.cpp) and the
// memory paths of the recompiled code (aot_read*/aot_write*: RAM directly, the rest through the
// address space, as the interpreter's nommu accesses). The FPU's PR/SZ are those of the block's
// variant (fpu), constant inside a block. Empty: not handled (the interpreter's function is called).
std::string inlineOp(u32 a, u16 op, u32 fpu)
{
	const int n = (op >> 8) & 0xf, m = (op >> 4) & 0xf;
	const std::string R = "ctx->r[", Rn = R + std::to_string(n) + "]", Rm = R + std::to_string(m) + "]", R0 = "ctx->r[0]";
	const std::string T = "ctx->sr.T";
	const s32 simm = (s8)(op & 0xff);
	const u32 imm8 = op & 0xff, d4 = op & 0xf;
	const bool sz = (fpu & 0x00100000) != 0, pr = (fpu & 0x00080000) != 0;
	auto st = [](const std::string& x) { return "\t" + x + ";\n"; };
	auto blk = [](const std::string& x) { return "\t{ " + x + " }\n"; };
	auto cond = [&](const std::string& c) { return st(T + " = (" + c + ") ? 1 : 0"); };
	auto num = [](s64 v) { return std::to_string(v); };
	const std::string FRn = "ctx->fr[" + std::to_string(n) + "]", FRm = "ctx->fr[" + std::to_string(m) + "]";
	const std::string FXn = "ctx->fr_hex(" + std::to_string(n) + ")", FXm = "ctx->fr_hex(" + std::to_string(m) + ")";
	// 64-bit FPU register for fmov with SZ=1: DRn (bit 0 = 0) or XDn (bit 0 = 1)
	auto dx = [](int r) { return std::string(r & 1 ? "ctx->xd_hex(" : "ctx->dr_hex(") + std::to_string(r >> 1) + ")"; };

	switch (op >> 12) {
	case 0x0:
		switch (op & 0xf) {
		case 0x4: return st("aot_write8(" + R0 + " + " + Rn + ", (u8)" + Rm + ")");
		case 0x5: return st("aot_write16(" + R0 + " + " + Rn + ", (u16)" + Rm + ")");
		case 0x6: return st("aot_write32(" + R0 + " + " + Rn + ", " + Rm + ")");
		case 0x7: return st("ctx->mac.l = (u32)((s32)" + Rn + " * (s32)" + Rm + ")");
		case 0xC: return st(Rn + " = (u32)aot_read8sx(" + Rm + " + " + R0 + ")");
		case 0xD: return st(Rn + " = (u32)aot_read16sx(" + Rm + " + " + R0 + ")");
		case 0xE: return st(Rn + " = aot_read32(" + Rm + " + " + R0 + ")");
		}
		if (op == 0x0009) return "\t;\n";				// nop
		if (op == 0x0008) return st(T + " = 0");			// clrt
		if (op == 0x0018) return st(T + " = 1");			// sett
		if ((op & 0xF0FF) == 0x0029) return st(Rn + " = " + T);	// movt
		if ((op & 0xF0FF) == 0x001A) return st(Rn + " = ctx->mac.l");	// sts macl
		if ((op & 0xF0FF) == 0x000A) return st(Rn + " = ctx->mac.h");	// sts mach
		if ((op & 0xF0FF) == 0x002A) return st(Rn + " = ctx->pr");	// sts pr
		return "";
	case 0x1: return st("aot_write32(" + Rn + " + " + num(d4 << 2) + ", " + Rm + ")");
	case 0x2:
		switch (op & 0xf) {
		case 0x0: return st("aot_write8(" + Rn + ", (u8)" + Rm + ")");
		case 0x1: return st("aot_write16(" + Rn + ", (u16)" + Rm + ")");
		case 0x2: return st("aot_write32(" + Rn + ", " + Rm + ")");
		case 0x4: return blk("const u32 addr = " + Rn + " - 1; aot_write8(addr, (u8)" + Rm + "); " + Rn + " = addr;");
		case 0x5: return blk("const u32 addr = " + Rn + " - 2; aot_write16(addr, (u16)" + Rm + "); " + Rn + " = addr;");
		case 0x6: return blk("const u32 addr = " + Rn + " - 4; aot_write32(addr, " + Rm + "); " + Rn + " = addr;");
		case 0x8: return cond("(" + Rn + " & " + Rm + ") == 0");	// tst
		case 0x9: return st(Rn + " &= " + Rm);
		case 0xA: return st(Rn + " ^= " + Rm);
		case 0xB: return st(Rn + " |= " + Rm);
		case 0xD: return st(Rn + " = ((" + Rn + " >> 16) & 0xFFFF) | ((" + Rm + " << 16) & 0xFFFF0000)");	// xtrct
		case 0xE: return st("ctx->mac.l = (u16)" + Rn + " * (u16)" + Rm);	// mulu.w
		case 0xF: return st("ctx->mac.l = (u32)((s16)" + Rn + " * (s16)" + Rm + ")");	// muls.w
		}
		return "";
	case 0x3:
		switch (op & 0xf) {
		case 0x0: return cond(Rm + " == " + Rn);
		case 0x2: return cond(Rn + " >= " + Rm);
		case 0x3: return cond("(s32)" + Rn + " >= (s32)" + Rm);
		case 0x5: return st("ctx->mac.full = (u64)" + Rn + " * (u64)" + Rm);	// dmulu.l
		case 0x6: return cond(Rn + " > " + Rm);
		case 0x7: return cond("(s32)" + Rn + " > (s32)" + Rm);
		case 0x8: return st(Rn + " -= " + Rm);
		case 0xC: return st(Rn + " += " + Rm);
		case 0xD: return st("ctx->mac.full = (s64)(s32)" + Rn + " * (s64)(s32)" + Rm);	// dmuls.l
		}
		return "";
	case 0x4:
		switch (op & 0xff) {
		case 0x00: return blk(T + " = " + Rn + " >> 31; " + Rn + " <<= 1;");
		case 0x20: return blk(T + " = " + Rn + " >> 31; " + Rn + " = ((s32)" + Rn + ") << 1;");
		case 0x01: return blk(T + " = " + Rn + " & 1; " + Rn + " >>= 1;");
		case 0x21: return blk(T + " = " + Rn + " & 1; " + Rn + " = ((s32)" + Rn + ") >> 1;");
		case 0x08: return st(Rn + " <<= 2");
		case 0x09: return st(Rn + " >>= 2");
		case 0x18: return st(Rn + " <<= 8");
		case 0x19: return st(Rn + " >>= 8");
		case 0x28: return st(Rn + " <<= 16");
		case 0x29: return st(Rn + " >>= 16");
		case 0x10: return blk(Rn + " -= 1; " + T + " = " + Rn + " == 0 ? 1 : 0;");	// dt
		case 0x11: return cond("(s32)" + Rn + " >= 0");	// cmp/pz
		case 0x15: return cond("(s32)" + Rn + " > 0");	// cmp/pl
		case 0x22: return blk("const u32 addr = " + Rn + " - 4; aot_write32(addr, ctx->pr); " + Rn + " = addr;");	// sts.l pr,@-Rn
		case 0x26: return blk("ctx->pr = aot_read32(" + Rn + "); " + Rn + " += 4;");	// lds.l @Rn+,pr
		case 0x2A: return st("ctx->pr = " + Rn);	// lds pr
		}
		if ((op & 0xf) == 0xC)	// shad
			return blk("const u32 s = " + Rm + "; if ((s & 0x80000000) == 0) " + Rn + " <<= s & 0x1F; else if ((s & 0x1F) == 0) "
					+ Rn + " = (s32)" + Rn + " >> 31; else " + Rn + " = (s32)" + Rn + " >> ((~s & 0x1F) + 1);");
		if ((op & 0xf) == 0xD)	// shld
			return blk("const u32 s = " + Rm + "; if ((s & 0x80000000) == 0) " + Rn + " <<= s & 0x1F; else if ((s & 0x1F) == 0) "
					+ Rn + " = 0; else " + Rn + " = (u32)" + Rn + " >> ((~s & 0x1F) + 1);");
		return "";
	case 0x5: return st(Rn + " = aot_read32(" + Rm + " + " + num(d4 << 2) + ")");
	case 0x6:
		switch (op & 0xf) {
		case 0x0: return st(Rn + " = (u32)aot_read8sx(" + Rm + ")");
		case 0x1: return st(Rn + " = (u32)aot_read16sx(" + Rm + ")");
		case 0x2: return st(Rn + " = aot_read32(" + Rm + ")");
		case 0x3: return st(Rn + " = " + Rm);
		case 0x4: return st(Rn + " = (u32)aot_read8sx(" + Rm + ")") + (n != m ? st(Rm + " += 1") : "");
		case 0x5: return st(Rn + " = (u32)aot_read16sx(" + Rm + ")") + (n != m ? st(Rm + " += 2") : "");
		case 0x6: return st(Rn + " = aot_read32(" + Rm + ")") + (n != m ? st(Rm + " += 4") : "");
		case 0x7: return st(Rn + " = ~" + Rm);
		case 0x8: return blk("const u32 rg = " + Rm + "; " + Rn + " = (rg & 0xFFFF0000) | ((rg & 0xFF) << 8) | ((rg >> 8) & 0xFF);");	// swap.b
		case 0x9: return blk("const u32 rg = " + Rm + "; " + Rn + " = (rg << 16) | (u16)(rg >> 16);");	// swap.w
		case 0xB: return st(Rn + " = -" + Rm);
		case 0xC: return st(Rn + " = (u32)(u8)" + Rm);
		case 0xD: return st(Rn + " = (u32)(u16)" + Rm);
		case 0xE: return st(Rn + " = (u32)(s32)(s8)(u8)" + Rm);
		case 0xF: return st(Rn + " = (u32)(s32)(s16)(u16)" + Rm);
		}
		return "";
	case 0x7: return st(Rn + " += " + num(simm));
	case 0x8:
		switch (n) {
		case 0x0: return st("aot_write8(" + Rm + " + " + num(d4) + ", (u8)" + R0 + ")");
		case 0x1: return st("aot_write16(" + Rm + " + " + num(d4 << 1) + ", (u16)" + R0 + ")");
		case 0x4: return st(R0 + " = (u32)aot_read8sx(" + Rm + " + " + num(d4) + ")");
		case 0x5: return st(R0 + " = (u32)aot_read16sx(" + Rm + " + " + num(d4 << 1) + ")");
		case 0x8: return cond(R0 + " == " + hex((u32)simm));	// cmp/eq #imm,r0
		}
		return "";
	case 0x9: return st(Rn + " = (u32)aot_read16sx(" + hex(a + 4 + (imm8 << 1)) + ")");	// mov.w @(disp,pc)
	case 0xC:
		switch (n) {
		case 0x7: return st(R0 + " = " + hex(((a + 4) & ~3u) + (imm8 << 2)));	// mova
		case 0x8: return cond("(" + R0 + " & " + hex(imm8) + ") == 0");		// tst #imm
		case 0x9: return st(R0 + " &= " + hex(imm8));
		case 0xA: return st(R0 + " ^= " + hex(imm8));
		case 0xB: return st(R0 + " |= " + hex(imm8));
		}
		return "";
	case 0xD: return st(Rn + " = aot_read32(" + hex(((a + 4) & ~3u) + (imm8 << 2)) + ")");	// mov.l @(disp,pc)
	case 0xE: return st(Rn + " = " + hex((u32)simm));	// mov #imm
	case 0xF:
		switch (op & 0xf) {
		case 0x0: if (!pr) return st(FRn + " += " + FRm); return "";	// fadd
		case 0x1: if (!pr) return st(FRn + " -= " + FRm); return "";	// fsub
		case 0x2: if (!pr) return st(FRn + " *= " + FRm); return "";	// fmul
		case 0x4: if (!pr) return cond(FRm + " == " + FRn); return "";	// fcmp/eq
		case 0x5: if (!pr) return cond(FRn + " > " + FRm); return "";	// fcmp/gt
		case 0x6:	// fmov @(r0,Rm)
			if (!sz) return st(FXn + " = aot_read32(" + Rm + " + " + R0 + ")");
			return st(dx(n) + " = aot_read64(" + Rm + " + " + R0 + ")");
		case 0x7:	// fmov to @(r0,Rn)
			if (!sz) return st("aot_write32(" + R0 + " + " + Rn + ", " + FXm + ")");
			return st("aot_write64(" + Rn + " + " + R0 + ", " + dx(m) + ")");
		case 0x8:	// fmov @Rm
			if (!sz) return st(FXn + " = aot_read32(" + Rm + ")");
			return st(dx(n) + " = aot_read64(" + Rm + ")");
		case 0x9:	// fmov @Rm+
			if (!sz) return st(FXn + " = aot_read32(" + Rm + ")") + st(Rm + " += 4");
			return st(dx(n) + " = aot_read64(" + Rm + ")") + st(Rm + " += 8");
		case 0xA:	// fmov to @Rn
			if (!sz) return st("aot_write32(" + Rn + ", " + FXm + ")");
			return st("aot_write64(" + Rn + ", " + dx(m) + ")");
		case 0xB:	// fmov to @-Rn
			if (!sz) return blk("const u32 addr = " + Rn + " - 4; aot_write32(addr, " + FXm + "); " + Rn + " = addr;");
			return blk("const u32 addr = " + Rn + " - 8; aot_write64(addr, " + dx(m) + "); " + Rn + " = addr;");
		case 0xC:	// fmov
			if (!sz) return st(FRn + " = " + FRm);
			return st(dx(n) + " = " + dx(m));
		}
		return "";
	}
	return "";
}

// the 32 x (ROTCL r1 ; DIV1 r2,r3) sequence after a DIV0 (same rules as vnba_block.cpp)
bool divisionSequence(u32 at, int& r1, int& r2, int& r3)
{
	u32 match = 1;
	for (int i = 0; i < 32; i++)
	{
		u16 o = IReadMem16(at);
		at += 2;
		if ((o & 0xF0FF) != 0x4024)
			break;
		const int n = (o >> 8) & 0xf;
		if (r1 == -1) r1 = n;
		else if (r1 != n) break;
		match++;
		o = IReadMem16(at);
		at += 2;
		if ((o & 0xF00F) != 0x3004)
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

struct Block
{
	u32 vaddr, fpu, hash, size;
	std::string name;
	std::string code;
};

// C++ for a block: what the interpreter does, with the delay slot of a branch inside the block
std::string emitBlock(const BlockInfo& info, u32 fpu, const std::string& name)
{
	std::string s = "void " + name + "(Sh4Context *ctx)\n{\n";
	s += "\tctx->cycle_counter -= " + std::to_string(info.cycles) + ";\n";
	const u32 end = info.pc + info.size;
	u32 curFpu = fpu;	// fschg flips SZ inside a block (it does not end one)
	bool hasRte = false;
	for (u32 a = info.pc; a < end; a += 2)
	{
		const u16 op = IReadMem16(a);
		if (a != info.pc && IReadMem16(a - 2) == 0xF3FD)
			curFpu ^= 0x00100000;
		auto is = [op](u32 mask, u32 key) { return (op & mask) == key; };
		const bool delayed = a + 4 == end && (is(0xFF00, 0x8D00) || is(0xFF00, 0x8F00) || is(0xF000, 0xA000)
				|| is(0xF000, 0xB000) || is(0xF0FF, 0x0023) || is(0xF0FF, 0x0003) || is(0xF0FF, 0x402B)
				|| is(0xF0FF, 0x400B) || op == 0x000B);
		if (op == 0x0019 || is(0xF00F, 0x2007)) {	// div0u, div0s: a whole division?
			int r1 = -1, r2 = -1, r3 = -1;
			if (op != 0x0019) {
				r2 = (op >> 4) & 0xf;
				r3 = (op >> 8) & 0xf;
			}
			if (a + 130 <= end && divisionSequence(a + 2, r1, r2, r3)) {
				s += std::string(op == 0x0019 ? "\tvnba_div32u(ctx, " : "\tvnba_div32s(ctx, ")
						+ std::to_string(r1) + ", " + std::to_string(r2) + ", " + std::to_string(r3) + ");\n";
				a += 128;
				continue;
			}
		}
		if (!delayed) {
			if (op == 0x002B) {
				// rte: the interpreter runs the slot itself (with SR restored), counting its cycles
				// as it does for any instruction: the block's charge stands
				s += "\t{\n\tconst int cc = ctx->cycle_counter;\n" + interp(a, op) + "\tctx->cycle_counter = cc;\n\t}\n";
				hasRte = true;
				break;
			}
			if (a + 2 == end && (is(0xFF00, 0x8900) || is(0xFF00, 0x8B00))) {
				// bt / bf (no delay slot): the block's end
				const u32 target = a + 4 + (s32)(s8)(op & 0xff) * 2;
				s += std::string("\tctx->pc = ctx->sr.T ") + (is(0xFF00, 0x8900) ? "!= 0" : "== 0") + " ? " + hex(target) + " : " + hex(a + 2) + ";\n";
				continue;
			}
			const std::string in = inlineOp(a, op, curFpu);
			if (in.empty())
				s += interp(a, op);
			else {
				s += in;
				if (a + 2 == end)	// the block ends after it: the next instruction
					s += "\tctx->pc = " + hex(a + 2) + ";\n";
			}
			continue;
		}
		// a delayed branch: target and return address as the interpreter computes them before
		// the slot, the slot, then the jump
		const u16 slot = IReadMem16(a + 2);
		const s32 d8 = (s8)(op & 0xff) * 2, d12 = (((s32)op << 20) >> 20) * 2;
		const std::string rn = "ctx->r[" + std::to_string((op >> 8) & 0xf) + "]";
		std::string target;
		bool call = false;
		std::string pre;
		if (is(0xFF00, 0x8D00) || is(0xFF00, 0x8F00)) {		// bt/s, bf/s: the slot runs either way
			pre = std::string("\tconst bool taken = ") + (is(0xFF00, 0x8D00) ? "ctx->sr.T != 0" : "ctx->sr.T == 0") + ";\n";
			target = "taken ? " + hex(a + 4 + d8) + " : " + hex(a + 4);
		}
		else if (is(0xF000, 0xA000)) target = hex(a + 4 + d12);			// bra
		else if (is(0xF000, 0xB000)) { target = hex(a + 4 + d12); call = true; }	// bsr
		else if (is(0xF0FF, 0x0023)) pre = "\tconst u32 target = " + hex(a + 4) + " + " + rn + ";\n";	// braf
		else if (is(0xF0FF, 0x0003)) { pre = "\tconst u32 target = " + hex(a + 4) + " + " + rn + ";\n"; call = true; }	// bsrf
		else if (is(0xF0FF, 0x402B)) pre = "\tconst u32 target = " + rn + ";\n";	// jmp
		else if (is(0xF0FF, 0x400B)) { pre = "\tconst u32 target = " + rn + ";\n"; call = true; }	// jsr
		else pre = "\tconst u32 target = ctx->pr;\n";					// rts
		if (target.empty())
			target = "target";
		s += pre;
		{
			const std::string in = inlineOp(a + 2, slot, curFpu);
			s += in.empty() ? interp(a + 2, slot) : in;
		}
		if (call)
			s += "\tctx->pr = " + hex(a + 4) + ";\n";
		s += "\tctx->pc = " + target + ";\n";
		break;
	}
	if (info.checksInterrupts())
		s += "\taot_update_intc();\n";
	else if (!hasRte) {
		// link to the next block when it is one of the static successors (filled in by write())
		std::set<u32> next;
		for (u32 t : { info.jump, info.next, end })
			if (t != BlockInfo::kNoAddress && t != 0)
				next.insert(t);
		s += "\t/*@LINK";
		for (u32 t : next)
			s += " " + hex(t);
		s += " */\n";
	}
	s += "}\n\n";
	return s;
}

// an address in the segment the game's code runs from (P0 by default)
static u32 seg(u32 a) { return (a & 0x1FFFFFFF) | vnba::game::profile().codeSegment; }

// trial analysis of what a pointer target reaches: data taken for code almost always contains
// an undefined instruction
bool plausibleCode(u32 start, const std::set<u32>& known)
{
	std::deque<u32> work{ start };
	std::set<u32> local{ start };
	int budget = 400;
	while (!work.empty())
	{
		const u32 pc = work.front();
		work.pop_front();
		if (known.count(pc) != 0)
			continue;
		if (--budget < 0)
			return true;
		BlockInfo b;
		if (!analyze(pc, vnba::game::gameFpscr(), b))
			return false;
		for (u32 a = pc; a < pc + b.size; a += 2)
			if (strcmp(OpDesc[IReadMem16(a)]->diss, "missing") == 0)
				return false;
		const u32 ret = b.end == BlockEnd::StaticCall || b.end == BlockEnd::DynamicCall ? b.pc + b.size : 0xFFFFFFFFu;
		for (u32 n : { b.jump, b.next, ret })
			if (inProgram(n) && local.insert(seg(n)).second)
				work.push_back(seg(n));
	}
	return true;
}

class Generator
{
public:
	void run(const char *seedFile)
	{
		size_t fileSeeds = 0;
		std::vector<u32> rawSeeds;	// code outside the program image: listed entries only
		if (FILE *f = fopen(seedFile, "r"))
		{
			unsigned a;
			while (fscanf(f, "%x%*[^\n]", &a) == 1)
			{
				if (inProgram(a))
					push(a);
				else if (((a >> 26) & 7) == 3 && (a >> 29) != 7 && (a & 0x01FFFFFF) < (kProgStart & 0x01FFFFFF))
					rawSeeds.push_back(a);
				fileSeeds++;
			}
			fclose(f);
		}
		drain();
		size_t ptrSeeds = 0;
		for (u32 a = kProgStart; a < kProgEnd; a += 4)
		{
			const u32 v = ReadMem32_nommu(a);
			if (inProgram(v) && seen.count(seg(v)) == 0 && plausibleCode(seg(v), seen)) {
				const size_t before = seen.size();
				push(v);
				ptrSeeds += seen.size() - before;
			}
		}
		drain();
		for (u32 pc : rawSeeds)
			for (u32 cfg : kFpuConfigs)
			{
				BlockInfo b;
				if (!analyze(pc, cfg, b)) {
					failed++;
					break;
				}
				add(b, cfg);
				if (!b.hasFpu)
					break;
			}
		fprintf(stderr, "VNBA generator: %zu seeds from file, %zu code pointers, %zu addresses, %zu blocks, %zu undecodable\n",
				fileSeeds, ptrSeeds, seen.size(), blocks.size(), failed);
	}

	bool write(const char *outDir, int units)
	{
		std::vector<const Block *> items;
		for (auto& kv : blocks)
			items.push_back(&kv.second);	// sorted by (vaddr, fpu, hash)
		const size_t per = (items.size() + units - 1) / units;
		// every version of the blocks at an address, with its index in the table
		std::map<u32, std::vector<size_t>> byAddr;
		for (size_t i = 0; i < items.size(); i++)
			byAddr[items[i]->vaddr].push_back(i);
		// the /*@LINK targets */ marker -> calls to the successor's versions that the executor
		// confirmed in the current epoch (same FPU mode, cycles left in the timeslice)
		auto link = [&](const std::string& code, std::set<std::string>& decls) {
			const size_t at = code.find("\t/*@LINK");
			if (at == std::string::npos)
				return code;
			const size_t endAt = code.find("*/\n", at);
			std::istringstream in(code.substr(at + 9, endAt - at - 9));
			std::string out, t;
			while (in >> t) {
				const u32 target = (u32)strtoul(t.c_str(), nullptr, 16);
				auto it = byAddr.find(target);
				if (it == byAddr.end())
					continue;
				std::string calls;
				for (size_t i : it->second) {
					const Block *b = items[i];
					calls += "\t\t\tif (fp == " + hex(b->fpu) + " && vnba_link[" + std::to_string(i) + "] == ep) { " + b->name + "(ctx); return; }\n";
					decls.insert(b->name);
				}
				out += "\t\tif (np == " + hex(target) + ") {\n" + calls + "\t\t}\n";
			}
			std::string r = code.substr(0, at);
			if (!out.empty())
				r += "\tif (ctx->cycle_counter > 0) {\n\t\tconst u32 np = ctx->pc, fp = ctx->fpscr.full & 0x00180003u, ep = *vnba_epoch;\n"
						+ out + "\t}\n";
			return r + code.substr(endAt + 3);
		};
		for (int u = 0; u < units; u++)
		{
			char path[1024];
			snprintf(path, sizeof(path), "%s/aot_gen_%02d.cpp", outDir, u);
			FILE *f = fopen(path, "w");
			if (f == nullptr)
				return false;
			fputs("// Generated from your ROM by the NAOMI recompilation builder -- do not distribute\n"
					"#include \"vnba/gen/vnba_gen_prelude.h\"\n\n", f);
			std::set<std::string> decls;
			std::string body;
			for (size_t i = u * per; i < std::min(items.size(), (u + 1) * per); i++)
				body += link(items[i]->code, decls);
			for (const std::string& d : decls)
				fprintf(f, "void %s(Sh4Context *);\n", d.c_str());
			fputs("\n", f);
			fputs(body.c_str(), f);
			fclose(f);
		}
		char path[1024];
		snprintf(path, sizeof(path), "%s/aot_gen_table.cpp", outDir);
		FILE *f = fopen(path, "w");
		if (f == nullptr)
			return false;
		fputs("// Generated from your ROM by the NAOMI recompilation builder -- do not distribute\n"
				"#include \"hw/sh4/aot/aot_runtime.h\"\n\n", f);
		for (const Block *b : items)
			fprintf(f, "void %s(Sh4Context *);\n", b->name.c_str());
		fputs("\nconst AotBlockEntry aot_blocks[] = {\n", f);
		for (const Block *b : items)
			fprintf(f, "\t{ 0x%08Xu, 0x%06Xu, 0x%08Xu, %uu, %s },\n", b->vaddr, b->fpu, b->hash, b->size, b->name.c_str());
		fputs("};\nconst size_t aot_block_count = sizeof(aot_blocks) / sizeof(aot_blocks[0]);\n", f);
		fprintf(f, "u32 vnba_link[%zu];\n", items.size());
		fprintf(f, "extern const unsigned vnba_gen_version = %d;\n", VNBA_GEN_VERSION);
		fclose(f);
		fprintf(stderr, "VNBA generator: %zu blocks in %d files -> %s\n", items.size(), units, outDir);
		return true;
	}

private:
	// the game's FPSCR (default PR=0 SZ=0 RM=1), and SZ=1 (64-bit fmov), also used by the game
	const u32 kFpuConfigs[2] = { vnba::game::gameFpscr(), vnba::game::gameFpscr() | 0x00100000u };

	void push(u32 a)
	{
		if (a == 0xFFFFFFFF || !inProgram(a))
			return;
		a = seg(a);	// the segment the game runs from (P0 by default)
		if (seen.insert(a).second)
			work.push_back(a);
	}

	void add(const BlockInfo& b, u32 cfg)
	{
		if ((b.pc & 0x1FFFFFFF) < 0x00200000)
			return;		// BIOS: never generated
		const u32 fpu = cfg & kFpuMask;
		const u32 hash = codeHash(b.pc, b.size);
		const auto key = std::make_tuple(b.pc, fpu, hash);
		if (blocks.count(key) != 0)
			return;
		char name[64];
		snprintf(name, sizeof(name), "b_%08X_%06X_%08X", b.pc, fpu, hash);
		blocks[key] = Block{ b.pc, fpu, hash, b.size, name, emitBlock(b, fpu, name) };
	}

	void drain()
	{
		while (!work.empty())
		{
			const u32 pc = work.front();
			work.pop_front();
			for (int c = 0; c < 2; c++)
			{
				BlockInfo b;
				if (!analyze(pc, kFpuConfigs[c], b)) {
					failed++;
					break;
				}
				if (c == 1 && !b.hasFpu)
					break;
				add(b, kFpuConfigs[c]);
				if (c == 0) {
					push(b.jump);
					push(b.next);
					if (b.end == BlockEnd::StaticCall || b.end == BlockEnd::DynamicCall)
						push(b.pc + b.size);	// return address
				}
				if (!b.hasFpu)
					break;
			}
		}
	}

	std::deque<u32> work;
	std::set<u32> seen;
	std::map<std::tuple<u32, u32, u32>, Block> blocks;
	size_t failed = 0;
};

} // namespace

// Builder: the program is in RAM (game entry point reached). VNBA_AOT_STATIC: the seed list,
// VNBA_GENERATE: the output folder. Exits the program.
[[noreturn]] void generate()
{
	const char *seeds = getenv("VNBA_AOT_STATIC");
	const char *outDir = getenv("VNBA_GENERATE");
	Generator g;
	g.run(seeds != nullptr ? seeds : "");
	const bool ok = outDir != nullptr && g.write(outDir, 32);
	fflush(stderr);
	std::_Exit(ok ? 0 : 2);
}

} // namespace vnba::gen
