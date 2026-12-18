// VIRTUA NBA - RECOMP: the settings the emulated board reads (cfg/option.h), for the project's
// runtime (phase 2, milestone 6). Replaces Flycast's shell/libretro/option.cpp. The values are
// Flycast's defaults; vnba_libretro.cpp sets the ones the frontend chooses (readOptions).
// Also here: the Dreamcast-only hooks some remaining code still names.
#include "types.h"
#include "cfg/option.h"
#include "hw/sh4/sh4_if.h"
#include <cstring>

namespace config {

// system
Option<bool> DynarecEnabled("", true);	// the builder's BIOS run without a boot snapshot
Option<int> Cable("", 3);				// TV composite (saved in states)
Option<int> Region("", 1);				// USA
Option<int> Broadcast("", 0);			// NTSC
Option<bool> ForceFreePlay("", true);	// coin setting "free play" in the EEPROM
Option<bool> GGPOEnable("", false);		// (network play: none)
Option<bool> DSPEnabled("", false);		// sound DSP effects (reverb)

// video
Option<bool> ThreadedRendering("", true);
Option<bool> VblankPacing("", false);
Option<bool> DelayFrameSwapping("", false);
Option<int> SkipFrame("", 0);
Option<int> AutoSkipFrame("", 0);
Option<int> RenderResolution("", 480);
Option<bool> Widescreen("", false);
Option<bool> SuperWidescreen("", false);
Option<int> ScreenStretching("", 100);
Option<bool> Rotate90("", false);
Option<bool> EmulateFramebuffer("", false);
Option<bool> RenderToTextureBuffer("", false);
Option<bool> UseMipmaps("", true);
Option<int> AnisotropicFiltering("", 0);
Option<int> TextureFiltering("", 0);	// 0 the game's, 1 nearest, 2 linear (also what it draws unfiltered)
Option<int64_t> PixelBufferSize("", 512_MB);
IntOption TextureUpscale("", 1);
Option<bool> DumpTextures("", false);
Option<bool> FixUpscaleBleedingEdge("", true);
// translucent polygons sorted per polygon and blended directly (fast, for weak GPUs), not per pixel
Option<bool> PerStripSorting("", false);
// perspective-correct interpolation by the GPU (w = 1/z) instead of by hand: avoids texture
// glitches on some GPUs (Intel), as Flycast's option
Option<bool> NativeDepthInterpolation("", true);
Option<float> ExtraDepthScale("", 1.f);
IntOption Sh4Clock("", 200);

} // namespace config

// Dreamcast parts some remaining code still calls
void DYNACALL reios_trap(Sh4Context *, u32) {}		// HLE BIOS trap opcode: no HLE BIOS
void libCore_CDDA_Sector(s16 *sector) { memset(sector, 0, 2352); }	// CD audio: no drive

