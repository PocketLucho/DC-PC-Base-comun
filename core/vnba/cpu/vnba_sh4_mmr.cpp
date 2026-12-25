// VIRTUA NBA - RECOMP: SH-4 on-chip registers and peripherals (phase 2, milestone 6, step 3).
// Replaces Flycast's hw/sh4/sh4_mmr.cpp, modules/{ccn,bsc,cpg,rtc,ubc,serial}.cpp and storeq.cpp
// when VNBA_OWN_SH4 is on. (Interrupt controller, timers and DMA are the board's, milestone 2.)
//
// P4 area (0xE0000000-0xFFFFFFFF) and its area 7 mirror (0x1F000000-0x1FFFFFFF):
//   0xE0-0xE3  store queues: two 32-byte buffers the CPU fills with normal stores and flushes
//              with "pref"; the game uses them for all its TA (graphics) traffic and some copies
//   0xF0-0xF7  cache / TLB arrays (cache not emulated; TLB kept for completeness)
//   0xFF       control registers, one block per module:
//              CCN  cache / MMU control, exception codes (TRA, EXPEVT, INTEVT), store queue areas
//              BSC  bus and memory controller setup (written once by the BIOS) and port A, where
//                   the NAOMI's main board ID chip is (hw/naomi)
//              CPG, RTC, UBC, SCI  set up by the BIOS, otherwise unused (plain registers)
//              SCIF serial port: the BIOS programs it; nothing is connected, but its bit rate
//                   timer runs on the SH-4 scheduler, as on Flycast, so timing stays the same
//   0x7C-0x7F  operand cache used as on-chip RAM (8 KB, when CCR.ORA is set)
// Registers are RegisterBank objects (hw/hwreg.h): a value array per module with per-register
// writable bits and optional handlers. Save states keep Flycast's layout.
#include "vnba/dc/vnba_dc.h"
#include "types.h"
#include "hw/vnba_mmio_log.h"
#include "hw/sh4/sh4_mmr.h"
#include "hw/sh4/sh4_core.h"
#include "hw/sh4/sh4_if.h"
#include "hw/sh4/sh4_mem.h"
#include "hw/sh4/sh4_cache.h"
#include "hw/sh4/sh4_sched.h"
#include "hw/sh4/sh4_interrupts.h"
#include "hw/sh4/modules/mmu.h"
#include "hw/sh4/modules/ccn.h"
#include "hw/sh4/modules/modules.h"
#include "hw/mem/addrspace.h"
#include "hw/pvr/pvr_mem.h"
#include "hw/naomi/naomi.h"
#include "emulator.h"
#include "cfg/option.h"
#include "serialize.h"
#include <array>

namespace {
std::array<u8, 0x2000> onChipRam;
}

// register values, saved in states
u32 CCN[18];
u32 UBC[9];
u32 BSC[19];
u32 DMAC[17];
u32 CPG[5];
u32 RTC[16];
u32 INTC[5];
u32 TMU[12];
u32 SCI[8];
u32 SCIF[10];

CCNRegisters ccn;
UBCRegisters ubc;
BSCRegisters bsc;
CPGRegisters cpg;
RTCRegisters rtc;
SCIRegisters sci;
SCIFRegisters scif;

// =============================================================================================
// Store queues
// =============================================================================================
namespace {

u32 sqAreaBase;	// (QACR0 area << 26) - 0xE0000000: added to the store queue address

// any area through the bus (flush of 32 bytes)
template<bool Mmu>
void DYNACALL sqWrite(u32 dest, Sh4Context *ctx)
{
	u32 address;
	if (Mmu)
		mmu_TranslateSQW(dest, &address);
	else
		address = sqAreaBase + (dest & ~0x1f);	// (QACR1 is not used for the second queue)
	if (((address >> 26) & 7) != 4)
		WriteMemBlock_nommu_sq(address, &ctx->sq_buffer[(dest >> 5) & 1]);
	else
		TAWriteSQ(address, ctx->sq_buffer);	// area 4: tile accelerator
}

// system RAM, through the host mapping of the guest address space
void DYNACALL sqWriteRam(u32 dest, Sh4Context *ctx)
{
	SQBuffer *ram = (SQBuffer *)((u8 *)ctx + sizeof(Sh4Context) + 0x0C000000);
	ram[(dest & (RAM_SIZE_MAX - 1)) >> 5] = ctx->sq_buffer[(dest >> 5) & 1];
}

// system RAM without the host mapping
void DYNACALL sqWriteRamNoVmem(u32 dest, Sh4Context *ctx)
{
	memcpy(&mem_b[dest & (RAM_MASK - 0x1F)], &ctx->sq_buffer[(dest >> 5) & 1], sizeof(SQBuffer));
}

void DYNACALL sqWriteTa(u32 dest, Sh4Context *ctx)
{
	TAWriteSQ(dest, ctx->sq_buffer);
}

} // namespace

