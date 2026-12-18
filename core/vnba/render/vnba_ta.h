// VIRTUA NBA - RECOMP: own tile accelerator parser (see vnba_ta.cpp).
#pragma once
#include "types.h"
#include "hw/pvr/ta_structs.h"
#include <functional>
#include <string>

struct TA_context;
struct rend_context;
class BaseTextureCacheData;

namespace vnba {

// the renderer's texture for a polygon's texture words (area 0, or 1 for a second volume)
using TextureGetter = std::function<BaseTextureCacheData *(TSP tsp, TCW tcw, int area)>;

// Decodes the context's display lists into ctx->rend (vertices, parameters, passes, index).
void taParse(TA_context *ctx, const TextureGetter& getTexture);
// Fills the background plane (polygon 0, vertices 0-3) from ISP_BACKGND_T/D: called when the
// render starts, while the registers still describe this frame.
void taFillBackground(TA_context *ctx);

// Debugging (VNBA_TA_VERIFY): describes the first difference between two decoded contexts,
// empty if they are identical.
std::string taCompare(const rend_context& a, const rend_context& b);

} // namespace vnba
