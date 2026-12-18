// VIRTUA NBA - RECOMP: SH-4 instruction semantics (phase 2, milestone 6, step 1).
// Replaces Flycast's hw/sh4/interpr/sh4_opcodes.cpp and sh4_fpu.cpp when VNBA_OWN_SH4_ISA is on.
//
// One function per instruction form, with the names the opcode table (sh4_opcode_list.cpp)
// and the recompiled game module (OpPtr[], for the few instructions the recompiler leaves to the
// interpreter) refer to: iBBBB_BBBB_BBBB_BBBB, where n/m/i mark register and immediate fields.
//
// The behaviour is the one the game was validated with (Flycast's interpreter), including its
// simplifications: no operand cache (ocbi/ocbp/ocbwb do nothing), no double precision for
// fsca/fsrra/fipr/ftrv/fmac (ignored), signalling NaNs not converted, "sleep" polls the interrupt
// controller up to 1000 times then re-executes, mac.w/mac.l with saturation (S=1) unsupported.
// Checked against Flycast's with the differential fuzzer vnba/tools/sh4_fuzz.
#include "types.h"
#include "hw/sh4/sh4_core.h"
#include "hw/sh4/sh4_mem.h"
#include "hw/sh4/sh4_mmr.h"
#include "hw/sh4/sh4_rom.h"
#include "hw/sh4/sh4_interpreter.h"
#include "hw/sh4/sh4_interrupts.h"
#include "hw/sh4/modules/mmu.h"
#include "hw/sh4/interpr/sh4_opcodes.h"
#include <cmath>

#define OP(name) void DYNACALL name(Sh4Context *ctx, u32 op)

namespace {

// instruction fields
inline u32 rn(u32 op) { return (op >> 8) & 0xf; }
inline u32 rm(u32 op) { return (op >> 4) & 0xf; }
inline u32 imm4(u32 op) { return op & 0xf; }
inline u32 imm8(u32 op) { return op & 0xff; }
inline s32 simm8(u32 op) { return (s8)(op & 0xff); }
inline s32 simm12(u32 op) { return ((s32)(op << 20)) >> 20; }

// sign-extending loads into a 32-bit register
inline u32 load8(u32 addr) { return (u32)(s32)(s8)ReadMem8(addr); }
inline u32 load16(u32 addr) { return (u32)(s32)(s16)ReadMem16(addr); }
inline u32 load32(u32 addr) { return ReadMem32(addr); }

inline void setT(Sh4Context *ctx, bool v) { ctx->sr.T = v ? 1 : 0; }

// the delay slot runs through the interpreter (it may raise its own exceptions)
inline void delaySlot() { Sh4Interpreter::Instance->ExecuteDelayslot(); }

// double precision register pairs DRn (n = bits 11-9) / DRm (bits 7-5)
inline double drN(Sh4Context *ctx, u32 op) { return ctx->getDR((op >> 9) & 7); }
inline double drM(Sh4Context *ctx, u32 op) { return ctx->getDR((op >> 5) & 7); }
inline void setDrN(Sh4Context *ctx, u32 op, double v) { ctx->setDR((op >> 9) & 7, v); }

void unsupportedFpu(const char *what) {
	WARN_LOG(INTERPRETER, "VNBA: unsupported SH-4 FPU form %s", what);
}

} // namespace

// =============================================================================================
// Data transfer
// =============================================================================================

OP(i1110_nnnn_iiii_iiii) { ctx->r[rn(op)] = (u32)simm8(op); }						// mov #imm,Rn
OP(i0110_nnnn_mmmm_0011) { ctx->r[rn(op)] = ctx->r[rm(op)]; }						// mov Rm,Rn
OP(i1100_0111_iiii_iiii) { ctx->r[0] = ((ctx->pc + 2) & ~3u) + (imm8(op) << 2); }	// mova @(disp,PC),R0
OP(i1001_nnnn_iiii_iiii) { ctx->r[rn(op)] = load16(ctx->pc + 2 + (imm8(op) << 1)); }	// mov.w @(disp,PC),Rn
OP(i1101_nnnn_iiii_iiii) { ctx->r[rn(op)] = load32(((ctx->pc + 2) & ~3u) + (imm8(op) << 2)); }	// mov.l @(disp,PC),Rn

// @Rm -> Rn
OP(i0110_nnnn_mmmm_0000) { ctx->r[rn(op)] = load8(ctx->r[rm(op)]); }
OP(i0110_nnnn_mmmm_0001) { ctx->r[rn(op)] = load16(ctx->r[rm(op)]); }
OP(i0110_nnnn_mmmm_0010) { ctx->r[rn(op)] = load32(ctx->r[rm(op)]); }
// @Rm+ -> Rn (no increment when Rn is Rm: the load wins)
OP(i0110_nnnn_mmmm_0100) { u32 n = rn(op), m = rm(op); ctx->r[n] = load8(ctx->r[m]); if (n != m) ctx->r[m] += 1; }
OP(i0110_nnnn_mmmm_0101) { u32 n = rn(op), m = rm(op); ctx->r[n] = load16(ctx->r[m]); if (n != m) ctx->r[m] += 2; }
OP(i0110_nnnn_mmmm_0110) { u32 n = rn(op), m = rm(op); ctx->r[n] = load32(ctx->r[m]); if (n != m) ctx->r[m] += 4; }
// @(R0,Rm) -> Rn
OP(i0000_nnnn_mmmm_1100) { ctx->r[rn(op)] = load8(ctx->r[0] + ctx->r[rm(op)]); }
OP(i0000_nnnn_mmmm_1101) { ctx->r[rn(op)] = load16(ctx->r[0] + ctx->r[rm(op)]); }
OP(i0000_nnnn_mmmm_1110) { ctx->r[rn(op)] = load32(ctx->r[0] + ctx->r[rm(op)]); }
// @(disp,Rm)
OP(i0101_nnnn_mmmm_iiii) { ctx->r[rn(op)] = load32(ctx->r[rm(op)] + (imm4(op) << 2)); }
OP(i1000_0100_mmmm_iiii) { ctx->r[0] = load8(ctx->r[rm(op)] + imm4(op)); }
OP(i1000_0101_mmmm_iiii) { ctx->r[0] = load16(ctx->r[rm(op)] + (imm4(op) << 1)); }
// @(disp,GBR) -> R0
OP(i1100_0100_iiii_iiii) { ctx->r[0] = load8(ctx->gbr + imm8(op)); }
OP(i1100_0101_iiii_iiii) { ctx->r[0] = load16(ctx->gbr + (imm8(op) << 1)); }
OP(i1100_0110_iiii_iiii) { ctx->r[0] = load32(ctx->gbr + (imm8(op) << 2)); }

