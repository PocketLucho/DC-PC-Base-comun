// VIRTUA NBA - RECOMP: own ARM7 interpreter core (phase 2, milestone 4).
//
// The AICA's sound CPU (an ARM7DI at ~22.5 MHz running Sega's sound driver from sound RAM).
// The core is independent of the memory map: Bus provides
//   u32 fetch(u32 addr); u8/u16/u32 read8/read16/read32(u32 addr); write8/16/32(u32 addr, v)
// (read32 of an unaligned address returns the word rotated, as the CPU does).
//
// The register file uses the same layout as Flycast's (aica::arm::Arm7Reg indices), so the
// sound CPU's state in save states is unchanged. Timing follows Flycast's ARM interpreter: 6
// cycles per instruction plus the instruction's extra cycles (checked instruction by
// instruction against it by vnba/tools/arm7_fuzz).
#pragma once
#include "types.h"
#include "hw/arm7/arm7.h"

namespace vnba::arm7 {

using aica::arm::reg_pair;
using namespace aica::arm;	// register indices

// the parts of the CPU state outside the register file
struct CpuFlags {
	bool *irqEnable, *fiqEnable;
	int *mode;
	bool *enabled;
	bool *fiqLine;		// the AICA interrupt controller's output (FIQ pin)
};

template<typename Bus>
class Core
{
public:
	reg_pair *r;
	CpuFlags f;
	Bus *bus;

	Core(reg_pair *regs, CpuFlags flags, Bus *b) : r(regs), f(flags), bus(b) {}

	u32& nextPc() { return r[R15_ARM_NEXT].I; }

	// --- PSR handling ---
	bool flagN() const { return r[RN_PSR_FLAGS].FLG.N; }
	bool flagZ() const { return r[RN_PSR_FLAGS].FLG.Z; }
	bool flagC() const { return r[RN_PSR_FLAGS].FLG.C; }
	bool flagV() const { return r[RN_PSR_FLAGS].FLG.V; }
	void setN(bool v) { r[RN_PSR_FLAGS].FLG.N = v; }
	void setZ(bool v) { r[RN_PSR_FLAGS].FLG.Z = v; }
	void setC(bool v) { r[RN_PSR_FLAGS].FLG.C = v; }
	void setV(bool v) { r[RN_PSR_FLAGS].FLG.V = v; }
	void setNZ(u32 v) { setN(v >> 31); setZ(v == 0); }

	// the CPSR register from the separately kept flags, mode and interrupt enables
	void updateCpsr()
	{
		u32 cpsr = (r[RN_CPSR].I & 0x40) | (r[RN_PSR_FLAGS].FLG.NZCV << 28);
		if (!*f.fiqEnable) cpsr |= 0x40;
		if (!*f.irqEnable) cpsr |= 0x80;
		cpsr |= *f.mode & 0x1f;
		r[RN_CPSR].I = cpsr;
	}
	// flags and interrupt enables from the CPSR register
	void updateFlags()
	{
		const u32 cpsr = r[RN_CPSR].I;
		r[RN_PSR_FLAGS].FLG.NZCV = cpsr >> 28;
		*f.irqEnable = !(cpsr & 0x80);
		*f.fiqEnable = !(cpsr & 0x40);
		updateInterruptLine();
	}
	void updateInterruptLine() { r[INTR_PEND].I = *f.fiqLine && *f.fiqEnable; }

