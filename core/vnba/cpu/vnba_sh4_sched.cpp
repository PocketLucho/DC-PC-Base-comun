// VIRTUA NBA - RECOMP: event scheduler on the SH-4 clock (phase 2, milestone 6, step 4).
// Replaces Flycast's hw/sh4/sh4_sched.cpp when VNBA_OWN_SH4 is on.
//
// Every timed device (video timing, sound sample clock, timers, DMA ends, the ROM board's DMA,
// the serial port...) registers a callback and asks to be called back after N SH-4 cycles
// (200 MHz). One-shot: the callback returns the delay to the next call, or 0 to stop.
//
// Time keeping: "base" is the time (in cycles since reset) at which the next event is due;
// the CPU counts down ctx->sh4_sched_next, so now = base - sh4_sched_next. The CPU checks once
// per timeslice (448 cycles) whether sh4_sched_next went negative and then runs every event due
// within that timeslice, in registration order. Times are kept in 32 bits relative to now
// (an event is at most 1 second away), like Flycast's, so behaviour and save states match.
#include "types.h"
#include "hw/sh4/sh4_if.h"
#include "hw/sh4/sh4_sched.h"
#include "serialize.h"
#include <algorithm>
#include <vector>

namespace {

struct Event
{
	sh4_sched_callback *callback;
	void *arg;
	int tag;
	int start;	// when it was requested (low 32 bits of the time)
	int end;	// when it is due, -1 = not scheduled
};

u64 base;					// time at which sh4_sched_next reaches 0
std::vector<Event> events;	// indexed by id
int nextEvent = -1;			// soonest event, -1 = none

u32 now32()
{
	return (u32)(base - Sh4cntx.sh4_sched_next);
}

// cycles until the event is due (as unsigned: unscheduled = 0xffffffff)
u32 remaining(const Event& e, u32 reference)
{
	return e.end != -1 ? (u32)(e.end - reference) : (u32)-1;
}

// the event is due: call it, reschedule it if asked to (minus the lateness)
void fire(Event& e)
{
	const int requested = e.end - e.start;
	const int elapsed = (int)(now32() - e.start);
	e.start = (int)now32();
	const int late = elapsed - requested;
	e.end = -1;
	const int again = e.callback(e.tag, requested, late, e.arg);
	if (again > 0)
		sh4_sched_request((int)(&e - &events[0]), std::max(0, again - late));
}

} // namespace

// find the soonest event and set the CPU's countdown to it (1 second if none)
void sh4_sched_ffts()
{
	u32 soonest = (u32)-1;
	int id = -1;
	const u32 now = now32();
	for (const Event& e : events) {
		const u32 r = remaining(e, now);
		if (r < soonest) {
			soonest = r;
			id = (int)(&e - &events[0]);
		}
	}
	base -= Sh4cntx.sh4_sched_next;
	nextEvent = id;
	Sh4cntx.sh4_sched_next = id != -1 ? (int)soonest : SH4_MAIN_CLOCK;
	base += Sh4cntx.sh4_sched_next;
}

int sh4_sched_register(int tag, sh4_sched_callback *callback, void *arg)
{
	const Event e { callback, arg, tag, -1, -1 };
	for (Event& slot : events)	// reuse a free slot
		if (slot.callback == nullptr) {
			slot = e;
			return (int)(&slot - &events[0]);
		}
	events.push_back(e);
	return (int)events.size() - 1;
}

void sh4_sched_unregister(int id)
{
	if (id == -1)
		return;
	verify(id < (int)events.size());
	if (id == (int)events.size() - 1)
		events.pop_back();
	else {
		events[id].callback = nullptr;
		events[id].end = -1;
	}
	sh4_sched_ffts();
}

u64 sh4_sched_now64()
{
	return base - Sh4cntx.sh4_sched_next;
}

void sh4_sched_request(int id, int cycles)
{
	verify(cycles == -1 || (cycles >= 0 && cycles <= SH4_MAIN_CLOCK));
	Event& e = events[id];
	e.start = (int)now32();
	if (cycles == -1)
		e.end = -1;
	else {
		e.end = e.start + cycles;
		if (e.end == -1)	// -1 means "not scheduled"
			e.end = 0;
	}
	sh4_sched_ffts();
}

bool sh4_sched_is_scheduled(int id)
{
	return events[id].end != -1;
}

// called when the countdown went negative: run the events due in the last 'cycles'
void sh4_sched_tick(int cycles)
{
	if (Sh4cntx.sh4_sched_next >= 0)
		return;
	const u32 sliceStart = now32() - cycles;
	if (nextEvent != -1)
		for (Event& e : events) {
			const int r = (int)remaining(e, sliceStart);
			if (r >= 0 && r <= cycles)
				fire(e);
		}
	sh4_sched_ffts();
}

void sh4_sched_reset(bool hard)
{
	if (!hard)
		return;
	base = 0;
	nextEvent = -1;
	for (Event& e : events)
		e.start = e.end = -1;
	Sh4cntx.sh4_sched_next = 0;
}

void sh4_sched_serialize(Serializer& ser, int id)
{
	ser << events[id].tag;
	ser << events[id].start;
	ser << events[id].end;
}

void sh4_sched_deserialize(Deserializer& deser, int id)
{
	deser >> events[id].tag;
	deser >> events[id].start;
	deser >> events[id].end;
}

// the events saved with the CPU state (the others with their device)
namespace aica {
extern int aica_schid;
extern int rtc_schid;
extern int dma_sched_id;
}
#ifdef VNBA_OWN_FRONT
// the GD-ROM drive's event (a Dreamcast part, absent in the project's runtime): never scheduled
static void serializeNoEvent(Serializer& ser) { const int tag = 0, start = -1, end = -1; ser << tag; ser << start; ser << end; }
static void skipNoEvent(Deserializer& deser) { deser.skip(3 * sizeof(int)); }
#else
extern int gdrom_schid;
static void serializeNoEvent(Serializer& ser) { sh4_sched_serialize(ser, gdrom_schid); }
static void skipNoEvent(Deserializer& deser) { sh4_sched_deserialize(deser, gdrom_schid); }
#endif
extern int maple_schid;
extern int render_end_schid;
extern int vblank_schid;

void sh4_sched_serialize(Serializer& ser)
{
	ser << base;
	sh4_sched_serialize(ser, aica::aica_schid);
	sh4_sched_serialize(ser, aica::rtc_schid);
	serializeNoEvent(ser);	// GD-ROM
	sh4_sched_serialize(ser, maple_schid);
	sh4_sched_serialize(ser, aica::dma_sched_id);
	sh4_sched_serialize(ser, render_end_schid);
	sh4_sched_serialize(ser, vblank_schid);
}

void sh4_sched_deserialize(Deserializer& deser)
{
	if (deser.version() < Deserializer::V58)
		throw Deserializer::Exception("VNBA: save state too old");
	deser >> base;
	sh4_sched_deserialize(deser, aica::aica_schid);
	sh4_sched_deserialize(deser, aica::rtc_schid);
	skipNoEvent(deser);		// GD-ROM
	sh4_sched_deserialize(deser, maple_schid);
	sh4_sched_deserialize(deser, aica::dma_sched_id);
	sh4_sched_deserialize(deser, render_end_schid);
	sh4_sched_deserialize(deser, vblank_schid);
}