// Rm -> @Rn
OP(i0010_nnnn_mmmm_0000) { WriteMem8(ctx->r[rn(op)], (u8)ctx->r[rm(op)]); }
OP(i0010_nnnn_mmmm_0001) { WriteMem16(ctx->r[rn(op)], (u16)ctx->r[rm(op)]); }
OP(i0010_nnnn_mmmm_0010) { WriteMem32(ctx->r[rn(op)], ctx->r[rm(op)]); }
// Rm -> @-Rn (the register is updated after the store, so a fault leaves it unchanged)
OP(i0010_nnnn_mmmm_0100) { u32 n = rn(op); u32 a = ctx->r[n] - 1; WriteMem8(a, (u8)ctx->r[rm(op)]); ctx->r[n] = a; }
OP(i0010_nnnn_mmmm_0101) { u32 n = rn(op); u32 a = ctx->r[n] - 2; WriteMem16(a, (u16)ctx->r[rm(op)]); ctx->r[n] = a; }
OP(i0010_nnnn_mmmm_0110) { u32 n = rn(op); u32 a = ctx->r[n] - 4; WriteMem32(a, ctx->r[rm(op)]); ctx->r[n] = a; }
// Rm -> @(R0,Rn)
OP(i0000_nnnn_mmmm_0100) { WriteMem8(ctx->r[0] + ctx->r[rn(op)], (u8)ctx->r[rm(op)]); }
OP(i0000_nnnn_mmmm_0101) { WriteMem16(ctx->r[0] + ctx->r[rn(op)], (u16)ctx->r[rm(op)]); }
OP(i0000_nnnn_mmmm_0110) { WriteMem32(ctx->r[0] + ctx->r[rn(op)], ctx->r[rm(op)]); }
// @(disp,Rn)
OP(i0001_nnnn_mmmm_iiii) { WriteMem32(ctx->r[rn(op)] + (imm4(op) << 2), ctx->r[rm(op)]); }
OP(i1000_0000_mmmm_iiii) { WriteMem8(ctx->r[rm(op)] + imm4(op), (u8)ctx->r[0]); }
OP(i1000_0001_mmmm_iiii) { WriteMem16(ctx->r[rm(op)] + (imm4(op) << 1), (u16)ctx->r[0]); }
// R0 -> @(disp,GBR)
OP(i1100_0000_iiii_iiii) { WriteMem8(ctx->gbr + imm8(op), (u8)ctx->r[0]); }
OP(i1100_0001_iiii_iiii) { WriteMem16(ctx->gbr + (imm8(op) << 1), (u16)ctx->r[0]); }
OP(i1100_0010_iiii_iiii) { WriteMem32(ctx->gbr + (imm8(op) << 2), ctx->r[0]); }
// movca.l R0,@Rn: a plain store (no cache)
OP(i0000_nnnn_1100_0011) { WriteMem32(ctx->r[rn(op)], ctx->r[0]); }

OP(i0000_nnnn_0010_1001) { ctx->r[rn(op)] = ctx->sr.T; }							// movt
OP(i0110_nnnn_mmmm_1000) {															// swap.b
	u32 v = ctx->r[rm(op)];
	ctx->r[rn(op)] = (v & 0xffff0000) | ((v & 0xff) << 8) | ((v >> 8) & 0xff);
}
OP(i0110_nnnn_mmmm_1001) { u32 v = ctx->r[rm(op)]; ctx->r[rn(op)] = (v << 16) | (v >> 16); }	// swap.w
OP(i0010_nnnn_mmmm_1101) { ctx->r[rn(op)] = (ctx->r[rn(op)] >> 16) | (ctx->r[rm(op)] << 16); }	// xtrct
OP(i0110_nnnn_mmmm_1100) { ctx->r[rn(op)] = (u8)ctx->r[rm(op)]; }					// extu.b
OP(i0110_nnnn_mmmm_1101) { ctx->r[rn(op)] = (u16)ctx->r[rm(op)]; }				// extu.w
OP(i0110_nnnn_mmmm_1110) { ctx->r[rn(op)] = (u32)(s32)(s8)ctx->r[rm(op)]; }		// exts.b
OP(i0110_nnnn_mmmm_1111) { ctx->r[rn(op)] = (u32)(s32)(s16)ctx->r[rm(op)]; }		// exts.w

// =============================================================================================
// Arithmetic
// =============================================================================================