// picks the flush routine for the current MMU state and target area
void setSqwHandler()
{
	Sh4Context& ctx = p_sh4rcb->cntx;
	if (CCN_MMUCR.AT == 1) {
		ctx.doSqWrite = &sqWrite<true>;
		return;
	}
	const u32 area = CCN_QACR0.Area;
	sqAreaBase = (area << 26) - 0xE0000000;
	if (area == 3)
		ctx.doSqWrite = addrspace::virtmemEnabled() ? &sqWriteRam : &sqWriteRamNoVmem;
	else if (area == 4)
		ctx.doSqWrite = &sqWriteTa;
	else
		ctx.doSqWrite = &sqWrite<false>;
}

// =============================================================================================
// CCN: cache and MMU control
// =============================================================================================
template<u32 Index>
void CCN_QACR_write(u32, u32 value)
{
	(Index == 0 ? CCN_QACR0 : CCN_QACR1).reg_data = value & 0x1c;
	setSqwHandler();
}
template void CCN_QACR_write<0>(u32, u32);
template void CCN_QACR_write<1>(u32, u32);

namespace {

void writePteh(u32, u32 value)
{
	CCN_PTEH_type v;
	v.reg_data = value & 0xfffffcff;
#ifdef FAST_MMU
	if (v.ASID != CCN_PTEH.ASID)
		mmuAddressLUTFlush(false);
#endif
	CCN_PTEH = v;
}

void writeMmucr(u32, u32 value)
{
	CCN_MMUCR_type v;
	v.reg_data = value & 0xfcfcff05;
	const bool translationChanged = v.AT != CCN_MMUCR.AT;
	if (v.TI != 0) {	// invalidate all TLB entries
		mmu_flush_table();
		v.TI = 0;
	}
	CCN_MMUCR = v;
	if (translationChanged) {
		mmu_set_state();
		emu.getSh4Executor()->ResetCache();
	}
}

void writeCcr(u32, u32 value)
{
	CCN_CCR_type v;
	v.reg_data = value & 0x89AF;
	// cache invalidation bits: self-clearing (no cache contents to invalidate with recompiled code)
	if (v.ICI) {
		if (!config::DynarecEnabled)
			icache.Invalidate();
		v.ICI = 0;
	}
	if (v.OCI) {
		if (!config::DynarecEnabled)
			ocache.Invalidate();
		v.OCI = 0;
	}
	CCN_CCR = v;
}

u32 readCpuVersion(u32) { return 0x040205c1; }	// an SH7091; later NAOMI BIOSes check it
u32 readPrr(u32) { return 0; }

} // namespace

void CCNRegisters::init()
{
	super::init();
	setWriteHandler<CCN_PTEH_addr>(writePteh);
	setRW<CCN_PTEL_addr, u32, 0x1ffffdff>();
	setRW<CCN_TTB_addr>();
	setRW<CCN_TEA_addr>();
	setWriteHandler<CCN_MMUCR_addr>(writeMmucr);
	setRW<CCN_BASRA_addr, u8>();
	setRW<CCN_BASRB_addr, u8>();
	setWriteHandler<CCN_CCR_addr>(writeCcr);
	setRW<CCN_TRA_addr, u32, 0x000003fc>();
	setRW<CCN_EXPEVT_addr, u32, 0x00000fff>();
	setRW<CCN_INTEVT_addr, u32, 0x00000fff>();
	setReadOnly<CPU_VERSION_addr>(readCpuVersion);
	setRW<CCN_PTEA_addr, u32, 0x0000000f>();
	setWriteHandler<CCN_QACR0_addr>(CCN_QACR_write<0>);
	setWriteHandler<CCN_QACR1_addr>(CCN_QACR_write<1>);
	setReadOnly<CCN_PRR_addr>(readPrr);
	reset();
}

// =============================================================================================
// BSC: bus state controller; port A bits go to the main board ID chip
// =============================================================================================
namespace {
void writePdtra(u32, u16 data)
{
	BSC_PDTRA.full = data;
	if (!settings.platform.isConsole())
		NaomiBoardIDWrite(data);
}
u16 readPdtra(u32)
{
	return settings.platform.isConsole() ? vnba::dc::readPdtra() : NaomiBoardIDRead();	// (Dreamcast: the video cable)
}
}

