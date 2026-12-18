// VIRTUA NBA - RECOMP: video timing (sync pulse generator) (phase 2, milestone 6, video).
// Replaces Flycast's hw/pvr/spg.cpp when VNBA_OWN_VIDEO is on.
//
// The PowerVR2 counts scanlines at a pixel clock of 27 MHz (13.5 MHz unless FB_R_CTRL.vclk_div):
// a line lasts (SPG_LOAD.hcount + 1) pixels and a frame SPG_LOAD.vcount + 1 lines (half-lines
// interlaced). On given lines it raises interrupts: "vblank in" and "vblank out" (SPG_VBLANK_INT;
// at vblank out the Maple bus may also start its vblank-triggered DMA), and an hblank interrupt
// at one line or every line (SPG_HBLANK_INT). It also maintains SPG_STATUS (current line, vsync,
// field) for the program to poll. Line 0 is the start of a frame for the frontend.
// Rather than ticking every line, the next interesting line is computed and the scheduler wakes
// the generator there (same arithmetic as Flycast's, so interrupts land on the same cycle).
// Also here: the time a render takes before its "render done" interrupt (Renderer_if).
#include "types.h"
#include "hw/pvr/spg.h"
#include "hw/pvr/pvr_regs.h"
#include "hw/pvr/Renderer_if.h"
#include "hw/holly/holly_intc.h"
#include "hw/holly/sb.h"
#include "hw/sh4/sh4_sched.h"
#include "hw/maple/maple_if.h"
#include "stdclass.h"
#include "vnba/game/vnba_game.h"
#include "serialize.h"
#include <algorithm>
#include <array>

#ifdef LIBRETRO
extern void retro_setfps(double fps);
#endif

int render_end_schid;
int vblank_schid;
bool SH4FastEnough;		// the emulation keeps up with real time (frame skipping)
u32 fskip;				// frames skipped (statistics)

namespace {

constexpr int kPixelClock = 27 * 1000 * 1000;

u32 lineCycles;			// SH-4 cycles per line
u32 frameCycles;
u32 lines = 512;		// per frame
u32 line = (u32)-1;		// current line
u32 lineElapsed;		// cycles into the current line
bool mapleIntPending;	// light gun: Maple DMA waits for the beam
u32 gunLine = 0xffff;	// light gun hit line (0xffff: none)
u32 gunHpos;

// speed measurement over the last 4 frames
std::array<double, 4> realTimes;
std::array<u64, 4> cpuCycles;
u32 timeIndex;

// cycles until the next line where something happens
int nextEvent()
{
	if (SPG_HBLANK_INT.hblank_int_mode == 2)	// hblank interrupt on every line
		return lineCycles;
	const u32 from = line + 1;
	u32 next = lines;
	auto consider = [&](u32 l) {
		if (from <= l)
			next = std::min(next, l);
	};
	consider(SPG_VBLANK_INT.vblank_in_interrupt_line_number);
	consider(SPG_VBLANK_INT.vblank_out_interrupt_line_number);
	consider(SPG_VBLANK.vstart);
	consider(SPG_VBLANK.vbend);
	if (gunLine != 0xffff)
		consider(gunLine);
	if (SPG_HBLANK_INT.hblank_int_mode == 0)
		consider(SPG_HBLANK_INT.line_comp_val);
	next = std::max(next, from);
	return (next - line) * lineCycles;
}

void frameStart()
{
	if (SPG_CONTROL.interlace)
		SPG_STATUS.fieldnum = ~SPG_STATUS.fieldnum;
	else
		SPG_STATUS.fieldnum = 0;
	rend_vblank();
	// the game's per-frame work (its profile), on the emulation thread: deterministic
	if (vnba::game::profile().frameTick)
		vnba::game::profile().frameTick();

	const u64 now = getTimeMs();
	timeIndex = (timeIndex + 1) % cpuCycles.size();
	if (cpuCycles[timeIndex] != 0) {
		const u32 cycleSpan = (u32)(sh4_sched_now64() - cpuCycles[timeIndex]);
		const u64 timeSpan = now - realTimes[timeIndex];
		const float speed = ((float)cycleSpan / timeSpan) / (SH4_MAIN_CLOCK / 100000);
		SH4FastEnough = speed >= 85.f;
	}
	else
		SH4FastEnough = false;
	cpuCycles[timeIndex] = sh4_sched_now64();
	realTimes[timeIndex] = now;
}

int lineEvent(int, int cycles, int late, void *)
{
	lineElapsed += cycles + late;
	while (lineElapsed >= lineCycles)
	{
		line = (line + 1) % lines;
		lineElapsed -= lineCycles;
		if (SPG_VBLANK_INT.vblank_in_interrupt_line_number == line) {
			if (mapleIntPending) {
				mapleIntPending = false;
				SB_MDST = 0;
			}
			asic_RaiseInterrupt(holly_SCANINT1);
		}
		if (SPG_VBLANK_INT.vblank_out_interrupt_line_number == line) {
			maple_vblank();
			asic_RaiseInterrupt(holly_SCANINT2);
		}
		if (SPG_VBLANK.vstart == line)
			SPG_STATUS.vsync = 1;
		if (SPG_VBLANK.vbend == line)
			SPG_STATUS.vsync = 0;
		SPG_STATUS.scanline = line;
		if (SPG_HBLANK_INT.hblank_int_mode == 0) {
			if (line == SPG_HBLANK_INT.line_comp_val)
				asic_RaiseInterrupt(holly_HBLank);
		}
		else if (SPG_HBLANK_INT.hblank_int_mode == 2)
			asic_RaiseInterrupt(holly_HBLank);
		if (line == 0)
			frameStart();
		if (gunLine != 0xffff && gunLine == line) {
			mapleIntPending = false;
			SPG_TRIGGER_POS = ((gunLine & 0x3FF) << 16) | (gunHpos & 0x3FF);
			SB_MDST = 0;
			gunLine = 0xffff;
		}
	}
	return nextEvent();
}

} // namespace

