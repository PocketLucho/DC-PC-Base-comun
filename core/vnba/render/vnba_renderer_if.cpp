// VIRTUA NBA - RECOMP: the emulator side of rendering (phase 2, milestone 6, video). Replaces
// Flycast's hw/pvr/Renderer_if.cpp (and the TA helpers it used from ta_util.cpp / ta_vtx.cpp /
// rend/transform_matrix.cpp) in the libretro build, where the project's own OpenGL renderer
// (vnba_gl.cpp) is the only renderer.
//
// What happens when the program renders a frame:
//  1. STARTRENDER: the region array (in VRAM) names the TA lists of each render pass; their
//     contexts are taken (vnba_ta_fifo.cpp), the frame's registers copied into the context, and
//     the "render done" interrupts scheduled (their delay grows with the amount of data).
//  2. The context is queued for the renderer, which decodes and draws it: on this thread, or on
//     the frontend's video thread with threaded rendering (then the emulation waits for the
//     decode at the render-done interrupt, so the next frame's TA data cannot overwrite it).
//  3. The frame is presented when the program shows the frame buffer it rendered to
//     (FB_R_SOF1), or right away.
// A frame the program wrote directly into VRAM (no render: boot screens) is copied to the screen
// at vblank when the frame buffer being shown was written to.
#include "types.h"
#include "hw/pvr/Renderer_if.h"
#include "hw/pvr/pvr_mem.h"
#include "hw/pvr/pvr_regs.h"
#include "hw/pvr/spg.h"
#include "hw/pvr/ta_ctx.h"
#include "hw/holly/holly_intc.h"
#include "hw/sh4/sh4_if.h"
#include "hw/sh4/sh4_core.h"
#include "cfg/option.h"
#include "emulator.h"
#include "serialize.h"
#include "stdclass.h"
#include "vnba_ta.h"
#include "vnba_view.h"
#include <algorithm>
#include <cmath>
#include <deque>
#include <mutex>

void retro_rend_present();
void retro_resize_renderer(int w, int h, float aspectRatio);
Renderer *rend_VnbaGL();
Renderer *rend_VnbaVK();
bool vnba_use_vulkan();
Renderer *rend_VnbaD3D11();
bool vnba_use_d3d11();

u32 FrameCount = 1;
Renderer *renderer;
u32 fb_watch_addr_start;	// the frame buffer being shown (VRAM offsets)
u32 fb_watch_addr_end;
bool fb_dirty;				// ... was written to by the CPU
extern bool pal_needs_update;	// vnba_pvr.cpp

// ---- region array ----

// the region array's first tile and the size of its entries (5 or 6 words)
void getRegionTileAddrAndSize(u32& address, u32& size)
{
	address = REGION_BASE;
	const bool type1 = ((FPU_PARAM_CFG >> 21) & 1) == 0;
	size = (type1 ? 5 : 6) * 4;
	// a first entry with every list empty is a dummy one (skipped by the hardware)
	bool emptyFirst = true;
	for (int i = type1 ? 4 : 5; i > 0; i--)
		if ((pvr_read32p<u32>(address + i * 4) & 0x80000000) == 0) {
			emptyFirst = false;
			break;
		}
	if (emptyFirst)
		address += size;
	RegionArrayTile tile;
	tile.full = pvr_read32p<u32>(address);
	if (tile.PreSort)
		size = 6 * 4;
}

// The TA list of each render pass: the entries for the first tile (a pass per entry until the
// tile changes), each giving its first non-empty list's object block, whose first word is the
// TA_OL_BASE the list was built with (written by the TA: vnba_ta_fifo.cpp).
int getTAContextAddresses(u32 *addresses)
{
	u32 addr, tileSize;
	getRegionTileAddrAndSize(addr, tileSize);
	RegionArrayTile tile;
	tile.full = pvr_read32p<u32>(addr);
	const u32 x = tile.X, y = tile.Y;
	u32 count = 0;
	do {
		tile.full = pvr_read32p<u32>(addr);
		if (tile.X != x || tile.Y != y)
			break;
		u32 opb = pvr_read32p<u32>(addr + 4);			// opaque
		if (opb & 0x80000000) {
			opb = pvr_read32p<u32>(addr + 12);			// translucent
			if (opb & 0x80000000) {
				if (tileSize >= 24)
					opb = pvr_read32p<u32>(addr + 20);	// punch-through
				if (opb & 0x80000000)
					break;
			}
		}
		addresses[count++] = pvr_read32p<u32>(opb);
		addr += tileSize;
	} while (!tile.LastRegion && count < MAX_PASSES);
	return count;
}