void BSCRegisters::init()
{
	super::init();
	setRW<BSC_BCR1_addr, u32, 0x033efffd>();
	setRW<BSC_BCR2_addr, u16, 0x3ffd>();
	setRW<BSC_WCR1_addr, u32, 0x77777777>();
	setRW<BSC_WCR2_addr, u32, 0xfffeefff>();
	setRW<BSC_WCR3_addr, u32, 0x07777777>();
	setRW<BSC_MCR_addr, u32, 0xf8bbffff>();
	setRW<BSC_PCR_addr, u16>();
	setRW<BSC_RTCSR_addr, u16, 0x00ff>();
	setRW<BSC_RTCNT_addr, u16, 0x00ff>();
	setRW<BSC_RTCOR_addr, u16, 0x00ff>();
	setReadOnly<BSC_RFCR_addr, u16>();
	setRW<BSC_PCTRA_addr, u32>();
	setRW<BSC_PDTRA_addr, u16>();
	setRW<BSC_PCTRB_addr, u32, 0x000000ff>();
	setRW<BSC_PDTRB_addr, u16, 0x000f>();
	setRW<BSC_GPIOIC_addr, u16>();
	reset();
}

void BSCRegisters::reset()
{
	super::reset();
	// power-on values
	BSC_BCR2.full = 0x3FFC;
	BSC_WCR1.full = 0x77777777;
	BSC_WCR2.full = 0xFFFEEFFF;
	BSC_WCR3.full = 0x07777777;
	BSC_RFCR.full = 17;
	setHandlers<BSC_PDTRA_addr>(readPdtra, writePdtra);
}

// =============================================================================================
// CPG, RTC, UBC, SCI: plain registers
// =============================================================================================
void CPGRegisters::init()
{
	super::init();
	setRW<CPG_FRQCR_addr, u16, 0x0fff>();
	setRW<CPG_STBCR_addr, u8>();
	setRW<CPG_WTCNT_addr, u8>();
	setRW<CPG_WTCSR_addr, u16, 0xff>();
	setRW<CPG_STBCR2_addr, u8, 0x80>();
	reset();
}

void RTCRegisters::init()
{
	super::init();
	setReadOnly<RTC_R64CNT_addr, u8>();
	setRW<RTC_RSECCNT_addr, u8, 0x7f>();
	setRW<RTC_RMINCNT_addr, u8, 0x7f>();
	setRW<RTC_RHRCNT_addr, u8, 0x3f>();
	setRW<RTC_RWKCNT_addr, u8, 0x07>();
	setRW<RTC_RDAYCNT_addr, u8, 0x3f>();
	setRW<RTC_RMONCNT_addr, u8, 0x1f>();
	setRW<RTC_RYRCNT_addr, u16>();
	setRW<RTC_RSECAR_addr, u8>();
	setRW<RTC_RMINAR_addr, u8>();
	setRW<RTC_RHRAR_addr, u8, 0xbf>();
	setRW<RTC_RWKAR_addr, u8, 0x87>();
	setRW<RTC_RDAYAR_addr, u8, 0xbf>();
	setRW<RTC_RMONAR_addr, u8, 0x9f>();
	setRW<RTC_RCR1_addr, u8, 0x99>();
	setRW<RTC_RCR2_addr, u8>();
	reset();
}

void RTCRegisters::reset()
{
	super::reset();
	RTC_RCR2 = 9;
}

void UBCRegisters::init()
{
	super::init();
	setRW<UBC_BARA_addr>();
	setRW<UBC_BAMRA_addr, u8, 0x0f>();
	setRW<UBC_BBRA_addr, u16, 0x007f>();
	setRW<UBC_BARB_addr>();
	setRW<UBC_BAMRB_addr, u8, 0x0f>();
	setRW<UBC_BBRB_addr, u16, 0x007f>();
	setRW<UBC_BDRB_addr>();
	setRW<UBC_BDMRB_addr>();
	setRW<UBC_BRCR_addr, u16, 0xc4c9>();
	reset();
}

void SCIRegisters::init()
{
	super::init();
	setRW<SCI_SCSMR1_addr, u8>();
	setRW<SCI_SCBRR1_addr, u8>();
	setRW<SCI_SCSCR1_addr, u8>();
	setRW<SCI_SCTDR1_addr, u8>();
	setRW<SCI_SCSSR1_addr, u8, 0xf9>();
	setReadOnly<SCI_SCRDR1_addr, u8>();
	setRW<SCI_SCSPTR1_addr, u8, 0x8f>();
	reset();
}

void SCIRegisters::reset()
{
	super::reset();
	SCI_SCBRR1 = 0xff;
	SCI_SCTDR1 = 0xff;
	SCI_SCSSR1 = 0x84;
}

// =============================================================================================
// SCIF serial port with FIFOs. A "pipe" (an attached device) may send / receive bytes; on this
// game nothing is attached, but the transmit timer still runs at the programmed bit rate.
// =============================================================================================
namespace {
void updateScifInterrupts()
{
	InterruptPend(sh4_SCIF_TXI, SCIF_SCFSR2.TDFE);
	InterruptMask(sh4_SCIF_TXI, SCIF_SCSCR2.TIE);
	InterruptPend(sh4_SCIF_RXI, SCIF_SCFSR2.RDF || SCIF_SCFSR2.DR);
	InterruptMask(sh4_SCIF_RXI, SCIF_SCSCR2.RIE);
	InterruptPend(sh4_SCIF_BRI, SCIF_SCFSR2.BRK);
	InterruptMask(sh4_SCIF_BRI, SCIF_SCSCR2.RIE || SCIF_SCSCR2.REIE);
	InterruptPend(sh4_SCIF_ERI, SCIF_SCFSR2.ER || SCIF_SCFSR2.FER || SCIF_SCFSR2.PER);
	InterruptMask(sh4_SCIF_ERI, SCIF_SCSCR2.RIE || SCIF_SCSCR2.REIE);
}
}

