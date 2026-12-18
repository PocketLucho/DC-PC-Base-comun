// VIRTUA NBA - RECOMP: the AICA's 64 sound channels and the output mix (phase 2, milestone 4).
//
// Replaces Flycast's channel engine (core/hw/aica/sgc_if.cpp) behind the same interface
// (aica::sgc). What the game's driver uses (vnba/docs/aica_survey.md): 16-bit, 8-bit and ADPCM
// samples with loops, the amplitude envelope, the low-pass filter and its envelope, pan and
// send levels; LFOs are programmed with depth 0 but still run. The arithmetic is Flycast's, so
// the output is identical sample for sample (checked with LR_AUDIO_DUMP), and so is the save
// state format.
//
// Per channel and per 44.1 kHz sample: interpolate between the two current samples, filter,
// attenuate (total level + envelope + LFO + send levels, in 0.375 dB steps), then advance the
// envelopes and the sample position (pitch from OCT/FNS, with the pitch LFO).
#include "hw/aica/sgc_if.h"
#include "hw/aica/aica.h"
#include "hw/aica/aica_if.h"
#include "hw/aica/aica_mem.h"
#include "hw/aica/dsp.h"
#include "audio/audiostream.h"
#include "hw/gdrom/gdrom_if.h"
#include "cfg/option.h"
#include "serialize.h"
#include <algorithm>
#include <cmath>

