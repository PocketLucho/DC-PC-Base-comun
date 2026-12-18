// VIRTUA NBA - RECOMP: SH-4 memory management unit (phase 2, milestone 6).
// Replaces Flycast's hw/sh4/modules/mmu.cpp and fastmmu.cpp when VNBA_OWN_SH4 is on.
//
// The NAOMI BIOS and Virtua NBA never turn address translation on, so the CPU always runs with
// the MMU off. What still matters:
//  - the TLB arrays (written through LDTLB and the P4 arrays, saved in states). An entry's page
//    number is masked to its page size when written, as on the chip;
//  - with MMUCR.AT set, store queue flushes are translated through the entries that map the
//    store queue area (0xE0000000-0xE3FFFFFF), 1 MB pages (sq_remap), as some games do without
//    otherwise using the MMU.
// A program that sets MMUCR.AT and maps other memory would need full translation: the lookup
// below is complete (UTLB search, ASID / shared pages, protection and first-write checks,
// exceptions), but it is only switched on for such a program and is untested on this game.
#include "types.h"
#include "hw/sh4/modules/mmu.h"
#include "hw/sh4/modules/ccn.h"
#include "hw/sh4/sh4_core.h"
#include "hw/sh4/sh4_mem.h"
#include "hw/sh4/sh4_interrupts.h"
#include "hw/mem/addrspace.h"
#include "debug/gdb_server.h"
#include "serialize.h"

TLB_Entry UTLB[64];
TLB_Entry ITLB[4];
bool mmuOn;
u32 sq_remap[64];	// physical base of each 1 MB of the store queue area
#ifdef FAST_MMU
u32 mmuAddressLUT[0x100000];	// (used by Flycast's dynarec only)
#endif

namespace {

inline u32 pageMask(const CCN_PTEL_type& d) { return mmu_mask[d.SZ1 * 2 + d.SZ0]; }

} // namespace

bool mmu_match(u32 va, CCN_PTEH_type address, CCN_PTEL_type data)
{
	if (data.V == 0)
		return false;
	const u32 mask = pageMask(data);
	if (((address.VPN << 10) & mask) != (va & mask))
		return false;
	// private pages need the current address space ID, unless privileged with MMUCR.SV
	const bool asidMatters = data.SH == 0 && (Sh4cntx.sr.MD == 0 || CCN_MMUCR.SV == 0);
	return !asidMatters || address.ASID == CCN_PTEH.ASID;
}

bool UTLB_Sync(u32 entry)
{
	TLB_Entry& e = UTLB[entry];
	const u32 mask = pageMask(e.Data);
	e.Address.VPN &= mask >> 10;
	e.Data.PPN &= mask >> 10;
	if (!mmuOn)
	{
		if ((e.Address.VPN & (0xFC000000 >> 10)) == (0xE0000000 >> 10))
			sq_remap[((e.Address.VPN & 0x7FFFF) >> 10) & 0x3F] = e.Data.PPN << 10;
		else if (CCN_MMUCR.AT == 1 && e.Data.V == 1 && e.Address.VPN != 0x30040 && e.Address.VPN != 0x30000)
		{
			// a real translation: switch the full MMU on
			ERROR_LOG(SH4, "VNBA: the program maps memory through the MMU (untested on this game)");
			mmuOn = true;
			mmu_set_state();
		}
	}
	return true;
}

void ITLB_Sync(u32) {}

// UTLB search: the entry and the physical address
MmuError mmu_full_lookup(u32 va, const TLB_Entry **entry, u32& rv)
{
	const TLB_Entry *found = nullptr;
	for (const TLB_Entry& e : UTLB)
		if (mmu_match(va, e.Address, e.Data)) {
			if (found != nullptr)
				return MmuError::TLB_MHIT;
			found = &e;
		}
	if (found == nullptr)
		return MmuError::TLB_MISS;
	const u32 mask = pageMask(found->Data);
	rv = ((found->Data.PPN << 10) & mask) | (va & ~mask);
	if (entry != nullptr)
		*entry = found;
	return MmuError::NONE;
}