	// Switch to another mode's register bank. With saveState, the old CPSR goes into the new
	// mode's SPSR (exception entry); otherwise the new mode's SPSR is its banked one. Entering
	// a privileged mode other than FIQ (and user mode) also loads the CPSR from the SPSR seen
	// before the switch, as Flycast's ARM core does.
	void switchMode(int mode, bool saveState)
	{
		updateCpsr();
		auto swap = [this](int a, int b) { u32 t = r[b].I; r[b].I = r[a].I; r[a].I = t; };
		switch (*f.mode) {	// bank out
		case 0x10: case 0x1f: r[R13_USR].I = r[13].I; r[R14_USR].I = r[14].I; r[RN_SPSR].I = r[RN_CPSR].I; break;
		case 0x11:
			for (int i = 0; i < 5; i++) swap(R8_FIQ + i, 8 + i);
			r[R13_FIQ].I = r[13].I; r[R14_FIQ].I = r[14].I; r[SPSR_FIQ].I = r[RN_SPSR].I; break;
		case 0x12: r[R13_IRQ].I = r[13].I; r[R14_IRQ].I = r[14].I; r[SPSR_IRQ].I = r[RN_SPSR].I; break;
		case 0x13: r[R13_SVC].I = r[13].I; r[R14_SVC].I = r[14].I; r[SPSR_SVC].I = r[RN_SPSR].I; break;
		case 0x17: r[R13_ABT].I = r[13].I; r[R14_ABT].I = r[14].I; r[SPSR_ABT].I = r[RN_SPSR].I; break;
		case 0x1b: r[R13_UND].I = r[13].I; r[R14_UND].I = r[14].I; r[SPSR_UND].I = r[RN_SPSR].I; break;
		}
		const u32 cpsr = r[RN_CPSR].I, spsr = r[RN_SPSR].I;
		auto bankIn = [&](int r13, int r14, int spsrReg, bool loadCpsr) {
			r[13].I = r[r13].I; r[14].I = r[r14].I;
			if (loadCpsr) r[RN_CPSR].I = spsr;
			r[RN_SPSR].I = saveState ? cpsr : r[spsrReg].I;
		};
		switch (mode) {	// bank in
		case 0x10: case 0x1f: r[13].I = r[R13_USR].I; r[14].I = r[R14_USR].I; r[RN_CPSR].I = spsr; break;
		case 0x11:
			for (int i = 0; i < 5; i++) swap(8 + i, R8_FIQ + i);
			bankIn(R13_FIQ, R14_FIQ, SPSR_FIQ, false); break;
		case 0x12: bankIn(R13_IRQ, R14_IRQ, SPSR_IRQ, true); break;
		case 0x13: bankIn(R13_SVC, R14_SVC, SPSR_SVC, true); break;
		case 0x17: bankIn(R13_ABT, R14_ABT, SPSR_ABT, true); break;
		case 0x1b: bankIn(R13_UND, R14_UND, SPSR_UND, true); break;
		default:	// an invalid mode: the CPU stops
			*f.enabled = false;
			break;
		}
		*f.mode = mode;
		updateFlags();
		updateCpsr();
	}

	void exception(int mode, u32 vector, u32 returnAddr)
	{
		switchMode(mode, true);
		r[14].I = returnAddr;
		*f.irqEnable = false;
		nextPc() = vector;
	}
	void fiq()
	{
		const u32 ret = nextPc() + 4;
		switchMode(0x11, true);
		r[14].I = ret;
		*f.irqEnable = false;
		*f.fiqEnable = false;
		updateInterruptLine();
		nextPc() = 0x1c;
	}

	// --- execution ---
	bool condition(u32 cond) const
	{
		switch (cond) {
		case 0x0: return flagZ();
		case 0x1: return !flagZ();
		case 0x2: return flagC();
		case 0x3: return !flagC();
		case 0x4: return flagN();
		case 0x5: return !flagN();
		case 0x6: return flagV();
		case 0x7: return !flagV();
		case 0x8: return flagC() && !flagZ();
		case 0x9: return !flagC() || flagZ();
		case 0xa: return flagN() == flagV();
		case 0xb: return flagN() != flagV();
		case 0xc: return !flagZ() && flagN() == flagV();
		case 0xd: return flagZ() || flagN() != flagV();
		case 0xe: return true;
		default: return false;	// NV
		}
	}

	void jump(u32 addr) { nextPc() = addr & ~3u; r[15].I = nextPc() + 4; }