namespace aica::sgc {
namespace {

// --- tables ---
s32 volumeLut[16];		// 4-bit volumes (3 dB steps), x.15
s32 attLut[256 + 768];		// attenuation in 0.375 dB steps, x.15; >= 255: silent
// send levels (DISDL, IMXL, EFSDL...) as attenuations
const u32 kSendLevel[16] = { 255, 14 << 3, 13 << 3, 12 << 3, 11 << 3, 10 << 3, 9 << 3, 8 << 3,
	7 << 3, 6 << 3, 5 << 3, 4 << 3, 3 << 3, 2 << 3, 1 << 3, 0 };
// envelope times (ms) per effective rate
const double kAttackTime[64] = {
	-1, -1, 8100.0, 6900.0, 6000.0, 4800.0, 4000.0, 3400.0, 3000.0, 2400.0, 2000.0, 1700.0, 1500.0,
	1200.0, 1000.0, 860.0, 760.0, 600.0, 500.0, 430.0, 380.0, 300.0, 250.0, 220.0, 190.0, 150.0, 130.0, 110.0, 95.0,
	76.0, 63.0, 55.0, 47.0, 38.0, 31.0, 27.0, 24.0, 19.0, 15.0, 13.0, 12.0, 9.4, 7.9, 6.8, 6.0, 4.7, 3.8, 3.4, 3.0, 2.4,
	2.0, 1.8, 1.6, 1.3, 1.1, 0.93, 0.85, 0.65, 0.53, 0.44, 0.40, 0.35, 0.0, 0.0 };
const double kDecayTime[64] = {
	-1, -1, 118200.0, 101300.0, 88600.0, 70900.0, 59100.0, 50700.0, 44300.0, 35500.0, 29600.0, 25300.0, 22200.0, 17700.0,
	14800.0, 12700.0, 11100.0, 8900.0, 7400.0, 6300.0, 5500.0, 4400.0, 3700.0, 3200.0, 2800.0, 2200.0, 1800.0, 1600.0, 1400.0, 1100.0,
	920.0, 790.0, 690.0, 550.0, 460.0, 390.0, 340.0, 270.0, 230.0, 200.0, 170.0, 140.0, 110.0, 98.0, 85.0, 68.0, 57.0, 49.0, 43.0, 34.0,
	28.0, 25.0, 22.0, 18.0, 14.0, 12.0, 11.0, 8.5, 7.1, 6.1, 5.4, 4.3, 3.6, 3.1 };
const float kPlfoDepth[8] = { 0.f, 3.61f, 7.22f, 14.44f, 28.88f, 57.75f, 115.5f, 231.f };	// cents
int plfoScale[8][256];		// pitch LFO value -> step multiplier, x.10
constexpr int EG_BITS = 16;	// envelope fraction bits
constexpr int ATTACK_SHIFT = 16;
u32 attackSteps[64], decaySteps[64];
// ADPCM (Yamaha)
constexpr s32 kAdpcmQuant[8] = { 0x0e6, 0x0e6, 0x0e6, 0x0e6, 0x133, 0x199, 0x200, 0x266 };	// x.8
constexpr s32 kAdpcmScale[8] = { 1, 3, 5, 7, 9, 11, 13, 15 };	// x.3
// filter resonance per Q
const s32 kQTable[32] = { 2048, 1536, 1024, 512, 0, -256, -512, -768, -1024, -1280, -1536, -1792,
	-2048, -2176, -2304, -2432, -2560, -2688, -2816, -2944, -3072, -3136, -3200, -3264,
	-3328, -3392, -3456, -3520, -3584, -3648, -3712, -3776 };
constexpr u32 RAND_FACTOR = 0x41c64e6d, RAND_TERM = 0x3039;

template<typename T> T mulShift(T a, T b, int bits) { return (a * b) >> bits; }

struct Tables {
	Tables() {
		for (int i = 1; i < 16; i++)
			volumeLut[i] = (s32)((1 << 15) / pow(2.0, (15 - i) / 2.0));
		for (int i = 0; i < 256; i++)
			attLut[i] = (s32)((1 << 15) / pow(2.0, i / 16.0));
		const double allSteps = 1024 * (1 << EG_BITS) - 1;
		for (int i = 0; i < 64; i++) {
			const float ta = (float)kAttackTime[i], td = (float)kDecayTime[i];
			// attack: exponential, the steps a divisor of the value
			attackSteps[i] = ta < 0 ? 0 : ta == 0 ? 1 << ATTACK_SHIFT
					: (u32)lround((1.0 / (1.0 - 1.0 / pow(0x280, 1.0 / (44.1 * ta)))) * (1 << ATTACK_SHIFT));
			decaySteps[i] = td < 0 ? 0 : td == 0 ? (u32)allSteps : (u32)lround(allSteps / (44.1 * td));
		}
		for (int s = 0; s < 8; s++)
			for (int i = -128; i < 128; i++)
				plfoScale[s][i + 128] = (int)(1024.f * powf(2.f, kPlfoDepth[s] * i / 128.f / 1200.f));
	}
} tables;

// --- channel registers (16-bit words at channel * 0x80 + offset) ---
u16& creg(int ch, u32 off) { return *(u16 *)&aica_reg[ch * 0x80 + off]; }
u32 field(int ch, u32 off, int shift, int bits) { return (creg(ch, off) >> shift) & ((1u << bits) - 1); }
enum Fmt { PCM16, PCM8, ADPCM, ADPCM_STREAM, NOISE };
enum EG { ATTACK, DECAY1, DECAY2, RELEASE };
enum Lfo { SAW, SQUARE, TRIANGLE, RANDOM };

struct Channel
{
	int n;
	// registers, as used
	u32 pcms() { return field(n, 0x00, 7, 2); }
	u32 lpctl() { return field(n, 0x00, 9, 1); }
	u32 ssctl() { return field(n, 0x00, 10, 1); }
	u32 kyonb() { return field(n, 0x00, 14, 1); }
	u32 lpslnk() { return field(n, 0x14, 14, 1); }
	u32 krs() { return field(n, 0x14, 10, 4); }
	u32 fns() { return field(n, 0x18, 0, 10); }
	u32 oct() { return field(n, 0x18, 11, 4); }
	u32 voff() { return field(n, 0x28, 6, 1); }
	u32 flv(int i) { return field(n, 0x2C + i * 4, 0, 13); }

