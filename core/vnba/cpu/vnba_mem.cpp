// VIRTUA NBA - RECOMP: SH-4 address space (phase 2, milestone 6, step 5).
// Replaces Flycast's hw/mem/addrspace.cpp and hw/sh4/sh4_mem.cpp when VNBA_OWN_SH4 is on.
//
// The 4 GB SH-4 address space is split in 256 pages of 16 MB (address bits 31-24). Each page is
// either a block of host memory (with a power-of-two size mask, so mirrors repeat) or a handler
// (functions for 8/16/32-bit reads and writes). One table entry per page packs both cases:
// a host pointer whose low 5 bits hold the shift that masks the offset, or a handler number
// (< 32) with a null pointer part.
//
// NAOMI map (the same in each of the 8 "areas" mirrors, address bits 31-29 ignored, then P4):
//   area 0 0x00-0x03  BIOS, SRAM, system bus registers, sound chip... (core/vnba/board/vnba_bus.cpp)
//   area 1 0x04/0x06  video RAM 64-bit path (8 MB, mirrored), 0x05/0x07 the 32-bit path
//   area 3 0x0C-0x0F  system RAM (32 MB, mirrored)
//   area 4 0x10-0x13  tile accelerator FIFOs (0x11 / 0x13: direct texture writes)
//   area 5 0x14-0x17  external devices (nothing: reads 0)
//   area 7 0x1C-0x1F  operand cache RAM / on-chip registers; P4 0xE0-0xFF (vnba_sh4_mmr.cpp)
//
// Memory is plain host allocations (no reserved 512 MB host window with mirrors made by the OS
// as Flycast does): the recompiled game accesses RAM through its own pointer, and everything else
// goes through the table, so the results are the same. The CPU state block (Sh4RCB) is allocated
// page aligned. MMU translation is off on this game (the MMU state is still kept and saved).
#include "types.h"
#include "hw/mem/addrspace.h"
#include "hw/sh4/sh4_mem.h"
#include "hw/sh4/sh4_mmr.h"
#include "hw/sh4/sh4_if.h"
#include "hw/sh4/modules/mmu.h"
#include "hw/sh4/dyna/blockmanager.h"
#include "hw/holly/sb_mem.h"
#include "hw/pvr/pvr_mem.h"
#include "hw/aica/aica_if.h"
#include "oslib/oslib.h"
#include "oslib/virtmem.h"
#include <cassert>

RamRegion mem_b;

// CPU memory access functions (MMU off: straight to the table)
ReadMem8Func ReadMem8;
ReadMem16Func ReadMem16;
ReadMem16Func IReadMem16;
ReadMem32Func ReadMem32;
ReadMem64Func ReadMem64;
WriteMem8Func WriteMem8;
WriteMem16Func WriteMem16;
WriteMem32Func WriteMem32;
WriteMem64Func WriteMem64;