OP(i0011_nnnn_mmmm_1100) { ctx->r[rn(op)] += ctx->r[rm(op)]; }					// add
OP(i0111_nnnn_iiii_iiii) { ctx->r[rn(op)] += simm8(op); }							// add #imm
OP(i0011_nnnn_mmmm_1000) { ctx->r[rn(op)] -= ctx->r[rm(op)]; }					// sub
OP(i0110_nnnn_mmmm_1011) { ctx->r[rn(op)] = 0 - ctx->r[rm(op)]; }					// neg
OP(i0011_nnnn_mmmm_1110) {															// addc
	u32& r = ctx->r[rn(op)];
	const u64 sum = (u64)r + ctx->r[rm(op)] + ctx->sr.T;
	r = (u32)sum;
	ctx->sr.T = (u32)(sum >> 32);
}
OP(i0011_nnnn_mmmm_1010) {															// subc
	u32& r = ctx->r[rn(op)];
	const u64 diff = (u64)r - ctx->r[rm(op)] - ctx->sr.T;
	r = (u32)diff;
	ctx->sr.T = (u32)(diff >> 32) & 1;
}
OP(i0110_nnnn_mmmm_1010) {															// negc
	const u64 diff = (u64)0 - ctx->r[rm(op)] - ctx->sr.T;
	ctx->r[rn(op)] = (u32)diff;
	ctx->sr.T = (u32)(diff >> 32) & 1;
}
OP(i0011_nnnn_mmmm_1111) {															// addv
	const s64 v = (s64)(s32)ctx->r[rn(op)] + (s32)ctx->r[rm(op)];
	setT(ctx, v > INT32_MAX || v < INT32_MIN);
	ctx->r[rn(op)] += ctx->r[rm(op)];
}
OP(i0011_nnnn_mmmm_1011) {															// subv
	const s64 v = (s64)(s32)ctx->r[rn(op)] - (s32)ctx->r[rm(op)];
	setT(ctx, v > INT32_MAX || v < INT32_MIN);
	ctx->r[rn(op)] -= ctx->r[rm(op)];
}
OP(i0100_nnnn_0001_0000) { setT(ctx, --ctx->r[rn(op)] == 0); }					// dt

// compares
OP(i1000_1000_iiii_iiii) { setT(ctx, ctx->r[0] == (u32)simm8(op)); }				// cmp/eq #imm,R0
OP(i0011_nnnn_mmmm_0000) { setT(ctx, ctx->r[rn(op)] == ctx->r[rm(op)]); }			// cmp/eq
OP(i0011_nnnn_mmmm_0010) { setT(ctx, ctx->r[rn(op)] >= ctx->r[rm(op)]); }			// cmp/hs
OP(i0011_nnnn_mmmm_0011) { setT(ctx, (s32)ctx->r[rn(op)] >= (s32)ctx->r[rm(op)]); }	// cmp/ge
OP(i0011_nnnn_mmmm_0110) { setT(ctx, ctx->r[rn(op)] > ctx->r[rm(op)]); }			// cmp/hi
OP(i0011_nnnn_mmmm_0111) { setT(ctx, (s32)ctx->r[rn(op)] > (s32)ctx->r[rm(op)]); }	// cmp/gt
OP(i0100_nnnn_0001_0001) { setT(ctx, (s32)ctx->r[rn(op)] >= 0); }					// cmp/pz
OP(i0100_nnnn_0001_0101) { setT(ctx, (s32)ctx->r[rn(op)] > 0); }					// cmp/pl
OP(i0010_nnnn_mmmm_1100) {															// cmp/str: any byte equal
	const u32 x = ctx->r[rn(op)] ^ ctx->r[rm(op)];
	setT(ctx, (x & 0xff000000) == 0 || (x & 0xff0000) == 0 || (x & 0xff00) == 0 || (x & 0xff) == 0);
}

// multiplication
OP(i0010_nnnn_mmmm_1110) { ctx->mac.l = (u32)(u16)ctx->r[rn(op)] * (u32)(u16)ctx->r[rm(op)]; }		// mulu.w
OP(i0010_nnnn_mmmm_1111) { ctx->mac.l = (u32)((s16)ctx->r[rn(op)] * (s16)ctx->r[rm(op)]); }		// muls.w
OP(i0000_nnnn_mmmm_0111) { ctx->mac.l = ctx->r[rn(op)] * ctx->r[rm(op)]; }							// mul.l
OP(i0011_nnnn_mmmm_0101) { ctx->mac.full = (u64)ctx->r[rn(op)] * ctx->r[rm(op)]; }				// dmulu.l
OP(i0011_nnnn_mmmm_1101) { ctx->mac.full = (u64)((s64)(s32)ctx->r[rn(op)] * (s32)ctx->r[rm(op)]); }	// dmuls.l
OP(i0000_0000_0010_1000) { ctx->mac.full = 0; }																// clrmac
OP(i0100_nnnn_mmmm_1111)	// mac.w @Rm+,@Rn+ (both operands read before the increments)
{
	const u32 n = rn(op), m = rm(op);
	if (ctx->sr.S != 0)
		die("mac.w with saturation");
	const s32 a = (s16)ReadMem16(ctx->r[n]);
	const s32 b = (s16)ReadMem16(ctx->r[m] + (n == m ? 2 : 0));
	ctx->r[n] += 2;
	ctx->r[m] += 2;
	ctx->mac.full += (s64)(a * b);
}
OP(i0000_nnnn_mmmm_1111)	// mac.l @Rm+,@Rn+
{
	const u32 n = rn(op), m = rm(op);
	verify(ctx->sr.S == 0);
	const s32 a = (s32)ReadMem32(ctx->r[m]);
	const s32 b = (s32)ReadMem32(ctx->r[n] + (n == m ? 4 : 0));
	ctx->r[m] += 4;
	ctx->r[n] += 4;
	ctx->mac.full += (s64)a * b;
}