namespace {

// the area the region array covers, intersected with the TA's global clip
void tileClipping(rend_context& ctx)
{
	u32 xmin = 20, xmax = 0, ymin = 15, ymax = 0;
	u32 addr, tileSize;
	getRegionTileAddrAndSize(addr, tileSize);
	RegionArrayTile tile;
	int maxTiles = 3000;
	do {
		tile.full = pvr_read32p<u32>(addr);
		xmin = std::min(xmin, (u32)tile.X);
		xmax = std::max(xmax, (u32)tile.X);
		ymin = std::min(ymin, (u32)tile.Y);
		ymax = std::max(ymax, (u32)tile.Y);
		addr += tileSize;
	} while (!tile.LastRegion && --maxTiles >= 0);
	ctx.tileClip.origin.x = xmin * 32;
	ctx.tileClip.origin.y = ymin * 32;
	xmax = std::min<u32>(xmax * 32 + 32, ctx.globClip.x);
	ymax = std::min<u32>(ymax * 32 + 32, ctx.globClip.y);
	ctx.tileClip.size.x = xmax - ctx.tileClip.origin.x;
	ctx.tileClip.size.y = ymax - ctx.tileClip.origin.y;
}

// ---- sizes and aspect ratios (frontend options: resolution, widescreen, rotation) ----

void scaledFramebufferSize(const rend_context& ctx, int& width, int& height)
{
	vnba::pvrFramebufferSize(ctx, width, height);
	if (config::EmulateFramebuffer)
		return;
	if (!ctx.isRTT)
	{
		const float scale = config::RenderResolution / 480.f;
		float w = width * scale;
		const float h = height * scale;
		if (config::Widescreen && !config::Rotate90) {
			if (config::SuperWidescreen)
				w *= (float)settings.display.width / settings.display.height / 4.f * 3.f;
			else
				w *= 4.f / 3.f;
		}
		if (!config::Rotate90)
			w = std::round(w / 2.f) * 2.f;
		width = w;
		height = std::round(h);
	}
	else if (!config::RenderToTextureBuffer)
	{
		const float scale = config::RenderResolution / 480.f;
		width = std::round(width * scale);
		height = std::round(height * scale);
	}
	else
	{
		if (ctx.scaler_ctl.vscalefactor < 1024 || ctx.scaler_ctl.vscalefactor > 1025)
			height = height * 1024 / ctx.scaler_ctl.vscalefactor;
		if (ctx.scaler_ctl.hscale == 1)
			width /= 2;
	}
}

float renderAspectRatio()
{
	float ar;
	if (config::Rotate90)
		ar = 3.f / 4.f;
	else if (config::Widescreen && !config::EmulateFramebuffer)
		ar = config::SuperWidescreen ? (float)settings.display.width / settings.display.height : 16.f / 9.f;
	else
		ar = 4.f / 3.f;
	return ar * config::ScreenStretching / 100.f;
}

float framebufferAspectRatio()
{
	return (config::Rotate90 ? 3.f / 4.f : 4.f / 3.f) * config::ScreenStretching / 100.f;
}

// the size of the picture in the frame buffer being shown
void framebufferReadSize(const FramebufferInfo& info, int& width, int& height)
{
	width = (info.fb_r_size.fb_x_size + 1) * 2;	// 16-bit words
	height = info.fb_r_size.fb_y_size + 1;
	int modulus = (info.fb_r_size.fb_modulus - 1) * 2;
	int bpp = 2;
	if (info.fb_r_ctrl.fb_depth == fbde_888) {
		bpp = 3;
		width = width * 2 / 3;
		modulus = modulus * 2 / 3;
	}
	else if (info.fb_r_ctrl.fb_depth == fbde_C888) {
		bpp = 4;
		width /= 2;
		modulus /= 2;
	}
	// interlaced with the fields interleaved: both at once
	if (info.spg_control.interlace && width == modulus && info.fb_r_sof2 == info.fb_r_sof1 + width * bpp)
		height *= 2;
}

// ---- state ----

cResetEvent renderEnd;		// threaded: the queued render was decoded
cResetEvent vramRollback;
u32 fbWriteAddr = 1;		// FB_W_SOF1 of the last render to the screen
bool renderCalled;			// a render started since the last vblank
bool renderPending;			// a render is queued (render done waits for it, threaded)
bool rendererEnabled = true;
bool presented;
u32 fbHistory[2] { 1, 1 };	// the last two frame buffers rendered to

// Work for the renderer: on this thread, or the frontend's video thread (threaded rendering,
// which then calls rend_single_frame to run it)
class Queue
{
public:
	enum Type { None = -1, Render, RenderFramebuffer, Present, Stop };
	struct Message {
		Type type = None;
		FramebufferInfo fb;
	};

