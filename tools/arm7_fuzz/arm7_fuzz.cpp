// VIRTUA NBA - RECOMP: differential fuzzer for the own ARM7 core (vnba_arm7_core.h) against
// Flycast's ARM interpreter (core/hw/arm7/arm-new.h): random instructions on random states,
// comparing registers, modes, memory accesses and cycles after every instruction.
// Build and run: vnba/tools/arm7_fuzz/run.sh [iterations]
#include "types.h"
#include "hw/arm7/arm7.h"
#include "vnba/sound/vnba_arm7_core.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <string>
#include <vector>

void GenericLog(LogTypes::LOG_LEVELS, LogTypes::LOG_TYPE, const char *, int, const char *, ...) {}

// --- test memory, shared by both sides; accesses logged ---
static u8 mem[0x10000];
struct Access { char kind; int size; u32 addr, value; bool operator==(const Access& o) const { return kind == o.kind && size == o.size && addr == o.addr && value == o.value; } };
static std::vector<Access> logRef, logOwn, *log_ = &logRef;
template<typename T> static T rd(u32 a) {
	a &= 0xFFFF & ~(u32)(sizeof(T) - 1);
	T v; memcpy(&v, &mem[a], sizeof(T));
	log_->push_back({ 'r', (int)sizeof(T), a, (u32)v });
	return v;
}
template<typename T> static void wr(u32 a, T v) {
	a &= 0xFFFF & ~(u32)(sizeof(T) - 1);
	log_->push_back({ 'w', (int)sizeof(T), a, (u32)v });
	memcpy(&mem[a], &v, sizeof(T));
}
static u32 rd32rot(u32 a) {	// unaligned word reads rotate (Flycast's readMem<u32>)
	u32 v = rd<u32>(a);
	u32 sf = (a & 3) * 8;
	return sf ? (v >> sf) | (v << (32 - sf)) : v;
}
static u32 fetchOp;	// the instruction under test, at every address

// --- reference: Flycast's interpreter ---
namespace ref {
using namespace aica::arm;
reg_pair arm_Reg[RN_ARM_REG_COUNT];
bool armIrqEnable, armFiqEnable, Arm7Enabled, e68k_out;
int armMode;
u8 cpuBitsSet[256];
#define reg arm_Reg
#define armNextPC reg[R15_ARM_NEXT].I
#define N_FLAG (reg[RN_PSR_FLAGS].FLG.N)
#define Z_FLAG (reg[RN_PSR_FLAGS].FLG.Z)
#define C_FLAG (reg[RN_PSR_FLAGS].FLG.C)
#define V_FLAG (reg[RN_PSR_FLAGS].FLG.V)
#define CPUReadMemoryQuick(addr) (fetchOp)
#define CPUReadByte rd<u8>
#define CPUReadMemory rd32rot
#define CPUReadHalfWord rd<u16>
#define CPUReadHalfWordSigned(addr) ((s16)rd<u16>(addr))
#define CPUWriteMemory wr<u32>
#define CPUWriteHalfWord wr<u16>
#define CPUWriteByte wr<u8>
#define CPUUpdateTicksAccessSeq32(a) 1
#define CPUUpdateTicksAccess32(a) 1
#define CPUUpdateTicksAccess16(a) 1
#ifndef ERROR_LOG
#define ERROR_LOG(...)
#endif
#ifndef WARN_LOG
#define WARN_LOG(...)
#endif
static void CPUSwap(u32 *a, u32 *b) { u32 c = *b; *b = *a; *a = c; }
static void CPUSwitchMode(int mode, bool saveState);
static void CPUUpdateFlags();
static void CPUSoftwareInterrupt(int comment);
static void CPUUndefinedException();
void CPUUpdateCPSR();
void update_armintc();
#include "ref_funcs.inc"
static int step()
{
	int clockTicks = 0;
	reg[15].I = armNextPC + 8;
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-but-set-variable"
#include "hw/arm7/arm-new.h"
#pragma GCC diagnostic pop
	return clockTicks;
}
#undef reg
} // namespace ref

// --- own core ---
struct TestBus {
	u32 fetch(u32) { return fetchOp; }
	u8 read8(u32 a) { return rd<u8>(a); }
	u16 read16(u32 a) { return rd<u16>(a); }
	u32 read32(u32 a) { return rd32rot(a); }
	void write8(u32 a, u8 v) { wr<u8>(a, v); }
	void write16(u32 a, u16 v) { wr<u16>(a, v); }
	void write32(u32 a, u32 v) { wr<u32>(a, v); }
};
static aica::arm::reg_pair ownReg[aica::arm::RN_ARM_REG_COUNT];
static bool ownIrq, ownFiq, ownEnabled, ownLine;
static int ownMode;
static TestBus bus;
static vnba::arm7::Core<TestBus> core(ownReg, { &ownIrq, &ownFiq, &ownMode, &ownEnabled, &ownLine }, &bus);

static std::mt19937 rng(12345);
static u32 rnd() { return rng(); }

static const int kModes[] = { 0x10, 0x11, 0x12, 0x13, 0x17, 0x1b, 0x1f };