// division steps
OP(i0000_0000_0001_1001) { ctx->sr.Q = 0; ctx->sr.M = 0; ctx->sr.T = 0; }			// div0u
OP(i0010_nnnn_mmmm_0111) {															// div0s
	ctx->sr.Q = ctx->r[rn(op)] >> 31;
	ctx->sr.M = ctx->r[rm(op)] >> 31;
	ctx->sr.T = ctx->sr.M ^ ctx->sr.Q;
}
OP(i0011_nnnn_mmmm_0100)	// div1: one step of non-restoring division
{
	u32& r = ctx->r[rn(op)];
	const u32 divisor = ctx->r[rm(op)];
	const u32 oldQ = ctx->sr.Q;
	const u32 msb = r >> 31;
	r = (r << 1) | ctx->sr.T;
	const u32 shifted = r;
	bool carry;
	if (oldQ == ctx->sr.M) {	// subtract
		r -= divisor;
		carry = r > shifted;
	}
	else {						// add
		r += divisor;
		carry = r < shifted;
	}
	// new Q = msb ^ M ^ carry (as the manual's tables)
	ctx->sr.Q = (msb ^ ctx->sr.M ^ (carry ? 1 : 0)) & 1;
	ctx->sr.T = ctx->sr.Q == ctx->sr.M;
}

// =============================================================================================
// Logic, shifts
// =============================================================================================

OP(i0010_nnnn_mmmm_1001) { ctx->r[rn(op)] &= ctx->r[rm(op)]; }					// and
OP(i0010_nnnn_mmmm_1011) { ctx->r[rn(op)] |= ctx->r[rm(op)]; }					// or
OP(i0010_nnnn_mmmm_1010) { ctx->r[rn(op)] ^= ctx->r[rm(op)]; }					// xor
OP(i0110_nnnn_mmmm_0111) { ctx->r[rn(op)] = ~ctx->r[rm(op)]; }					// not
OP(i1100_1001_iiii_iiii) { ctx->r[0] &= imm8(op); }								// and #imm,R0
OP(i1100_1011_iiii_iiii) { ctx->r[0] |= imm8(op); }								// or #imm,R0
OP(i1100_1010_iiii_iiii) { ctx->r[0] ^= imm8(op); }								// xor #imm,R0
OP(i0010_nnnn_mmmm_1000) { setT(ctx, (ctx->r[rn(op)] & ctx->r[rm(op)]) == 0); }	// tst
OP(i1100_1000_iiii_iiii) { setT(ctx, (ctx->r[0] & imm8(op)) == 0); }				// tst #imm,R0
// byte operations at @(R0,GBR)
OP(i1100_1100_iiii_iiii) { setT(ctx, (ReadMem8(ctx->gbr + ctx->r[0]) & imm8(op)) == 0); }	// tst.b
OP(i1100_1101_iiii_iiii) { u32 a = ctx->gbr + ctx->r[0]; WriteMem8(a, ReadMem8(a) & imm8(op)); }	// and.b
OP(i1100_1111_iiii_iiii) { u32 a = ctx->gbr + ctx->r[0]; WriteMem8(a, ReadMem8(a) | imm8(op)); }	// or.b
OP(i1100_1110_iiii_iiii) { u32 a = ctx->gbr + ctx->r[0]; WriteMem8(a, ReadMem8(a) ^ imm8(op)); }	// xor.b
OP(i0100_nnnn_0001_1011) {															// tas.b
	const u32 a = ctx->r[rn(op)];
	const u8 v = ReadMem8(a);
	WriteMem8(a, v | 0x80);
	setT(ctx, v == 0);
}

OP(i0100_nnnn_0000_0000) { u32& r = ctx->r[rn(op)]; ctx->sr.T = r >> 31; r <<= 1; }		// shll
OP(i0100_nnnn_0010_0000) { u32& r = ctx->r[rn(op)]; ctx->sr.T = r >> 31; r <<= 1; }		// shal
OP(i0100_nnnn_0000_0001) { u32& r = ctx->r[rn(op)]; ctx->sr.T = r & 1; r >>= 1; }		// shlr
OP(i0100_nnnn_0010_0001) { u32& r = ctx->r[rn(op)]; ctx->sr.T = r & 1; r = (u32)((s32)r >> 1); }	// shar
OP(i0100_nnnn_0000_1000) { ctx->r[rn(op)] <<= 2; }									// shll2
OP(i0100_nnnn_0001_1000) { ctx->r[rn(op)] <<= 8; }									// shll8
OP(i0100_nnnn_0010_1000) { ctx->r[rn(op)] <<= 16; }								// shll16
OP(i0100_nnnn_0000_1001) { ctx->r[rn(op)] >>= 2; }									// shlr2
OP(i0100_nnnn_0001_1001) { ctx->r[rn(op)] >>= 8; }									// shlr8
OP(i0100_nnnn_0010_1001) { ctx->r[rn(op)] >>= 16; }								// shlr16
OP(i0100_nnnn_0000_0100) { u32& r = ctx->r[rn(op)]; ctx->sr.T = r >> 31; r = (r << 1) | ctx->sr.T; }	// rotl
OP(i0100_nnnn_0000_0101) { u32& r = ctx->r[rn(op)]; ctx->sr.T = r & 1; r = (r >> 1) | (ctx->sr.T << 31); }	// rotr
OP(i0100_nnnn_0010_0100) { u32& r = ctx->r[rn(op)]; u32 t = ctx->sr.T; ctx->sr.T = r >> 31; r = (r << 1) | t; }	// rotcl
OP(i0100_nnnn_0010_0101) { u32& r = ctx->r[rn(op)]; u32 t = ctx->sr.T; ctx->sr.T = r & 1; r = (r >> 1) | (t << 31); }	// rotcr
OP(i0100_nnnn_mmmm_1100)	// shad: shift left by Rm, or arithmetic right by -Rm (32 when the low bits are 0)
{
	u32& r = ctx->r[rn(op)];
	const u32 s = ctx->r[rm(op)];
	if ((s & 0x80000000) == 0)
		r <<= s & 0x1f;
	else if ((s & 0x1f) == 0)
		r = (u32)((s32)r >> 31);
	else
		r = (u32)((s32)r >> ((~s & 0x1f) + 1));
}
OP(i0100_nnnn_mmmm_1101)	// shld: same, logical
{
	u32& r = ctx->r[rn(op)];
	const u32 s = ctx->r[rm(op)];
	if ((s & 0x80000000) == 0)
		r <<= s & 0x1f;
	else if ((s & 0x1f) == 0)
		r = 0;
	else
		r >>= (~s & 0x1f) + 1;
}