MmuError mmu_instruction_lookup(u32 va, const TLB_Entry **entry, u32& rv)
{
	return mmu_full_lookup(va, entry, rv);
}

template<u32 Type>
MmuError mmu_full_SQ(u32 va, u32& rv)
{
	if ((va & 3) != 0 || (CCN_MMUCR.SQMD == 1 && Sh4cntx.sr.MD == 0))
		return MmuError::BADADDR;
	if (CCN_MMUCR.AT == 0) {
		rv = va;
		return MmuError::NONE;
	}
	const TLB_Entry *e;
	const MmuError err = mmu_full_lookup(va, &e, rv);
	if (err != MmuError::NONE)
		return err;
	const u32 pr = e->Data.PR;
	if (Sh4cntx.sr.MD == 0 && (pr >> 1) == 0)
		return MmuError::PROTECTED;
	if (Type == MMU_TT_DWRITE && (pr & 1) == 0)
		return MmuError::PROTECTED;
	return MmuError::NONE;
}
template MmuError mmu_full_SQ<MMU_TT_DREAD>(u32, u32&);
template MmuError mmu_full_SQ<MMU_TT_DWRITE>(u32, u32&);

// P0/P3 and U0 are translated; P1, P2 and P4 are not
template<u32 Type>
MmuError mmu_data_translation(u32 va, u32& rv)
{
	if ((va & 0xFC000000) == 0xE0000000)	// store queues
		return mmu_full_SQ<Type>(va, rv);
	if (Sh4cntx.sr.MD == 0 && (va >> 31) != 0)
		return MmuError::BADADDR;
	if (fast_reg_lut[va >> 29] != 0 || (va & 0xFC000000) == 0x7C000000) {
		rv = va;
		return MmuError::NONE;
	}
	const TLB_Entry *e;
	const MmuError err = mmu_full_lookup(va, &e, rv);
	if (err != MmuError::NONE)
		return err;
	const u32 pr = e->Data.PR;
	if (Sh4cntx.sr.MD == 0 && (pr >> 1) == 0)
		return MmuError::PROTECTED;
	if (Type == MMU_TT_DWRITE) {
		if ((pr & 1) == 0)	// read-only page
			return MmuError::PROTECTED;
		if (e->Data.D == 0)
			return MmuError::FIRSTWRITE;
	}
	return MmuError::NONE;
}
template MmuError mmu_data_translation<MMU_TT_DREAD>(u32, u32&);
template MmuError mmu_data_translation<MMU_TT_DWRITE>(u32, u32&);

namespace {
template<typename F>
void mmuException(MmuError error, u32 address, u32 accessType, F raise)
{
	CCN_TEA = address;
	CCN_PTEH.VPN = address >> 10;
	switch (error)
	{
	case MmuError::TLB_MISS:
		raise(accessType == MMU_TT_DWRITE ? Sh4Ex_TlbMissWrite : Sh4Ex_TlbMissRead);
		break;
	case MmuError::TLB_MHIT:
		raise(Sh4Ex_TlbMultiHit);
		break;
	case MmuError::PROTECTED:
		raise(accessType == MMU_TT_DWRITE ? Sh4Ex_TlbProtViolWrite : Sh4Ex_TlbProtViolRead);
		break;
	case MmuError::FIRSTWRITE:
		raise(Sh4Ex_TlbInitPageWrite);
		break;
	case MmuError::BADADDR:
		raise(accessType == MMU_TT_DWRITE ? Sh4Ex_AddressErrorWrite : Sh4Ex_AddressErrorRead);
		break;
	default:
		die("VNBA: bad MMU error");
	}
}
}

[[noreturn]] void mmu_raise_exception(MmuError error, u32 address, u32 accessType)
{
	mmuException(error, address, accessType, [](Sh4ExceptionCode ex) {
		throw SH4ThrownException(Sh4cntx.pc - 2, ex);
	});
	die("VNBA: MMU exception");
}

void DoMMUException(u32 address, MmuError error, u32 accessType)
{
	mmuException(error, address, accessType, [](Sh4ExceptionCode ex) {
		Do_Exception(Sh4cntx.pc, ex);
	});
}