	// state (as in save states)
	u32 sa = 0, ca = 0;
	fp_22_10 step {};
	u32 pitch = 0;			// update rate, x.10
	SampleType s0 = 0, s1 = 0;
	u32 lsa = 0, lea = 0, leaAligned = 0;
	u8 looped = 0;
	s32 adpcmQuant = 0, adpcmLoopQuant = 0;
	SampleType adpcmLoopPrev = 0;
	bool adpcmInLoop = false;
	u32 noise = 0;
	u32 attLeft = 0, attRight = 0, attDsp = 0;
	SampleType *dspOut = nullptr;
	Fmt fmt = PCM16;
	struct { s32 val = 0; EG state = ATTACK; u32 ar = 0, d1r = 0, d2v = 0, d2r = 0, rr = 0; s32 value() const { return val >> EG_BITS; } } aeg;
	struct { u32 val = 0; EG state = ATTACK; SampleType prev1 = 0, prev2 = 0; s32 fract = 0, q = 0; u32 ar = 0, d1r = 0, d2r = 0, rr = 0; bool active = false; } feg;
	struct { u32 counter = 0, start = 0; u8 state = 0, alfo = 0, alfoShift = 0; fp_22_10 plfoStep {}; int *plfo = nullptr; Lfo alfoType = SAW, plfoType = SAW; } lfo;
	bool enabled = false;

	void setAeg(EG s) { aeg.state = s; if (s == RELEASE) creg(n, 0x00) &= ~(1 << 14); }	// KYONB reads 0
	void setFeg(EG s)
	{
		feg.state = s;
		if (s == ATTACK) {
			feg.val = flv(0) << EG_BITS;
			feg.prev1 = feg.prev2 = 0;
			feg.fract = 0;
		}
	}
	void disable() { enabled = false; setAeg(RELEASE); aeg.val = 0x3FF << EG_BITS; ca = 0; }

	void keyOn()
	{
		if (aeg.state != RELEASE)
			return;
		enabled = true;
		setAeg(ATTACK);
		aeg.val = 0x280 << EG_BITS;
		setFeg(ATTACK);
		ca = 0;
		step.full = 0;
		looped = 0;
		adpcmQuant = 127; adpcmLoopQuant = 0; adpcmLoopPrev = 0; adpcmInLoop = false;
		s0 = 0;
		decode(0, true);
	}
	void keyOff()
	{
		if (aeg.state == RELEASE)
			return;
		setAeg(RELEASE);
		setFeg(RELEASE);
	}

