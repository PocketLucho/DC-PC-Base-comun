// VIRTUA NBA - RECOMP: sound feature survey (phase 2, milestone 4).
//
// With VNBA_AICA_SURVEY=<file>, counts which AICA features the game's sound driver uses
// (sample formats and loops of each note, envelopes, filter, LFOs, DSP sends and program,
// timers, interrupts, DMA, register writes) and writes the totals on exit. Scopes the
// project's own sound chip (vnba/docs/aica_survey.md).
#include "vnba_aica_survey.h"
#include <cstdio>
#include <cstdlib>
#include <map>
#include <string>
#include <mutex>

bool vnba_aica_survey_on = getenv("VNBA_AICA_SURVEY") != nullptr;

namespace {
std::map<std::string, unsigned long long> counts;
std::mutex lock;
struct Writer {
	~Writer() {
		const char *path = getenv("VNBA_AICA_SURVEY");
		if (path == nullptr || counts.empty())
			return;
		if (FILE *f = fopen(path, "w")) {
			for (auto& [k, n] : counts)
				fprintf(f, "%12llu  %s\n", n, k.c_str());
			fclose(f);
		}
	}
} writer;
}

void vnba_aica_survey(const char *fmt, ...)
{
	char key[256];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(key, sizeof(key), fmt, ap);
	va_end(ap);
	std::lock_guard<std::mutex> g(lock);
	counts[key]++;
}