	// executes the instruction at nextPc(); returns its cycles
	int step()
	{
		const u32 pc = nextPc();
		r[15].I = pc + 8;
		const u32 op = bus->fetch(pc);
		nextPc() = pc + 4;
		int cycles = 6;
		if (!condition(op >> 28))
			return cycles;

		// decoded on bits 27-20 and 7-4, the "should be" fields ignored (as Flycast)
		const u32 hi = (op >> 20) & 0xff, lo = (op >> 4) & 15;
		switch ((op >> 25) & 7) {
		case 0:
			if (lo == 9) {
				if (hi <= 0x03) return cycles + multiply(op);
				if (hi >= 0x08 && hi <= 0x0f) return cycles + multiplyLong(op);
				if (hi == 0x10 || hi == 0x14) { swap(op); return cycles; }
				undefined();
				return cycles;
			}
			if (lo == 0xb || lo == 0xd || lo == 0xf) {	// halfword transfers (ARMv4): signed loads only
				if ((hi & 1) && lo != 0xb)
					return cycles + signedLoad(op);
				undefined();
				return cycles;
			}
			if (hi == 0x10 || hi == 0x12 || hi == 0x14 || hi == 0x16) {	// TST..CMN without S: PSR transfers
				if (lo != 0) undefined();
				else if (hi & 2) msr(op, r[op & 15].I);
				else mrs(op);
				return cycles;
			}
			return cycles + dataProcessing(op);
		case 1:
			if (hi == 0x32 || hi == 0x36) { msr(op, ror(op & 0xff, ((op >> 8) & 15) * 2)); return cycles; }
			if (hi == 0x30 || hi == 0x34) { undefined(); return cycles; }
			return cycles + dataProcessing(op);
		case 2: case 3:
			if ((op & 0x02000010) == 0x02000010) { undefined(); return cycles; }
			return cycles + singleTransfer(op);
		case 4:
			return cycles + blockTransfer(op);
		case 5: {	// B, BL
			s32 offset = (s32)(op << 8) >> 6;
			if (op & (1 << 24))
				r[14].I = pc + 4;
			jump(r[15].I + offset);
			return cycles + 3;
		}
		case 6:
			undefined();
			return cycles;
		default:
			if ((op & 0x0F000000) == 0x0F000000) {	// SWI
				exception(0x13, 0x08, nextPc() + 4);
				return cycles + 3;
			}
			undefined();
			return cycles;
		}
	}

private:
	static u32 ror(u32 v, u32 s) { s &= 31; return s ? (v >> s) | (v << (32 - s)) : v; }

	// (Flycast returns from exceptions 8 bytes after the instruction)
	void undefined() { exception(0x1b, 0x04, nextPc() + 4); }

	// shifter operand of a data processing instruction; carry out in carry
	u32 operand2(u32 op, bool& carry, int& cycles)
	{
		carry = flagC();
		if (op & (1 << 25)) {
			const u32 rot = ((op >> 8) & 15) * 2;
			const u32 v = ror(op & 0xff, rot);
			if (rot)
				carry = v >> 31;
			return v;
		}
		const u32 type = (op >> 5) & 3;
		if (!(op & 0x10)) {	// shift by immediate
			const u32 rm = r[op & 15].I;
			const u32 s = (op >> 7) & 31;
			switch (type) {
			case 0: if (s) carry = (rm >> (32 - s)) & 1; return s ? rm << s : rm;
			case 1: if (s) { carry = (rm >> (s - 1)) & 1; return rm >> s; } carry = rm >> 31; return 0;
			case 2: if (s) { carry = ((s32)rm >> (s - 1)) & 1; return (s32)rm >> s; } carry = rm >> 31; return (s32)rm >> 31;
			default:
				if (s) { carry = (rm >> (s - 1)) & 1; return ror(rm, s); }
				carry = rm & 1; return (rm >> 1) | ((u32)flagC() << 31);	// RRX
			}
		}
		// shift by register: one more cycle, PC reads 12 ahead (but the shift register)
		cycles++;
		const u32 s = r[(op >> 8) & 15].I & 0xff;
		r[15].I += 4;
		const u32 rm = r[op & 15].I;
		switch (type) {
		case 0:
			if (s == 0) return rm;
			if (s < 32) { carry = (rm >> (32 - s)) & 1; return rm << s; }
			carry = s == 32 ? rm & 1 : 0; return 0;
		case 1:
			if (s == 0) return rm;
			if (s < 32) { carry = (rm >> (s - 1)) & 1; return rm >> s; }
			carry = s == 32 ? rm >> 31 : 0; return 0;
		case 2:
			if (s == 0) return rm;
			if (s < 32) { carry = ((s32)rm >> (s - 1)) & 1; return (s32)rm >> s; }
			carry = rm >> 31; return (s32)rm >> 31;
		default:
			if ((s & 31) == 0) { carry = rm >> 31; return rm; }	// also by 0 (Flycast)
			carry = (rm >> ((s & 31) - 1)) & 1; return ror(rm, s);
		}
	}