	// --- derived values, updated on register writes ---
	void updateFormat() { fmt = ssctl() ? NOISE : (Fmt)pcms(); }
	void updateSa() { sa = (field(n, 0x00, 0, 7) << 16) | creg(n, 0x04); if (pcms() == PCM16) sa &= ~1; }
	void updateLoop() { lsa = creg(n, 0x08); lea = creg(n, 0x0C); leaAligned = (lea + 3) & ~3; }
	u32 effRate(u32 rate)
	{
		u32 e = rate * 2;
		if (krs() < 0xF) {
			e += (fns() >> 9) & 1;
			e += std::max<int>(0, ((int)krs() + (int)(oct() ^ 8) - 8) * 2);
		}
		return std::min(e, 0x3fu);
	}
	void updateAeg()
	{
		aeg.ar = attackSteps[effRate(field(n, 0x10, 0, 5))];
		aeg.d1r = decaySteps[effRate(field(n, 0x10, 6, 5))];
		aeg.d2v = field(n, 0x14, 5, 5) << 5;
		aeg.d2r = decaySteps[effRate(field(n, 0x10, 11, 5))];
		aeg.rr = decaySteps[effRate(field(n, 0x14, 0, 5))];
	}
	void updatePitch()
	{
		u32 rate = 1024 | fns();
		if (oct() & 8) rate >>= 16 - oct();
		else rate <<= oct();
		pitch = rate;
	}
	void calcLfo()
	{
		auto wave = [&](Lfo type, bool pitchLfo) -> u32 {
			switch (type) {
			case SAW: return lfo.state;
			case SQUARE: return lfo.state & 0x80 ? 0xff : 0;
			case TRIANGLE: return ((lfo.state & 0x7f) ^ (lfo.state & 0x80 ? 0x7F : 0)) << 1;
			default: return (lfo.state * RAND_FACTOR + RAND_TERM) & 0xff;
			}
		};
		lfo.alfo = wave(lfo.alfoType, false) >> lfo.alfoShift;
		lfo.plfoStep.full = lfo.plfo[(u8)wave(lfo.plfoType, true)];
	}
	void updateLfo(bool restoring)
	{
		lfo.alfoType = (Lfo)field(n, 0x1C, 3, 2);
		lfo.plfoType = (Lfo)field(n, 0x1C, 8, 2);
		if (lfo.alfoType == RANDOM && lfo.plfoType == RANDOM) {	// frequency ignored
			lfo.start = 1;
			lfo.counter = 1;
		}
		else {
			const int f = field(n, 0x1C, 10, 5);
			const int g = 128 >> (f >> 2);
			const int o = (g - 1) * 4 + g * (((~f) & 3) + 1);
			lfo.start = o;
			if (!restoring)
				lfo.counter = o;
		}
		lfo.alfoShift = 8 - field(n, 0x1C, 0, 3);
		lfo.plfo = plfoScale[field(n, 0x1C, 5, 3)];
		if (field(n, 0x1C, 15, 1) && !restoring) {	// LFORE: reset
			lfo.state = 0;
			lfo.counter = lfo.start;
		}
		calcLfo();
	}
	void stepLfo()
	{
		if (--lfo.counter == 0) {
			lfo.state++;
			lfo.counter = lfo.start;
			calcLfo();
		}
		else if (lfo.alfoType == RANDOM || lfo.plfoType == RANDOM)
			calcLfo();	// the random waves change every sample (the other wave stays put)
	}
	void updateDspMix() { dspOut = &dsp::state.MIXS[field(n, 0x20, 0, 4)]; }
	void updateAtts()
	{
		const u32 tl = voff() ? 0 : field(n, 0x28, 8, 8);
		const u32 pan = field(n, 0x24, 0, 5);
		const u32 full = tl + kSendLevel[field(n, 0x24, 8, 4)];
		const u32 panned = full + kSendLevel[(~pan) & 0xF];
		attLeft = pan & 0x10 ? full : panned;	// 0x1x: right side attenuated
		attRight = pan & 0x10 ? panned : full;
		attDsp = tl + kSendLevel[field(n, 0x20, 4, 4)];
	}
	void updateFeg()
	{
		const u32 q = field(n, 0x28, 0, 5);
		feg.active = field(n, 0x28, 5, 1) == 0
				&& (flv(0) < 0x1ff8 || flv(1) < 0x1ff8 || flv(2) < 0x1ff8 || flv(3) < 0x1ff8 || flv(4) < 0x1ff8 || q != 4);
		if (!feg.active)
			return;
		feg.q = kQTable[q];
		feg.ar = decaySteps[effRate(field(n, 0x40, 8, 5))];
		feg.d1r = decaySteps[effRate(field(n, 0x40, 0, 5))];
		feg.d2r = decaySteps[effRate(field(n, 0x44, 8, 5))];
		feg.rr = decaySteps[effRate(field(n, 0x44, 0, 5))];
	}

	// --- sample decoding ---
	static SampleType adpcm(u32 nibble, s32 prev, s32& quant)
	{
		const s32 sign = 1 - 2 * (nibble / 8);
		const u32 data = nibble & 7;
		SampleType v = (quant * kAdpcmScale[data]) >> 3;
		if (v > 0x7FFF) v = 0x7FFF;
		v = sign * v + prev;
		quant = std::clamp((quant * kAdpcmQuant[data]) >> 8, 127, 24576);
		return std::clamp(v, -32768, 32767);
	}
	template<typename T> static T ram(u32 addr) { return *(const T *)&aica_ram[addr & ARAM_MASK & ~(sizeof(T) - 1)]; }