// a random instruction, biased towards valid encodings of each class
static u32 randomOp()
{
	u32 cond = (rnd() % 4) ? 0xE : rnd() % 15;
	u32 op = rnd();
	switch (rnd() % 12) {
	case 0: case 1: case 2: op = (op & 0x03FFFFFF); break;			// data processing
	case 3: op = (op & 0x00F0FF0F) | 0x90 | (rnd() % 2 ? 0 : 0x00200000); op &= ~0x0F000000u; op = (op & 0x003FFF0F) | 0x90 | ((rnd() % 4) << 20); break;	// MUL/MLA
	case 4: op = (op & 0x01FFFFFF) | 0x04000000; break;			// LDR/STR imm
	case 5: op = (op & 0x01FFFF6F) | 0x06000000; break;			// LDR/STR reg
	case 6: op = (op & 0x01FFFFFF) | 0x08000000; break;			// LDM/STM
	case 7: op = (op & 0x01FFFFFF) | 0x0A000000; break;			// B/BL
	case 8: op = (op & 0x000F0000) | 0x010F0000 | ((op & 1) << 22) | ((rnd() % 16) << 12); break;	// MRS
	case 9: op = 0x0120F000 | ((rnd() % 16) << 16) | ((op & 1) << 22) | (rnd() % 16) | ((rnd() % 2) << 25); if (op & (1 << 25)) op |= rnd() & 0xFFF; break;	// MSR
	case 10: op = (op & 0x0F4FF00F) | 0x01000090; op &= 0x0040F00F; op |= 0x01000090 | ((rnd() % 16) << 16); break;	// SWP
	default: break;	// anything
	}
	return (op & 0x0FFFFFFF) | (cond << 28);
}

static void randomState()
{
	for (auto& v : ref::arm_Reg) v.I = rnd();
	// registers mostly within the test memory, some small values
	for (int i = 0; i < 16; i++) if (rnd() % 3 == 0) ref::arm_Reg[i].I &= rnd() % 2 ? 0xFFFF : 0x1F;
	ref::armMode = kModes[rnd() % 7];
	ref::armIrqEnable = rnd() & 1;
	ref::armFiqEnable = rnd() & 1;
	ref::Arm7Enabled = true;
	ref::e68k_out = false;
	ref::arm_Reg[aica::arm::RN_CPSR].I = (ref::arm_Reg[aica::arm::RN_CPSR].I & ~0x1fu) | ref::armMode;
	ref::arm_Reg[aica::arm::RN_SPSR].I = (ref::arm_Reg[aica::arm::RN_SPSR].I & ~0x1fu) | kModes[rnd() % 7];
	ref::arm_Reg[aica::arm::R15_ARM_NEXT].I = rnd() & 0xFFFC;
	ref::arm_Reg[aica::arm::INTR_PEND].I = 0;
	memcpy(ownReg, ref::arm_Reg, sizeof(ownReg));
	ownMode = ref::armMode; ownIrq = ref::armIrqEnable; ownFiq = ref::armFiqEnable; ownEnabled = true; ownLine = false;
	for (auto& b : mem) b = rnd();
}

int main(int argc, char **argv)
{
	for (int i = 0; i < 256; i++) ref::cpuBitsSet[i] = __builtin_popcount(i);
	const long iterations = argc > 1 ? atol(argv[1]) : 1000000;
	const char *only = argc > 2 ? argv[2] : nullptr;	// hex mask/value filter "mask:value"
	u32 fmask = 0, fval = 0;
	if (only) sscanf(only, "%x:%x", &fmask, &fval);
	long failures = 0, tested = 0;
	static u8 memRef[0x10000];
	for (long it = 0; it < iterations && failures < 30; it++) {
		randomState();
		fetchOp = randomOp();
		if (fmask && (fetchOp & fmask) != fval) continue;
		tested++;
		memcpy(memRef, mem, sizeof(mem));
		logRef.clear(); logOwn.clear();
		log_ = &logRef;
		const bool fiq = rnd() % 16 == 0;	// sometimes an interrupt entry instead
		if (fiq) { const bool line = rnd() & 1; ref::e68k_out = line; ownLine = line; }
		const int tRef = fiq ? (ref::CPUFiq(), 0) : ref::step();
		u8 memAfterRef[0x10000];
		memcpy(memAfterRef, mem, sizeof(mem));
		memcpy(mem, memRef, sizeof(mem));
		log_ = &logOwn;
		const int tOwn = fiq ? (core.fiq(), 0) : core.step();
		std::string diff;
		for (int i = 0; i < aica::arm::RN_ARM_REG_COUNT; i++) {
			if (i == aica::arm::CYCL_CNT || i == aica::arm::RN_SCRATCH) continue;
			if (ref::arm_Reg[i].I != ownReg[i].I) { char b[64]; snprintf(b, sizeof b, " r%d %08x/%08x", i, ref::arm_Reg[i].I, ownReg[i].I); diff += b; }
		}
		if (ref::armMode != ownMode) diff += " mode";
		if (ref::armIrqEnable != ownIrq || ref::armFiqEnable != ownFiq) diff += " irqfiq";
		if (ref::Arm7Enabled != ownEnabled) diff += " enabled";
		if (tRef != tOwn) { char b[64]; snprintf(b, sizeof b, " cycles %d/%d", tRef, tOwn); diff += b; }
		if (logRef.size() != logOwn.size() || !std::equal(logRef.begin(), logRef.end(), logOwn.begin())) {
			diff += " memory:";
			for (auto& a : logRef) { char b[48]; snprintf(b, sizeof b, " %c%d@%04x=%x", a.kind, a.size, a.addr, a.value); diff += b; }
			diff += " /";
			for (auto& a : logOwn) { char b[48]; snprintf(b, sizeof b, " %c%d@%04x=%x", a.kind, a.size, a.addr, a.value); diff += b; }
		}
		if (memcmp(memAfterRef, mem, sizeof(mem))) diff += " memstate";
		if (!diff.empty()) {
			failures++;
			printf("op %08x:%s\n", fetchOp, diff.c_str());
		}
	}
	printf("%ld tested, %ld failures\n", tested, failures);
	return failures != 0;
}