SCIFSerialPort& SCIFSerialPort::Instance()
{
	static SCIFSerialPort port;
	return port;
}

// tag 0: one frame time elapsed (transmit / receive); tag 1: break
int SCIFSerialPort::schedCallback(int tag, int, int, void *arg)
{
	SCIFSerialPort& port = *(SCIFSerialPort *)arg;
	if (tag != 0) {
		port.sendBreak();
		return 0;
	}
	const bool more = port.txDone();
	port.rxSched();
	return more || port.pipe != nullptr ? port.frameSize * port.cyclesPerBit : 0;
}

bool SCIFSerialPort::isTDFE() const
{
	return (int)txFifo.size() <= 1 << (3 - SCIF_SCFCR2.TTRG);
}

bool SCIFSerialPort::isRDF() const
{
	constexpr u32 trigger[] { 1, 4, 8, 14 };
	return rxFifo.size() >= trigger[SCIF_SCFCR2.RTRG];
}

bool SCIFSerialPort::txDone()
{
	if (!transmitting || SCIF_SCFCR2.TFRST == 1)
		return false;
	if (txFifo.empty()) {
		setStatusBit(TEND);
		transmitting = false;
		return false;
	}
	const u8 v = txFifo.front();
	txFifo.pop_front();
	if (pipe != nullptr)
		pipe->write(v);
	if (isTDFE()) {
		setStatusBit(TDFE);
		updateScifInterrupts();
	}
	return true;
}

void SCIFSerialPort::rxSched()
{
	if (pipe == nullptr)
		return;
	if (pipe->available() > 0)
	{
		const u8 v = pipe->read();
		if (SCIF_SCSCR2.RE == 0 || SCIF_SCFCR2.RFRST == 1)
			return;
		if (rxFifo.size() == 16) {
			SCIF_SCLSR2.ORER = 1;	// overrun
			updateScifInterrupts();
		}
		else {
			rxFifo.push_back(v);
			if (isRDF()) {
				setStatusBit(RDF);
				updateScifInterrupts();
			}
		}
	}
	else if (!rxFifo.empty()) {
		setStatusBit(DR);
		updateScifInterrupts();
	}
}

void SCIFSerialPort::updateBaudRate()
{
	// start + 7/8 data + parity + 1/2 stop bits
	frameSize = 1 + 8 - SCIF_SCSMR2.CHR + SCIF_SCSMR2.PE + 1 + SCIF_SCSMR2.STOP;
	const int bauds = SH4_MAIN_CLOCK / 4 / (SCIF_SCBRR2 + 1) / 32 / (1 << (SCIF_SCSMR2.CKS * 2));
	cyclesPerBit = SH4_MAIN_CLOCK / bauds;
	sh4_sched_request(schedId, frameSize * cyclesPerBit);
}

void SCIFSerialPort::SCFTDR2_write(u8 data)
{
	if (SCIF_SCFCR2.TFRST == 1)
		return;
	if (SCIF_SCSMR2.CHR == 1)
		data &= 0x7f;
	if (txFifo.empty() && !transmitting && SCIF_SCSCR2.TE == 1)
	{
		// straight into the shift register
		if (pipe != nullptr)
			pipe->write(data);
		transmitting = true;
		sh4_sched_request(schedId, frameSize * cyclesPerBit);
		setStatusBit(TDFE);
		updateScifInterrupts();
	}
	else if (txFifo.size() < 16)
		txFifo.push_back(data);
}

u16 SCIFSerialPort::readStatus()
{
	statusLastRead = SCIF_SCFSR2.full;
	return SCIF_SCFSR2.full;
}

void SCIFSerialPort::setStatusBit(StatusBit bit)
{
	statusLastRead &= ~bit;
	SCIF_SCFSR2.full |= bit;
}

// status bits are cleared by writing 0 after reading them as 1, unless the condition persists
void SCIFSerialPort::writeStatus(u16 data)
{
	data = data | ~0x00f3 | ~statusLastRead;
	if (isRDF())
		data |= RDF;
	if (isTDFE())
		data |= TDFE;
	if (!rxFifo.empty())
		data |= DR;
	SCIF_SCFSR2.full &= data;
	statusLastRead &= data;
	updateScifInterrupts();
}