	// the samples at a and a + 1 (looping); only ADPCM decodes those it skips over (last false)
	void decode(u32 a, bool last)
	{
		if (!last && fmt != ADPCM && fmt != ADPCM_STREAM)
			return;
		u32 next = a + 1;
		const u32 end = fmt == ADPCM_STREAM ? leaAligned : lea;
		if (next >= end && end > lsa)
			next = lsa;
		SampleType a0, a1;
		switch (fmt) {
		case NOISE:
			noise = noise * RAND_FACTOR + RAND_TERM; a0 = (s32)noise >> 16;
			noise = noise * RAND_FACTOR + RAND_TERM; a1 = (s32)noise >> 16;
			break;
		case PCM16:
			a0 = ram<s16>(sa + a * 2);
			a1 = ram<s16>(sa + next * 2);
			break;
		case PCM8:
			a0 = ram<s8>(sa + a) << 8;
			a1 = ram<s8>(sa + next) << 8;
			break;
		default: {
			const u32 n0 = (ram<u8>(sa + (a >> 1)) >> ((a & 1) * 4)) & 0xF;
			const u32 n1 = (ram<u8>(sa + (next >> 1)) >> ((next & 1) * 4)) & 0xF;
			s32 q = adpcmQuant;
			if (a == lsa) {	// the loop restarts from the state at its start (not streams)
				if (!adpcmInLoop) {
					adpcmInLoop = true;
					adpcmLoopQuant = q;
					adpcmLoopPrev = s0;
				}
				else if (fmt == ADPCM) {
					q = adpcmLoopQuant;
					s0 = adpcmLoopPrev;
				}
			}
			a0 = adpcm(n0, s0, q);
			adpcmQuant = q;
			if (last) {
				SampleType prev = a0;
				if (fmt == ADPCM && next == lsa && adpcmInLoop) {
					q = adpcmLoopQuant;
					prev = adpcmLoopPrev;
				}
				a1 = adpcm(n1, prev, q);
			}
			else
				a1 = 0;
			break;
		}
		}
		s0 = a0;
		s1 = a1;
	}
	// advance the sample position by the pitch
	void stepStream()
	{
		step.full += mulShift<u32>(pitch, lfo.plfoStep.full, 10);
		fp_22_10 sp = step;
		step.ip = 0;
		const u32 end = fmt == ADPCM_STREAM ? leaAligned : lea;
		const bool linkDecay = lpslnk();
		const bool loop = lpctl();
		while (sp.ip > 0) {
			sp.ip--;
			u32 a = ca + 1;
			if (linkDecay && aeg.state == ATTACK && a >= lsa)
				setAeg(DECAY1);	// LPSLNK: decay starts at the loop
			if (a >= end) {
				if (lsa > end) {	// LSA past LEA: plays on to LSA, then stops (even when looping)
					if (a >= lsa) {
						looped = 1;
						a = 0;
						disable();
					}
				}
				else {
					looped = 1;
					if (!loop) {
						a = 0;
						disable();
					}
					else
						a = lsa;
				}
			}
			ca = a;
			decode(a, sp.ip == 0);
		}
	}

	void stepAeg()
	{
		switch (aeg.state) {
		case ATTACK:
			if (aeg.ar != 0) {
				aeg.val -= (s32)((((u64)aeg.val << ATTACK_SHIFT) / aeg.ar) + 1);
				if (aeg.value() <= 0) {
					if (!lpslnk())
						setAeg(DECAY1);
					aeg.val = 0;
				}
			}
			break;
		case DECAY1:
			aeg.val += aeg.d1r;
			if ((u32)aeg.value() >= aeg.d2v)
				setAeg(DECAY2);
			break;
		case DECAY2:
			aeg.val += aeg.d2r;
			if (aeg.value() >= 0x3FF) {
				aeg.val = 0x3FF << EG_BITS;
				setAeg(RELEASE);
			}
			break;
		case RELEASE:
			aeg.val += aeg.rr;
			if (aeg.value() >= 0x3FF)
				disable();
			break;
		}
	}
	// the filter envelope moves towards FLV1..FLV4 at each state's rate
	void stepFeg()
	{
		if (!feg.active)
			return;
		u32 delta, target;
		switch (feg.state) {
		case ATTACK: delta = feg.ar; target = flv(1); break;
		case DECAY1: delta = feg.d1r; target = flv(2); break;
		case DECAY2: delta = feg.d2r; target = flv(3); break;
		default: delta = feg.rr; target = flv(4); break;
		}
		target <<= EG_BITS;
		if (feg.val < target)
			feg.val += std::min(delta, target - feg.val);
		else if (feg.val > target)
			feg.val -= std::min(delta, feg.val - target);
		else if (feg.state < DECAY2)
			setFeg((EG)(feg.state + 1));
	}