// =============================================================================================
// Branches
// =============================================================================================

OP(i1000_1001_iiii_iiii) { if (ctx->sr.T) ctx->pc += simm8(op) * 2 + 2; }			// bt
OP(i1000_1011_iiii_iiii) { if (!ctx->sr.T) ctx->pc += simm8(op) * 2 + 2; }			// bf
OP(i1000_1101_iiii_iiii) {															// bt/s
	if (ctx->sr.T) {
		const u32 target = ctx->pc + simm8(op) * 2 + 2;
		delaySlot();
		ctx->pc = target;
	}
}
OP(i1000_1111_iiii_iiii) {															// bf/s
	if (!ctx->sr.T) {
		const u32 target = ctx->pc + simm8(op) * 2 + 2;
		delaySlot();
		ctx->pc = target;
	}
}
OP(i1010_iiii_iiii_iiii) {															// bra
	const u32 target = ctx->pc + simm12(op) * 2 + 2;
	delaySlot();
	ctx->pc = target;
}
OP(i1011_iiii_iiii_iiii) {															// bsr
	const u32 target = ctx->pc + simm12(op) * 2 + 2;
	const u32 ret = ctx->pc + 2;
	delaySlot();
	ctx->pr = ret;
	ctx->pc = target;
}
OP(i0000_nnnn_0010_0011) {															// braf Rn
	const u32 target = ctx->pc + 2 + ctx->r[rn(op)];
	delaySlot();
	ctx->pc = target;
}
OP(i0000_nnnn_0000_0011) {															// bsrf Rn
	const u32 target = ctx->pc + 2 + ctx->r[rn(op)];
	const u32 ret = ctx->pc + 2;
	delaySlot();
	ctx->pr = ret;
	ctx->pc = target;
}
OP(i0100_nnnn_0010_1011) {															// jmp @Rn
	const u32 target = ctx->r[rn(op)];
	delaySlot();
	ctx->pc = target;
}
OP(i0100_nnnn_0000_1011) {															// jsr @Rn
	const u32 target = ctx->r[rn(op)];
	const u32 ret = ctx->pc + 2;
	delaySlot();
	ctx->pr = ret;
	ctx->pc = target;
}
OP(i0000_0000_0000_1011) {															// rts
	const u32 target = ctx->pr;
	delaySlot();
	ctx->pc = target;
}
OP(i0000_0000_0010_1011) {															// rte
	const u32 target = ctx->spc;
	Sh4Interpreter::Instance->ExecuteDelayslot_RTE();	// restores SR from SSR
	ctx->pc = target;
	if (UpdateSR())
		UpdateINTC();
}

// =============================================================================================
// System
// =============================================================================================

OP(i0000_0000_0000_1001) {}															// nop
OP(i0000_0000_0001_1000) { ctx->sr.T = 1; }										// sett
OP(i0000_0000_0000_1000) { ctx->sr.T = 0; }										// clrt
OP(i0000_0000_0101_1000) { ctx->sr.S = 1; }										// sets
OP(i0000_0000_0100_1000) { ctx->sr.S = 0; }										// clrs

OP(i1100_0011_iiii_iiii)	// trapa #imm
{
	CCN_TRA = imm8(op) << 2;
	Do_Exception(ctx->pc, Sh4Ex_Trap);
}

OP(i0000_0000_0001_1011)	// sleep: wait for an interrupt (bounded, then retried)
{
	for (int i = 0; i <= 1001; i++)
		if (UpdateSystem_INTC())
			return;
	ctx->pc -= 2;
}

OP(i0000_0000_0011_1000)	// ldtlb
{
	const u32 i = CCN_MMUCR.URC;
	UTLB[i].Data = CCN_PTEL;
	UTLB[i].Address = CCN_PTEH;
	UTLB[i].Assistance = CCN_PTEA;
	UTLB_Sync(i);
}

// cache control: no operand cache emulated
OP(i0000_nnnn_1001_0011) {}															// ocbi
OP(i0000_nnnn_1010_0011) {}															// ocbp
OP(i0000_nnnn_1011_0011) {}															// ocbwb
OP(i0000_nnnn_1000_0011)	// pref: flushes a store queue when pointed at 0xE0000000-0xE3FFFFFF
{
	const u32 addr = ctx->r[rn(op)];
	if ((addr >> 26) == 0x38)
		ctx->doSqWrite(addr, ctx);
}

// control / system registers: Rn <- reg
OP(i0000_nnnn_0000_0010) { ctx->r[rn(op)] = ctx->sr.getFull(); }					// stc sr
OP(i0000_nnnn_0001_0010) { ctx->r[rn(op)] = ctx->gbr; }
OP(i0000_nnnn_0010_0010) { ctx->r[rn(op)] = ctx->vbr; }
OP(i0000_nnnn_0011_0010) { ctx->r[rn(op)] = ctx->ssr; }
OP(i0000_nnnn_0100_0010) { ctx->r[rn(op)] = ctx->spc; }
OP(i0000_nnnn_0011_1010) { ctx->r[rn(op)] = ctx->sgr; }
OP(i0000_nnnn_1111_1010) { ctx->r[rn(op)] = ctx->dbr; }
OP(i0000_nnnn_1mmm_0010) { ctx->r[rn(op)] = ctx->r_bank[rm(op) & 7]; }
OP(i0000_nnnn_0000_1010) { ctx->r[rn(op)] = ctx->mac.h; }
OP(i0000_nnnn_0001_1010) { ctx->r[rn(op)] = ctx->mac.l; }
OP(i0000_nnnn_0010_1010) { ctx->r[rn(op)] = ctx->pr; }
OP(i0000_nnnn_0101_1010) { ctx->r[rn(op)] = ctx->fpul; }
OP(i0000_nnnn_0110_1010) { ctx->r[rn(op)] = ctx->fpscr.full; }