u16 SCIFSerialPort::SCFDR2_read()
{
	return rxFifo.size() | (txFifo.size() << 8);
}

u8 SCIFSerialPort::SCFRDR2_read()
{
	if (rxFifo.empty())
		return 0;
	const u8 v = rxFifo.front();
	rxFifo.pop_front();
	return v;
}

void SCIFSerialPort::SCSCR2_write(u16 data)
{
	SCIF_SCSCR2.full = data & 0x00fa;
	if (SCIF_SCSCR2.TE == 0) {
		setStatusBit(TEND);
		setBreak(SCIF_SCSPTR2.SPB2IO == 1 && SCIF_SCSPTR2.SPB2DT == 0);
	}
	else
		setBreak(false);
	updateScifInterrupts();
}

void SCIFSerialPort::setBreak(bool on)
{
	if (on) {
		if (!sh4_sched_is_scheduled(brkSchedId))
			sh4_sched_request(brkSchedId, cyclesPerBit * frameSize);
	}
	else if (sh4_sched_is_scheduled(brkSchedId))
		sh4_sched_request(brkSchedId, -1);
}

void SCIFSerialPort::SCSPTR2_write(u16 data)
{
	SCIF_SCSPTR2.full = data & 0x00f3;
	if (SCIF_SCSPTR2.SPB2IO == 1)
		setBreak(SCIF_SCSPTR2.SPB2DT == 0 && SCIF_SCSCR2.TE == 0);
	else
		setBreak(false);
}

u16 SCIFSerialPort::SCFCR2_read(u32)
{
	return SCIF_SCFCR2.full;
}

void SCIFSerialPort::SCFCR2_write(u16 data)
{
	if (SCIF_SCFCR2.TFRST == 1 && !(data & 4)) {	// leaving transmit FIFO reset
		setStatusBit(TEND);
		setStatusBit(TDFE);
		updateScifInterrupts();
	}
	SCIF_SCFCR2.full = data & 0x00ff;
	if (SCIF_SCFCR2.TFRST == 1) {
		txFifo.clear();
		if (pipe == nullptr)
			sh4_sched_request(schedId, -1);
		transmitting = false;
	}
	if (SCIF_SCFCR2.RFRST == 1)
		rxFifo.clear();
}

void SCIFSerialPort::SCBRR2_write(u32, u8 data)
{
	SCIF_SCBRR2 = data;
	Instance().updateBaudRate();
}

void SCIFSerialPort::SCSMR2_write(u32, u16 data)
{
	SCIF_SCSMR2.full = data & 0x007b;
	Instance().updateBaudRate();
}

void SCIFSerialPort::receiveBreak()
{
	setStatusBit(BRK);
	updateScifInterrupts();
}

void SCIFSerialPort::sendBreak()
{
	if (pipe != nullptr)
		pipe->sendBreak();
}

void SCIFSerialPort::init()
{
	if (schedId == -1)
		schedId = sh4_sched_register(0, schedCallback, this);
	if (brkSchedId == -1)
		brkSchedId = sh4_sched_register(1, schedCallback, this);
}

void SCIFSerialPort::term()
{
	if (schedId != -1)
		sh4_sched_unregister(schedId);
	if (brkSchedId != -1)
		sh4_sched_unregister(brkSchedId);
	schedId = brkSchedId = -1;
}

void SCIFSerialPort::reset()
{
	sh4_sched_request(brkSchedId, -1);
	transmitting = false;
	statusLastRead = 0;
	txFifo.clear();
	rxFifo.clear();
	updateBaudRate();
}

void SCIFSerialPort::serialize(Serializer& ser)
{
	sh4_sched_serialize(ser, schedId);
	sh4_sched_serialize(ser, brkSchedId);
	ser << statusLastRead;
	ser << (int)txFifo.size();
	for (u8 b : txFifo)
		ser << b;
	ser << (int)rxFifo.size();
	for (u8 b : rxFifo)
		ser << b;
	ser << transmitting;
}

void SCIFSerialPort::deserialize(Deserializer& deser)
{
	if (deser.version() < Deserializer::V43)
		throw Deserializer::Exception("VNBA: save state too old");
	txFifo.clear();
	rxFifo.clear();
	sh4_sched_deserialize(deser, schedId);
	sh4_sched_deserialize(deser, brkSchedId);
	deser >> statusLastRead;
	int size;
	deser >> size;
	for (int i = 0; i < size; i++) {
		u8 b;
		deser >> b;
		txFifo.push_back(b);
	}
	deser >> size;
	for (int i = 0; i < size; i++) {
		u8 b;
		deser >> b;
		rxFifo.push_back(b);
	}
	deser >> transmitting;
	SCIF_SCBRR2 &= 0xff;
}

// a terminal on the serial port (Flycast's "serial console" option): not supported
void setupPtyPipe() {}

