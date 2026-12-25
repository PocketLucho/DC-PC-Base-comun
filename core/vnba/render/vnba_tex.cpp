// VIRTUA NBA - RECOMP: own texture decoding and cache (phase 2, milestone 3, third part).
//
// Decodes PowerVR2 textures from VRAM into what the renderer uploads: twiddled, VQ-compressed
// and planar (stride) textures in 1555 / 565 / 4444 (and bump maps, stored as 4444), 4- and
// 8-bit palettes (as indices for the shader, or through the palette when they cannot be
// looked up there: mipmapped, VQ, second volume, trilinear), with their mipmap chains. The
// pixels are exactly Flycast's (checked texture by texture with VNBA_TEX_VERIFY=1). YUV
// textures (videos of the Dreamcast games) decode to 32 bits.
//
// Changes are found by content: the first time a texture is used in a frame, its VRAM (plus
// its palette and stride when they matter) is hashed and compared with what it was decoded
// from. Flycast write-protects VRAM pages instead; hashing needs nothing from the memory
// system and costs well under a millisecond for this game's textures.

#include "vnba_tex.h"
#include "hw/pvr/pvr_mem.h"
#include "hw/pvr/ta_ctx.h"
#include "hw/pvr/pvr_regs.h"
#include "hw/pvr/Renderer_if.h"
#include "cfg/option.h"
#include <xxhash.h>
#include <cstring>
#include <vector>