// memory access with translation (only installed while the MMU is on)
template<typename T>
T DYNACALL mmu_ReadMem(u32 va)
{
	if (va & (sizeof(T) - 1))
		mmu_raise_exception(MmuError::BADADDR, va, MMU_TT_DREAD);
	u32 pa;
	const MmuError err = mmu_data_translation<MMU_TT_DREAD>(va, pa);
	if (err != MmuError::NONE)
		mmu_raise_exception(err, va, MMU_TT_DREAD);
	return addrspace::readt<T>(pa);
}
template u8 DYNACALL mmu_ReadMem<u8>(u32);
template u16 DYNACALL mmu_ReadMem<u16>(u32);
template u32 DYNACALL mmu_ReadMem<u32>(u32);
template u64 DYNACALL mmu_ReadMem<u64>(u32);

u16 DYNACALL mmu_IReadMem16(u32 va)
{
	if (va & 1)
		mmu_raise_exception(MmuError::BADADDR, va, MMU_TT_IREAD);
	u32 pa;
	const MmuError err = mmu_instruction_translation(va, pa);
	if (err != MmuError::NONE)
		mmu_raise_exception(err, va, MMU_TT_IREAD);
	return addrspace::read16(pa);
}

template<typename T>
void DYNACALL mmu_WriteMem(u32 va, T data)
{
	if (va & (sizeof(T) - 1))
		mmu_raise_exception(MmuError::BADADDR, va, MMU_TT_DWRITE);
	u32 pa;
	const MmuError err = mmu_data_translation<MMU_TT_DWRITE>(va, pa);
	if (err != MmuError::NONE)
		mmu_raise_exception(err, va, MMU_TT_DWRITE);
	addrspace::writet<T>(pa, data);
}
template void DYNACALL mmu_WriteMem<u8>(u32, u8);
template void DYNACALL mmu_WriteMem<u16>(u32, u16);
template void DYNACALL mmu_WriteMem<u32>(u32, u32);
template void DYNACALL mmu_WriteMem<u64>(u32, u64);

// store queue flush with MMUCR.AT set
void mmu_TranslateSQW(u32 va, u32 *out)
{
	if (!mmuOn) {
		*out = sq_remap[(va >> 20) & 0x3F] | (va & 0xFFFE0);
		return;
	}
	u32 pa;
	const MmuError err = mmu_full_SQ<MMU_TT_DREAD>(va, pa);
	if (err != MmuError::NONE)
		mmu_raise_exception(err, va, MMU_TT_DREAD);
	*out = pa;
}

void mmu_set_state()
{
	if (CCN_MMUCR.AT == 0)
		mmuOn = false;
	SetMemoryHandlers();
	setSqwHandler();
}

void mmu_flush_table()
{
	for (TLB_Entry& e : ITLB)
		e.Data.V = 0;
	for (TLB_Entry& e : UTLB)
		e.Data.V = 0;
#ifdef FAST_MMU
	mmuAddressLUTFlush(true);
#endif
}

void MMU_init()
{
	mmu_set_state();
#ifdef FAST_MMU
	for (u32 vpn = std::size(mmuAddressLUT) / 2; vpn < std::size(mmuAddressLUT); vpn++)
		mmuAddressLUT[vpn] = vpn << 12;
#endif
}

void MMU_reset()
{
	memset(UTLB, 0, sizeof(UTLB));
	memset(ITLB, 0, sizeof(ITLB));
	mmu_set_state();
	mmu_flush_table();
	memset(sq_remap, 0, sizeof(sq_remap));
}

void MMU_term() {}

void mmu_serialize(Serializer& ser)
{
	ser << UTLB;
	ser << ITLB;
	ser << sq_remap;
}

void mmu_deserialize(Deserializer& deser)
{
	deser.skip(8, Deserializer::V33);
	deser >> UTLB;
	deser >> ITLB;
	deser >> sq_remap;
	deser.skip(64 * 4, Deserializer::V23);
}