namespace addrspace
{

u8 *ram_base;	// stays null: no host address window

namespace {

constexpr u32 kHandlerMask = 0x1F;
constexpr u32 kHandlers = kHandlerMask + 1;

handler handlerCount;
ReadMem8FP *read8Fn[kHandlers];
ReadMem16FP *read16Fn[kHandlers];
ReadMem32FP *read32Fn[kHandlers];
WriteMem8FP *write8Fn[kHandlers];
WriteMem16FP *write16Fn[kHandlers];
WriteMem32FP *write32Fn[kHandlers];
void *pages[0x100];	// see the header comment

inline uintptr_t entry(u32 addr) { return (uintptr_t)pages[addr >> 24]; }
inline u8 *blockOf(uintptr_t e) { return (u8 *)(e & ~(uintptr_t)kHandlerMask); }
// offset inside the block: the address with its high "shift" bits cleared
inline u32 offsetIn(uintptr_t e, u32 addr) {
	const u32 shift = e & kHandlerMask;
	return (addr << shift) >> shift;
}

template<typename T> T DYNACALL unmappedRead(u32) { return 0; }
template<typename T> void DYNACALL unmappedWrite(u32, T) {}

// number of leading zero bits of a mask of the form 0..01..1
u32 maskShift(u32 mask)
{
	u32 shift = 0;
	while (mask != 0xffffffffu >> shift)
		shift++;
	return shift;
}

} // namespace

template<typename T>
T DYNACALL readt(u32 addr)
{
	const uintptr_t e = entry(addr);
	if (u8 *block = blockOf(e); block != nullptr)
		return *(T *)&block[offsetIn(e, addr)];
	const u32 id = (u32)e;
	if constexpr (sizeof(T) == 1)
		return (T)read8Fn[id](addr);
	else if constexpr (sizeof(T) == 2)
		return (T)read16Fn[id](addr);
	else if constexpr (sizeof(T) == 4)
		return (T)read32Fn[id](addr);
	else	// 64 bits: two 32-bit accesses
		return (T)read32Fn[id](addr) | ((T)read32Fn[id](addr + 4) << 32);
}
template u8 DYNACALL readt<u8>(u32);
template u16 DYNACALL readt<u16>(u32);
template u32 DYNACALL readt<u32>(u32);
template u64 DYNACALL readt<u64>(u32);

template<typename T>
void DYNACALL writet(u32 addr, T data)
{
	const uintptr_t e = entry(addr);
	if (u8 *block = blockOf(e); block != nullptr) {
		*(T *)&block[offsetIn(e, addr)] = data;
		return;
	}
	const u32 id = (u32)e;
	if constexpr (sizeof(T) == 1)
		write8Fn[id](addr, data);
	else if constexpr (sizeof(T) == 2)
		write16Fn[id](addr, data);
	else if constexpr (sizeof(T) == 4)
		write32Fn[id](addr, data);
	else {
		write32Fn[id](addr, (u32)data);
		write32Fn[id](addr + 4, (u32)(data >> 32));
	}
}
template void DYNACALL writet<u8>(u32, u8);
template void DYNACALL writet<u16>(u32, u16);
template void DYNACALL writet<u32>(u32, u32);
template void DYNACALL writet<u64>(u32, u64);

u8 DYNACALL read8(u32 a) { return readt<u8>(a); }
u16 DYNACALL read16(u32 a) { return readt<u16>(a); }
u32 DYNACALL read32(u32 a) { return readt<u32>(a); }
u64 DYNACALL read64(u32 a) { return readt<u64>(a); }
void DYNACALL write8(u32 a, u8 d) { writet<u8>(a, d); }
void DYNACALL write16(u32 a, u16 d) { writet<u16>(a, d); }
void DYNACALL write32(u32 a, u32 d) { writet<u32>(a, d); }
void DYNACALL write64(u32 a, u64 d) { writet<u64>(a, d); }

// For block copies: a pointer to the memory, or (ismem false) the handler function of that size
void *readConst(u32 addr, bool& ismem, u32 size)
{
	const uintptr_t e = entry(addr);
	if (u8 *block = blockOf(e); block != nullptr) {
		ismem = true;
		return &block[offsetIn(e, addr)];
	}
	ismem = false;
	switch (size) {
	case 1: return (void *)read8Fn[e];
	case 2: return (void *)read16Fn[e];
	case 4: return (void *)read32Fn[e];
	default: die("Invalid size"); return nullptr;
	}
}

void *writeConst(u32 addr, bool& ismem, u32 size)
{
	const uintptr_t e = entry(addr);
	if (u8 *block = blockOf(e); block != nullptr) {
		ismem = true;
		return &block[offsetIn(e, addr)];
	}
	ismem = false;
	switch (size) {
	case 1: return (void *)write8Fn[e];
	case 2: return (void *)write16Fn[e];
	case 4: return (void *)write32Fn[e];
	default: die("Invalid size"); return nullptr;
	}
}

handler registerHandler(ReadMem8FP *r8, ReadMem16FP *r16, ReadMem32FP *r32,
		WriteMem8FP *w8, WriteMem16FP *w16, WriteMem32FP *w32)
{
	const handler h = handlerCount++;
	assert(h < kHandlers);
	read8Fn[h] = r8 != nullptr ? r8 : unmappedRead<u8>;
	read16Fn[h] = r16 != nullptr ? r16 : unmappedRead<u16>;
	read32Fn[h] = r32 != nullptr ? r32 : unmappedRead<u32>;
	write8Fn[h] = w8 != nullptr ? w8 : unmappedWrite<u8>;
	write16Fn[h] = w16 != nullptr ? w16 : unmappedWrite<u16>;
	write32Fn[h] = w32 != nullptr ? w32 : unmappedWrite<u32>;
	return h;
}

void mapHandler(handler h, u32 start, u32 end)
{
	assert(start <= end && end < 0x100);
	for (u32 p = start; p <= end; p++)
		pages[p] = (void *)(uintptr_t)h;
}

// map pages [start, end] to 'base'; 'mask' (size - 1) makes smaller blocks repeat
void mapBlock(void *base, u32 start, u32 end, u32 mask)
{
	assert(start <= end && end < 0x100);
	assert(base != nullptr && ((uintptr_t)base & 0xFF) == 0);
	// every page points at the start of the block: the address bits above the mask are cleared
	// on access, so pages past the block's size repeat it
	const u32 shift = maskShift(mask);
	for (u32 p = start; p <= end; p++)
		pages[p] = (u8 *)base + shift;
}

void mirrorMapping(u32 newRegion, u32 start, u32 size)
{
	assert(start + size - 1 < 0x100);
	for (u32 i = 0; i < size; i++)
		pages[(newRegion + i) & 0xFF] = pages[(start + i) & 0xFF];
}

void init()
{
	memset(read8Fn, 0, sizeof(read8Fn));
	memset(read16Fn, 0, sizeof(read16Fn));
	memset(read32Fn, 0, sizeof(read32Fn));
	memset(write8Fn, 0, sizeof(write8Fn));
	memset(write16Fn, 0, sizeof(write16Fn));
	memset(write32Fn, 0, sizeof(write32Fn));
	memset(pages, 0, sizeof(pages));
	handlerCount = 0;
	registerHandler(nullptr, nullptr, nullptr, nullptr, nullptr, nullptr);	// 0: unmapped
}

void term() {}

bool reserve()
{
	return true;	// nothing to reserve: memory is allocated by initMappings
}

namespace {
void freeMemory()
{
	if (p_sh4rcb != nullptr) {
		freeAligned(p_sh4rcb);
		p_sh4rcb = nullptr;
	}
	mem_b.free();
	vram.free();
	aica::aica_ram.free();
	memset(pages, 0, sizeof(pages));
}
}

void initMappings()
{
	freeMemory();
	p_sh4rcb = (Sh4RCB *)allocAligned(PAGE_SIZE, sizeof(Sh4RCB));
#if FEAT_SHREC != DYNAREC_NONE
	bm_vmem_pagefill((void **)p_sh4rcb->fpcb, sizeof(p_sh4rcb->fpcb));
#endif
	memset(&p_sh4rcb->cntx, 0, sizeof(p_sh4rcb->cntx));
	mem_b.alloc(RAM_SIZE);
	vram.alloc(VRAM_SIZE);
	aica::aica_ram.alloc(ARAM_SIZE);
	aica::aica_ram.zero();
	vram.zero();
	mem_b.zero();
	INFO_LOG(VMEM, "VNBA: RAM %u MB, video RAM %u MB, sound RAM %u MB", RAM_SIZE >> 20, VRAM_SIZE >> 20, ARAM_SIZE >> 20);
}

void release()
{
	unprotectVram(0, VRAM_SIZE);
	freeMemory();
}

#if FEAT_SHREC != DYNAREC_NONE
// block manager's table of code pointers (dynarec only)
void bm_reset()
{
	bm_vmem_pagefill((void **)p_sh4rcb->fpcb, sizeof(p_sh4rcb->fpcb));
}
bool bm_lockedWrite(u8 *)
{
	return false;	// only for the host address window
}
#endif

// write protection of video RAM pages (texture caches that watch writes)
void protectVram(u32 addr, u32 size)
{
	virtmem::region_lock(&vram[addr & VRAM_MASK], size);
}

void unprotectVram(u32 addr, u32 size)
{
	virtmem::region_unlock(&vram[addr & VRAM_MASK], size);
}

u32 getVramOffset(void *addr)
{
	const uintptr_t offset = virtmem::untag(addr) - virtmem::untag(&vram[0]);
	return offset < VRAM_SIZE ? (u32)offset : (u32)-1;
}

void getAddress(void **outRamBase, void **outRam, void **outVram, void **outAica)
{
	*outRamBase = *outRam = *outVram = *outAica = nullptr;	// (no host window)
}

} // namespace addrspace