// reg <- Rn
OP(i0100_nnnn_0000_1110) { ctx->sr.setFull(ctx->r[rn(op)]); if (UpdateSR()) UpdateINTC(); }	// ldc sr
OP(i0100_nnnn_0001_1110) { ctx->gbr = ctx->r[rn(op)]; }
OP(i0100_nnnn_0010_1110) { ctx->vbr = ctx->r[rn(op)]; }
OP(i0100_nnnn_0011_1110) { ctx->ssr = ctx->r[rn(op)]; }
OP(i0100_nnnn_0100_1110) { ctx->spc = ctx->r[rn(op)]; }
OP(i0100_nnnn_0011_1010) { ctx->sgr = ctx->r[rn(op)]; }
OP(i0100_nnnn_1111_1010) { ctx->dbr = ctx->r[rn(op)]; }
OP(i0100_nnnn_1mmm_1110) { ctx->r_bank[rm(op) & 7] = ctx->r[rn(op)]; }
OP(i0100_nnnn_0000_1010) { ctx->mac.h = ctx->r[rn(op)]; }
OP(i0100_nnnn_0001_1010) { ctx->mac.l = ctx->r[rn(op)]; }
OP(i0100_nnnn_0010_1010) { ctx->pr = ctx->r[rn(op)]; }
OP(i0100_nnnn_0101_1010) { ctx->fpul = ctx->r[rn(op)]; }
OP(i0100_nnnn_0110_1010) { ctx->fpscr.full = ctx->r[rn(op)]; Sh4Context::UpdateFPSCR(ctx); }	// lds fpscr

// reg -> @-Rn
namespace {
inline void push(Sh4Context *ctx, u32 op, u32 v) {
	const u32 n = rn(op);
	const u32 a = ctx->r[n] - 4;
	WriteMem32(a, v);
	ctx->r[n] = a;
}
}
OP(i0100_nnnn_0000_0011) { push(ctx, op, ctx->sr.getFull()); }
OP(i0100_nnnn_0001_0011) { push(ctx, op, ctx->gbr); }
OP(i0100_nnnn_0010_0011) { push(ctx, op, ctx->vbr); }
OP(i0100_nnnn_0011_0011) { push(ctx, op, ctx->ssr); }
OP(i0100_nnnn_0100_0011) { push(ctx, op, ctx->spc); }
OP(i0100_nnnn_0011_0010) { push(ctx, op, ctx->sgr); }
OP(i0100_nnnn_1111_0010) { push(ctx, op, ctx->dbr); }
OP(i0100_nnnn_1mmm_0011) { push(ctx, op, ctx->r_bank[rm(op) & 7]); }
OP(i0100_nnnn_0000_0010) { push(ctx, op, ctx->mac.h); }
OP(i0100_nnnn_0001_0010) { push(ctx, op, ctx->mac.l); }
OP(i0100_nnnn_0010_0010) { push(ctx, op, ctx->pr); }
OP(i0100_nnnn_0101_0010) { push(ctx, op, ctx->fpul); }
OP(i0100_nnnn_0110_0010) { push(ctx, op, ctx->fpscr.full); }

// @Rn+ -> reg
namespace {
inline u32 pop(Sh4Context *ctx, u32 op) {
	const u32 n = rn(op);
	const u32 v = ReadMem32(ctx->r[n]);
	ctx->r[n] += 4;
	return v;
}
}
OP(i0100_nnnn_0000_0111) {															// ldc.l @Rn+,sr
	const u32 n = rn(op);
	ctx->sr.setFull(ReadMem32(ctx->r[n]));
	ctx->r[n] += 4;
	if (UpdateSR())
		UpdateINTC();
}
OP(i0100_nnnn_0001_0111) { u32 n = rn(op); ctx->gbr = ReadMem32(ctx->r[n]); ctx->r[n] += 4; }
OP(i0100_nnnn_0010_0111) { u32 n = rn(op); ctx->vbr = ReadMem32(ctx->r[n]); ctx->r[n] += 4; }
OP(i0100_nnnn_0011_0111) { u32 n = rn(op); ctx->ssr = ReadMem32(ctx->r[n]); ctx->r[n] += 4; }
OP(i0100_nnnn_0100_0111) { u32 n = rn(op); ctx->spc = ReadMem32(ctx->r[n]); ctx->r[n] += 4; }
OP(i0100_nnnn_0011_0110) { u32 n = rn(op); ctx->sgr = ReadMem32(ctx->r[n]); ctx->r[n] += 4; }
OP(i0100_nnnn_1111_0110) { u32 n = rn(op); ctx->dbr = ReadMem32(ctx->r[n]); ctx->r[n] += 4; }
OP(i0100_nnnn_1mmm_0111) { u32 n = rn(op); ctx->r_bank[rm(op) & 7] = ReadMem32(ctx->r[n]); ctx->r[n] += 4; }
OP(i0100_nnnn_0000_0110) { u32 n = rn(op); ctx->mac.h = ReadMem32(ctx->r[n]); ctx->r[n] += 4; }
OP(i0100_nnnn_0001_0110) { u32 n = rn(op); ctx->mac.l = ReadMem32(ctx->r[n]); ctx->r[n] += 4; }
OP(i0100_nnnn_0010_0110) { u32 n = rn(op); ctx->pr = ReadMem32(ctx->r[n]); ctx->r[n] += 4; }
OP(i0100_nnnn_0101_0110) { u32 n = rn(op); ctx->fpul = ReadMem32(ctx->r[n]); ctx->r[n] += 4; }
OP(i0100_nnnn_0110_0110) {															// lds.l @Rn+,fpscr
	const u32 n = rn(op);
	ctx->fpscr.full = ReadMem32(ctx->r[n]);
	Sh4Context::UpdateFPSCR(ctx);
	ctx->r[n] += 4;
}

