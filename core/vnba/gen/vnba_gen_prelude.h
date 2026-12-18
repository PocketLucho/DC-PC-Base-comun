// VIRTUA NBA - RECOMP: included by every file of the game module the builder generates
// (core/vnba/gen/vnba_gen.cpp). The blocks call the program's interpreter functions (OpPtr, set
// up by aot_dll_shim.cpp) and aot_update_intc.
#pragma once
#include "hw/sh4/aot/aot_runtime.h"
#include "hw/sh4/sh4_opcode_list.h"

// block linking (see aot_dll_shim.cpp): one cell per block, the executor's write epoch
extern u32 vnba_link[];
extern const volatile u32 *vnba_epoch;

// A DIV0U / DIV0S followed by 32 x (ROTCL r1 ; DIV1 r2,r3) is one 64/32-bit division, done at
// once as the recompiled code always did (the DIV0 itself is not run: Q and M keep their values).
// r1: dividend low / quotient, r2: divisor, r3: dividend high / remainder.
static inline s32 vnba_div32_fixup(s32 a, s32 b, u32 T)
{
	// the sign of the quotient is in bit 31 of T
	if (!(T & 0x80000000)) {
		if (!(T & 1))
			a -= b;
	}
	else {
		if (b > 0)		// 2's complement -> 1's complement
			a--;
		if (T & 1)
			a += b;
	}
	return a;
}

static inline void vnba_div32u(Sh4Context *ctx, int r1, int r2, int r3)
{
	const u64 dividend = ((u64)ctx->r[r3] << 32) | ctx->r[r1];
	const u32 divisor = ctx->r[r2];
	u32 quo, rem;
	if (divisor != 0) {
		quo = (u32)(dividend / divisor);
		rem = (u32)(dividend % divisor);
	}
	else {
		quo = 0;
		rem = (u32)dividend;
	}
	ctx->r[r1] = quo;
	ctx->r[r3] = rem;
	ctx->sr.T = ctx->r[r1] & 1;
	ctx->r[r1] >>= 1;
	ctx->r[r3] = (u32)vnba_div32_fixup((s32)ctx->r[r3], (s32)ctx->r[r2], ctx->sr.T);
}

static inline void vnba_div32s(Sh4Context *ctx, int r1, int r2, int r3)
{
	ctx->sr.T = (ctx->r[r3] ^ ctx->r[r2]) & 0x80000000;		// quotient sign
	const s32 d = (s32)ctx->r[r2], hi = (s32)ctx->r[r3];
	s64 dividend = ((s64)hi << 32) | ctx->r[r1];
	if (dividend < 0)		// 1's complement -> 2's complement
		dividend++;
	s32 quo = (s32)(d ? dividend / d : 0);
	s32 rem = (s32)(dividend - (s64)quo * d);
	if ((hi ^ d) & 0x80000000)	// 2's complement -> 1's complement
		quo--;
	else if (hi < 0)
		rem--;
	ctx->r[r1] = (u32)quo;
	ctx->r[r3] = (u32)rem;
	const u32 lsb = ctx->r[r1] & 1;
	ctx->r[r1] = (u32)((s32)ctx->r[r1] >> 1);
	ctx->sr.T |= lsb;
	ctx->r[r3] = (u32)vnba_div32_fixup((s32)ctx->r[r3], (s32)ctx->r[r2], ctx->sr.T);
	ctx->sr.T &= 1;
}