// =============================================================================================
// NAOMI memory map
// =============================================================================================
namespace {

addrspace::handler vram32Handler;
addrspace::handler taLowerHandler;
addrspace::handler taUpperHandler;
addrspace::handler externalHandler;

template<class T> T DYNACALL readExternal(u32) { return 0; }
template<class T> void DYNACALL writeExternal(u32, T) {}

} // namespace

void mem_map_default()
{
	addrspace::init();
	map_area0_init();
	vram32Handler = addrspaceRegisterHandlerTemplate(pvr_read32p, pvr_write32p);
	taLowerHandler = addrspace::registerHandler(pvr_read_area4<u8, false>, pvr_read_area4<u16, false>, pvr_read_area4<u32, false>,
			pvr_write_area4<u8, false>, pvr_write_area4<u16, false>, pvr_write_area4<u32, false>);
	taUpperHandler = addrspace::registerHandler(pvr_read_area4<u8, true>, pvr_read_area4<u16, true>, pvr_read_area4<u32, true>,
			pvr_write_area4<u8, true>, pvr_write_area4<u16, true>, pvr_write_area4<u32, true>);
	externalHandler = addrspaceRegisterHandlerTemplate(readExternal, writeExternal);

	for (u32 area = 0; area < 8; area++)
	{
		const u32 base = area << 5;
		map_area0(base);
		// area 1: video RAM
		addrspace::mapBlock(&vram[0], 0x04 | base, 0x04 | base, VRAM_MASK);
		addrspace::mapHandler(vram32Handler, 0x05 | base, 0x05 | base);
		addrspace::mirrorMapping(0x06 | base, 0x04 | base, 0x02);
		// area 3: system RAM
		addrspace::mapBlockMirror(&mem_b[0], 0x0C | base, 0x0F | base, RAM_SIZE);
		// area 4: tile accelerator
		addrspace::mapHandler(taLowerHandler, 0x11 | base, 0x11 | base);
		addrspace::mapHandler(taUpperHandler, 0x13 | base, 0x13 | base);
		// area 5: external devices
		addrspace::mapHandler(externalHandler, base | 0x14, base | 0x17);
	}
	map_area7();
	map_p4();
}