	int dataProcessing(u32 op)
	{
		int cycles = 0;
		bool shiftCarry;
		const u32 b = operand2(op, shiftCarry, cycles);
		const u32 a = r[(op >> 16) & 15].I;
		const u32 rd = (op >> 12) & 15;
		const bool s = op & (1 << 20);
		const bool toPc = rd == 15;
		const u32 opc = (op >> 21) & 15;
		const bool compare = opc >= 8 && opc <= 11;
		// with rd = pc, S restores the CPSR instead (but comparisons still set the flags)
		const bool flags = s && (!toPc || compare);
		u32 res = 0;
		bool write = true;
		auto logical = [&](u32 v) { res = v; if (flags) { setNZ(v); setC(shiftCarry); } };
		auto add = [&](u32 x, u32 y, u32 c) {
			res = x + y + c;
			if (flags) {
				setNZ(res);
				setC(((x >> 31) & (y >> 31)) | ((x >> 31) & ~(res >> 31)) | ((y >> 31) & ~(res >> 31)));
				setV(((x >> 31) & (y >> 31) & ~(res >> 31)) | (~(x >> 31) & ~(y >> 31) & (res >> 31) & 1));
			}
		};
		auto sub = [&](u32 x, u32 y, u32 borrow) {
			res = x - y - borrow;
			if (flags) {
				setNZ(res);
				setC((((x >> 31) & ~(y >> 31)) | ((x >> 31) & ~(res >> 31)) | (~(y >> 31) & ~(res >> 31))) & 1);
				setV((((x >> 31) & ~(y >> 31) & ~(res >> 31)) | (~(x >> 31) & (y >> 31) & (res >> 31))) & 1);
			}
		};
		switch (opc) {
		case 0x0: logical(a & b); break;
		case 0x1: logical(a ^ b); break;
		case 0x2: sub(a, b, 0); break;
		case 0x3: sub(b, a, 0); break;
		case 0x4: add(a, b, 0); break;
		case 0x5: add(a, b, flagC()); break;
		case 0x6: sub(a, b, !flagC()); break;
		case 0x7: sub(b, a, !flagC()); break;
		case 0x8: logical(a & b); write = false; break;
		case 0x9: logical(a ^ b); write = false; break;
		case 0xa: sub(a, b, 0); write = false; break;
		case 0xb: add(a, b, 0); write = false; break;
		case 0xc: logical(a | b); break;
		case 0xd: logical(b); break;
		case 0xe: logical(a & ~b); break;
		default: logical(~b); break;
		}
		if (!toPc) {
			if (write)
				r[rd].I = res;
			return cycles;
		}
		if (write)
			r[15].I = res;
		if (s) {	// return from exception: CPSR from SPSR
			cycles++;
			switchMode(r[RN_SPSR].I & 0x1f, false);
		}
		jump(r[15].I);
		return cycles;
	}

