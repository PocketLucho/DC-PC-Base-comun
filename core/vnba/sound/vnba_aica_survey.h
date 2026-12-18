// VIRTUA NBA - RECOMP: sound feature survey (VNBA_AICA_SURVEY=<file>), see vnba_aica_survey.cpp.
#pragma once
#include <cstdarg>

extern bool vnba_aica_survey_on;
void vnba_aica_survey(const char *fmt, ...);	// counts one occurrence of the formatted key
#define VNBA_AICA_SURVEY(...) do { if (vnba_aica_survey_on) vnba_aica_survey(__VA_ARGS__); } while (0)