namespace vnba {
namespace {

constexpr u32 kVqCodebook = 256 * 8;
// offsets of each mipmap level (1x1, 2x2, ... 1024x1024): VQ in bytes after the codebook start,
// others in pixels (times bits per pixel / 8)
const u32 kVqMip[11] = { kVqCodebook + 0x0, kVqCodebook + 0x1, kVqCodebook + 0x2, kVqCodebook + 0x6,
	kVqCodebook + 0x16, kVqCodebook + 0x56, kVqCodebook + 0x156, kVqCodebook + 0x556, kVqCodebook + 0x1556,
	kVqCodebook + 0x5556, kVqCodebook + 0x15556 };
const u32 kMip[11] = { 0x3, 0x4, 0x8, 0x18, 0x58, 0x158, 0x558, 0x1558, 0x5558, 0x15558, 0x55558 };

const u8 *vramData() { return &vram[0]; }

// pixel formats (TCW.PixelFmt)
enum { F1555, F565, F4444, FYUV, FBUMP, FPAL4, FPAL8, FRESERVED };
u32 bitsPerPixel(u32 fmt) { return fmt == FPAL4 ? 4 : fmt == FPAL8 ? 8 : 16; }
bool isPaletted(TCW tcw) { return tcw.PixelFmt == FPAL4 || tcw.PixelFmt == FPAL8; }
bool hasPlanar(u32 fmt) { return fmt <= FBUMP; }

// texel conversions to the GPU formats
inline u16 to5551(u16 w) { return ((w >> 15) & 1) | (((w >> 10) & 0x1F) << 11) | (((w >> 5) & 0x1F) << 6) | ((w & 0x1F) << 1); }
inline u16 to4444(u16 w) { return ((w & 0xF) << 4) | (((w >> 4) & 0xF) << 8) | (((w >> 8) & 0xF) << 12) | ((w >> 12) & 0xF); }
inline u32 rgba(u32 r, u32 g, u32 b, u32 a) { return r | (g << 8) | (b << 16) | (a << 24); }
inline u32 from1555(u16 w) { return rgba((((w >> 10) & 0x1F) << 3) | ((w >> 12) & 7), (((w >> 5) & 0x1F) << 3) | ((w >> 7) & 7), ((w & 0x1F) << 3) | ((w >> 2) & 7), (w & 0x8000) ? 0xFF : 0); }
inline u32 from565(u16 w) { return rgba((((w >> 11) & 0x1F) << 3) | ((w >> 13) & 7), (((w >> 5) & 0x3F) << 2) | ((w >> 9) & 3), ((w & 0x1F) << 3) | ((w >> 2) & 7), 0xFF); }
inline u32 from4444(u16 w) { return rgba((((w >> 8) & 0xF) << 4) | ((w >> 8) & 0xF), (((w >> 4) & 0xF) << 4) | ((w >> 4) & 0xF), ((w & 0xF) << 4) | (w & 0xF), (((w >> 12) & 0xF) << 4) | ((w >> 12) & 0xF)); }
inline u32 from8888(u32 w) { return rgba((w >> 16) & 0xFF, (w >> 8) & 0xFF, w & 0xFF, (w >> 24) & 0xFF); }

// Twiddled order: the bits of y and x interleaved (y first) while both dimensions have bits
// left, then the remaining bits of the larger one.
u32 twiddle(u32 x, u32 y, u32 w, u32 h)
{
	u32 r = 0, sh = 0;
	for (w >>= 1, h >>= 1; w != 0 || h != 0; ) {
		if (h != 0) { r |= (y & 1) << sh; y >>= 1; h >>= 1; sh++; }
		if (w != 0) { r |= (x & 1) << sh; x >>= 1; w >>= 1; sh++; }
	}
	return r;
}

// how a texture is laid out in VRAM and what it decodes to
struct Layout {
	TCW tcw;		// with the fields that do not apply cleared, as the decoder sees them
	u32 width, height;
	u32 start;		// texture address (VQ: codebook)
	u32 dataStart;	// level 0 data (after the codebook and the smaller levels)
	u32 size;		// bytes of level 0 data
	u32 stride;		// planar
	bool planar;
	bool mipmaps;	// all levels decoded
	bool gpuPalette;
	TextureType type;
	u32 paletteIndex;
};

bool gpuHandledPalette(TSP tsp, TCW tcw, int area)
{
	return isPaletted(tcw) && config::TextureUpscale == 1 && !config::DumpTextures
			&& tsp.FilterMode <= 1 && !tcw.MipMapped && !tcw.VQ_Comp && area == 0;
}

Layout layout(TSP tsp, TCW tcw, int area)
{
	Layout l{};
	if (tcw.VQ_Comp && tcw.MipMapped)
		tcw.ScanOrder = 0;
	const u32 fmt = tcw.PixelFmt == FRESERVED ? F1555 : tcw.PixelFmt;
	l.start = (tcw.TexAddr << 3) & VRAM_MASK;
	l.dataStart = l.start;
	l.width = 8 << tsp.TexU;
	l.height = 8 << tsp.TexV;
	const u32 bpp = bitsPerPixel(fmt);
	if (tcw.ScanOrder && hasPlanar(fmt)) {
		tcw.MipMapped = 0;	// planar textures have no mipmaps
		l.planar = true;
		l.stride = l.width;
		if (tcw.StrideSel) {
			l.stride = (TEXT_CONTROL & 31) * 32;
			if (l.stride == 0)
				l.stride = l.width;
		}
		if (tcw.VQ_Comp) {
			l.dataStart += kVqCodebook;
			l.size = l.stride * l.height / 4;
		}
		else
			l.size = l.stride * l.height * bpp / 8;
	}
	else {
		if (!isPaletted(tcw)) {	// for palettes these bits select the palette
			tcw.ScanOrder = 0;
			tcw.StrideSel = 0;
		}
		if (tcw.MipMapped)	// square, TexV ignored
			l.height = l.width;
		if (tcw.VQ_Comp) {
			l.dataStart += tcw.MipMapped ? kVqMip[tsp.TexU + 3] : kVqCodebook;
			l.size = l.width * l.height / 4;
		}
		else {
			if (tcw.MipMapped)
				l.dataStart += kMip[tsp.TexU + 3] * bpp / 8;
			l.size = l.width * l.height * bpp / 8;
		}
	}
	l.tcw = tcw;
	l.mipmaps = tcw.MipMapped && tcw.ScanOrder == 0 && config::UseMipmaps && !config::DumpTextures;

	static const TextureType kType[8] = { TextureType::_5551, TextureType::_565, TextureType::_4444, TextureType::_8888,
			TextureType::_4444, TextureType::_5551, TextureType::_5551, TextureType::_5551 };
	static const TextureType kPalType[4] = { TextureType::_5551, TextureType::_565, TextureType::_4444, TextureType::_8888 };
	l.type = kType[fmt];
	if (isPaletted(tcw)) {
		l.gpuPalette = gpuHandledPalette(tsp, tcw, area);
		l.type = l.gpuPalette ? TextureType::_8 : kPalType[PAL_RAM_CTRL & 3];
		l.paletteIndex = fmt == FPAL4 ? tcw.PalSelect << 4 : (tcw.PalSelect >> 4) << 8;
	}
	else if (l.planar || fmt == FYUV)
		l.type = TextureType::_8888;	// planar textures decode to 32 bits
	return l;
}

// --- decoding ---

// the palette as the decoder uses it: 16-bit GPU texels, or RGBA
void paletteEntries(u32 index, u32 count, bool wide, std::vector<u32>& out)
{
	out.resize(count);
	const u32 mode = PAL_RAM_CTRL & 3;
	for (u32 i = 0; i < count; i++) {
		const u32 w = PALETTE_RAM[(index + i) & 1023];
		if (wide)
			out[i] = mode == 0 ? from1555(w) : mode == 1 ? from565(w) : mode == 2 ? from4444(w) : from8888(w);
		else
			out[i] = mode == 0 ? to5551(w) : mode == 1 ? (u16)w : mode == 2 ? to4444(w) : 0;
	}
}

// one level of a twiddled or VQ texture (size w x h) at src, into dst (texel size bytes)
template<typename T>
void decodeTwiddled(const Layout& l, const u8 *src, u32 w, u32 h, T *dst, const std::vector<u32>& pal)
{
	const u8 *vram = vramData();
	const u32 fmt = l.tcw.PixelFmt == FRESERVED ? F1555 : l.tcw.PixelFmt;
	const u32 bpp = bitsPerPixel(fmt);
	const u8 *codebook = &vram[l.start];
	const u32 perEntry = 64 / bpp;	// texels per 8-byte VQ codebook entry
	for (u32 y = 0; y < h; y++)
		for (u32 x = 0; x < w; x++) {
			u32 t = twiddle(x, y, w, h);
			const u8 *block = src;
			if (l.tcw.VQ_Comp) {
				block = &codebook[src[t / perEntry] * 8];
				t %= perEntry;
			}
			T out;
			if (bpp == 16) {
				const u16 v = ((const u16 *)block)[t];
				if (sizeof(T) == 4)
					out = fmt == F565 ? from565(v) : (fmt == F4444 || fmt == FBUMP) ? from4444(v) : from1555(v);
				else
					out = fmt == F565 ? v : (fmt == F4444 || fmt == FBUMP) ? to4444(v) : to5551(v);
			}
			else {
				const u32 idx = bpp == 8 ? block[t] : (block[t >> 1] >> ((t & 1) * 4)) & 0xF;
				out = pal.empty() ? (T)idx : (T)pal[idx];
			}
			dst[y * w + x] = out;
		}
}

// a planar texture (rows of stride texels) into 32-bit RGBA, width x height
void decodePlanar(const Layout& l, u32 *dst)
{
	const u8 *vram = vramData();
	const u32 fmt = l.tcw.PixelFmt;
	const u8 *src = &vram[l.dataStart];
	const u8 *codebook = &vram[l.start];
	const u32 w = std::min(l.stride, l.width);
	for (u32 y = 0; y < l.height; y++)
		for (u32 x = 0; x < w; x++) {
			const u32 i = y * l.stride + x;
			u16 v;
			if (l.tcw.VQ_Comp)	// one codebook entry per 4 texels of a row
				v = ((const u16 *)&codebook[src[i / 4] * 8])[i % 4];
			else
				v = ((const u16 *)src)[i];
			dst[y * l.width + x] = fmt == F565 ? from565(v) : (fmt == F4444 || fmt == FBUMP) ? from4444(v) : from1555(v);
		}
}

// YUV422: two texels of a row share U (low byte of the even one) and V (of the odd one); the high
// bytes are their luminances
inline u32 fromYuv(int y, int u, int v)
{
	u -= 128; v -= 128;
	const int r = y + v * 11 / 8, g = y - (u * 11 + v * 22) / 32, b = y + u * 110 / 64;
	return rgba(std::clamp(r, 0, 255), std::clamp(g, 0, 255), std::clamp(b, 0, 255), 0xFF);
}
void decodeYuvLevel(const Layout& l, const u8 *src, u32 w, u32 h, u32 *dst)
{
	const u8 *codebook = &vramData()[l.start];
	const u32 rowTexels = l.planar ? std::min(l.stride, l.width) : w;
	auto texel = [&](u32 x, u32 y) -> u32 {
		u32 t = l.planar ? y * l.stride + x : twiddle(x, y, w, h);
		const u8 *block = src;
		if (l.tcw.VQ_Comp) {
			block = &codebook[src[t / 4] * 8];
			t &= 3;
		}
		return ((const u16 *)block)[t];
	};
	for (u32 y = 0; y < h; y++)
		for (u32 x = 0; x + 1 < rowTexels; x += 2) {
			const u32 a = texel(x, y), b = texel(x + 1, y);
			dst[y * w + x] = fromYuv(a >> 8, a & 0xFF, b & 0xFF);
			dst[y * w + x + 1] = fromYuv(b >> 8, a & 0xFF, b & 0xFF);
		}
}
void decodeYuv(const Layout& l, Decoded& d)
{
	const u8 *vram = vramData();
	if (!l.mipmaps) {
		d.data.assign(l.width * l.height * 4, 0);
		decodeYuvLevel(l, &vram[l.dataStart], l.width, l.height, (u32 *)d.data.data());
		return;
	}
	size_t total = 0;
	for (u32 s = 1; s <= l.width; s <<= 1)
		total += s * s;
	d.data.assign(total * 4, 0);
	u32 *out = (u32 *)d.data.data();
	u32 i = 0;
	for (u32 s = 1; s <= l.width; s <<= 1, i++) {
		const u8 *src = &vram[l.start + (l.tcw.VQ_Comp ? kVqMip[i] : kMip[i] * 2)];
		if (s == 1)		// the 1x1 level is a 565 texel
			out[0] = from565(l.tcw.VQ_Comp ? ((const u16 *)&vram[l.start + src[0] * 8])[3] : ((const u16 *)src)[0]);
		else
			decodeYuvLevel(l, src, s, s, out);
		out += s * s;
	}
}

u32 texelBytes(TextureType t) { return t == TextureType::_8888 ? 4 : t == TextureType::_8 ? 1 : 2; }

template<typename T>
void decodeLevels(const Layout& l, Decoded& d, const std::vector<u32>& pal)
{
	const u8 *vram = vramData();
	const u32 bpp = bitsPerPixel(l.tcw.PixelFmt == FRESERVED ? F1555 : l.tcw.PixelFmt);
	if (!l.mipmaps) {
		d.data.assign(l.width * l.height * sizeof(T), 0);
		decodeTwiddled<T>(l, &vram[l.dataStart], l.width, l.height, (T *)d.data.data(), pal);
		return;
	}
	// every level, 1x1 first
	size_t total = 0;
	for (u32 s = 1; s <= l.width; s <<= 1)
		total += s * s;
	d.data.assign(total * sizeof(T), 0);
	T *out = (T *)d.data.data();
	const u32 levels = l.width == 0 ? 0 : 32 - __builtin_clz(l.width);	// log2(width) + 1
	for (u32 i = 0; i < levels; i++) {
		const u32 s = 1 << i;
		if (l.tcw.VQ_Comp) {
			if (i == 0) {	// the 1x1 level is the bottom right texel of a 2x2 VQ block
				T tmp[4];
				decodeTwiddled<T>(l, &vram[l.start + kVqMip[0]], 2, 2, tmp, pal);
				out[0] = tmp[3];
			}
			else
				decodeTwiddled<T>(l, &vram[l.start + kVqMip[i]], s, s, out, pal);
		}
		else
			decodeTwiddled<T>(l, &vram[l.start + kMip[i] * bpp / 8], s, s, out, pal);
		out += s * s;
	}
}

bool decode(const Layout& l, Decoded& d)
{
	d.type = l.type;
	d.width = l.width;
	d.height = l.height;
	d.mipmaps = l.mipmaps;
	if (l.tcw.PixelFmt == FYUV) {
		d.mipmaps = l.mipmaps;
		decodeYuv(l, d);
		return true;
	}
	if (l.planar) {
		d.mipmaps = false;
		d.data.assign(l.width * l.height * 4, 0);
		decodePlanar(l, (u32 *)d.data.data());
		return true;
	}
	std::vector<u32> pal;
	if (isPaletted(l.tcw) && !l.gpuPalette)
		paletteEntries(l.paletteIndex, l.tcw.PixelFmt == FPAL4 ? 16 : 256, l.type == TextureType::_8888, pal);
	switch (texelBytes(d.type)) {
	case 4: decodeLevels<u32>(l, d, pal); break;
	case 2: decodeLevels<u16>(l, d, pal); break;
	default: decodeLevels<u8>(l, d, pal); break;
	}
	return true;
}

// what the decode depends on
u64 sourceHash(const Layout& l)
{
	const u8 *vram = vramData();
	XXH64_state_t *st = XXH64_createState();
	XXH64_reset(st, 7);
	// codebook, smaller mipmap levels and level 0
	const u32 begin = std::min(l.start, l.dataStart);
	XXH64_update(st, &vram[begin], l.dataStart + l.size - begin);
	const u32 extra[4] = { l.stride, l.type == TextureType::_8 ? 0u : (u32)(PAL_RAM_CTRL & 3), (u32)config::UseMipmaps, 0 };
	XXH64_update(st, extra, sizeof(extra));
	if (isPaletted(l.tcw) && !l.gpuPalette) {
		const u32 n = l.tcw.PixelFmt == FPAL4 ? 16 : 256;
		XXH64_update(st, &PALETTE_RAM[l.paletteIndex & 1023], n * 4);
	}
	const u64 h = XXH64_digest(st);
	XXH64_freeState(st);
	return h;
}

const bool verifyTextures = getenv("VNBA_TEX_VERIFY") != nullptr;

} // namespace

u64 hashPixels(const void *data, size_t size)
{
	return XXH64(data, size, 7);
}

Texture& TextureCache::entry(TSP tsp, TCW tcw, int area)
{
	// the same cache key as Flycast's, so that the same polygons share a texture:
	// size, and the texture word but the stride selection (and the palette selection for
	// palettes looked up in the shader); palettes converted here keep their palette's
	// selection and format, and the filtering
	u64 key = tsp.full & 0x3F;
	if (isPaletted(tcw)) {
		if (gpuHandledPalette(tsp, tcw, area))
			key |= (u64)(tcw.full & 0xF81FFFFFu) << 32;	// address, format, VQ, mipmaps
		else
			key |= ((u64)tcw.full << 32) | ((PAL_RAM_CTRL & 3) << 6) | ((tsp.FilterMode != 0) << 8);
	}
	else
		key |= (u64)(tcw.full & 0xFC1FFFFFu) << 32;	// plus scan order
	return cache[key];
}

Texture *TextureCache::get(TSP tsp, TCW tcw, int area)
{
	Texture& t = entry(tsp, tcw, area);
	t.usedFrame = frame;
	if (t.checkedFrame == frame)
		return t.valid ? &t : nullptr;
	t.checkedFrame = frame;
	t.tsp = tsp;
	t.tcw = tcw;
	t.area = area;
	if (t.rtt)		// a render to texture stays until the next one (as Flycast)
		return &t;

	const Layout l = layout(tsp, tcw, area);
	if (l.start > VRAM_SIZE || l.dataStart + l.size > VRAM_SIZE) {	// invalid
		t.valid = false;
		return nullptr;
	}
	const u64 h = sourceHash(l);
	if (t.valid && h == t.contentHash)
		return &t;
	Decoded d;
	decode(l, d);
	t.contentHash = h;
	t.type = d.type;
	t.width = d.width;
	t.height = d.height;
	t.mipmapped = d.mipmaps;
	if (verifyTextures)
		t.decodedHash = hashPixels(d.data.data(), d.data.size());
	upload(t, d);
	t.valid = true;
	return &t;
}

Texture *TextureCache::getRTT(u32 address, u32 packMode, u32 width, u32 height)
{
	TCW tcw{};
	tcw.TexAddr = address >> 3;
	tcw.ScanOrder = 1;
	tcw.PixelFmt = packMode == 1 ? F565 : packMode == 2 ? F4444 : F1555;
	TSP tsp{};
	for (tsp.TexU = 0; tsp.TexU <= 7 && (8u << tsp.TexU) < width; tsp.TexU++);
	for (tsp.TexV = 0; tsp.TexV <= 7 && (8u << tsp.TexV) < height; tsp.TexV++);
	Texture *t = &entry(tsp, tcw, 0);
	t->tsp = tsp;
	t->tcw = tcw;
	t->usedFrame = frame;
	t->rtt = true;
	t->valid = true;
	t->type = TextureType::_8888;
	t->mipmapped = false;
	return t;
}

void TextureCache::clear()
{
	for (auto& [key, t] : cache)
		release(t);
	cache.clear();
}

void TextureCache::cleanup()
{
	// a few textures per frame, unused for two seconds
	int n = 0;
	for (auto it = cache.begin(); it != cache.end() && n < 6; ) {
		if (frame - it->second.usedFrame > 120) {
			release(it->second);
			it = cache.erase(it);
			n++;
		}
		else
			++it;
	}
}

void readFramebuffer(const ::FramebufferInfo& info, std::vector<u32>& out, int& width, int& height)
{
	// FB_R_SIZE: width in 32-bit words - 1, lines - 1, modulus (words skipped per line) + 1
	width = (info.fb_r_size.fb_x_size + 1) * 2;	// 16-bit words
	height = info.fb_r_size.fb_y_size + 1;
	int modulus = (info.fb_r_size.fb_modulus - 1) * 2;
	int bpp = 2;
	switch (info.fb_r_ctrl.fb_depth) {
	case fbde_888: bpp = 3; width = width * 2 / 3; modulus = modulus * 2 / 3; break;
	case fbde_C888: bpp = 4; width /= 2; modulus /= 2; break;
	default: break;
	}
	u32 addr = info.fb_r_sof1;
	if (info.spg_control.interlace) {
		if (width == modulus && info.fb_r_sof2 == info.fb_r_sof1 + width * bpp) {
			modulus = 0;	// both fields interleaved in one buffer: read it whole
			height *= 2;
		}
		else
			addr = info.spg_status.fieldnum ? info.fb_r_sof2 : info.fb_r_sof1;
	}
	else if (info.fb_r_ctrl.vclk_div == 0)
		height = std::min(height, 240);	// 240p

	out.assign((size_t)width * height, 0);
	u32 *dst = out.data();
	const u32 concat = info.fb_r_ctrl.fb_concat;	// low bits appended to 5/6-bit components
	for (int y = 0; y < height; y++) {
		switch (info.fb_r_ctrl.fb_depth) {
		case fbde_0555:
			for (int i = 0; i < width; i++, addr += 2) {
				const u16 c = pvr_read32p<u16>(addr);
				*dst++ = rgba((((c >> 10) & 0x1F) << 3) | concat, (((c >> 5) & 0x1F) << 3) | concat, ((c & 0x1F) << 3) | concat, 0xFF);
			}
			break;
		case fbde_565:
			for (int i = 0; i < width; i++, addr += 2) {
				const u16 c = pvr_read32p<u16>(addr);
				*dst++ = rgba((((c >> 11) & 0x1F) << 3) | concat, (((c >> 5) & 0x3F) << 2) | (concat & 3), ((c & 0x1F) << 3) | concat, 0xFF);
			}
			break;
		case fbde_888:	// 4 pixels in 3 words
			for (int i = 0; i < width; i += 4) {
				const u32 a = pvr_read32p<u32>(addr); addr += 4;
				*dst++ = rgba((a >> 16) & 0xFF, (a >> 8) & 0xFF, a & 0xFF, 0xFF);
				if (i + 1 >= width) break;
				const u32 b = pvr_read32p<u32>(addr); addr += 4;
				*dst++ = rgba((b >> 8) & 0xFF, b & 0xFF, a >> 24, 0xFF);
				if (i + 2 >= width) break;
				const u32 c = pvr_read32p<u32>(addr); addr += 4;
				*dst++ = rgba(c & 0xFF, b >> 24, (b >> 16) & 0xFF, 0xFF);
				if (i + 3 >= width) break;
				*dst++ = rgba(c >> 24, (c >> 16) & 0xFF, (c >> 8) & 0xFF, 0xFF);
			}
			break;
		case fbde_C888:
			for (int i = 0; i < width; i++, addr += 4) {
				const u32 c = pvr_read32p<u32>(addr);
				*dst++ = rgba((c >> 16) & 0xFF, (c >> 8) & 0xFF, c & 0xFF, 0xFF);
			}
			break;
		}
		addr += modulus * bpp;
	}
}

void decodePalette(u32 *out)
{
	const u32 mode = PAL_RAM_CTRL & 3;
	for (int i = 0; i < 1024; i++) {
		const u32 w = PALETTE_RAM[i];
		out[i] = mode == 0 ? from1555(w) : mode == 1 ? from565(w) : mode == 2 ? from4444(w) : from8888(w);
	}
}

} // namespace vnba