	int multiplyCycles(u32 rs, int base)
	{
		if ((s32)rs < 0) rs = ~rs;
		return (rs & 0xFFFFFF00) == 0 ? base : (rs & 0xFFFF0000) == 0 ? base + 1 : (rs & 0xFF000000) == 0 ? base + 2 : base + 3;
	}
	int multiply(u32 op)
	{
		const u32 rd = (op >> 16) & 15;
		const u32 rs = r[(op >> 8) & 15].I;
		const bool acc = op & (1 << 21);
		u32 res = r[op & 15].I * rs;
		if (acc)
			res += r[(op >> 12) & 15].I;
		r[rd].I = res;
		if (op & (1 << 20))
			setNZ(res);
		return multiplyCycles(rs, acc ? 3 : 2);
	}
	int multiplyLong(u32 op)
	{
		const u32 lo = (op >> 12) & 15, hi = (op >> 16) & 15;
		const u32 rm = r[op & 15].I, rs = r[(op >> 8) & 15].I;
		const bool sign = op & (1 << 22), acc = op & (1 << 21);
		u64 res = sign ? (u64)((s64)(s32)rm * (s32)rs) : (u64)rm * rs;
		if (acc)
			res += ((u64)r[hi].I << 32) | r[lo].I;
		r[lo].I = (u32)res;
		r[hi].I = (u32)(res >> 32);
		if (op & (1 << 20)) {
			setN(res >> 63);
			setZ(res == 0);
		}
		u32 m = rs;
		if (sign && (s32)m < 0) m = ~m;
		const int base = acc ? 3 : 2;
		return (m & 0xFFFFFF00) == 0 ? base : (m & 0xFFFF0000) == 0 ? base + 1 : (m & 0xFF000000) == 0 ? base + 2 : base + 3;
	}
	void swap(u32 op)
	{
		const u32 addr = r[(op >> 16) & 15].I;
		const u32 rm = r[op & 15].I;
		const u32 rd = (op >> 12) & 15;
		if (op & (1 << 22)) {
			const u32 v = bus->read8(addr);
			bus->write8(addr, (u8)rm);
			r[rd].I = v;
		}
		else {
			const u32 v = bus->read32(addr);
			bus->write32(addr, rm);
			r[rd].I = v;
		}
	}
	// LDRSB / LDRSH (ARMv4; Flycast's interpreter has these but not LDRH / STRH). A load
	// into pc does not jump.
	int signedLoad(u32 op)
	{
		const u32 rn = (op >> 16) & 15, rd = (op >> 12) & 15;
		const bool pre = op & (1 << 24), up = op & (1 << 23), wb = op & (1 << 21);
		const u32 offset = (op & (1 << 22)) ? ((op & 15) | ((op >> 4) & 0xf0)) : r[op & 15].I;
		u32 addr = r[rn].I;
		const u32 moved = up ? addr + offset : addr - offset;
		if (pre) addr = moved;
		r[rd].I = (op & 0x20) ? (u32)(s32)(s16)bus->read16(addr) : (u32)(s32)(s8)bus->read8(addr);
		if (rd != rn && (!pre || wb))
			r[rn].I = moved;
		return 4;
	}
	int singleTransfer(u32 op)
	{
		const u32 rn = (op >> 16) & 15, rd = (op >> 12) & 15;
		const bool reg = op & (1 << 25), pre = op & (1 << 24), up = op & (1 << 23);
		const bool byte = op & (1 << 22), wb = op & (1 << 21), load = op & (1 << 20);
		u32 offset;
		if (!reg)
			offset = op & 0xfff;
		else {
			const u32 rm = r[op & 15].I, s = (op >> 7) & 31;
			switch ((op >> 5) & 3) {
			case 0: offset = rm << s; break;
			case 1: offset = s ? rm >> s : 0; break;
			case 2: offset = s ? (u32)((s32)rm >> s) : (u32)((s32)rm >> 31); break;
			default: offset = s ? ror(rm, s) : (rm >> 1) | ((u32)flagC() << 31); break;
			}
		}
		u32 addr = r[rn].I;
		const u32 moved = up ? addr + offset : addr - offset;
		if (pre) addr = moved;
		const bool writeBack = !pre || wb;
		if (load) {
			r[rd].I = byte ? bus->read8(addr) : bus->read32(addr);
			int cycles = 4;
			if (writeBack && rd != rn)
				r[rn].I = moved;
			// a word load into pc jumps (not bytes, nor the user-mode "T" form with an
			// immediate offset: Flycast)
			if (rd == 15 && !byte && !(!pre && wb && !reg)) { cycles += 2; jump(r[15].I); }
			return cycles;
		}
		// pre-indexed with write-back: the base is updated first (and stored if it is rd);
		// pc stores as pc + 8 (Flycast)
		if (pre && wb)
			r[rn].I = moved;
		const u32 v = r[rd].I;
		if (byte) bus->write8(addr, (u8)v);
		else bus->write32(addr, v);
		if (!pre)
			r[rn].I = moved;
		return 3;
	}
	int blockTransfer(u32 op)
	{
		const u32 rn = (op >> 16) & 15;
		const bool pre = op & (1 << 24), up = op & (1 << 23), psr = op & (1 << 22);
		const bool wb = op & (1 << 21), load = op & (1 << 20);
		const u32 list = op & 0xffff;
		const int count = __builtin_popcount(list);
		u32 base = r[rn].I;
		// lowest register at the lowest address
		u32 addr = up ? base : base - count * 4;
		if (pre == up) addr += 4;
		addr &= ~3u;	// word accesses
		const u32 newBase = up ? base + count * 4 : base - count * 4;
		int cycles = 2;
		// user bank transfer: S without pc in an LDM, or S in an STM
		const bool userBank = psr && !(load && (list & 0x8000));
		auto regRef = [&](int i) -> u32& {
			if (userBank && *f.mode != 0x10 && *f.mode != 0x1f) {
				if (i == 13) return r[R13_USR].I;
				if (i == 14) return r[R14_USR].I;
				if (i >= 8 && i <= 12 && *f.mode == 0x11) return r[R8_FIQ + i - 8].I;
			}
			return r[i].I;
		};
		if (load) {
			for (int i = 0; i < 15; i++)
				if (list & (1 << i)) {
					regRef(i) = bus->read32(addr);
					cycles += 2;
					addr += 4;
				}
			if (list & 0x8000) {
				r[15].I = bus->read32(addr);
				cycles += 3;
			}
			// written back after the loads, unless the base was loaded
			if (wb && !(list & (1 << rn)))
				r[rn].I = newBase;
			if (list & 0x8000) {
				if (psr) {
					switchMode(r[RN_SPSR].I & 0x1f, false);
					jump(r[15].I);
				}
				else {	// not aligned (Flycast)
					nextPc() = r[15].I;
					r[15].I += 4;
				}
			}
		}
		else {
			bool first = true;
			for (int i = 0; i < 16; i++)
				if (list & (1 << i)) {
					const u32 v = i == 15 ? r[15].I + 4 : regRef(i);
					bus->write32(addr, v);
					cycles += 2;
					if (first && wb)
						r[rn].I = newBase;	// the base, if stored first, is its old value
					first = false;
					addr += 4;
				}
			if (wb)
				r[rn].I = newBase;
		}
		return cycles;
	}
	void mrs(u32 op)
	{
		if (op & (1 << 22))
			r[(op >> 12) & 15].I = r[RN_SPSR].I;
		else {
			updateCpsr();
			r[(op >> 12) & 15].I = r[RN_CPSR].I;
		}
	}
	void msr(u32 op, u32 v)
	{
		const u32 mask = (op >> 16) & 15;
		if (op & (1 << 22)) {	// SPSR: in privileged modes but system
			if (*f.mode > 0x10 && *f.mode < 0x1f) {
				u32 n = r[RN_SPSR].I;
				if (mask & 1) n = (n & 0xFFFFFF00) | (v & 0x000000FF);
				if (mask & 2) n = (n & 0xFFFF00FF) | (v & 0x0000FF00);
				if (mask & 4) n = (n & 0xFF00FFFF) | (v & 0x00FF0000);
				if (mask & 8) n = (n & 0x00FFFFFF) | (v & 0xFF000000);
				r[RN_SPSR].I = n;
			}
			return;
		}
		updateCpsr();
		u32 n = r[RN_CPSR].I;
		if (*f.mode > 0x10) {	// the control field only in privileged modes
			if (mask & 1) n = (n & 0xFFFFFF00) | (v & 0x000000FF);
			if (mask & 2) n = (n & 0xFFFF00FF) | (v & 0x0000FF00);
			if (mask & 4) n = (n & 0xFF00FFFF) | (v & 0x00FF0000);
		}
		if (mask & 8) n = (n & 0x00FFFFFF) | (v & 0xFF000000);
		n |= 0x10;
		switchMode(n & 0x1f, false);
		r[RN_CPSR].I = n;
		updateFlags();
	}
};

} // namespace vnba::arm7
