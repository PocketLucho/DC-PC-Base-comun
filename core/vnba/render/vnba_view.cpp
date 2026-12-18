// VIRTUA NBA - RECOMP: own TA-to-screen transform (phase 2, milestone 3, fourth part).
//
// The tile accelerator works in frame buffer pixels (640x480 for this game, or the
// render-to-texture size); the renderer needs normalized device coordinates for its target,
// which may be larger (internal resolution) and wider (widescreen: the 4:3 view is widened
// and centred). Also the clip rectangles: the frame's base clip and the polygons' user tile
// clips. Results identical to Flycast's TransformMatrix (checked with VNBA_TA_VERIFY=1).

#include "vnba_view.h"
#include "hw/pvr/pvr_regs.h"
#include "cfg/option.h"
#include <glm/gtc/matrix_transform.hpp>
#include <algorithm>
#include <cmath>

namespace vnba {
namespace {

Rect intersect(const Rect& a, const Rect& b)
{
	Rect r;
	r.origin = glm::max(a.origin, b.origin);
	r.size = glm::max(glm::min(a.bottomRight(), b.bottomRight()) - r.origin + glm::ivec2(1, 1), glm::ivec2(0, 0));
	return r;
}
glm::mat4 translate(float x, float y, float z) { return glm::translate(glm::mat4(1.f), glm::vec3(x, y, z)); }
glm::mat4 scale(float x, float y, float z) { return glm::scale(glm::mat4(1.f), glm::vec3(x, y, z)); }

} // namespace

void pvrFramebufferSize(const rend_context& ctx, int& width, int& height)
{
	if (!ctx.isRTT) {
		// the TA's global clip, limited to the lines the video output shows
		width = ctx.globClip.x;
		height = ctx.globClip.y;
		if (!config::EmulateFramebuffer) {
			int maxHeight = FB_R_CTRL.vclk_div == 0 && SPG_CONTROL.interlace == 0 ? 240 : 480;
			if (ctx.scaler_ctl.vscalefactor != 0
					&& (ctx.scaler_ctl.vscalefactor > 1025 || ctx.scaler_ctl.vscalefactor < 1024)
					&& SPG_CONTROL.interlace == 0)
				maxHeight /= 1024.f / ctx.scaler_ctl.vscalefactor;
			if (FB_R_CTRL.fb_line_double)
				maxHeight /= 2;
			height = std::min(maxHeight, height);
		}
	}
	else if (config::RenderToTextureBuffer) {
		width = ctx.tileClip.bottomRight().x + 1;
		height = ctx.tileClip.bottomRight().y + 1;
	}
	else {
		const Rect clip = intersect(ctx.tileClip, ctx.fbClip);
		const int w = clip.bottomRight().x + 1, h = clip.bottomRight().y + 1;
		width = height = 8;
		for (int i = 0; i < 8; i++) {
			if (width < w) width *= 2;
			if (height < h) height *= 2;
		}
	}
}

void View::calc(const rend_context *c, int w, int h)
{
	ctx = c;
	const glm::vec2 target(w == 0 ? settings.display.width : w, h == 0 ? settings.display.height : h);
	int pw, ph;
	pvrFramebufferSize(*ctx, pw, ph);
	glm::vec2 pvr(pw, ph);
	if (ctx->isRTT)
		ndcMatrix = translate(-1, -1, 0) * scale(2.f / pvr.x, 2.f / pvr.y, 1.f);
	else {
		// widescreen: the 4:3 picture's width becomes 16:9's, the extra shows at the sides
		float shift = 0.f;
		if (config::Widescreen && !config::Rotate90 && !config::EmulateFramebuffer) {
			shift = 1.f - pvr.x / pvr.y * target.y / target.x;
			if (config::SuperWidescreen)
				pvr.x *= (float)settings.display.width / settings.display.height / 4.f * 3.f;
			else
				pvr.x *= 4.f / 3.f;
		}
		ndcMatrix = translate(-1 + shift, -1, 0) * scale(2.f / pvr.x, 2.f / pvr.y, 1.f);
	}
	ndcMatrix = scale(1, 1, 1 / config::ExtraDepthScale) * ndcMatrix;
	viewportMatrix = scale(target.x / 2, target.y / 2, 1.f) * translate(1, 1, 0) * ndcMatrix;
}

// scaler: the frame buffer clip applies after the horizontal / vertical scaling
void View::scissorScale(float& sx, float& sy) const
{
	sx = sy = 1.f;
	if ((!ctx->isRTT && !config::EmulateFramebuffer) || (ctx->isRTT && !config::RenderToTextureBuffer)) {
		if (ctx->scaler_ctl.vscalefactor < 1024 || ctx->scaler_ctl.vscalefactor > 1025)
			sy *= ctx->scaler_ctl.vscalefactor / 1024.f;
		if (ctx->scaler_ctl.hscale == 1)
			sx *= 2.f;
	}
}

Rect View::tileAndFbClip() const
{
	glm::ivec2 br = ctx->fbClip.origin + ctx->fbClip.size;
	float sx, sy;
	scissorScale(sx, sy);
	Rect r;
	r.origin = glm::max(glm::ivec2(std::round(ctx->fbClip.origin.x * sx), std::round(ctx->fbClip.origin.y * sy)), ctx->tileClip.origin);
	br = glm::min(glm::ivec2(std::round(br.x * sx), std::round(br.y * sy)), ctx->tileClip.origin + ctx->tileClip.size);
	r.size = glm::max(br - r.origin, glm::ivec2(0, 0));
	return r;
}

bool View::clipped() const
{
	const Rect clip = tileAndFbClip();
	return clip.origin.x > 0 || clip.bottomRight().x < ctx->globClip.x - 1;
}

Rect View::baseScissor() const
{
	// widescreen with an unclipped picture: the whole target
	if (!ctx->isRTT && config::Widescreen && !clipped() && !config::Rotate90 && !config::EmulateFramebuffer)
		return Rect{ glm::ivec2(0, 0), glm::ivec2(ctx->framebufferWidth, ctx->framebufferHeight) };
	glm::vec4 origin, size;
	if ((!ctx->isRTT && config::EmulateFramebuffer) || (ctx->isRTT && config::RenderToTextureBuffer)) {
		origin = glm::vec4(ctx->tileClip.origin, 0, 1);
		size = glm::vec4(ctx->tileClip.size, 0, 0);
	}
	else {
		const Rect r = tileAndFbClip();
		origin = glm::vec4(r.origin, 0, 1);
		size = glm::vec4(r.size, 0, 0);
	}
	origin = viewportMatrix * origin;
	size = viewportMatrix * size;
	if (size.x < 0) { origin.x += size.x; size.x = -size.x; }
	if (size.y < 0) { origin.y += size.y; size.y = -size.y; }
	return Rect{ glm::ivec2(glm::max(glm::round(glm::vec2(origin)), glm::vec2(0, 0))),
		glm::ivec2(glm::max(glm::round(glm::vec2(size)), glm::vec2(0, 0))) };
}

Clip View::tileClip(u32 val, Rect& rect) const
{
	if (!config::Clipping)
		return Clip::Off;
	const u32 mode = val >> 28;
	if (mode < 2)
		return Clip::Off;
	// tiles of 32 pixels: x 6 bits, y 5 bits, inclusive end
	const float csx = (val & 63) * 32.f, cex = (((val >> 6) & 63) + 1) * 32.f;
	const float csy = ((val >> 12) & 31) * 32.f, cey = (((val >> 17) & 31) + 1) * 32.f;
	if (csx == 0 && csy == 0 && cex >= ctx->globClip.x && cey >= ctx->globClip.y)
		return Clip::Off;	// the whole frame
	const glm::vec4 s = viewportMatrix * glm::vec4(csx, csy, 0, 1);
	const glm::vec4 e = viewportMatrix * glm::vec4(cex, cey, 0, 1);
	rect = Rect{ glm::ivec2(std::max(0, (int)std::round(s.x)), std::max(0, (int)std::round(std::min(s.y, e.y)))),
		glm::ivec2(std::max(0, (int)std::round(e.x - s.x)), std::max(0, (int)std::round(std::abs(e.y - s.y)))) };
	return (mode & 1) ? Clip::Inside : Clip::Outside;
}

} // namespace vnba