namespace {
// register handlers that call the port object
u16 readScscr2(u32) { return SCIF_SCSCR2.full; }
u16 readScsptr2(u32) { return SCIF_SCSPTR2.full & ~0x10; }	// CTS active
void writeScscr2(u32, u16 v) { SCIFSerialPort::Instance().SCSCR2_write(v); }
void writeScftdr2(u32, u8 v) { SCIFSerialPort::Instance().SCFTDR2_write(v); }
u16 readScfsr2(u32) { return SCIFSerialPort::Instance().readStatus(); }
void writeScfsr2(u32, u16 v) { SCIFSerialPort::Instance().writeStatus(v); }
u8 readScfrdr2(u32) { return SCIFSerialPort::Instance().SCFRDR2_read(); }
void writeScfcr2(u32, u16 v) { SCIFSerialPort::Instance().SCFCR2_write(v); }
u16 readScfdr2(u32) { return SCIFSerialPort::Instance().SCFDR2_read(); }
void writeScsptr2(u32, u16 v) { SCIFSerialPort::Instance().SCSPTR2_write(v); }
}

void SCIFRegisters::init()
{
	super::init();
	setWriteHandler<SCIF_SCSMR2_addr, u16>(SCIFSerialPort::SCSMR2_write);
	setWriteHandler<SCIF_SCBRR2_addr, u8>(SCIFSerialPort::SCBRR2_write);
	setHandlers<SCIF_SCSCR2_addr>(readScscr2, writeScscr2);
	setWriteOnly<SCIF_SCFTDR2_addr>(writeScftdr2);
	setHandlers<SCIF_SCFSR2_addr>(readScfsr2, writeScfsr2);
	setReadOnly<SCIF_SCFRDR2_addr>(readScfrdr2);
	setHandlers<SCIF_SCFCR2_addr>(SCIFSerialPort::SCFCR2_read, writeScfcr2);
	setReadOnly<SCIF_SCFDR2_addr>(readScfdr2);
	setHandlers<SCIF_SCSPTR2_addr>(readScsptr2, writeScsptr2);
	setRW<SCIF_SCLSR2_addr, u16, 1>();
	SCIFSerialPort::Instance().init();
	reset(true);
}

void SCIFRegisters::reset(bool hard)
{
	super::reset();
	SCIF_SCBRR2 = 0xFF;
	SCIF_SCFSR2.full = 0x060;
	if (hard)
		SCIFSerialPort::Instance().setPipe(nullptr);
	SCIFSerialPort::Instance().reset();
}

void SCIFRegisters::term()
{
	SCIFSerialPort::Instance().term();
	super::term();
}

// =============================================================================================
// P4 dispatch
// =============================================================================================

// cache and TLB arrays (0xF0-0xF7)
template<class T>
T DYNACALL ReadMem_P4(u32 addr)
{
	switch (addr >> 24)
	{
	case 0xF0:
		if constexpr (sizeof(T) == 4) return icache.ReadAddressArray(addr);
		return 0;
	case 0xF1:
		if constexpr (sizeof(T) == 4) return icache.ReadDataArray(addr);
		return 0;
	case 0xF2: {
		const u32 e = (addr >> 8) & 3;
		return ITLB[e].Address.reg_data | (ITLB[e].Data.V << 8);
	}
	case 0xF3:
		return ITLB[(addr >> 8) & 3].Data.reg_data;
	case 0xF4:
		if constexpr (sizeof(T) == 4) return ocache.ReadAddressArray(addr);
		return 0;
	case 0xF5:
		if constexpr (sizeof(T) == 4) return ocache.ReadDataArray(addr);
		return 0;
	case 0xF6: {
		const u32 e = (addr >> 8) & 63;
		return UTLB[e].Address.reg_data | (UTLB[e].Data.D << 9) | (UTLB[e].Data.V << 8);
	}
	case 0xF7:
		return UTLB[(addr >> 8) & 63].Data.reg_data;
	default:	// store queues are mapped as memory; the rest is reserved
		return 0;
	}
}