	// resonant low-pass filter (two poles), cutoff from the filter envelope
	SampleType filter(SampleType s)
	{
		if (!feg.active)
			return s;
		constexpr u32 COEF_BITS = 30;
		const u32 fv = feg.val >> EG_BITS;
		const u32 exp = fv >> 9;
		const u32 mant = (fv & 0x1FF) | 0x200;
		u64 a0 = ((u64)mant << 30) >> ((15 - exp) * 2);
		a0 *= (mant - 1) / 8;
		a0 >>= (47 - COEF_BITS);
		s64 f = ((s64)mant << exp) << (COEF_BITS - 25);
		f += (s64)feg.q * f / 4096;
		const s64 b1 = 128ll * 1024 * (1 << (COEF_BITS - 16)) - (f + a0);
		const s64 b2 = 64ll * 1024 * (1 << (COEF_BITS - 16)) - f;
		if (exp == 0)
			feg.fract = 0;	// no residual signal
		const s64 mac = -(s64)a0 * s + b1 * feg.prev1 - b2 * feg.prev2 - feg.fract;
		s = mac >> COEF_BITS;
		feg.fract = ((s64)s << COEF_BITS) - mac;
		feg.prev2 = feg.prev1;
		s = std::clamp(s, -512 * 1024, 512 * 1024 - 1);
		feg.prev1 = s;
		return s;
	}

	// one output sample: left, right and DSP send
	void render(SampleType& left, SampleType& right, SampleType& dsp)
	{
		if (!enabled) {
			left = right = dsp = 0;
			return;
		}
		const SampleType fp = step.fp;
		SampleType s = mulShift(s0, 1024 - fp, 10) + mulShift(s1, fp, 10);
		s = filter(s << 4);
		u32 envAtt = 0;
		if (voff() == 0)
			envAtt = std::min<u32>(lfo.alfo + (aeg.value() >> 2), 255);
		const u32 maxAtt = 255 - envAtt;
		const s32 *lut = attLut + envAtt;
		left = mulShift<s64>(s, lut[std::min(attLeft, maxAtt)], 19);
		right = mulShift<s64>(s, lut[std::min(attRight, maxAtt)], 19);
		dsp = mulShift<s64>(s, lut[std::min(attDsp, maxAtt)], 15);
		stepAeg();
		if (enabled) {
			stepFeg();
			stepStream();
			stepLfo();
		}
	}

