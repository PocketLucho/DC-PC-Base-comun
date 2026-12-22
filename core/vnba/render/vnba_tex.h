// VIRTUA NBA - RECOMP: own texture decoding and cache (see vnba_tex.cpp).
#pragma once
#include "types.h"
#include "hw/pvr/ta_structs.h"
#include "rend/texconv.h"	// TextureType
#include <functional>
#include <unordered_map>
#include <vector>

struct FramebufferInfo;
struct rend_context;

namespace vnba {

// A decoded texture, ready for the GPU: 16-bit (565 / RGBA5551 / RGBA4444), 32-bit RGBA, or
// 8-bit palette indices (looked up in the shader). Mipmapped textures hold every level,
// smallest first.
struct Decoded {
	TextureType type;
	u32 width, height;
	bool mipmaps;
	std::vector<u8> data;
};

struct Texture {
	TSP tsp;
	TCW tcw;
	int area = 0;
	u32 gpuId = 0;			// the renderer's texture object
	TextureType type = TextureType::_8888;
	u32 width = 0, height = 0;	// level 0
	bool mipmapped = false;	// sampled with mipmaps (levels uploaded)
	bool rtt = false;		// holds a render to texture: kept until the next one
	bool valid = false;
	u64 contentHash = 0;		// what the current decode was made from
	u64 decodedHash = 0;		// debugging: hash of the decoded pixels
	u32 checkedFrame = ~0u;	// the source is checked once per frame
	u32 usedFrame = 0;
};

class TextureCache
{
public:
	// uploads a decode into tex.gpuId (creating it), and deletes a texture object
	std::function<void(Texture& tex, const Decoded& d)> upload;
	std::function<void(Texture& tex)> release;

	void newFrame() { frame++; }
	// the texture for the polygon's texture words, decoded again if its VRAM, palette or
	// stride changed since; null if invalid (outside VRAM)
	Texture *get(TSP tsp, TCW tcw, int area);
	// the entry a render to texture at this address replaces
	Texture *getRTT(u32 address, u32 packMode, u32 width, u32 height);
	void clear();
	void cleanup();		// frees textures not used for a while
	u32 frameNumber() const { return frame; }

private:
	Texture& entry(TSP tsp, TCW tcw, int area);
	std::unordered_map<u64, Texture> cache;
	u32 frame = 0;
};

// The 32-bit RGBA palette (1024 entries) for palette RAM in its current format.
void decodePalette(u32 *out);

// The picture the game drew directly into the frame buffer (boot screens), RGBA.
void readFramebuffer(const ::FramebufferInfo& info, std::vector<u32>& out, int& width, int& height);
// "Copy rendered textures to VRAM" (config::RenderToTextureBuffer, games that read their render
// to texture back): a render to texture's picture (RGBA8, row 0 at the top, width x height) packed
// in the frame buffer format (fb_W_CTRL) into VRAM at fb_W_SOF1, inside the frame buffer clip
void writeRenderToVram(const ::rend_context& ctx, const u32 *rgba, int width, int height);

// Debugging (VNBA_TEX_VERIFY): hash of decoded pixels, as Texture::decodedHash.
u64 hashPixels(const void *data, size_t size);

} // namespace vnba