	void enqueue(Type type, const FramebufferInfo& fb = FramebufferInfo())
	{
		const Message msg { type, fb };
		if (!config::ThreadedRendering)
		{
			setDefaultRoundingMode();
			while (!queue.empty())
				waitAndExecute();
			execute(msg);
			Sh4cntx.restoreHostRoundingMode();
			return;
		}
		// one of each kind at most (wait for the renderer to take the previous one); a
		// present beyond 4 queued messages replaces the oldest
		bool dupe;
		do {
			dupe = false;
			{
				std::lock_guard<std::mutex> _(mutex);
				for (const Message& m : queue)
					if (m.type == type) {
						dupe = true;
						break;
					}
				if (!dupe || type == Present)
				{
					if (queue.size() >= 4)
						for (auto it = queue.begin(); it != queue.end(); ++it)
							if (it->type == Present) {
								queue.erase(it);
								break;
							}
					queue.push_back(msg);
					dupe = false;
				}
			}
			if (dupe) {
				if (type == Stop)
					return;
				dequeued.Wait();
			}
		} while (dupe);
		enqueued.Set();
	}

	bool waitAndExecute(int timeoutMs = -1)
	{
		return execute(dequeue(timeoutMs));
	}

	void reset()
	{
		std::lock_guard<std::mutex> _(mutex);
		queue.clear();
	}

	// stopping: drop everything but a pending render
	void cancel()
	{
		std::lock_guard<std::mutex> _(mutex);
		for (auto it = queue.begin(); it != queue.end(); )
			if (it->type != Render)
				it = queue.erase(it);
			else
				++it;
		dequeued.Set();
	}

private:
	Message dequeue(int timeoutMs)
	{
		Message msg;
		while (true)
		{
			{
				std::lock_guard<std::mutex> _(mutex);
				if (!queue.empty()) {
					msg = queue.front();
					queue.pop_front();
				}
			}
			if (msg.type != None) {
				dequeued.Set();
				break;
			}
			if (timeoutMs == -1)
				enqueued.Wait();
			else if (!enqueued.Wait(timeoutMs))
				break;
		}
		return msg;
	}

	bool execute(const Message& msg)
	{
		switch (msg.type)
		{
		case Render: render(); return true;
		case RenderFramebuffer: renderFramebuffer(msg.fb); return true;
		case Present: present(); return true;
		default: return false;
		}
	}

	void render()
	{
		TA_context *ctx = DequeueRender();
		if (ctx == nullptr)
			return;
		tileClipping(ctx->rend);
		int width, height;
		scaledFramebufferSize(ctx->rend, width, height);
		ctx->rend.framebufferWidth = width;
		ctx->rend.framebufferHeight = height;
		const bool toScreen = !ctx->rend.isRTT && !config::EmulateFramebuffer;
		if (toScreen)
			retro_resize_renderer(width, height, renderAspectRatio());
		try {
			renderer->Process(ctx);
		} catch (...) {
			renderEnd.Set();
			rend_allow_rollback();
			FinishRender(ctx);
			throw;
		}
		// the TA data is decoded: the emulation may go on
		if (toScreen)
			renderEnd.Set();
		rend_allow_rollback();
		try {
			renderer->Render();
		} catch (...) {
			if (!toScreen)
				renderEnd.Set();
			FinishRender(ctx);
			throw;
		}
		if (!toScreen)
			renderEnd.Set();	// render to texture: the texture is ready
		else if (config::DelayFrameSwapping && fbWriteAddr == FB_R_SOF1)
			present();
		FinishRender(ctx);
	}

