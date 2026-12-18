// Phase 2 survey (VNBA_MMIO_LOG=<file>): counts which board registers / memory areas the game
// touches, to size the project's own runtime. Off by default; one branch per access when off.
#pragma once
#include "types.h"
#include <cstdio>
#include <cstdlib>
#include <map>
#include <mutex>
#include <string>

struct VnbaMmioLog
{
	bool on = false;
	const char *path = nullptr;
	std::map<u64, u64> counts;
	std::mutex mtx;
	static VnbaMmioLog& get() { static VnbaMmioLog l; return l; }
	VnbaMmioLog() {
		path = getenv("VNBA_MMIO_LOG");
		on = path != nullptr;
		if (on) atexit([] { VnbaMmioLog::get().dump(); });
	}
	void dump() {
		std::string tmp = std::string(path) + ".tmp";
		FILE *f = fopen(tmp.c_str(), "w");
		if (!f) return;
		for (auto& [k, n] : counts)
			fprintf(f, "%c%d %08x %llu\n", (char)(k >> 40), (int)((k >> 32) & 0xff), (u32)k, (unsigned long long)n);
		fclose(f);
		rename(tmp.c_str(), path);
	}
};
// kind: 'R' / 'W'; addr: physical address (grouped for memory-like areas)
static inline void vnba_mmio(char kind, u32 addr, u32 size)
{
	VnbaMmioLog& l = VnbaMmioLog::get();
	if (likely(!l.on)) return;
	u32 a = addr >= 0xe0000000 ? addr : addr & 0x1fffffff;
	if (a < 0x00200000 || (a >= 0x00800000 && a < 0x01000000) || (a >= 0x00200000 && a < 0x00400000))
		a &= ~0xffffu;	// BIOS, flash, AICA RAM: 64 KB groups
	std::lock_guard<std::mutex> _(l.mtx);
	l.counts[((u64)kind << 40) | ((u64)size << 32) | a]++;
	static u64 total;
	if (++total % 20000000 == 0) l.dump();	// the test host may exit without atexit
}