// timing registers changed
void CalculateSync()
{
	const u32 pixelClock = kPixelClock / (FB_R_CTRL.vclk_div ? 1 : 2);
	lines = SPG_LOAD.vcount + 1;
	lineCycles = (u32)((u64)SH4_MAIN_CLOCK * (SPG_LOAD.hcount + 1) / pixelClock);
	if (SPG_CONTROL.interlace)
		lineCycles /= 2;
	frameCycles = lines * lineCycles;
	line = 0;
	lineElapsed = 0;
	sh4_sched_request(vblank_schid, lineCycles);
#ifdef LIBRETRO
	retro_setfps((double)SH4_MAIN_CLOCK / ((double)lineCycles * lines));
#endif
}

void rescheduleSPG()
{
	sh4_sched_request(vblank_schid, nextEvent());
}

// light gun: the frontend reports where the gun points; the hit is latched on that line
void read_lightgun_position(int x, int y)
{
	static u32 flip;
	mapleIntPending = true;
	if (y < 0 || y >= 480 || x < 0 || x >= 640)
		gunLine = 0xffff;
	else {
		gunLine = y / (SPG_CONTROL.interlace ? 2 : 1) + SPG_VBLANK_INT.vblank_out_interrupt_line_number;
		gunLine ^= (flip >> 1) & 1;
		gunHpos = (x + 286) ^ (flip & 1);
		flip++;
	}
}

bool spg_Init()
{
	render_end_schid = sh4_sched_register(0, &rend_end_render);
	vblank_schid = sh4_sched_register(0, &lineEvent);
	return true;
}

void spg_Term()
{
	sh4_sched_unregister(render_end_schid);
	render_end_schid = -1;
	sh4_sched_unregister(vblank_schid);
	vblank_schid = -1;
}

void spg_Reset(bool)
{
	CalculateSync();
	SH4FastEnough = false;
	timeIndex = 0;
	cpuCycles.fill(0);
	realTimes.fill(0.0);
	mapleIntPending = false;
	gunLine = 0xffff;
	gunHpos = 0;
}

// the render-done interrupt comes after a time that grows with the amount of TA data
void scheduleRenderDone(TA_context *ctx)
{
	int cycles = 4096;
	if (ctx != nullptr) {
		int size = 0;
		for (TA_context *c = ctx; c != nullptr; c = c->nextContext)
			size += c->tad.thd_data - c->tad.thd_root;
		cycles = std::min(450000 + size * 100, 1500000);
	}
	sh4_sched_request(render_end_schid, cycles);
}

void spg_Serialize(Serializer& ser)
{
	ser << lineElapsed;
	ser << mapleIntPending;
	ser << lines;
	ser << line;
	ser << lineCycles;
	ser << frameCycles;
	ser << gunLine;
	ser << gunHpos;
}

void spg_Deserialize(Deserializer& deser)
{
	if (deser.version() < Deserializer::V30)
		throw Deserializer::Exception("VNBA: save state too old");
	deser >> lineElapsed;
	deser >> mapleIntPending;
	deser >> lines;
	deser >> line;
	deser >> lineCycles;
	deser >> frameCycles;
	deser >> gunLine;
	deser >> gunHpos;
}