	void regWrite(u32 off, int size)
	{
		switch (off) {
		case 0x00: case 0x01:	// PCMS, SA, LPCTL, SSCTL, KYONB, KYONEX
			updateFormat();
			if (off == 0 || size == 2)
				updateSa();
			if ((off == 1 || size == 2) && (creg(n, 0x00) & 0x8000)) {
				creg(n, 0x00) &= ~0x8000;	// KYONEX: every channel keys on or off
				keyAll();
			}
			break;
		case 0x04: case 0x05: updateSa(); break;
		case 0x08: case 0x09: case 0x0C: case 0x0D: updateLoop(); break;
		case 0x10: case 0x11: updateAeg(); break;
		case 0x14: case 0x15: updateFormat(); updateAeg(); break;
		case 0x18: case 0x19: updatePitch(); updateAeg(); updateFeg(); break;
		case 0x1C: case 0x1D: updateLfo(false); break;
		case 0x20: updateDspMix(); updateAtts(); break;
		case 0x24: case 0x25: updateAtts(); break;
		case 0x28: case 0x29:
			if (size == 2 || off == 0x28)
				updateFeg();
			updateAtts();
			break;
		case 0x2C: case 0x2D: case 0x30: case 0x31: case 0x34: case 0x35: case 0x38: case 0x39:
		case 0x3C: case 0x3D: case 0x40: case 0x41: case 0x44: case 0x45:
			updateFeg();
			break;
		}
	}
	static void keyAll();
};

Channel channels[64];

void Channel::keyAll()
{
	for (Channel& c : channels) {
		if (c.kyonb()) c.keyOn();
		else c.keyOff();
	}
}

// 4-bit volume and pan (CD audio, DSP outputs)
void volumePan(SampleType v, u32 vol, u32 pan, SampleType& left, SampleType& right)
{
	const SampleType t = mulShift(v, volumeLut[vol], 15);
	const SampleType p = mulShift(t, volumeLut[0xF - (pan & 0xF)], 15);
	if (pan & 0x10) { left += t; right += p; }
	else { left += p; right += t; }
}

constexpr int CDDA_SIZE = 2352 / 2;
s16 cddaSector[CDDA_SIZE];
u32 cddaIndex = CDDA_SIZE;

} // namespace

void init()
{
	for (int i = 0; i < 64; i++) {
		Channel& c = channels[i];
		c.n = i;
		for (u32 off = 0; off < 0x80; off += 2)
			c.regWrite(off, 2);
		c.disable();
	}
	dsp::init();
}

void term()
{
	dsp::term();
}

void WriteChannelReg(u32 channel, u32 reg, int size)
{
	channels[channel].regWrite(reg, size);
}

void ReadCommonReg(u32 reg, bool byte)
{
	switch (reg) {
	case 0x2808: case 0x2809:	// MIDI input buffer: nothing
		if (!midiSendBuffer.empty()) {
			if (!byte || reg == 0x2808) {
				CommonData->MIBUF = midiSendBuffer.front();
				midiSendBuffer.pop_front();
			}
			CommonData->MIEMP = 0;
			CommonData->MIFUL = 1;
		}
		else {
			CommonData->MIEMP = 1;
			CommonData->MIFUL = 0;
		}
		CommonData->MIOVF = 0;
		CommonData->MOEMP = 1;
		CommonData->MOFUL = 0;
		break;
	case 0x2810: case 0x2811: {	// monitor of channel MSLC: envelope, its state, looped
		Channel& c = channels[CommonData->MSLC];
		CommonData->LP = c.looped;
		const s32 eg = c.aeg.value();
		CommonData->EG = eg > 0x3BF ? 0x1FFF : eg;
		CommonData->SGC = c.aeg.state;
		if (!byte || reg == 0x2811)
			c.looped = 0;	// read clears
		break;
	}
	case 0x2814: case 0x2815: {	// its position (a little before the loop end, as Flycast)
		const Channel& c = channels[CommonData->MSLC];
		CommonData->CA = c.ca;
		if (c.lea > c.lsa && c.lea > 3)
			CommonData->CA = std::min<u32>(CommonData->CA, c.lea - 3);
		break;
	}
	}
}

void vmuBeep(int, int) {}	// a Dreamcast VMU: not on this board

void AICA_Sample()
{
	SampleType left = 0, right = 0;
	memset(dsp::state.MIXS, 0, sizeof(dsp::state.MIXS));
	for (Channel& c : channels) {
		SampleType l, r, d;
		c.render(l, r, d);
		*c.dspOut += d;
		// with the DSP off, a channel sent only to it still plays (direct, attenuated)
		if (l + r == 0 && !config::DSPEnabled)
			l = r = d >> 4;
		left += l;
		right += r;
	}
	// external input (CD audio: silent on this board)
	if (cddaIndex >= CDDA_SIZE) {
		cddaIndex = 0;
		libCore_CDDA_Sector(cddaSector);
	}
	const s32 extL = cddaSector[cddaIndex], extR = cddaSector[cddaIndex + 1];
	cddaIndex += 2;
	volumePan(extL, dsp_out_vol[16].EFSDL, dsp_out_vol[16].EFPAN, left, right);
	volumePan(extR, dsp_out_vol[17].EFSDL, dsp_out_vol[17].EFPAN, left, right);
	DSPData->EXTS[0] = extL;
	DSPData->EXTS[1] = extR;
	if (config::DSPEnabled) {
		dsp::step();
		for (int i = 0; i < 16; i++)
			volumePan(*(s16 *)&DSPData->EFREG[i], dsp_out_vol[i].EFSDL, dsp_out_vol[i].EFPAN, left, right);
	}
#ifdef LIBRETRO
	if (settings.aica.muteAudio)
#else
	if (settings.input.fastForwardMode || settings.aica.muteAudio)
#endif
		return;
	if (CommonData->Mono)
		left = right = (left + right) >> 1;
	const s32 mvol = volumeLut[CommonData->MVOL];
	left = (s32)mulShift<s64>(left, mvol, 15);
	right = (s32)mulShift<s64>(right, mvol, 15);
	if (CommonData->DAC18B) {
		left >>= 2;
		right >>= 2;
	}
	WriteSample(std::clamp(right, -32768, 32767), std::clamp(left, -32768, 32767));
}

// same format as Flycast's (save states stay compatible)
void serialize(Serializer& ser)
{
	for (const Channel& c : channels) {
		ser << c.sa; ser << c.ca; ser << c.step; ser << c.s0; ser << c.s1;
		ser << c.looped;
		ser << c.adpcmQuant; ser << c.adpcmLoopQuant; ser << c.adpcmLoopPrev; ser << c.adpcmInLoop;
		ser << c.noise;
		ser << c.aeg.val; ser << c.aeg.state;
		ser << c.feg.val; ser << c.feg.state; ser << c.feg.prev1; ser << c.feg.prev2; ser << c.feg.fract;
		ser << c.lfo.counter; ser << c.lfo.state;
		ser << c.enabled;
	}
	// VMU beep (not on this board): active, attenuation, wave index, wave step
	ser << false; ser << (int)256; ser << (u32)0; ser << (int)0;
	ser << cddaSector;
	ser << cddaIndex;
	ser << (u32)midiSendBuffer.size();
	for (u8 b : midiSendBuffer)
		ser << b;
}

void deserialize(Deserializer& deser)
{
	for (Channel& c : channels) {
		deser >> c.sa; deser >> c.ca; deser >> c.step;
		c.updatePitch();
		deser >> c.s0; deser >> c.s1;
		deser >> c.looped;
		c.updateLoop();
		deser >> c.adpcmQuant; deser >> c.adpcmLoopQuant; deser >> c.adpcmLoopPrev; deser >> c.adpcmInLoop;
		deser >> c.noise;
		c.updateAtts();
		c.updateDspMix();
		deser >> c.aeg.val; deser >> c.aeg.state;
		c.setAeg(c.aeg.state);
		c.updateAeg();
		deser >> c.feg.val; deser >> c.feg.state; deser >> c.feg.prev1; deser >> c.feg.prev2;
		if (deser.version() >= Deserializer::V56)
			deser >> c.feg.fract;
		else
			c.feg.fract = c.feg.prev1 = c.feg.prev2 = 0;
		c.setFeg(c.feg.state);
		c.updateFeg();
		c.updateFormat();
		deser >> c.lfo.counter; deser >> c.lfo.state;
		c.updateLfo(true);
		deser >> c.enabled;
	}
	// VMU beep
	if (deser.version() < Deserializer::V49) {
		if (deser.version() >= Deserializer::V22) {
			deser.skip<int>(); deser.skip<int>(); deser.skip<int>();
		}
	}
	else {
		bool active; int att; u32 idx; int step;
		deser >> active; deser >> att; deser >> idx; deser >> step;
	}
	deser >> cddaSector;
	deser >> cddaIndex;
	midiSendBuffer.clear();
	if (deser.version() >= Deserializer::V28) {
		u32 size;
		deser >> size;
		for (u32 i = 0; i < size; i++) {
			u8 b;
			deser >> b;
			midiSendBuffer.push_back(b);
		}
	}
}

} // namespace aica::sgc
