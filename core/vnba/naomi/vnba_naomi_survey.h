// VIRTUA NBA - RECOMP phase 2, milestone 5: NAOMI board feature survey.
// VNBA_NAOMI_SURVEY=<file> counts which Maple / MIE / JVS commands and cartridge features the game
// and the BIOS use (hooks in Flycast's modules, so it only reports with VNBA_OWN_NAOMI off).
#pragma once
#include <cstdio>
#include <cstdlib>
#include <map>
#include <mutex>
#include <string>

namespace vnba::survey {

struct NaomiCounter
{
	const char *path = getenv("VNBA_NAOMI_SURVEY");
	std::map<std::string, unsigned long long> counts;
	std::mutex mtx;
	static NaomiCounter& get() { static NaomiCounter c; return c; }
	unsigned long long total = 0;
	void dump() {	// called with the lock held
		FILE *f = fopen(path, "w");
		if (f == nullptr)
			return;
		for (auto& [k, n] : counts)
			fprintf(f, "%s %llu\n", k.c_str(), n);
		fclose(f);
	}
};

inline void naomiCount(const char *fmt, unsigned a = 0, unsigned b = 0, unsigned c = 0)
{
	NaomiCounter& s = NaomiCounter::get();
	if (s.path == nullptr)
		return;
	char key[96];
	snprintf(key, sizeof(key), fmt, a, b, c);
	std::lock_guard<std::mutex> lock(s.mtx);
	s.counts[key]++;
	if (++s.total % 2000 == 0)	// rewritten periodically: exit handlers race with the emulation thread
		s.dump();
}

} // namespace vnba::survey