	void renderFramebuffer(const FramebufferInfo& fb)
	{
		int w, h;
		framebufferReadSize(fb, w, h);
		retro_resize_renderer(w, h, framebufferAspectRatio());
		renderer->RenderFramebuffer(fb);
	}

	void present()
	{
		if (renderer->Present())
		{
			presented = true;
			if (!config::ThreadedRendering && !config::VblankPacing)
				emu.getSh4Executor()->Stop();	// end of the frontend's frame
			retro_rend_present();
		}
	}

	std::mutex mutex;
	cResetEvent enqueued;
	cResetEvent dequeued;
	std::deque<Message> queue;
};

Queue queue;

// a renderer that draws nothing (when OpenGL 4.3 is not available)
struct NullRenderer final : public Renderer
{
	bool Init() override { return true; }
	void Term() override {}
	void Process(TA_context *) override {}
	bool Render() override { return true; }
	void RenderFramebuffer(const FramebufferInfo&) override {}
};

} // namespace

// threaded rendering: the frontend's video thread runs the queue until a frame is presented
bool rend_single_frame(const bool& enabled)
{
	const int timeout = SPG_CONTROL.isPAL() ? 23 : 20;
	presented = false;
	while (enabled && !presented)
		if (!queue.waitAndExecute(timeout))
			return false;
	return true;
}

bool rend_init_renderer()
{
	rendererEnabled = true;
	if (renderer == nullptr)
		renderer = vnba_use_d3d11() ? rend_VnbaD3D11() : vnba_use_vulkan() ? rend_VnbaVK() : rend_VnbaGL();
	if (renderer->Init())
		return true;
	ERROR_LOG(RENDERER, "VNBA renderer failed to initialize (%s needed): nothing will be drawn",
			vnba_use_d3d11() ? "Direct3D 11" : vnba_use_vulkan() ? "Vulkan 1.3" : "OpenGL 4.3");
	delete renderer;
	renderer = new NullRenderer();
	renderer->Init();
	return false;
}

void rend_term_renderer()
{
	rend_cancel_emu_wait();
	if (renderer != nullptr) {
		renderer->Term();
		delete renderer;
		renderer = nullptr;
	}
}

void rend_reset()
{
	FinishRender(DequeueRender());
	renderCalled = false;
	renderPending = false;
	FrameCount = 1;
	fbWriteAddr = 1;
	queue.reset();
	rendererEnabled = true;
	fbHistory[0] = fbHistory[1] = 1;
}

void rend_start_render()
{
	renderCalled = true;
	renderPending = false;
	TA_context *ctx = nullptr;
	u32 addresses[MAX_PASSES];
	const int count = getTAContextAddresses(addresses);
	if (count > 0)
	{
		ctx = tactx_Pop(addresses[0]);
		if (ctx != nullptr) {
			// further render passes are chained
			TA_context *last = ctx;
			for (int i = 1; i < count; i++) {
				last->nextContext = tactx_Pop(addresses[i]);
				if (last->nextContext != nullptr)
					last = last->nextContext;
				else
					WARN_LOG(PVR, "TA context for pass %d not found (%08x)", i, addresses[i]);
			}
		}
		else
			WARN_LOG(PVR, "TA context not found (%08x)", addresses[0]);
	}
	scheduleRenderDone(ctx);
	if (ctx == nullptr)
		return;

	// the frame's registers, kept with its lists
	vnba::taFillBackground(ctx);
	rend_context& r = ctx->rend;
	r.isRTT = (FB_W_SOF1 & 0x1000000) != 0;
	r.fb_W_SOF1 = FB_W_SOF1;
	r.fb_W_CTRL.full = FB_W_CTRL.full;
	r.globClip.x = (TA_GLOB_TILE_CLIP.tile_x_num + 1) * 32;
	r.globClip.y = (TA_GLOB_TILE_CLIP.tile_y_num + 1) * 32;
	r.scaler_ctl = SCALER_CTL;
	r.fbClip.origin.x = FB_X_CLIP.min;
	r.fbClip.origin.y = FB_Y_CLIP.min;
	r.fbClip.size.x = FB_X_CLIP.max - FB_X_CLIP.min + 1;
	r.fbClip.size.y = FB_Y_CLIP.max - FB_Y_CLIP.min + 1;
	r.fb_W_LINESTRIDE = FB_W_LINESTRIDE.stride;
	r.fog_clamp_min = FOG_CLAMP_MIN;
	r.fog_clamp_max = FOG_CLAMP_MAX;
	r.swapInterval = 1;
	if (!r.isRTT)
	{
		// a frame buffer not among the last two: its old contents are not wanted
		if (FB_W_SOF1 != fbHistory[0] && FB_W_SOF1 != fbHistory[1]) {
			r.clearFramebuffer = true;
			fbHistory[0] = fbHistory[1];
			fbHistory[1] = FB_W_SOF1;
		}
		else
			r.clearFramebuffer = false;
	}
	if (QueueRender(ctx))
	{
		// palette RAM changed since the last render: the renderer reloads it
		if (pal_needs_update) {
			pal_needs_update = false;
			rend_updatePalette();
		}
		renderPending = true;
		queue.enqueue(Queue::Render);
		if (!config::DelayFrameSwapping && !r.isRTT && !config::EmulateFramebuffer)
			queue.enqueue(Queue::Present);
	}
}