template<class T>
void DYNACALL WriteMem_P4(u32 addr, T data)
{
	switch (addr >> 24)
	{
	case 0xF0:
		if constexpr (sizeof(T) == 4) icache.WriteAddressArray(addr, data);
		return;
	case 0xF1:
		if constexpr (sizeof(T) == 4) icache.WriteDataArray(addr, data);
		return;
	case 0xF2: {
		const u32 e = (addr >> 8) & 3;
		ITLB[e].Address.reg_data = data & 0xFFFFFCFF;
		ITLB[e].Data.V = (data >> 8) & 1;
		ITLB_Sync(e);
		return;
	}
	case 0xF3: {
		const u32 e = (addr >> 8) & 3;
		if (addr & 0x800000)
			ITLB[e].Assistance.reg_data = data & 0xf;
		else
			ITLB[e].Data.reg_data = data;
		ITLB_Sync(e);
		return;
	}
	case 0xF4:
		if constexpr (sizeof(T) == 4) ocache.WriteAddressArray(addr, data);
		return;
	case 0xF5:
		if constexpr (sizeof(T) == 4) ocache.WriteDataArray(addr, data);
		return;
	case 0xF6:
		if (addr & 0x80)	// associative write: update V / D of the entries matching the address
		{
			CCN_PTEH_type t;
			t.reg_data = data;
			const u32 va = t.VPN << 10;
			for (std::size_t i = 0; i < std::size(UTLB); i++)
				if (mmu_match(va, UTLB[i].Address, UTLB[i].Data)) {
					UTLB[i].Data.V = ((u32)data >> 8) & 1;
					UTLB[i].Data.D = ((u32)data >> 9) & 1;
					UTLB_Sync(i);
				}
			for (std::size_t i = 0; i < std::size(ITLB); i++)
				if (mmu_match(va, ITLB[i].Address, ITLB[i].Data)) {
					ITLB[i].Data.V = ((u32)data >> 8) & 1;
					ITLB[i].Data.D = ((u32)data >> 9) & 1;
					ITLB_Sync(i);
				}
		}
		else {
			const u32 e = (addr >> 8) & 63;
			UTLB[e].Address.reg_data = data & 0xFFFFFCFF;
			UTLB[e].Data.D = (data >> 9) & 1;
			UTLB[e].Data.V = (data >> 8) & 1;
			UTLB_Sync(e);
		}
		return;
	case 0xF7: {
		const u32 e = (addr >> 8) & 63;
		if (addr & 0x800000)
			UTLB[e].Assistance.reg_data = data & 0xf;
		else
			UTLB[e].Data.reg_data = data;
		UTLB_Sync(e);
		return;
	}
	default:
		return;
	}
}

// control registers (0xFF / area 7 0x1F): module by address bits 16-28
#define MODULE_OF(addr) (((addr) >> 16) & 0x1FFF)

template<class T>
T DYNACALL ReadMem_p4mmr(u32 addr)
{
	vnba_mmio('R', addr | 0xe0000000, sizeof(T));
	// the two registers read most (interrupt code, DMA channel 2 status)
	if (addr == 0xFF000028)
		return (T)CCN_INTEVT;
	if (addr == 0xFFA0002C)
		return (T)DMAC_CHCR(2).full;
	addr &= 0x1FFFFFFF;
	switch (MODULE_OF(addr))
	{
	case MODULE_OF(CCN_BASE_addr): return ccn.read<T>(addr);
	case MODULE_OF(UBC_BASE_addr): return ubc.read<T>(addr);
	case MODULE_OF(BSC_BASE_addr): return bsc.read<T>(addr);
	case MODULE_OF(BSC_SDMR2_addr): return 0;
	case MODULE_OF(BSC_SDMR3_addr): return 0;
	case MODULE_OF(DMAC_BASE_addr): return dmac.read<T>(addr);
	case MODULE_OF(CPG_BASE_addr): return cpg.read<T>(addr);
	case MODULE_OF(RTC_BASE_addr): return rtc.read<T>(addr);
	case MODULE_OF(INTC_BASE_addr): return intc.read<T>(addr);
	case MODULE_OF(TMU_BASE_addr): return tmu.read<T>(addr);
	case MODULE_OF(SCI_BASE_addr): return sci.read<T>(addr);
	case MODULE_OF(SCIF_BASE_addr): return scif.read<T>(addr);
	default: return 0;	// UDI, reserved
	}
}

template<class T>
void DYNACALL WriteMem_p4mmr(u32 addr, T data)
{
	vnba_mmio('W', addr | 0xe0000000, sizeof(T));
	// store queue area registers, written before every TA list
	if (addr == 0xFF000038) {
		CCN_QACR_write<0>(addr, data);
		return;
	}
	if (addr == 0xFF00003C) {
		CCN_QACR_write<1>(addr, data);
		return;
	}
	addr &= 0x1FFFFFFF;
	switch (MODULE_OF(addr))
	{
	case MODULE_OF(CCN_BASE_addr): ccn.write(addr, data); return;
	case MODULE_OF(UBC_BASE_addr): ubc.write(addr, data); return;
	case MODULE_OF(BSC_BASE_addr): bsc.write(addr, data); return;
	case MODULE_OF(BSC_SDMR2_addr): return;	// SDRAM mode setting: nothing to do
	case MODULE_OF(BSC_SDMR3_addr): return;
	case MODULE_OF(DMAC_BASE_addr): dmac.write(addr, data); return;
	case MODULE_OF(CPG_BASE_addr): cpg.write(addr, data); return;
	case MODULE_OF(RTC_BASE_addr): rtc.write(addr, data); return;
	case MODULE_OF(INTC_BASE_addr): intc.write(addr, data); return;
	case MODULE_OF(TMU_BASE_addr): tmu.write(addr, data); return;
	case MODULE_OF(SCI_BASE_addr): sci.write(addr, data); return;
	case MODULE_OF(SCIF_BASE_addr): scif.write(addr, data); return;
	default: return;
	}
}

