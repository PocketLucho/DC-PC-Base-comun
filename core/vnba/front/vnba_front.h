// VIRTUA NBA - RECOMP: the project's runtime front end (phase 2, milestone 6): what the emulated
// board asks of the program around it. Implemented by vnba_libretro.cpp.
#pragma once
#include "types.h"
#include <string>

struct MapleInputState;

namespace vnba::front {

// the controls at a Maple poll (the frontend's state; polled now without threaded rendering)
void pollInput(MapleInputState state[4]);

// data folder: BIOS, boot snapshots ("data" of the native program, or <system>/dc)
const std::string& dataDir();

} // namespace vnba::front