OP(iNotImplemented)
{
	INFO_LOG(INTERPRETER, "VNBA: illegal SH-4 instruction %04x", op);
	throw SH4ThrownException(ctx->pc - 2, Sh4Ex_IllegalInstr);
}

// =============================================================================================
// Floating point
// FPSCR.PR selects single (FRn) or double (DRn) precision, FPSCR.SZ 32-bit or 64-bit moves
// (DRn / XDn pairs, bit 0 of the register field selects the XD bank).
// =============================================================================================

namespace {
template<typename F32, typename F64>
inline void fpBinary(Sh4Context *ctx, u32 op, F32 f32, F64 f64)
{
	if (ctx->fpscr.PR == 0) {
		float& d = ctx->fr[rn(op)];
		d = fixNaN(f32(d, ctx->fr[rm(op)]));
	}
	else
		setDrN(ctx, op, fixNaN64(f64(drN(ctx, op), drM(ctx, op))));
}

// 64-bit register pair for moves: even field = DR, odd = XD
inline u64& pairReg(Sh4Context *ctx, u32 field) {
	return (field & 1) ? ctx->xd_hex(field >> 1) : ctx->dr_hex(field >> 1);
}
}

OP(i1111_nnnn_mmmm_0000) { fpBinary(ctx, op, [](float a, float b) { return a + b; }, [](double a, double b) { return a + b; }); }	// fadd
OP(i1111_nnnn_mmmm_0001) { fpBinary(ctx, op, [](float a, float b) { return a - b; }, [](double a, double b) { return a - b; }); }	// fsub
OP(i1111_nnnn_mmmm_0010) { fpBinary(ctx, op, [](float a, float b) { return a * b; }, [](double a, double b) { return a * b; }); }	// fmul
OP(i1111_nnnn_mmmm_0011) { fpBinary(ctx, op, [](float a, float b) { return a / b; }, [](double a, double b) { return a / b; }); }	// fdiv
OP(i1111_nnnn_mmmm_0100) {															// fcmp/eq
	if (ctx->fpscr.PR == 0)
		setT(ctx, ctx->fr[rm(op)] == ctx->fr[rn(op)]);
	else
		setT(ctx, drN(ctx, op) == drM(ctx, op));
}
OP(i1111_nnnn_mmmm_0101) {															// fcmp/gt
	if (ctx->fpscr.PR == 0)
		setT(ctx, ctx->fr[rn(op)] > ctx->fr[rm(op)]);
	else
		setT(ctx, drN(ctx, op) > drM(ctx, op));
}
OP(i1111_nnnn_mmmm_1110) {															// fmac FR0,FRm,FRn
	if (ctx->fpscr.PR == 0) {
		float& d = ctx->fr[rn(op)];
		d = fixNaN(std::fma(ctx->fr[0], ctx->fr[rm(op)], d));
	}
	else
		unsupportedFpu("fmac (double)");
}
OP(i1111_nnnn_0110_1101) {															// fsqrt
	if (ctx->fpscr.PR == 0) {
		float& d = ctx->fr[rn(op)];
		d = fixNaN(sqrtf(d));
	}
	else
		setDrN(ctx, op, fixNaN64(sqrt(drN(ctx, op))));
}
OP(i1111_nnnn_0111_1101) {															// fsrra: 1/sqrt
	if (ctx->fpscr.PR == 0) {
		float& d = ctx->fr[rn(op)];
		d = fixNaN(1.f / sqrtf(d));
	}
	else
		unsupportedFpu("fsrra (double)");
}
OP(i1111_nnnn_0101_1101) {															// fabs
	if (ctx->fpscr.PR == 0)
		ctx->fr_hex(rn(op)) &= 0x7fffffff;
	else
		ctx->fr_hex(rn(op) & 0xe) &= 0x7fffffff;
}
OP(i1111_nnnn_0100_1101) { ctx->fr_hex(rn(op)) ^= 0x80000000; }					// fneg (sign of FRn / high half of DRn)
OP(i1111_nnnn_1000_1101) { if (ctx->fpscr.PR == 0) ctx->fr[rn(op)] = 0.f; }		// fldi0
OP(i1111_nnnn_1001_1101) { if (ctx->fpscr.PR == 0) ctx->fr[rn(op)] = 1.f; }		// fldi1
OP(i1111_nnnn_0001_1101) { ctx->fpul = ctx->fr_hex(rn(op)); }						// flds FRn,FPUL
OP(i1111_nnnn_0000_1101) { ctx->fr_hex(rn(op)) = ctx->fpul; }						// fsts FPUL,FRn
OP(i1111_nnnn_0010_1101) {															// float FPUL,FRn/DRn
	if (ctx->fpscr.PR == 0)
		ctx->fr[rn(op)] = (float)(s32)ctx->fpul;
	else
		setDrN(ctx, op, (double)(s32)ctx->fpul);
}
OP(i1111_nnnn_0011_1101)	// ftrc FRn/DRn,FPUL: truncation, saturating
{
	if (ctx->fpscr.PR == 0)
	{
		const float f = ctx->fr[rn(op)];
		if (std::isnan(f))
			ctx->fpul = 0x80000000;
		else {
			ctx->fpul = (u32)(s32)f;	// x86 gives 0x80000000 when out of range
			if ((s32)ctx->fpul > 0x7fffff80)
				ctx->fpul = 0x7fffffff;
			else if (ctx->fpul == 0x80000000 && f > 0)
				ctx->fpul = 0x7fffffff;
		}
	}
	else
	{
		const double f = drN(ctx, op);
		if (std::isnan(f))
			ctx->fpul = 0x80000000;
		else {
			ctx->fpul = (u32)(s32)f;
			if (ctx->fpul == 0x80000000 && f > 0)
				ctx->fpul = 0x7fffffff;
		}
	}
}
OP(i1111_nnnn_1011_1101) {															// fcnvds DRn,FPUL
	if (ctx->fpscr.PR == 1) {
		const float f = (float)drN(ctx, op);
		memcpy(&ctx->fpul, &f, 4);
	}
	else
		unsupportedFpu("fcnvds (single)");
}
OP(i1111_nnnn_1010_1101) {															// fcnvsd FPUL,DRn
	if (ctx->fpscr.PR == 1) {
		float f;
		memcpy(&f, &ctx->fpul, 4);
		setDrN(ctx, op, (double)f);
	}
	else
		unsupportedFpu("fcnvsd (single)");
}
OP(i1111_nnn0_1111_1101) {															// fsca FPUL,DRn: sine / cosine table
	const u32 n = rn(op) & 0xe;
	if (ctx->fpscr.PR == 0) {
		const u32 angle = ctx->fpul & 0xffff;
		ctx->fr[n] = sin_table[angle].u[0];
		ctx->fr[n + 1] = sin_table[angle].u[1];
	}
	else
		unsupportedFpu("fsca (double)");
}
OP(i1111_nnmm_1110_1101) {															// fipr FVm,FVn: dot product
	const u32 n = rn(op) & 0xc;
	const u32 m = (rn(op) & 3) << 2;
	if (ctx->fpscr.PR == 0) {
		double sum = (double)ctx->fr[n] * ctx->fr[m];
		for (u32 i = 1; i < 4; i++)
			sum += (double)ctx->fr[n + i] * ctx->fr[m + i];
		ctx->fr[n + 3] = fixNaN((float)sum);
	}
	else
		unsupportedFpu("fipr (double)");
}
OP(i1111_nn01_1111_1101) {															// ftrv XMTRX,FVn: matrix x vector
	const u32 n = rn(op) & 0xc;
	if (ctx->fpscr.PR == 0) {
		double v[4];
		for (u32 row = 0; row < 4; row++) {
			v[row] = (double)ctx->xf[row] * ctx->fr[n];
			for (u32 col = 1; col < 4; col++)
				v[row] += (double)ctx->xf[row + col * 4] * ctx->fr[n + col];
		}
		for (u32 row = 0; row < 4; row++)
			ctx->fr[n + row] = fixNaN((float)v[row]);
	}
	else
		unsupportedFpu("ftrv (double)");
}
OP(i1111_1011_1111_1101) { ctx->fpscr.FR = 1 - ctx->fpscr.FR; Sh4Context::UpdateFPSCR(ctx); }	// frchg
OP(i1111_0011_1111_1101) { ctx->fpscr.SZ = 1 - ctx->fpscr.SZ; }					// fschg

