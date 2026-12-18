// VIRTUA NBA - RECOMP: small helpers declared in core/stdclass.h, for the project's runtime
// (phase 2, milestone 6): replaces Flycast's stdclass.cpp, which also needs its file storage
// layer and MD5. Thread events, memory regions, a millisecond clock, file names.
#include "types.h"
#include "stdclass.h"
#include "serialize.h"
#include "oslib/oslib.h"
#include "vnba_front.h"
#include <chrono>
#include <nowide/cstdio.hpp>

// trimmed by trim_ws / trim_trailing_ws: spaces and NULs
const std::string defaultWs(" \0", 2);

// files the program writes (boot snapshots): in the data folder (with the BIOS)
std::string get_writable_data_path(const std::string& filename)
{
	return vnba::front::dataDir() + filename;
}

bool file_exists(const std::string& filename)
{
	FILE *f = nowide::fopen(filename.c_str(), "rb");
	if (f == nullptr)
		return false;
	std::fclose(f);
	return true;
}

size_t get_last_slash_pos(const std::string& path)
{
	const size_t slash = path.find_last_of('/');
#ifdef _WIN32
	const size_t backslash = path.find_last_of('\\');
	if (slash == std::string::npos || (backslash != std::string::npos && backslash > slash))
		return backslash;
#endif
	return slash;
}

// ---- an event threads wait for (set once: wakes one waiter, then resets) ----

cResetEvent::cResetEvent() : state(false) {}
cResetEvent::~cResetEvent() = default;

void cResetEvent::Set()
{
	std::lock_guard<std::mutex> lock(mutx);
	state = true;
	cond.notify_one();
}

void cResetEvent::Reset()
{
	std::lock_guard<std::mutex> lock(mutx);
	state = false;
}

bool cResetEvent::Wait(u32 msec)
{
	std::unique_lock<std::mutex> lock(mutx);
	if (!state)
		cond.wait_for(lock, std::chrono::milliseconds(msec));
	const bool rc = state;
	state = false;
	return rc;
}

void cResetEvent::Wait()
{
	std::unique_lock<std::mutex> lock(mutx);
	if (!state)
		cond.wait(lock);
	state = false;
}

// ---- memory regions (RAM, VRAM, ARAM) ----

void RamRegion::serialize(Serializer& ser) const
{
	ser.serialize(data, size);
}

void RamRegion::deserialize(Deserializer& deser)
{
	deser.deserialize(data, size);
}

void RamRegion::alloc(size_t size)
{
	this->size = size;
	data = (u8 *)allocAligned(PAGE_SIZE, size);
	ownsMemory = true;
}

void RamRegion::free()
{
	size = 0;
	if (ownsMemory)
		freeAligned(data);
	data = nullptr;
}

// milliseconds since the first call
u64 getTimeMs()
{
	using clock = std::chrono::steady_clock;
	const auto now = clock::now();
	static const auto start = now;
	return std::chrono::duration_cast<std::chrono::milliseconds>(now - start).count();
}