namespace vnba {

void writeRenderToVram(const rend_context& ctx, const u32 *rgba, int width, int height)
{
	const u32 addr = ctx.fb_W_SOF1 & VRAM_MASK;
	u32 stride = ctx.fb_W_LINESTRIDE * 8;
	if (stride == 0)
		stride = width * 2;
	const int x0 = std::max(0, ctx.fbClip.origin.x), y0 = std::max(0, ctx.fbClip.origin.y);
	const int x1 = std::min(width, ctx.fbClip.origin.x + ctx.fbClip.size.x);
	const int y1 = std::min(height, ctx.fbClip.origin.y + ctx.fbClip.size.y);
	const u32 mode = ctx.fb_W_CTRL.fb_packmode;
	const u32 kval = (ctx.fb_W_CTRL.fb_kval & 0x80) << 8;
	const u32 threshold = ctx.fb_W_CTRL.fb_alpha_threshold;
	for (int y = y0; y < y1; y++) {
		const u8 *p = (const u8 *)&rgba[(size_t)y * width];
		for (int x = x0; x < x1; x++) {
			const u32 r = p[x * 4], g = p[x * 4 + 1], b = p[x * 4 + 2], a = p[x * 4 + 3];
			u16 v;
			switch (mode) {
			case 1: v = (u16)(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3)); break;	// 565
			case 2: v = (u16)(((a >> 4) << 12) | ((r >> 4) << 8) | ((g >> 4) << 4) | (b >> 4)); break;	// 4444
			case 3: v = (u16)(((a >= threshold) << 15) | ((r >> 3) << 10) | ((g >> 3) << 5) | (b >> 3)); break;	// 1555
			default: v = (u16)(kval | ((r >> 3) << 10) | ((g >> 3) << 5) | (b >> 3)); break;	// 0555 + K
			}
			const u32 o = (addr + y * stride + x * 2) & VRAM_MASK;
			vram[o] = (u8)v;
			vram[(o + 1) & VRAM_MASK] = (u8)(v >> 8);
		}
	}
}

} // namespace vnba
