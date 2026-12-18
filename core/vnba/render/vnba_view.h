// VIRTUA NBA - RECOMP: own TA-to-screen transform (see vnba_view.cpp).
#pragma once
#include "hw/pvr/ta_ctx.h"
#include <glm/glm.hpp>

namespace vnba {

enum class Clip { Off, Inside, Outside };	// Inside: drawn outside the rectangle; Outside: inside it

class View
{
public:
	// for a render of the context into a w x h target
	void calc(const rend_context *ctx, int w, int h);
	const glm::mat4& ndc() const { return ndcMatrix; }		// TA coordinates -> normalized device
	const glm::mat4& viewport() const { return viewportMatrix; }	// TA coordinates -> target pixels
	Rect baseScissor() const;	// the frame's clip area, in target pixels
	Clip tileClip(u32 tileclip, Rect& rect) const;	// a polygon's user clip, in target pixels

private:
	const rend_context *ctx = nullptr;
	glm::mat4 ndcMatrix, viewportMatrix;
	bool clipped() const;
	Rect tileAndFbClip() const;
	void scissorScale(float& sx, float& sy) const;
};

// the PowerVR frame buffer size of a render (to texture: power of two)
void pvrFramebufferSize(const rend_context& ctx, int& width, int& height);

} // namespace vnba
