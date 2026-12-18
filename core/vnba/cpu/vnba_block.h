// VIRTUA NBA - RECOMP: block analysis for the interpreter fallback (see vnba_block.cpp).
#pragma once
#include "types.h"
#include "hw/sh4/sh4_if.h"

namespace vnba::sh4 {

enum class BlockEnd { Interrupt, StaticJump, StaticCall, DynamicJump, DynamicCall, DynamicReturn,
	DynamicInterrupt, StaticInterrupt, CondFalse, CondTrue };

struct BlockInfo
{
	u32 pc = 0;
	u32 size = 0;		// bytes
	u32 cycles = 0;		// SH-4 cycles charged for the whole block
	BlockEnd end = BlockEnd::Interrupt;
	// successors known statically (kNoAddress if none), as the recompiler's decoder records them
	u32 jump = kNoAddress;	// branch target (or where the block stops: limit, FPSCR / SR write)
	u32 next = kNoAddress;	// fall-through after a conditional branch or a dynamic end
	bool hasFpu = false;	// contains FPU instructions (its code depends on FPSCR.PR / SZ)

	static constexpr u32 kNoAddress = 0xFFFFFFFF;

	bool checksInterrupts() const {
		return end == BlockEnd::StaticInterrupt || end == BlockEnd::DynamicInterrupt;
	}
};

// false: an exception was raised instead (already delivered to the CPU)
bool analyzeBlock(u32 pc, const fpscr_t& fpu, BlockInfo& out);

} // namespace vnba::sh4