// operand cache as RAM: two 4 KB halves selected by address bit 12 (or 25 when CCR.OIX)
namespace {
inline u32 onChipRamOffset(u32 addr) {
	return ((addr >> (CCN_CCR.OIX == 1 ? 13 : 1)) & 0x1000) | (addr & 0xfff);
}
template<class T>
T DYNACALL readOnChipRam(u32 addr) {
	return CCN_CCR.ORA == 1 ? *(T *)&onChipRam[onChipRamOffset(addr)] : 0;
}
template<class T>
void DYNACALL writeOnChipRam(u32 addr, T data) {
	if (CCN_CCR.ORA == 1)
		*(T *)&onChipRam[onChipRamOffset(addr)] = data;
}
}

// =============================================================================================
// Lifetime, mapping, save states
// =============================================================================================

void sh4_mmr_init()
{
	bsc.init();
	ccn.init();
	cpg.init();
	dmac.init();
	intc.init();
	rtc.init();
	scif.init();
	sci.init();
	tmu.init();
	ubc.init();
	MMU_init();
}

void sh4_mmr_reset(bool hard)
{
	onChipRam = {};
	bsc.reset();
	ccn.reset();
	cpg.reset();
	dmac.reset();
	intc.reset();
	rtc.reset();
	scif.reset(hard);
	sci.reset();
	tmu.reset();
	ubc.reset();
	MMU_reset();
	memset(p_sh4rcb->cntx.sq_buffer, 0, sizeof(p_sh4rcb->cntx.sq_buffer));
}

void sh4_mmr_term()
{
	MMU_term();
	ubc.term();
	tmu.term();
	scif.term();
	sci.term();
	rtc.term();
	intc.term();
	dmac.term();
	cpg.term();
	ccn.term();
	bsc.term();
}

void map_area7()
{
	addrspace::handler h = addrspaceRegisterHandlerTemplate(readOnChipRam, writeOnChipRam);
	addrspace::mapHandler(h, 0x7C, 0x7F);
}

void map_p4()
{
	// the store queues are plain memory (the context's buffers), mirrored over 0xE0-0xE3
	for (u32 page = 0xE0; page <= 0xE3; page++)
		addrspace::mapBlock(p_sh4rcb->cntx.sq_buffer, page, page, 63);
	addrspace::handler arrays = addrspaceRegisterHandlerTemplate(ReadMem_P4, WriteMem_P4);
	addrspace::mapHandler(arrays, 0xF0, 0xF7);
	addrspace::handler regs = addrspaceRegisterHandlerTemplate(ReadMem_p4mmr, WriteMem_p4mmr);
	addrspace::mapHandler(regs, 0xFF, 0xFF);
}

namespace sh4
{

void serialize(Serializer& ser)
{
	ser << onChipRam;
	ser << CCN;
	ser << UBC;
	ser << BSC;
	ser << DMAC;
	ser << CPG;
	ser << RTC;
	ser << INTC;
	ser << TMU;
	ser << SCI;
	ser << SCIF;
	SCIFSerialPort::Instance().serialize(ser);
	icache.Serialize(ser);
	ocache.Serialize(ser);
	if (!ser.rollback())
		mem_b.serialize(ser);
	interrupts_serialize(ser);
	ser << p_sh4rcb->cntx;
	sh4_sched_serialize(ser);
}

void deserialize(Deserializer& deser)
{
	if (deser.version() < Deserializer::V43)
		throw Deserializer::Exception("VNBA: save state too old");
	deser >> onChipRam;
	deser >> CCN;
	deser >> UBC;
	deser >> BSC;
	deser >> DMAC;
	deser >> CPG;
	deser >> RTC;
	deser >> INTC;
	deser >> TMU;
	deser >> SCI;
	deser >> SCIF;
	SCIFSerialPort::Instance().deserialize(deser);
	icache.Deserialize(deser);
	ocache.Deserialize(deser);
	if (!deser.rollback())
		mem_b.deserialize(deser);
	interrupts_deserialize(deser);
	CCN_QACR_write<0>(0, CCN_QACR0.reg_data);
	CCN_QACR_write<1>(0, CCN_QACR1.reg_data);
	deser >> p_sh4rcb->cntx;
	sh4_sched_deserialize(deser);
	SCIFSerialPort::Instance().postDeserialize();
}

void serialize2(Serializer& ser)
{
	tmu.serialize(ser);
	mmu_serialize(ser);
}

void deserialize2(Deserializer& deser)
{
	tmu.deserialize(deser);
	mmu_deserialize(deser);
}

} // namespace sh4
