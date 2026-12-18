// VIRTUA NBA - RECOMP: the AICA's effects DSP (phase 2, milestone 4).
//
// Replaces Flycast's DSP (core/hw/aica/dsp.cpp and its recompilers) behind the same interface
// (aica::dsp). The DSP runs its 128-step program once per sample: it reads the channels' sends
// (MIXS), keeps 24-bit values in TEMP (a ring indexed by the step and a counter that moves
// every sample) and in MEMS, reads and writes a delay ring buffer in sound RAM (16-bit
// floating point words) and outputs the effects (EFREG) that are mixed with EFSDL / EFPAN.
// Same arithmetic as Flycast's DSP interpreter (identical output, checked with
// LR_AUDIO_DUMP and the DSP enabled).
//
// The game programs the DSP (an effect such as reverb), but the DSP only runs with the
// "reicast_enable_dsp" option (config::DSPEnabled), off unless the frontend turns it on.
#include "hw/aica/dsp.h"
#include "hw/aica/aica.h"
#include "hw/aica/aica_if.h"
#include <algorithm>
#include <cstring>

namespace aica::dsp {

DSPState state;

// 24-bit value <-> 16-bit float (sign, 4-bit exponent, 11-bit mantissa) used in the ring buffer
u16 PACK(s32 val)
{
	const int sign = (val >> 23) & 1;
	u32 temp = (val ^ (val << 1)) & 0xFFFFFF;	// leading bits equal to the sign
	int exponent = 0;
	for (; exponent < 12 && !(temp & 0x800000); exponent++)
		temp <<= 1;
	val <<= exponent < 12 ? exponent : 11;
	return (u16)(((val >> 11) & 0x7FF) | (sign << 15) | (exponent << 11));
}

s32 UNPACK(u16 val)
{
	const int sign = (val >> 15) & 1;
	int exponent = (val >> 11) & 0xF;
	s32 v = ((val & 0x7FF) << 11) | (sign << 22);
	if (exponent > 11)
		exponent = 11;	// denormals
	else
		v ^= 1 << 22;	// normals: the hidden bit
	v |= sign << 23;
	v = (v << 8) >> 8;	// sign extend from 24 bits
	return v >> exponent;
}

namespace {

// one program step, decoded
struct Step {
	bool empty;
	u8 tra, twa, ira, iwa, ewa, shift, ysel, masa;
	bool twt, xsel, iwt, ewt, adrl, frcl, yrl, negb, zero, bsel, mwt, mrd, table, adreb, nxadr;
};
Step program[128];

void decode()
{
	for (int s = 0; s < 128; s++) {
		const u32 *w = DSPData->MPRO + s * 4;
		Step& i = program[s];
		i.empty = w[0] == 0 && w[1] == 0 && w[2] == 0 && w[3] == 0;
		i.tra = (w[0] >> 9) & 0x7F;  i.twt = w[0] & 0x100;  i.twa = (w[0] >> 1) & 0x7F;
		i.xsel = w[1] & 0x8000;      i.ysel = (w[1] >> 13) & 3; i.ira = (w[1] >> 7) & 0x3F;
		i.iwt = w[1] & 0x40;         i.iwa = (w[1] >> 1) & 0x1F;
		i.table = w[2] & 0x8000;     i.mwt = w[2] & 0x4000;   i.mrd = w[2] & 0x2000;
		i.ewt = w[2] & 0x1000;       i.ewa = (w[2] >> 8) & 0x0F;
		i.adrl = w[2] & 0x80;        i.frcl = w[2] & 0x40;    i.shift = (w[2] >> 4) & 3;
		i.yrl = w[2] & 8;            i.negb = w[2] & 4;       i.zero = w[2] & 2;  i.bsel = w[2] & 1;
		i.masa = (w[3] >> 9) & 0x3F; i.adreb = w[3] & 0x100;  i.nxadr = w[3] & 0x80;
	}
}

void run()
{
	s32 acc = 0, shifted = 0, x = 0, y = 0, b = 0, inputs = 0;
	s32 memval[4] = {};
	s32 frc = 0, yReg = 0;
	u32 adrs = 0;
	for (int s = 0; s < 128; s++) {
		const Step& i = program[s];
		if (i.empty) {	// a no-op step still multiplies TEMP by FRC_REG into ACC
			x = state.TEMP[state.MDEC_CT & 0x7F];
			y = frc;
			acc = (((s64)x * y) >> 12) + x;
			continue;
		}
		// inputs: MEMS, channel sends (20 bits), external (16 bits)
		inputs = i.ira <= 0x1f ? state.MEMS[i.ira] : i.ira <= 0x2f ? state.MIXS[i.ira - 0x20] << 4
				: i.ira <= 0x31 ? DSPData->EXTS[i.ira - 0x30] << 8 : 0;
		if (i.iwt)
			state.MEMS[i.iwa] = memval[s & 3];	// read by an earlier step
		const s32 temp = state.TEMP[(i.tra + state.MDEC_CT) & 0x7F];
		b = i.zero ? 0 : i.negb ? -(i.bsel ? acc : temp) : (i.bsel ? acc : temp);
		x = i.xsel ? inputs : temp;
		switch (i.ysel) {
		case 0: y = frc; break;
		case 1: y = ((s32)(s16)DSPData->COEF[s]) >> 3; break;	// coefficient, 13 bits
		case 2: y = yReg >> 11; break;
		default: y = (yReg >> 4) & 0x0FFF; break;
		}
		if (i.yrl)
			yReg = inputs;
		// the shifter sees the previous step's accumulator (1-step delay)
		shifted = (i.shift == 0 || i.shift == 3) ? acc : acc << 1;
		if (i.shift < 2)
			shifted = std::clamp(shifted, -0x00800000, 0x007FFFFF);
		acc = (((s64)x * y) >> 12) + b;
		if (i.twt)
			state.TEMP[(i.twa + state.MDEC_CT) & 0x7F] = shifted;
		if (i.frcl)
			frc = i.shift == 3 ? shifted & 0x0FFF : shifted >> 11;
		if ((s & 1) && (i.mrd || i.mwt)) {	// memory access on odd steps
			u32 addr = DSPData->MADRS[i.masa];
			if (i.adreb) addr += adrs & 0x0FFF;
			if (i.nxadr) addr++;
			if (!i.table) {
				addr += state.MDEC_CT;
				addr &= state.RBL;	// ring buffer
			}
			else
				addr &= 0xFFFF;
			addr = (addr << 1) + state.RBP;
			if (i.mrd)
				memval[(s + 2) & 3] = UNPACK(*(u16 *)&aica_ram[addr & ARAM_MASK]);	// available two steps later
			if (i.mwt)
				*(u16 *)&aica_ram[addr & ARAM_MASK] = PACK(shifted);
		}
		if (i.adrl)
			adrs = i.shift == 3 ? shifted >> 12 : inputs >> 16;
		if (i.ewt)
			DSPData->EFREG[i.ewa] = shifted >> 8;
	}
	if (--state.MDEC_CT == 0)
		state.MDEC_CT = state.RBL + 1;
}

} // namespace

void init()
{
	memset(&state, 0, sizeof(state));
	state.RBL = 0x8000 - 1;
	state.RBP = 0;
	state.MDEC_CT = 1;
	state.dirty = true;
}

void term()
{
	state.stopped = true;
}

void writeProg(u32 addr)
{
	if (addr >= 0x3400 && addr < 0x3C00)	// MPRO
		state.dirty = true;
}

void step()
{
	if (state.dirty) {	// program changed: decode, and skip it if empty
		state.dirty = false;
		state.stopped = true;
		for (u32 w : DSPData->MPRO)
			if (w != 0) {
				state.stopped = false;
				break;
			}
		if (!state.stopped)
			decode();
	}
	if (!state.stopped)
		run();
}

} // namespace aica::dsp
