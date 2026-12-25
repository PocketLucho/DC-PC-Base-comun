// VIRTUA NBA - RECOMP: own NAOMI "area 0" bus (phase 2, milestone 2).
// Used instead of Flycast's multi-system dispatcher (holly/sb_mem.cpp) when VNBA_OWN_BOARD is on
// and the board is a NAOMI. Only what a NAOMI has: no GD-ROM, modem, broadband adapter,
// Atomiswave or System SP paths.
//
//   0x00000000-0x001FFFFF  BIOS ROM            0x005F8000-0x005F9FFF  TA / PVR core registers
//   0x00200000-0x0021FFFF  flash / SRAM        0x00700000-0x00707FFF  AICA sound registers
//   0x005F6800-0x005F7CFF  system bus (SB)     0x00710000-0x0071000B  AICA real time clock
//   0x005F7000-0x005F70FF  NAOMI cartridge     0x00800000-0x00FFFFFF  AICA sound RAM
//   0x01000000-0x01FFFFFF  G2 external (NAOMI board: DIMM / network...)
// Addresses 0x02000000-0x03FFFFFF mirror the above without BIOS and flash.
#include "types.h"
#include "hw/vnba_mmio_log.h"
#include "hw/holly/sb.h"
#include "hw/holly/sb_mem.h"
#include "hw/aica/aica_if.h"
#include "hw/flashrom/nvmem.h"
#include "hw/naomi/naomi.h"
#include "hw/pvr/pvr_mem.h"
#include "hw/mem/addrspace.h"
#include "vnba/naomi/vnba_atomiswave.h"

namespace {

template<typename T, bool Mirror>
T DYNACALL readArea0(u32 paddr)
{
	constexpr u32 sz = sizeof(T);
	vnba_mmio('R', paddr, sz);
	const u32 addr = paddr & 0x01ffffff;
	switch (addr >> 21) {
	case 0:	// BIOS (Atomiswave: 128 KB of flash)
		if (Mirror || addr >= settings.platform.bios_size)
			return 0;
		return (T)nvmem::readBios(addr, sz);
	case 1:	// flash / SRAM
		if (addr < 0x00200000 + settings.platform.flash_size)
			return Mirror ? 0 : (T)nvmem::readFlash(addr, sz);
		break;
	case 2:
		if (addr >= 0x005F7000 && addr <= 0x005F70FF)
			return settings.platform.isConsole() ? 0 : (T)ReadMem_naomi(addr, sz);	// (Dreamcast: the drive, used through the BIOS)
		if (addr >= 0x005F6800 && addr <= 0x005F7CFF)
			return (T)sb_ReadMem(paddr);
		if (addr >= 0x005F8000 && addr <= 0x005F9FFF)
			return sz == 4 ? (T)pvr_ReadReg(paddr) : 0;	// 32-bit registers only
		break;
	case 3:
		if (addr <= 0x006007FF && settings.platform.isAtomiswave())
			return (T)vnba::aw::ioRead(addr, sz);	// coins, Maple devices, outputs
		if (addr >= 0x00700000 && addr <= 0x00707FFF)
			return aica::readAicaReg<T>(addr);
		if (addr >= 0x00710000 && addr <= 0x0071000B)
			return aica::readRtcReg<T>(addr);
		break;
	case 4: case 5: case 6: case 7:	// sound RAM (8 MB window, 8 MB on NAOMI)
		return ReadMemArr<T>(&aica::aica_ram[0], addr & ARAM_MASK);
	default:	// G2 external devices (nothing on an Atomiswave)
		return !settings.platform.isNaomi() ? 0 : (T)g2ext_readMem(addr, sz);
	}
	DEBUG_LOG(MEMORY, "area 0: read%d from unassigned %08x", sz * 8, addr);
	return 0;
}

template<typename T, bool Mirror>
void DYNACALL writeArea0(u32 paddr, T data)
{
	constexpr u32 sz = sizeof(T);
	vnba_mmio('W', paddr, sz);
	const u32 addr = paddr & 0x01ffffff;
	switch (addr >> 21) {
	case 0:	// BIOS: read only (Atomiswave: a flash, its upper half can be programmed)
		if (!Mirror && settings.platform.isAtomiswave() && addr < settings.platform.bios_size)
			nvmem::writeAWBios(addr, data, sz);
		return;
	case 1:
		if (!Mirror && addr < 0x00200000 + settings.platform.flash_size) {
			nvmem::writeFlash(addr, data, sz);
			return;
		}
		break;
	case 2:
		if (addr >= 0x005F7000 && addr <= 0x005F70FF) { WriteMem_naomi(addr, data, sz); return; }
		if (addr >= 0x005F6800 && addr <= 0x005F7CFF) { sb_WriteMem(paddr, data); return; }
		if (addr >= 0x005F8000 && addr <= 0x005F9FFF && sz == 4) { pvr_WriteReg(paddr, data); return; }
		break;
	case 3:
		if (addr <= 0x006007FF && settings.platform.isAtomiswave()) { vnba::aw::ioWrite(addr, data, sz); return; }
		if (addr >= 0x00700000 && addr <= 0x00707FFF) { aica::writeAicaReg(addr, data); return; }
		if (addr >= 0x00710000 && addr <= 0x0071000B) { aica::writeRtcReg(addr, data); return; }
		break;
	case 4: case 5: case 6: case 7:
		WriteMemArr(&aica::aica_ram[0], addr & ARAM_MASK, data);
		return;
	default:
		if (settings.platform.isNaomi())
			g2ext_writeMem(addr, data, sz);
		return;
	}
	DEBUG_LOG(MEMORY, "area 0: write%d to unassigned %08x = %x", sz * 8, addr, (u32)data);
}

} // namespace

// Called by map_area0_init() for NAOMI boards
void vnba_bus_register(addrspace::handler& area0, addrspace::handler& mirror)
{
	area0 = addrspace::registerHandler(readArea0<u8, false>, readArea0<u16, false>, readArea0<u32, false>,
			writeArea0<u8, false>, writeArea0<u16, false>, writeArea0<u32, false>);
	mirror = addrspace::registerHandler(readArea0<u8, true>, readArea0<u16, true>, readArea0<u32, true>,
			writeArea0<u8, true>, writeArea0<u16, true>, writeArea0<u32, true>);
}

#ifdef VNBA_OWN_FRONT
// The project's runtime: area 0 is always the NAOMI's (replaces Flycast's hw/holly/sb_mem.cpp,
// which dispatches area 0 for every platform).
static addrspace::handler area0Handler;
static addrspace::handler area0MirrorHandler;

void map_area0_init()
{
	vnba_bus_register(area0Handler, area0MirrorHandler);
}

// 0x00-0x01 of each 64 MB area: BIOS, backup RAM, registers; 0x02-0x03: the mirror
void map_area0(u32 base)
{
	addrspace::mapHandler(area0Handler, 0x00 | base, 0x01 | base);
	addrspace::mapHandler(area0MirrorHandler, 0x02 | base, 0x03 | base);
}

void sh4_area0_Init()
{
	sb_Init();
	nvmem::init();
}

void sh4_area0_Reset(bool hard)
{
	if (hard) {
		nvmem::term();
		nvmem::init();
	}
	else
		nvmem::reset();
	sb_Reset(hard);
}

void sh4_area0_Term()
{
	nvmem::term();
	sb_Term();
}
#endif