void mem_Init()
{
	sh4_area0_Init();
	sh4_mmr_init();
}

void mem_Reset(bool hard)
{
	if (hard)
		mem_b.zero();
	sh4_area0_Reset(hard);
	sh4_mmr_reset(hard);
}

void mem_Term()
{
	sh4_mmr_term();
	sh4_area0_Term();
	addrspace::term();
}

// copies through the address space (DMA engines)
void WriteMemBlock_nommu_dma(u32 dst, u32 src, u32 size)
{
	bool dstIsMem, srcIsMem;
	void *dstPtr = addrspace::writeConst(dst, dstIsMem, 4);
	void *srcPtr = addrspace::readConst(src, srcIsMem, 4);
	if (dstIsMem && srcIsMem)
		memcpy(dstPtr, srcPtr, size);
	else if (srcIsMem)
		WriteMemBlock_nommu_ptr(dst, (u32 *)srcPtr, size);
	else {
		verify(size % 4 == 0);
		for (u32 i = 0; i < size; i += 4)
			WriteMem32_nommu(dst + i, ReadMem32_nommu(src + i));
	}
}

void WriteMemBlock_nommu_ptr(u32 dst, const u32 *src, u32 size)
{
	bool dstIsMem;
	void *dstPtr = addrspace::writeConst(dst, dstIsMem, 4);
	if (dstIsMem) {
		memcpy(dstPtr, src, size);
		return;
	}
	for (u32 i = 0; i < size; ) {
		const u32 left = size - i;
		if (left >= 4) {
			WriteMem32_nommu(dst + i, src[i >> 2]);
			i += 4;
		}
		else if (left >= 2) {
			WriteMem16_nommu(dst + i, ((const u16 *)src)[i >> 1]);
			i += 2;
		}
		else {
			WriteMem8_nommu(dst + i, ((const u8 *)src)[i]);
			i++;
		}
	}
}

void WriteMemBlock_nommu_sq(u32 dst, const SQBuffer *src)
{
	if (SQBuffer *p = (SQBuffer *)GetMemPtr(dst, sizeof(SQBuffer)))
		*p = *src;
	else
		for (u32 i = 0; i < sizeof(SQBuffer); i += 4)
			WriteMem32_nommu(dst + i, *(const u32 *)&src->data[i]);
}

// host pointer to system RAM at a guest address (other areas: null)
u8 *GetMemPtr(u32 addr, u32 size)
{
	if (((addr >> 29) & 7) == 7)	// P4
		return nullptr;
	if (((addr >> 26) & 7) != 3)
		return nullptr;
	if ((addr & RAM_MASK) + size > RAM_SIZE)
		return nullptr;
	return &mem_b[addr & RAM_MASK];
}

void SetMemoryHandlers()
{
	if (mmu_enabled()) {
		IReadMem16 = &mmu_IReadMem16;
		ReadMem8 = &mmu_ReadMem<u8>;
		ReadMem16 = &mmu_ReadMem<u16>;
		ReadMem32 = &mmu_ReadMem<u32>;
		ReadMem64 = &mmu_ReadMem<u64>;
		WriteMem8 = &mmu_WriteMem<u8>;
		WriteMem16 = &mmu_WriteMem<u16>;
		WriteMem32 = &mmu_WriteMem<u32>;
		WriteMem64 = &mmu_WriteMem<u64>;
	}
	else {
		ReadMem8 = &addrspace::read8;
		ReadMem16 = &addrspace::read16;
		IReadMem16 = &addrspace::read16;
		ReadMem32 = &addrspace::read32;
		ReadMem64 = &addrspace::read64;
		WriteMem8 = &addrspace::write8;
		WriteMem16 = &addrspace::write16;
		WriteMem32 = &addrspace::write32;
		WriteMem64 = &addrspace::write64;
	}
}
