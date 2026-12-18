// VIRTUA NBA - RECOMP: FSCA sine / cosine table (phase 2, milestone 6).
// Replaces Flycast's hw/sh4/sh4_rom.cpp when VNBA_OWN_SH4 is on.
//
// FSCA returns sin and cos of a 16-bit angle (0x10000 = one turn) from an internal table.
// The quarter values below are the chip's results as measured on hardware (data file
// hw/sh4/fsca-table.h: sin for angles 0-0x7FFF); the rest follows by symmetry. The exact bits
// matter: the game was validated with them, and some programs depend on sin(0x8000) being +0.
#include "types.h"
#include "hw/sh4/sh4_rom.h"
#include <cstring>

f32_x2 sin_table[0x10000];

namespace {

const u32 measuredSin[0x8000] = {
#include "hw/sh4/fsca-table.h"
};

struct BuildTable
{
	BuildTable()
	{
		for (u32 i = 0; i < 0x10000; i++) {
			float s;
			memcpy(&s, &measuredSin[i & 0x7FFF], 4);
			sin_table[i].u[0] = i < 0x8000 ? s : -s;	// sin(x + pi) = -sin(x)
		}
		verify(sin_table[0x8000].u[0] == 0);
		for (u32 i = 0; i < 0x10000; i++)	// cos(x) = sin(x + pi/2)
			sin_table[i].u[1] = sin_table[(i + 0x4000) & 0xFFFF].u[0];
	}
} buildTable;

} // namespace