OP(i1111_nnnn_mmmm_1100) {															// fmov
	if (ctx->fpscr.SZ == 0)
		ctx->fr[rn(op)] = ctx->fr[rm(op)];
	else
		pairReg(ctx, rn(op)) = pairReg(ctx, rm(op));
}
// loads
OP(i1111_nnnn_mmmm_1000) {															// fmov @Rm,FRn
	const u32 a = ctx->r[rm(op)];
	if (ctx->fpscr.SZ == 0)
		ctx->fr_hex(rn(op)) = ReadMem32(a);
	else
		pairReg(ctx, rn(op)) = ReadMem64(a);
}
OP(i1111_nnnn_mmmm_0110) {															// fmov @(R0,Rm),FRn
	const u32 a = ctx->r[rm(op)] + ctx->r[0];
	if (ctx->fpscr.SZ == 0)
		ctx->fr_hex(rn(op)) = ReadMem32(a);
	else
		pairReg(ctx, rn(op)) = ReadMem64(a);
}
OP(i1111_nnnn_mmmm_1001) {															// fmov @Rm+,FRn
	const u32 m = rm(op);
	if (ctx->fpscr.SZ == 0) {
		ctx->fr_hex(rn(op)) = ReadMem32(ctx->r[m]);
		ctx->r[m] += 4;
	}
	else {
		pairReg(ctx, rn(op)) = ReadMem64(ctx->r[m]);
		ctx->r[m] += 8;
	}
}
// stores
OP(i1111_nnnn_mmmm_1010) {															// fmov FRm,@Rn
	const u32 a = ctx->r[rn(op)];
	if (ctx->fpscr.SZ == 0)
		WriteMem32(a, ctx->fr_hex(rm(op)));
	else
		WriteMem64(a, pairReg(ctx, rm(op)));
}
OP(i1111_nnnn_mmmm_0111) {															// fmov FRm,@(R0,Rn)
	const u32 a = ctx->r[0] + ctx->r[rn(op)];
	if (ctx->fpscr.SZ == 0)
		WriteMem32(a, ctx->fr_hex(rm(op)));
	else
		WriteMem64(a, pairReg(ctx, rm(op)));
}
OP(i1111_nnnn_mmmm_1011) {															// fmov FRm,@-Rn
	const u32 n = rn(op);
	if (ctx->fpscr.SZ == 0) {
		const u32 a = ctx->r[n] - 4;
		WriteMem32(a, ctx->fr_hex(rm(op)));
		ctx->r[n] = a;
	}
	else {
		const u32 a = ctx->r[n] - 8;
		WriteMem64(a, pairReg(ctx, rm(op)));
		ctx->r[n] = a;
	}
}