// scheduled by scheduleRenderDone (vnba_spg.cpp)
int rend_end_render(int, int, int, void *)
{
	asic_RaiseInterrupt(holly_RENDER_DONE);
	asic_RaiseInterrupt(holly_RENDER_DONE_isp);
	asic_RaiseInterrupt(holly_RENDER_DONE_vd);
	if (renderPending && config::ThreadedRendering)
		renderEnd.Wait();
	return 0;
}

void rend_vblank()
{
	if (config::EmulateFramebuffer || (!renderCalled && fb_dirty && FB_R_CTRL.fb_enable))
	{
		// no render this frame but the frame buffer was written: show it
		if (rend_is_enabled()) {
			FramebufferInfo info;
			info.update();
			queue.enqueue(Queue::RenderFramebuffer, info);
			queue.enqueue(Queue::Present);
		}
		fb_dirty = false;
	}
	renderCalled = false;
	check_framebuffer_write();
	emu.vblank();
}

void check_framebuffer_write()
{
	const u32 size = (FB_R_SIZE.fb_y_size + 1) * (FB_R_SIZE.fb_x_size + FB_R_SIZE.fb_modulus) * 4;
	fb_watch_addr_start = (SPG_CONTROL.interlace ? FB_R_SOF2 : FB_R_SOF1) & VRAM_MASK;
	fb_watch_addr_end = fb_watch_addr_start + size;
}

void rend_cancel_emu_wait()
{
	if (config::ThreadedRendering) {
		FinishRender(nullptr);
		renderEnd.Set();
		rend_allow_rollback();
		queue.cancel();
		queue.enqueue(Queue::Stop);
	}
}

void rend_set_fb_write_addr(u32 fb_w_sof1)
{
	if (fb_w_sof1 & 0x1000000)	// render to texture
		return;
	fbWriteAddr = fb_w_sof1;
}

// the program shows a frame buffer: present the frame rendered into it
void rend_swap_frame(u32 fb_r_sof)
{
	if (!config::EmulateFramebuffer && fb_r_sof == fbWriteAddr && rend_is_enabled())
		queue.enqueue(Queue::Present);
}

void rend_disable_rollback() { vramRollback.Reset(); }
void rend_allow_rollback() { vramRollback.Set(); }
void rend_start_rollback()
{
	if (config::ThreadedRendering)
		vramRollback.Wait();
}

void rend_enable_renderer(bool enabled) { rendererEnabled = enabled; }
bool rend_is_enabled() { return rendererEnabled; }

void rend_serialize(Serializer& ser)
{
	ser << fbWriteAddr;
	ser << renderCalled;
	ser << fb_dirty;
	ser << fb_watch_addr_start;
	ser << fb_watch_addr_end;
}

void rend_deserialize(Deserializer& deser)
{
	deser >> fbWriteAddr;
	deser >> renderCalled;
	deser >> fb_dirty;
	deser >> fb_watch_addr_start;
	deser >> fb_watch_addr_end;
	renderPending = false;
	fbHistory[0] = fbHistory[1] = 1;
}
