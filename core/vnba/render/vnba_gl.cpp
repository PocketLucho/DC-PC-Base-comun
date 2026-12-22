// VIRTUA NBA - RECOMP: own PowerVR2 renderer, OpenGL 4.3 (phase 2, milestone 3).
//
// Draws the display lists the tile accelerator decoded, implementing what the graphics survey
// (vnba_pvr_survey.cpp, vnba/docs/pvr_survey.md) says the game uses:
//   - screen-space rasterisation like the hardware: no near/far clipping, depth = z (1/w) in a
//     float buffer (nearer = larger), attributes perspective-corrected per pixel, flat shading
//     from the last vertex;
//   - opaque list, "greater" depth test (plus "always" for the background plane), 3 cull modes;
//   - modifier volumes on the opaque list as shadows (stencil parity, inclusion/exclusion), also
//     applied to the shadow-enabled translucent fragments;
//   - translucent list with per-pixel sorting, as the PowerVR sorts it (an A-buffer: fragments
//     go into per-pixel linked lists, then each pixel is sorted and blended back to front);
//   - textures 1555 / 565 / 4444, VQ, mipmaps (with the LoD bias), 8-bit palettes (bilinear),
//     clamp / repeat;
//   - modulate and modulate-alpha shading, offset (specular) colour, colour clamping;
//   - look-up table fog and vertex fog;
//   - render to texture (kept on the GPU, as Flycast does by default).
// Not used by the game, not implemented: punch-through list (drawn as opaque), two-volume
// polygons, bump maps, flipped UVs.
//
// Its input is the project's own too: the tile accelerator parser (vnba_ta.cpp), texture
// decoding and cache (vnba_tex.cpp) and the TA-to-screen transform (vnba_view.cpp). From
// Flycast it still takes the Renderer class and the TA context structures (rend_context).
// (Until milestone 6 it was checked against Flycast's parser, transform and texture cache with
// VNBA_TA_VERIFY / VNBA_TEX_VERIFY; with Flycast's renderers gone it is the only renderer.)
#include "types.h"
#include "hw/pvr/Renderer_if.h"
#include "hw/pvr/ta.h"
#include "hw/pvr/ta_ctx.h"
#include "hw/pvr/pvr_regs.h"
#include "rend/texconv.h"	// TextureType
#include <libretro.h>
#include <glsm/glsm.h>
#include <glsm/glsmsym.h>
#ifndef GL_MAJOR_VERSION
#define GL_MAJOR_VERSION 0x821B
#endif
#include <glsym/glsym.h>	// glClipControl (resolved by libretro-common with the other entry points)
#include "cfg/option.h"
#include "vnba_ta.h"
#include "vnba_tex.h"
#include "vnba_view.h"
#include <algorithm>
#include <array>
#include <cstring>
#include <string>

#ifndef GL_PRIMITIVE_RESTART_FIXED_INDEX
#define GL_PRIMITIVE_RESTART_FIXED_INDEX 0x8D69
#endif

extern bool vnba_renderer_per_pixel;

namespace {
// LoD bias for the mipmap "D adjust" parameter (an approximation that only sharpens: the
// hardware's 1.0 = no change, smaller values pick larger levels)
constexpr float kLodBias[16] = { 0.f, -4.f, -2.f, -1.f, 0.f, 0.f, 0.f, 0.f, 0.f, 0.f, 0.f, 0.f, 0.f, 0.f, 0.f, 0.f };
}

#ifndef GL_TEXTURE_MAX_ANISOTROPY
#define GL_TEXTURE_MAX_ANISOTROPY 0x84FE
#endif
#ifndef GL_MAX_TEXTURE_MAX_ANISOTROPY
#define GL_MAX_TEXTURE_MAX_ANISOTROPY 0x84FF
#endif

namespace {

constexpr int kMaxLayers = 64;		// translucent fragments sorted per pixel
constexpr int kNodesPerPixel = 16;	// A-buffer pool size (average fragments per pixel)

// ------------------------------------------------------------------ shaders
const char *kVertex = R"(#version 430 core
layout(location = 0) in vec3 inPos;
layout(location = 1) in vec4 inBase;
layout(location = 2) in vec4 inOffs;
layout(location = 3) in vec2 inUv;
uniform mat4 ndcMat;
uniform float invMaxZ;
uniform bool nativeDepth;
out vec4 vBaseZ;	// attributes pre-multiplied by z (= 1/w), divided per pixel (w = 1: linear in screen space)
out vec4 vOffsZ;
out vec3 vUvZ;	// uv * z, z
noperspective out float vZ;	// z = 1/w, linear in screen space (fog)
flat out vec4 vBaseF;		// flat shading: the last vertex's colours, like the hardware
flat out vec4 vOffsF;
flat out uint vSeq;		// provoking vertex: vertices are numbered in submission order
void main()
{
	vec4 p = ndcMat * vec4(inPos, 1.0);
	// The PowerVR rasterises in screen space with z = 1/w and has no near/far clipping:
	// emit screen positions with w = 1 (no GL clipping or perspective division) and do the
	// perspective correction of the attributes by hand. Depth is z/maxZ (clip control 0..1,
	// float buffer): linear in screen space and nearer = larger, like the hardware's
	float z = p.z;
	vZ = z;
	vBaseF = inBase;
	vOffsF = inOffs;
	vSeq = uint(gl_VertexID);
	if (nativeDepth) {
		// "native depth interpolation": clip w = 1/z, so the GPU interpolates the attributes with
		// perspective correction itself (more precise on some GPUs); clip z = invMaxZ keeps the
		// window depth z/maxZ, linear in screen space as before
		vBaseZ = inBase;
		vOffsZ = inOffs;
		vUvZ = vec3(inUv, 1.0);
		gl_Position = vec4(p.xy / z, invMaxZ, 1.0 / z);
	}
	else {
		vBaseZ = inBase * z;
		vOffsZ = inOffs * z;
		vUvZ = vec3(inUv * z, z);
		gl_Position = vec4(p.xy, z * invMaxZ, 1.0);
	}
})";

// shared shading code: the PowerVR texture/shading pipeline for one polygon
const char *kShading = R"(
uniform bool nativeDepth;
uniform int texMode;	// 0 none, 1 texture, 2 palette indices
uniform sampler2D tex;
uniform sampler2D palTex;
uniform int palOffset;
uniform bool palBilinear;
uniform bvec2 clampUV;
uniform int shadInstr;
uniform bool useAlpha, ignoreTexA, offsetOn, colorClamp;
uniform int fogCtrl;	// 0 table, 1 vertex, 2 none, 3 table mode 2
uniform float fogDensity;
uniform float fogTable[256];	// 128 entries: (value, next value) pairs
uniform vec3 fogColRam, fogColVert;
uniform vec4 fogClampMin, fogClampMax;
uniform bool gouraud;
in vec4 vBaseZ;
in vec4 vOffsZ;
in vec3 vUvZ;
noperspective in float vZ;
flat in vec4 vBaseF;
flat in vec4 vOffsF;
flat in uint vSeq;
vec4 vBase, vOffs;
vec2 vUv;
float fragZ;

vec4 palFetch(ivec2 c, ivec2 sz)
{
	c.x = clampUV.x ? clamp(c.x, 0, sz.x - 1) : (c.x & (sz.x - 1));
	c.y = clampUV.y ? clamp(c.y, 0, sz.y - 1) : (c.y & (sz.y - 1));
	int idx = int(texelFetch(tex, c, 0).r * 255.0 + 0.5);
	return texelFetch(palTex, ivec2(palOffset + idx, 0), 0);
}

vec4 palSample(vec2 uv)
{
	ivec2 sz = textureSize(tex, 0);
	if (!palBilinear)
		return palFetch(ivec2(floor(uv * vec2(sz))), sz);
	vec2 pc = uv * vec2(sz) - 0.5;
	vec2 o = floor(pc);
	vec2 f = pc - o;
	ivec2 i = ivec2(o);
	vec4 a = mix(palFetch(i, sz), palFetch(i + ivec2(1, 0), sz), f.x);
	vec4 b = mix(palFetch(i + ivec2(0, 1), sz), palFetch(i + ivec2(1, 1), sz), f.x);
	return mix(a, b, f.y);
}

float fogLookup(float z)
{
	float d = clamp(fogDensity * z, 1.0, 255.9999);
	float e = floor(log2(d));
	float m = d * 16.0 / exp2(e) - 16.0;	// mantissa, 0..16
	int i = int(floor(m) + e * 16.0);
	float f = m - floor(m);
	return mix(fogTable[i * 2], fogTable[i * 2 + 1], f);
}

uniform bool clipInside;	// tile clipping "inside": nothing is drawn within the rectangle
uniform vec4 clipRect;		// x0 y0 x1 y1, pixels
vec4 shade()
{
	if (clipInside && gl_FragCoord.x >= clipRect.x && gl_FragCoord.x <= clipRect.z
			&& gl_FragCoord.y >= clipRect.y && gl_FragCoord.y <= clipRect.w)
		discard;
	// native depth: 1/w = z comes with the fragment itself (robust where the GPU clips huge polygons)
	fragZ = nativeDepth ? gl_FragCoord.w : vZ;
	vUv = vUvZ.xy / vUvZ.z;
	vBase = gouraud ? vBaseZ / vUvZ.z : vBaseF;
	vOffs = gouraud ? vOffsZ / vUvZ.z : vOffsF;
	vec4 color = vBase;
	if (!useAlpha)
		color.a = 1.0;
	if (fogCtrl == 3)
		return vec4(fogColRam, fogLookup(fragZ));
	if (texMode != 0) {
		vec4 t;
		if (texMode == 1)
			t = texture(tex, vUv);
		else
			t = palSample(vUv);
		if (ignoreTexA)
			t.a = 1.0;
		if (shadInstr == 0) color = t;
		else if (shadInstr == 1) { color.rgb *= t.rgb; color.a = t.a; }
		else if (shadInstr == 2) color.rgb = mix(color.rgb, t.rgb, t.a);
		else color *= t;
		if (offsetOn)
			color.rgb += vOffs.rgb;
	}
	if (colorClamp)
		color = clamp(color, fogClampMin, fogClampMax);
	if (fogCtrl == 0)
		color.rgb = mix(color.rgb, fogColRam, fogLookup(fragZ));
	else if (fogCtrl == 1 && offsetOn)
		color.rgb = mix(color.rgb, fogColVert, vOffs.a);
	return clamp(color, 0.0, 1.0);
}
)";

const char *kOpaqueFS = R"(
layout(location = 0) out vec4 outColor;
void main() { outColor = vec4(shade().rgb, 1.0); }
)";

// fast translucency: the shaded fragment, blended by the GPU's fixed function
const char *kTransFastFS = R"(
layout(location = 0) out vec4 outColor;
void main() { outColor = shade(); }
)";

// translucent: store the shaded fragment in the pixel's list (depth tested against the opaque scene)
const char *kTranslucentFS = R"(
layout(early_fragment_tests) in;
struct Node { uint color; float depth; uint next; uint blend; uint seq; };
layout(binding = 0, std430) coherent buffer NodeBuffer { Node nodes[]; };
layout(binding = 0, offset = 0) uniform atomic_uint nodeCount;
layout(binding = 0, r32ui) uniform coherent uimage2D heads;
uniform uint maxNodes;
uniform uint blendMode;	// src | dst << 3 | shadow enable << 6
void main()
{
	vec4 c = shade();
	uint n = atomicCounterIncrement(nodeCount);
	if (n >= maxNodes)
		return;
	nodes[n].color = packUnorm4x8(c);
	nodes[n].depth = gl_FragCoord.z;
	nodes[n].blend = blendMode;
	nodes[n].seq = vSeq;
	nodes[n].next = imageAtomicExchange(heads, ivec2(gl_FragCoord.xy), n);
}
)";

const char *kQuadVS = R"(#version 430 core
uniform vec4 dst;	// x0 y0 x1 y1, NDC
uniform vec4 src;	// u0 v0 u1 v1
out vec2 uv;
void main()
{
	vec2 t = vec2(float(gl_VertexID & 1), float(gl_VertexID >> 1));
	gl_Position = vec4(mix(dst.xy, dst.zw, t), 0.0, 1.0);
	uv = mix(src.xy, src.zw, t);
})";

// resolve: sort each pixel's translucent fragments far to near and blend them over the opaque colour
std::string resolveSource() { return std::string(R"(#version 430 core
struct Node { uint color; float depth; uint next; uint blend; uint seq; };
layout(binding = 0, std430) readonly buffer NodeBuffer { Node nodes[]; };
layout(binding = 0, r32ui) uniform readonly uimage2D heads;
uniform sampler2D opaque;
uniform uint maxNodes;
uniform bool flipY;
uniform ivec2 size;
in vec2 uv;
out vec4 outColor;
const int MAXL = )" + std::to_string(kMaxLayers) + R"(;
const uint SHADOW_ACC = 0x80000000u;
uniform float shadeScale;
// blend factors; "other colour" is the destination for the source factor and vice versa
vec4 factor(uint f, vec4 s, vec4 d, vec4 other)
{
	switch (f) {
	case 0u: return vec4(0.0);
	case 1u: return vec4(1.0);
	case 2u: return other;
	case 3u: return 1.0 - other;
	case 4u: return vec4(s.a);
	case 5u: return vec4(1.0 - s.a);
	case 6u: return vec4(d.a);
	default: return vec4(1.0 - d.a);
	}
}
void main()
{
	ivec2 p = ivec2(gl_FragCoord.xy);
	ivec2 q = flipY ? ivec2(p.x, size.y - 1 - p.y) : p;
	vec4 color = texelFetch(opaque, q, 0);
	uint idx[MAXL];
	float dep[MAXL];
	uint seq[MAXL];
	int n = 0;
	for (uint i = imageLoad(heads, q).r; i != 0xffffffffu && i < maxNodes && n < MAXL; i = nodes[i].next) {
		idx[n] = i;
		dep[n] = nodes[i].depth;
		seq[n] = nodes[i].seq;
		n++;
	}
	// insertion sort: far (smaller depth) first; equal depths in submission order
	for (int i = 1; i < n; i++) {
		uint ki = idx[i], ks = seq[i]; float kd = dep[i]; int j = i - 1;
		while (j >= 0 && (dep[j] > kd || (dep[j] == kd && seq[j] > ks))) {
			idx[j + 1] = idx[j]; dep[j + 1] = dep[j]; seq[j + 1] = seq[j]; j--;
		}
		idx[j + 1] = ki; dep[j + 1] = kd; seq[j + 1] = ks;
	}
	for (int i = 0; i < n; i++) {
		vec4 s = unpackUnorm4x8(nodes[idx[i]].color);
		uint b = nodes[idx[i]].blend;
		if ((b & SHADOW_ACC) != 0u)	// inside a modifier volume
			s.rgb *= shadeScale;
		color = clamp(s * factor(b & 7u, s, color, color) + color * factor((b >> 3) & 7u, s, color, s), 0.0, 1.0);
	}
	outColor = vec4(color.rgb, 1.0);
})"); }

const char *kColorFS = R"(#version 430 core
uniform vec4 col;
out vec4 outColor;
void main() { outColor = col; })";

const char *kModvolVS = R"(#version 430 core
layout(location = 0) in vec3 inPos;
uniform mat4 ndcMat;
uniform float invMaxZ;
uniform bool nativeDepth;
void main()
{
	vec4 p = ndcMat * vec4(inPos, 1.0);
	float z = p.z;
	// same arithmetic as the scene shader, so volume and scene depths compare exactly
	if (nativeDepth && z > 1e-6)
		gl_Position = vec4(p.xy / z, invMaxZ, 1.0 / z);
	else
		gl_Position = vec4(p.xy, z * invMaxZ, 1.0);
})";

// translucent modifier volumes: mark the fragments of shadow-enabled polygons that lie inside a
// volume (the hardware applies the opaque list's volumes to translucent pixels as well)
const char *kTrModvolFS = R"(#version 430 core
struct Node { uint color; float depth; uint next; uint blend; uint seq; };
layout(binding = 0, std430) coherent buffer NodeBuffer { Node nodes[]; };
layout(binding = 0, r32ui) uniform readonly uimage2D heads;
uniform uint maxNodes;
uniform int mode;	// 0 xor (closed volume), 1 or (open volume), 2 inclusion, 3 exclusion
const uint SHADOW_EN = 0x40u, STENCIL = 0x40000000u, ACC = 0x80000000u;
void main()
{
	int n = 0;
	for (uint i = imageLoad(heads, ivec2(gl_FragCoord.xy)).r; i != 0xffffffffu && i < maxNodes && n < 64; n++) {
		uint b = nodes[i].blend;
		if ((b & SHADOW_EN) != 0u) {
			if (mode == 0) {
				if (gl_FragCoord.z >= nodes[i].depth) atomicXor(nodes[i].blend, STENCIL);
			}
			else if (mode == 1) {
				if (gl_FragCoord.z >= nodes[i].depth) atomicOr(nodes[i].blend, STENCIL);
			}
			else if (mode == 2) {	// accumulate: acc |= stencil
				uint prev = atomicAnd(nodes[i].blend, ~STENCIL);
				if ((prev & (STENCIL | ACC)) == STENCIL) atomicOr(nodes[i].blend, ACC);
			}
			else {			// acc &= !stencil
				uint prev = atomicAnd(nodes[i].blend, ~(STENCIL | ACC));
				if ((prev & (STENCIL | ACC)) == ACC) atomicOr(nodes[i].blend, ACC);
			}
		}
		i = nodes[i].next;
	}
	discard;
})";

const char *kClearHeadsFS = R"(#version 430 core
layout(location = 0) out uint head;
void main() { head = 0xffffffffu; })";

const char *kCopyFS = R"(#version 430 core
uniform sampler2D tex;
in vec2 uv;
out vec4 outColor;
void main() { outColor = texture(tex, uv); })";

GLuint compileProgram(const std::string& vs, const std::string& fs)
{
	auto sh = [](GLenum type, const std::string& src) {
		GLuint s = glCreateShader(type);
		const char *p = src.c_str();
		glShaderSource(s, 1, &p, nullptr);
		glCompileShader(s);
		GLint ok = 0;
		glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
		if (!ok) {
			char log[4096];
			glGetShaderInfoLog(s, sizeof(log), nullptr, log);
			ERROR_LOG(RENDERER, "VNBA renderer shader error: %s", log);
		}
		return s;
	};
	GLuint v = sh(GL_VERTEX_SHADER, vs), f = sh(GL_FRAGMENT_SHADER, fs);
	GLuint p = glCreateProgram();
	glAttachShader(p, v);
	glAttachShader(p, f);
	glLinkProgram(p);
	GLint ok = 0;
	glGetProgramiv(p, GL_LINK_STATUS, &ok);
	if (!ok) {
		char log[4096];
		glGetProgramInfoLog(p, sizeof(log), nullptr, log);
		ERROR_LOG(RENDERER, "VNBA renderer link error: %s", log);
	}
	glDeleteShader(v);
	glDeleteShader(f);
	return ok ? p : 0;
}

// ------------------------------------------------------------------ textures
// upload a decoded texture (vnba_tex.cpp) into tex.gpuId
void uploadTexture(vnba::Texture& tex, const vnba::Decoded& d)
{
	GLenum fmt, type, internal;
	u32 bpp;
	switch (d.type) {
	case TextureType::_565: fmt = GL_RGB; type = GL_UNSIGNED_SHORT_5_6_5; internal = GL_RGB565; bpp = 2; break;
	case TextureType::_5551: fmt = GL_RGBA; type = GL_UNSIGNED_SHORT_5_5_5_1; internal = GL_RGB5_A1; bpp = 2; break;
	case TextureType::_4444: fmt = GL_RGBA; type = GL_UNSIGNED_SHORT_4_4_4_4; internal = GL_RGBA4; bpp = 2; break;
	case TextureType::_8: fmt = GL_RED; type = GL_UNSIGNED_BYTE; internal = GL_R8; bpp = 1; break;
	default: fmt = GL_RGBA; type = GL_UNSIGNED_BYTE; internal = GL_RGBA8; bpp = 4; break;
	}
	int levels = 1;
	if (d.mipmaps)
		for (levels = 0; (d.width >> levels) != 0; levels++);
	if (tex.gpuId) glDeleteTextures(1, &tex.gpuId);	// size or format may change: recreate (immutable storage)
	glGenTextures(1, &tex.gpuId);
	glBindTexture(GL_TEXTURE_2D, tex.gpuId);
	glTexStorage2D(GL_TEXTURE_2D, levels, internal, d.width, d.height);
	glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
	const u8 *data = d.data.data();
	if (d.mipmaps) {
		for (int i = 0; i < levels; i++) {	// smallest level first in the buffer
			glTexSubImage2D(GL_TEXTURE_2D, levels - i - 1, 0, 0, 1 << i, 1 << i, fmt, type, data);
			data += (1 << (2 * i)) * bpp;
		}
	}
	else
		glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, d.width, d.height, fmt, type, data);
	glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
}

// ------------------------------------------------------------------ render target
struct Target {
	GLuint fbo = 0, color = 0, depth = 0;
	int w = 0, h = 0;
	void ensure(int width, int height)
	{
		if (fbo && width == w && height == h)
			return;
		release();
		w = width; h = height;
		glGenTextures(1, &color);
		glBindTexture(GL_TEXTURE_2D, color);
		glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, w, h);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
		glGenRenderbuffers(1, &depth);
		glBindRenderbuffer(GL_RENDERBUFFER, depth);
		glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH32F_STENCIL8, w, h);
		glGenFramebuffers(1, &fbo);
		glBindFramebuffer(GL_FRAMEBUFFER, fbo);
		glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, color, 0);
		glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, depth);
		if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
			ERROR_LOG(RENDERER, "VNBA renderer: incomplete framebuffer %dx%d", w, h);

	}
	GLuint detachColor()	// render to texture: the colour texture becomes a game texture
	{
		GLuint c = color;
		color = 0;
		release();
		return c;
	}
	void release()
	{
		if (fbo) glDeleteFramebuffers(1, &fbo);
		if (color) glDeleteTextures(1, &color);
		if (depth) glDeleteRenderbuffers(1, &depth);
		fbo = color = depth = 0;
		w = h = 0;
	}
};

// ------------------------------------------------------------------ renderer
struct Uniforms {
	GLint ndcMat, invMaxZ, texMode, tex, palTex, palOffset, palBilinear, clampUV, gouraud, clipInside, clipRect, shadInstr, useAlpha, ignoreTexA, offsetOn, colorClamp;
	GLint fogCtrl, fogDensity, fogTable, fogColRam, fogColVert, fogClampMin, fogClampMax, maxNodes, blendMode, nativeDepth;
	void get(GLuint p)
	{
#define U(n) n = glGetUniformLocation(p, #n);
		U(ndcMat) U(invMaxZ) U(texMode) U(tex) U(palTex) U(palOffset) U(palBilinear) U(clampUV) U(gouraud) U(clipInside) U(clipRect) U(shadInstr) U(useAlpha) U(ignoreTexA) U(offsetOn)
		U(colorClamp) U(fogCtrl) U(fogDensity) U(fogColRam) U(fogColVert) U(fogClampMin) U(fogClampMax) U(maxNodes) U(blendMode) U(nativeDepth)
#undef U
		fogTable = glGetUniformLocation(p, "fogTable[0]");
	}
};

class VnbaGLRenderer final : public Renderer
{
	GLuint progTransFast = 0;
	Uniforms uTf {};
	GLuint progOpaque = 0, progTrans = 0, progResolve = 0, progColor = 0, progModvol = 0, progCopy = 0, progClearHeads = 0, progTrModvol = 0;
	Uniforms uOp {}, uTr {};
	GLuint vao = 0, vbo = 0, ibo = 0, mvVao = 0, mvVbo = 0, quadVao = 0;
	GLuint nodeBuf = 0, counterBuf = 0, headTex = 0, palTex = 0, fbTex = 0;
	int abufW = 0, abufH = 0;
	u32 maxNodes = 0;
	Target main, rtt, rttRead;
	std::vector<u32> rttPixels;	// render to texture read back (config::RenderToTextureBuffer)
	const u32 debugSkipFirst = getenv("VNBA_SKIP_FIRST") ? (u32)atoi(getenv("VNBA_SKIP_FIRST")) : ~0u;
	float maxAnisotropy = 1.f;
	vnba::TextureCache cache;
	u32 palette[1024] {};
	vnba::View view;
	rend_context *ctx = nullptr;
	float fogTable[256] {};
	bool frameRendered = false;

	// depth range: the largest 1/w of the frame (sanitised), with a margin so the nearest vertices
	// are not clipped
	float maxZ() const
	{
		float z = ctx->fZ_max;
		if (!(z > 0.f) || z > 1024.f * 1024.f)
			z = 10 * 1024;
		return z * 1.001f;
	}

	void setCommonUniforms(GLuint prog, const Uniforms& u)
	{
		glUseProgram(prog);
		glUniformMatrix4fv(u.ndcMat, 1, GL_FALSE, &view.ndc()[0][0]);
		glUniform1f(u.invMaxZ, 1.f / maxZ());
		glUniform1i(u.tex, 0);
		glUniform1i(u.palTex, 1);
		glUniform1f(u.fogDensity, FOG_DENSITY.get());
		glUniform1fv(u.fogTable, 256, fogTable);
		float c[4];
		FOG_COL_RAM.getRGBColor(c); glUniform3f(u.fogColRam, c[0], c[1], c[2]);
		FOG_COL_VERT.getRGBColor(c); glUniform3f(u.fogColVert, c[0], c[1], c[2]);
		ctx->fog_clamp_min.getRGBAColor(c); glUniform4fv(u.fogClampMin, 1, c);
		ctx->fog_clamp_max.getRGBAColor(c); glUniform4fv(u.fogClampMax, 1, c);
		glUniform1ui(u.maxNodes, maxNodes);
		glUniform1i(u.nativeDepth, config::NativeDepthInterpolation ? 1 : 0);
	}

	// native depth interpolation needs every vertex in front (z = 1/w > 0): the hardware also
	// draws polygons with vertices at or behind the eye, which the GPU would clip away (w = 1/z)
	bool nativeDepthFor(const PolyParam& pp) const
	{
		if (!config::NativeDepthInterpolation)
			return false;
		static const int dbg = getenv("VNBA_ND_LOG") ? 1 : 0;
		for (u32 k = pp.first; k < pp.first + pp.count && k < ctx->idx.size(); k++) {
			const u32 v = ctx->idx[k];
			if (v < ctx->verts.size() && !(ctx->verts[v].z > 1e-6f && ctx->verts[v].z < 1e30f)) {
				if (dbg) fprintf(stderr, "nd off: poly %u z=%g\n", pp.first, ctx->verts[v].z);
				return false;
			}
		}
		return true;
	}

	void setPolyState(const PolyParam& pp, const Uniforms& u)
	{
		glUniform1i(u.nativeDepth, nativeDepthFor(pp) ? 1 : 0);
		const bool texOn = pp.pcw.Texture && pp.texture != nullptr;
		vnba::Texture *t = texOn ? reinterpret_cast<vnba::Texture *>(pp.texture) : nullptr;
		int mode = 0;
		if (t) {
			mode = t->type == TextureType::_8 ? 2 : 1;	// palette indices: looked up in the shader
			glActiveTexture(GL_TEXTURE0);
			glBindTexture(GL_TEXTURE_2D, t->gpuId);
			// the game's filter, or the option (2: also the images it draws unfiltered, 1: none)
			const bool filtered = config::TextureFiltering == 2 || (config::TextureFiltering == 0 && pp.tsp.FilterMode != 0);
			const bool linear = filtered && mode == 1;
			const bool mip = t->mipmapped && mode == 1;
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, linear ? (mip ? GL_LINEAR_MIPMAP_LINEAR : GL_LINEAR) : GL_NEAREST);
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, linear ? GL_LINEAR : GL_NEAREST);
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, pp.tsp.ClampU ? GL_CLAMP_TO_EDGE : (pp.tsp.FlipU ? GL_MIRRORED_REPEAT : GL_REPEAT));
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, pp.tsp.ClampV ? GL_CLAMP_TO_EDGE : (pp.tsp.FlipV ? GL_MIRRORED_REPEAT : GL_REPEAT));
			if (mip)
				glTexParameterf(GL_TEXTURE_2D, GL_TEXTURE_LOD_BIAS, kLodBias[pp.tsp.MipMapD]);
			if (maxAnisotropy > 1.f)	// the frontend's anisotropic filtering option
				glTexParameterf(GL_TEXTURE_2D, GL_TEXTURE_MAX_ANISOTROPY,
						linear && config::AnisotropicFiltering > 1 ? std::min<float>(config::AnisotropicFiltering, maxAnisotropy) : 1.f);
			glUniform1i(u.palBilinear, filtered);
			glUniform2i(u.clampUV, pp.tsp.ClampU, pp.tsp.ClampV);
			if (mode == 2)
				glUniform1i(u.palOffset, pp.tcw.PixelFmt == PixelPal4 ? (pp.tcw.PalSelect << 4) : ((pp.tcw.PalSelect >> 4) << 8));
		}
		glUniform1i(u.texMode, mode);
		// tile clipping: "outside" keeps the rectangle (scissor), "inside" removes it (shader)
		Rect r;
		const vnba::Clip clip = view.tileClip(pp.tileclip, r);
		glUniform1i(u.clipInside, clip == vnba::Clip::Inside);
		if (clip == vnba::Clip::Inside)
			glUniform4f(u.clipRect, (float)r.origin.x, (float)r.origin.y, (float)r.bottomRight().x, (float)r.bottomRight().y);
		if (clip == vnba::Clip::Outside) {
			glEnable(GL_SCISSOR_TEST);
			glScissor(r.origin.x, r.origin.y, r.size.x, r.size.y);
		}
		else
			baseClipping();
		glUniform1i(u.shadInstr, pp.tsp.ShadInstr);
		glUniform1i(u.useAlpha, pp.tsp.UseAlpha);
		glUniform1i(u.ignoreTexA, pp.tsp.IgnoreTexA);
		glUniform1i(u.offsetOn, pp.pcw.Offset);
		glUniform1i(u.colorClamp, pp.tsp.ColorClamp);
		glUniform1i(u.fogCtrl, pp.tsp.FogCtrl);
		glUniform1i(u.gouraud, pp.pcw.Gouraud);
		// culling: 2 = cull if negative, 3 = cull if positive. The screen transform flips Y, which
		// mirrors the winding, so polygons use the opposite face of modifier volumes
		if (pp.isp.CullMode >= 2) {
			glEnable(GL_CULL_FACE);
			glCullFace(pp.isp.CullMode == 2 ? GL_BACK : GL_FRONT);
		}
		else
			glDisable(GL_CULL_FACE);
		// depth: z = 1/w, nearer is larger, same as our depth buffer: the hardware's comparisons as is
		static const GLenum kDepth[8] = { GL_NEVER, GL_LESS, GL_EQUAL, GL_LEQUAL, GL_GREATER, GL_NOTEQUAL, GL_GEQUAL, GL_ALWAYS };
		glDepthFunc(kDepth[pp.isp.DepthMode]);
		static const int dbg = getenv("VNBA_RENDER_DEBUG") ? atoi(getenv("VNBA_RENDER_DEBUG")) : 0;
		if (dbg & 2) glDepthFunc(GL_ALWAYS);
		if (dbg & 4) glDisable(GL_CULL_FACE);
	}

	void drawList(const std::vector<PolyParam>& list, u32 first, u32 count, const Uniforms& u, bool translucent)
	{
		for (u32 i = first; i < first + count && i < list.size(); i++) {
			const PolyParam& pp = list[i];
			if (pp.count < 3)
				continue;
			if (pp.first == debugSkipFirst)	// debugging (VNBA_SKIP_FIRST): leave one polygon out
				continue;
			setPolyState(pp, u);
			if (translucent) {
				glUniform1ui(u.blendMode, pp.tsp.SrcInstr | (pp.tsp.DstInstr << 3) | (pp.pcw.Shadow << 6));
				// auto-sorted translucent polygons ignore their depth mode: they are only tested
				// against the opaque scene, "greater or equal"
				glDepthFunc(GL_GEQUAL);
			}
			else {
				// stencil bit 7: this pixel can be shadowed by modifier volumes
				glStencilFunc(GL_ALWAYS, pp.pcw.Shadow ? 0x80 : 0, 0x80);
				glDepthMask(pp.isp.ZWriteDis ? GL_FALSE : GL_TRUE);
			}
			glDrawElements(GL_TRIANGLE_STRIP, pp.count, GL_UNSIGNED_INT, (void *)(uintptr_t)(pp.first * sizeof(u32)));
		}
	}

	void drawModifierVolumes(u32 first, u32 count)
	{
		if (count == 0 || ctx->modtrig.empty())
			return;
		baseClipping();
		glUseProgram(progModvol);
		glUniformMatrix4fv(glGetUniformLocation(progModvol, "ndcMat"), 1, GL_FALSE, &view.ndc()[0][0]);
		glUniform1f(glGetUniformLocation(progModvol, "invMaxZ"), 1.f / maxZ());
		glUniform1i(glGetUniformLocation(progModvol, "nativeDepth"), config::NativeDepthInterpolation ? 1 : 0);
		glBindVertexArray(mvVao);
		glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
		glDepthMask(GL_FALSE);
		glDepthFunc(GL_GREATER);	// volume surface nearer than the scene
		glEnable(GL_STENCIL_TEST);
		int groupStart = -1;
		for (u32 i = first; i < first + count && i < ctx->global_param_mvo.size(); i++) {
			const ModifierVolumeParam& mv = ctx->global_param_mvo[i];
			if (mv.count == 0)
				continue;
			if (groupStart < 0)
				groupStart = mv.first;
			const u32 mode = mv.isp.DepthMode;	// 0 normal, 1 inclusion (last), 2 exclusion (last)
			glEnable(GL_DEPTH_TEST);
			glStencilMask(2);
			if (pp_or(mv)) { glStencilFunc(GL_ALWAYS, 2, 2); glStencilOp(GL_KEEP, GL_KEEP, GL_REPLACE); }
			else { glStencilFunc(GL_ALWAYS, 0, 2); glStencilOp(GL_KEEP, GL_KEEP, GL_INVERT); }	// parity: inside a closed volume
			if (mv.isp.CullMode >= 2) { glEnable(GL_CULL_FACE); glCullFace(mv.isp.CullMode == 2 ? GL_FRONT : GL_BACK); }
			else glDisable(GL_CULL_FACE);
			glDrawArrays(GL_TRIANGLES, mv.first * 3, mv.count * 3);
			if (mode == 1 || mode == 2) {
				// fold the volume's result (bit 1) into the summary (bit 0)
				glDisable(GL_DEPTH_TEST);
				glDisable(GL_CULL_FACE);
				glStencilMask(3);
				if (mode == 1) { glStencilFunc(GL_LEQUAL, 1, 3); glStencilOp(GL_ZERO, GL_ZERO, GL_REPLACE); }
				else { glStencilFunc(GL_EQUAL, 1, 3); glStencilOp(GL_ZERO, GL_ZERO, GL_KEEP); }
				glDrawArrays(GL_TRIANGLES, groupStart * 3, (mv.first + mv.count - groupStart) * 3);
				groupStart = -1;
			}
		}
		// darken the shadowable pixels inside a volume
		glDisable(GL_CULL_FACE);
		glDisable(GL_DEPTH_TEST);
		glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
		glEnable(GL_BLEND);
		glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
		glStencilFunc(GL_EQUAL, 0x81, 0x81);
		glStencilMask(3);
		glStencilOp(GL_ZERO, GL_ZERO, GL_ZERO);
		glUseProgram(progColor);
		glUniform4f(glGetUniformLocation(progColor, "col"), 0, 0, 0, 1.f - FPU_SHAD_SCALE.scale_factor / 256.f);
		fullscreen(progColor);
		glDisable(GL_BLEND);
		glDisable(GL_STENCIL_TEST);
		glEnable(GL_DEPTH_TEST);
		glBindVertexArray(vao);
	}
	static bool pp_or(const ModifierVolumeParam& mv) { return !mv.isp.VolumeLast && mv.isp.DepthMode > 0; }

	void fullscreen(GLuint prog, bool flip = false)
	{
		glUseProgram(prog);
		glUniform4f(glGetUniformLocation(prog, "dst"), -1, -1, 1, 1);
		glUniform4f(glGetUniformLocation(prog, "src"), 0, flip ? 1.f : 0.f, 1, flip ? 0.f : 1.f);
		glBindVertexArray(quadVao);
		glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
	}

	void ensureABuffer(int w, int h)
	{
		if (w <= abufW && h <= abufH && nodeBuf)
			return;
		abufW = std::max(w, abufW); abufH = std::max(h, abufH);
		if (headTex) glDeleteTextures(1, &headTex);
		glGenTextures(1, &headTex);
		if (headFbo) { glDeleteFramebuffers(1, &headFbo); headFbo = 0; }
		glBindTexture(GL_TEXTURE_2D, headTex);
		glTexStorage2D(GL_TEXTURE_2D, 1, GL_R32UI, abufW, abufH);
		// pool: kNodesPerPixel per pixel, within the frontend's pixel buffer budget (as Flycast)
		maxNodes = (u32)std::min<u64>((u64)abufW * abufH * kNodesPerPixel, (u64)config::PixelBufferSize / 20);
		if (!nodeBuf) glGenBuffers(1, &nodeBuf);
		glBindBuffer(GL_SHADER_STORAGE_BUFFER, nodeBuf);
		glBufferData(GL_SHADER_STORAGE_BUFFER, (GLsizeiptr)maxNodes * 20, nullptr, GL_DYNAMIC_DRAW);
		if (!counterBuf) glGenBuffers(1, &counterBuf);
		glBindBuffer(GL_ATOMIC_COUNTER_BUFFER, counterBuf);
		glBufferData(GL_ATOMIC_COUNTER_BUFFER, 4, nullptr, GL_DYNAMIC_DRAW);
	}

	// every pixel's list starts empty (0xffffffff); OpenGL 4.3 has no glClearTexImage: clear through an FBO
	GLuint headFbo = 0;
	void clearHeads()
	{
		GLint prev = 0;
		glGetIntegerv(GL_FRAMEBUFFER_BINDING, &prev);
		if (!headFbo) glGenFramebuffers(1, &headFbo);
		glBindFramebuffer(GL_FRAMEBUFFER, headFbo);
		glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, headTex, 0);
		glDisable(GL_SCISSOR_TEST); glDisable(GL_DEPTH_TEST); glDisable(GL_STENCIL_TEST); glDisable(GL_BLEND); glDisable(GL_CULL_FACE);
		glViewport(0, 0, abufW, abufH);
		fullscreen(progClearHeads);
		glBindFramebuffer(GL_FRAMEBUFFER, (GLuint)prev);
	}

	void updateTables()
	{
		if (updateFogTable) {
			const u8 *t = (const u8 *)FOG_TABLE;
			for (int i = 0; i < 128; i++) {
				fogTable[i * 2] = t[i * 4 + 1] / 255.f;	// value at the entry
				fogTable[i * 2 + 1] = t[i * 4] / 255.f;	// value towards the next one
			}
			updateFogTable = false;
		}
		if (updatePalette) {
			glBindTexture(GL_TEXTURE_2D, palTex);
			vnba::decodePalette(palette);
			glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 1024, 1, GL_RGBA, GL_UNSIGNED_BYTE, palette);
			updatePalette = false;
		}
	}

	// draw the frame's lists into the bound target (w x h)
	void drawScene(int w, int h)
	{
		glViewport(0, 0, w, h);
		glDisable(GL_SCISSOR_TEST);
		glDisable(GL_BLEND);
		glEnable(GL_DEPTH_TEST);
		glDepthMask(GL_TRUE);
		glStencilMask(0xff);
		const float bc[3] = { VO_BORDER_COL.red(), VO_BORDER_COL.green(), VO_BORDER_COL.blue() };
		glClearColor(ctx->isRTT ? 0.f : bc[0], ctx->isRTT ? 0.f : bc[1], ctx->isRTT ? 0.f : bc[2], 1.f);
		glClearDepth(0.0);
		glClearStencil(0);
		glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
		// base clipping: render to texture, and the frame's clip area (4:3 window in widescreen...)
		baseScissor = view.baseScissor();
		baseScissorOn = ctx->isRTT || baseScissor.origin.x != 0 || baseScissor.origin.y != 0
				|| baseScissor.size.x < w || baseScissor.size.y < h;
		baseClipping();

		glBindVertexArray(vao);
		glBindBuffer(GL_ARRAY_BUFFER, vbo);
		glBufferData(GL_ARRAY_BUFFER, ctx->verts.size() * sizeof(Vertex), ctx->verts.data(), GL_STREAM_DRAW);
		glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ibo);
		glBufferData(GL_ELEMENT_ARRAY_BUFFER, ctx->idx.size() * sizeof(u32), ctx->idx.data(), GL_STREAM_DRAW);
		if (!ctx->modtrig.empty()) {
			glBindBuffer(GL_ARRAY_BUFFER, mvVbo);
			glBufferData(GL_ARRAY_BUFFER, ctx->modtrig.size() * sizeof(ModTriangle), ctx->modtrig.data(), GL_STREAM_DRAW);
		}
		glEnable(GL_PRIMITIVE_RESTART_FIXED_INDEX);
		glActiveTexture(GL_TEXTURE1);
		glBindTexture(GL_TEXTURE_2D, palTex);
		glActiveTexture(GL_TEXTURE0);

		u32 op = 0, mvo = 0, tr = 0, mvoTr = 0;
		for (const RenderPass& pass : ctx->render_passes) {
			// opaque (punch-through is not used by the game: drawn as opaque if present)
			setCommonUniforms(progOpaque, uOp);
			glEnable(GL_STENCIL_TEST);
			glStencilMask(0x80);
			glStencilOp(GL_KEEP, GL_KEEP, GL_REPLACE);
			drawList(ctx->global_param_op, op, pass.op_count - op, uOp, false);
			drawList(ctx->global_param_pt, 0, ctx->global_param_pt.size(), uOp, false);
			glDisable(GL_STENCIL_TEST);
			drawModifierVolumes(mvo, pass.mvo_count - mvo);
			// translucent: into the A-buffer, depth tested against the opaque scene, no colour writes
			if (pass.tr_count > tr && config::PerStripSorting)
				drawTranslucentFast(tr, pass.tr_count - tr, pass.autosort);
			else if (pass.tr_count > tr)
			{
				// translucent modifier volumes: the opaque list's when shared, else their own
				const bool shared = pass.mv_op_tr_shared;
				drawTranslucent(tr, pass.tr_count - tr, w, h,
						shared ? ctx->global_param_mvo : ctx->global_param_mvo_tr,
						shared ? mvo : mvoTr, shared ? pass.mvo_count - mvo : pass.mvo_tr_count - mvoTr);
			}
			op = pass.op_count; mvo = pass.mvo_count; tr = pass.tr_count; mvoTr = pass.mvo_tr_count;
			if (pass.z_clear) { glDepthMask(GL_TRUE); glClear(GL_DEPTH_BUFFER_BIT); }
		}
		glDisable(GL_PRIMITIVE_RESTART_FIXED_INDEX);
		glBindVertexArray(0);
	}

	// fast translucency (weak GPUs): polygons sorted far to near by their average depth (unless the
	// game presorted them) and blended straight into the colour, no per-pixel lists; translucent
	// modifier volumes are left out
	std::vector<u32> trOrder;
	std::vector<float> trDepth;
	void drawTranslucentFast(u32 first, u32 count, bool autosort)
	{
		const auto& list = ctx->global_param_tr;
		trOrder.clear();
		for (u32 i = first; i < first + count && i < list.size(); i++)
			if (list[i].count >= 3 && list[i].first != debugSkipFirst)
				trOrder.push_back(i);
		if (autosort) {
			trDepth.resize(list.size());
			for (u32 i : trOrder) {
				const PolyParam& pp = list[i];
				float sum = 0; u32 n = 0;
				for (u32 k = pp.first; k < pp.first + pp.count && k < ctx->idx.size(); k++) {
					const u32 v = ctx->idx[k];
					if (v < ctx->verts.size()) { sum += ctx->verts[v].z; n++; }
				}
				trDepth[i] = n ? sum / n : 0.f;
			}
			// z = 1/w: smaller is farther, drawn first
			std::stable_sort(trOrder.begin(), trOrder.end(), [&](u32 a, u32 b) { return trDepth[a] < trDepth[b]; });
		}
		setCommonUniforms(progTransFast, uTf);
		glBindVertexArray(vao);
		glDepthMask(GL_FALSE);
		glEnable(GL_BLEND);
		// PowerVR blend instructions; "other colour" is the destination for the source factor
		static const GLenum kSrc[8] = { GL_ZERO, GL_ONE, GL_DST_COLOR, GL_ONE_MINUS_DST_COLOR, GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_DST_ALPHA, GL_ONE_MINUS_DST_ALPHA };
		static const GLenum kDst[8] = { GL_ZERO, GL_ONE, GL_SRC_COLOR, GL_ONE_MINUS_SRC_COLOR, GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_DST_ALPHA, GL_ONE_MINUS_DST_ALPHA };
		for (u32 i : trOrder) {
			const PolyParam& pp = list[i];
			setPolyState(pp, uTf);
			glBlendFunc(kSrc[pp.tsp.SrcInstr & 7], kDst[pp.tsp.DstInstr & 7]);
			if (autosort)
				glDepthFunc(GL_GEQUAL);	// auto-sorted polygons are only tested against the opaque scene
			glDrawElements(GL_TRIANGLE_STRIP, pp.count, GL_UNSIGNED_INT, (void *)(uintptr_t)(pp.first * sizeof(u32)));
		}
		glDisable(GL_BLEND);
		glDepthMask(GL_TRUE);
	}

	bool pendingTranslucent = false;
	void drawTranslucent(u32 first, u32 count, int w, int h, const std::vector<ModifierVolumeParam>& mvList, u32 mvFirst, u32 mvCount)
	{
		ensureABuffer(w, h);
		clearHeads();
		glViewport(0, 0, w, h);
		glEnable(GL_DEPTH_TEST);
		const u32 zero = 0;
		glBindBuffer(GL_ATOMIC_COUNTER_BUFFER, counterBuf);
		glBufferSubData(GL_ATOMIC_COUNTER_BUFFER, 0, 4, &zero);
		glBindBufferBase(GL_ATOMIC_COUNTER_BUFFER, 0, counterBuf);
		glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, nodeBuf);
		glBindImageTexture(0, headTex, 0, GL_FALSE, 0, GL_READ_WRITE, GL_R32UI);
		glMemoryBarrier(GL_SHADER_IMAGE_ACCESS_BARRIER_BIT | GL_SHADER_STORAGE_BARRIER_BIT | GL_ATOMIC_COUNTER_BARRIER_BIT);

		setCommonUniforms(progTrans, uTr);
		glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
		glDepthMask(GL_FALSE);
		glBindVertexArray(vao);
		drawList(ctx->global_param_tr, first, count, uTr, true);
		glMemoryBarrier(GL_SHADER_IMAGE_ACCESS_BARRIER_BIT | GL_SHADER_STORAGE_BARRIER_BIT | GL_ATOMIC_COUNTER_BARRIER_BIT);
		drawTranslucentModifierVolumes(mvList, mvFirst, mvCount);
		glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
		pendingTranslucent = true;
		if (getenv("VNBA_RENDER_DEBUG")) {
			static int n;
			if (++n % 250 == 0) {
				u32 used = 0;
				glBindBuffer(GL_ATOMIC_COUNTER_BUFFER, counterBuf);
				glGetBufferSubData(GL_ATOMIC_COUNTER_BUFFER, 0, 4, &used);
				fprintf(stderr, "VNBA renderer: %u translucent polys, %u fragments stored (max %u)\n", count, used, maxNodes);
			}
		}
	}

	void drawTranslucentModifierVolumes(const std::vector<ModifierVolumeParam>& list, u32 first, u32 count)
	{
		if (count == 0 || ctx->modtrig.empty())
			return;
		baseClipping();
		glUseProgram(progTrModvol);
		glUniformMatrix4fv(glGetUniformLocation(progTrModvol, "ndcMat"), 1, GL_FALSE, &view.ndc()[0][0]);
		glUniform1f(glGetUniformLocation(progTrModvol, "invMaxZ"), 1.f / maxZ());
		glUniform1i(glGetUniformLocation(progTrModvol, "nativeDepth"), config::NativeDepthInterpolation ? 1 : 0);
		glUniform1ui(glGetUniformLocation(progTrModvol, "maxNodes"), maxNodes);
		const GLint uMode = glGetUniformLocation(progTrModvol, "mode");
		glBindVertexArray(mvVao);
		glDisable(GL_DEPTH_TEST);
		glDisable(GL_STENCIL_TEST);
		int groupStart = -1;
		for (u32 i = first; i < first + count && i < list.size(); i++) {
			const ModifierVolumeParam& mv = list[i];
			if (mv.count == 0 || mv.first + mv.count > ctx->modtrig.size())
				continue;
			if (groupStart < 0)
				groupStart = mv.first;
			const u32 mode = mv.isp.DepthMode;
			glUniform1i(uMode, pp_or(mv) ? 1 : 0);
			if (mv.isp.CullMode >= 2) { glEnable(GL_CULL_FACE); glCullFace(mv.isp.CullMode == 2 ? GL_FRONT : GL_BACK); }
			else glDisable(GL_CULL_FACE);
			glDrawArrays(GL_TRIANGLES, mv.first * 3, mv.count * 3);
			glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT);
			if (mode == 1 || mode == 2) {
				glUniform1i(uMode, mode == 1 ? 2 : 3);
				glDisable(GL_CULL_FACE);
				glDrawArrays(GL_TRIANGLES, groupStart * 3, (mv.first + mv.count - groupStart) * 3);
				glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT);
				groupStart = -1;
			}
		}
		glDisable(GL_CULL_FACE);
		glEnable(GL_DEPTH_TEST);
		glBindVertexArray(vao);
	}

	// colour of target + translucent layers -> destination framebuffer
	Rect baseScissor;
	bool baseScissorOn = false;
	void baseClipping()
	{
		if (baseScissorOn) {
			glEnable(GL_SCISSOR_TEST);
			glScissor(baseScissor.origin.x, baseScissor.origin.y, baseScissor.size.x, baseScissor.size.y);
		}
		else
			glDisable(GL_SCISSOR_TEST);
	}

	void resolve(GLuint srcColor, GLuint dstFbo, int w, int h, bool flip)
	{
		glDisable(GL_SCISSOR_TEST);
		glBindFramebuffer(GL_FRAMEBUFFER, dstFbo);
		glViewport(0, 0, w, h);
		glDisable(GL_DEPTH_TEST);
		glDisable(GL_STENCIL_TEST);
		glDisable(GL_CULL_FACE);
		glDisable(GL_BLEND);
		glActiveTexture(GL_TEXTURE0);
		glBindTexture(GL_TEXTURE_2D, srcColor);
		if (!pendingTranslucent && config::PerStripSorting) {	// fast mode: nothing to sort, a plain copy
			glUseProgram(progCopy);
			glUniform1i(glGetUniformLocation(progCopy, "tex"), 0);
			fullscreen(progCopy, flip);
			return;
		}
		if (!pendingTranslucent) {	// nothing translucent: a plain copy
			ensureABuffer(w, h);
			clearHeads();
			glBindFramebuffer(GL_FRAMEBUFFER, dstFbo);
			glViewport(0, 0, w, h);
		}
		glUseProgram(progResolve);
		glUniform1i(glGetUniformLocation(progResolve, "opaque"), 0);
		glUniform1ui(glGetUniformLocation(progResolve, "maxNodes"), maxNodes);
		glUniform1i(glGetUniformLocation(progResolve, "flipY"), flip);
		glUniform2i(glGetUniformLocation(progResolve, "size"), w, h);
		glUniform1f(glGetUniformLocation(progResolve, "shadeScale"), FPU_SHAD_SCALE.scale_factor / 256.f);
		glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, nodeBuf);
		glBindImageTexture(0, headTex, 0, GL_FALSE, 0, GL_READ_ONLY, GL_R32UI);
		fullscreen(progResolve);
		pendingTranslucent = false;
	}

public:
	bool Init() override
	{
		GLint major = 0, minor = 0;
		glGetIntegerv(GL_MAJOR_VERSION, &major);
		glGetIntegerv(GL_MINOR_VERSION, &minor);
		if (major * 10 + minor < 43 || glClipControl == nullptr) {
			WARN_LOG(RENDERER, "VNBA renderer needs OpenGL 4.3 + clip control (have %d.%d)", major, minor);
			return false;
		}
		glGetFloatv(GL_MAX_TEXTURE_MAX_ANISOTROPY, &maxAnisotropy);
		glGetError();	// not an error if the driver lacks the extension: no anisotropy
		const std::string head = "#version 430 core\n";
		progOpaque = compileProgram(kVertex, head + kShading + kOpaqueFS);
		progTrans = compileProgram(kVertex, head + kShading + kTranslucentFS);
		progTransFast = compileProgram(kVertex, head + kShading + kTransFastFS);
		progResolve = compileProgram(kQuadVS, resolveSource());
		progColor = compileProgram(kQuadVS, kColorFS);
		progModvol = compileProgram(kModvolVS, kColorFS);
		progTrModvol = compileProgram(kModvolVS, kTrModvolFS);
		progCopy = compileProgram(kQuadVS, kCopyFS);
		progClearHeads = compileProgram(kQuadVS, kClearHeadsFS);
		if (!progTransFast || !progClearHeads || !progOpaque || !progTrans || !progResolve || !progColor || !progModvol || !progCopy || !progTrModvol)
			return false;
		uOp.get(progOpaque);
		uTr.get(progTrans);
		uTf.get(progTransFast);

		glGenVertexArrays(1, &vao);
		glGenBuffers(1, &vbo);
		glGenBuffers(1, &ibo);
		glBindVertexArray(vao);
		glBindBuffer(GL_ARRAY_BUFFER, vbo);
		glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ibo);
		glEnableVertexAttribArray(0);
		glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, sizeof(Vertex), (void *)offsetof(Vertex, x));
		glEnableVertexAttribArray(1);
		glVertexAttribPointer(1, 4, GL_UNSIGNED_BYTE, GL_TRUE, sizeof(Vertex), (void *)offsetof(Vertex, col));
		glEnableVertexAttribArray(2);
		glVertexAttribPointer(2, 4, GL_UNSIGNED_BYTE, GL_TRUE, sizeof(Vertex), (void *)offsetof(Vertex, spc));
		glEnableVertexAttribArray(3);
		glVertexAttribPointer(3, 2, GL_FLOAT, GL_FALSE, sizeof(Vertex), (void *)offsetof(Vertex, u));
		glGenVertexArrays(1, &mvVao);
		glGenBuffers(1, &mvVbo);
		glBindVertexArray(mvVao);
		glBindBuffer(GL_ARRAY_BUFFER, mvVbo);
		glEnableVertexAttribArray(0);
		glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 3 * sizeof(float), nullptr);
		glGenVertexArrays(1, &quadVao);
		glBindVertexArray(0);

		cache.upload = uploadTexture;
		cache.release = [](vnba::Texture& t) {
			if (t.gpuId) glDeleteTextures(1, &t.gpuId);
			t.gpuId = 0;
		};
		glGenTextures(1, &palTex);
		glBindTexture(GL_TEXTURE_2D, palTex);
		glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, 1024, 1);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
		updatePalette = true;
		updateFogTable = true;
		vnba_renderer_per_pixel = true;
		NOTICE_LOG(RENDERER, "VNBA renderer (OpenGL %d.%d)", major, minor);
		return true;
	}

	void Term() override
	{
		vnba_renderer_per_pixel = false;
		cache.clear();
		main.release();
		rtt.release();
		rttRead.release();
		GLuint progs[] = { progOpaque, progTrans, progTransFast, progResolve, progColor, progModvol, progCopy, progTrModvol };
		for (GLuint p : progs) if (p) glDeleteProgram(p);
		GLuint bufs[] = { vbo, ibo, mvVbo, nodeBuf, counterBuf };
		glDeleteBuffers(5, bufs);
		GLuint vaos[] = { vao, mvVao, quadVao };
		glDeleteVertexArrays(3, vaos);
		GLuint texs[] = { headTex, palTex, fbTex };
		glDeleteTextures(3, texs);
	}

	void Process(TA_context *taCtx) override
	{
		if (resetTextureCache) {
			cache.clear();
			resetTextureCache = false;
		}
		static const bool noCache = getenv("VNBA_TEX_NOCACHE") != nullptr;	// debugging
		if (noCache)
			cache.clear();
		cache.newFrame();
		ctx = &taCtx->rend;
		const vnba::TextureGetter getTex = [this](TSP tsp, TCW tcw, int area) { return GetTexture(tsp, tcw, area); };
		vnba::taParse(taCtx, getTex);
		if (const char *d = getenv("VNBA_POLY_DUMP")) {	// debugging: dump the lists of render #n
			static int n = -1;
			if (++n == atoi(d)) {
				auto dump = [&](const char *name, const std::vector<PolyParam>& l) {
					for (const PolyParam& pp : l) {
						vnba::Texture *t = pp.texture ? reinterpret_cast<vnba::Texture *>(pp.texture) : nullptr;
						float zmin = 1e30f, zmax = -1e30f, xmin = 1e30f, xmax = -1e30f, ymin = 1e30f, ymax = -1e30f;
						for (u32 k = 0; k < pp.count; k++) {
							u32 vi = ctx->idx[pp.first + k];
							if (vi == ~0u) continue;
							const Vertex& v = ctx->verts[vi];
							zmin = std::min(zmin, v.z); zmax = std::max(zmax, v.z);
							xmin = std::min(xmin, v.x); xmax = std::max(xmax, v.x);
							ymin = std::min(ymin, v.y); ymax = std::max(ymax, v.y);
						}
						if (pp.first == debugSkipFirst)
							for (u32 k = 0; k < pp.count; k++) {
								u32 vi = ctx->idx[pp.first + k];
								if (vi == ~0u) { fprintf(stderr, "PV restart\n"); continue; }
								const Vertex& v = ctx->verts[vi];
								fprintf(stderr, "PV %g %g %g uv %g %g col %02x%02x%02x%02x\n", v.x, v.y, v.z, v.u, v.v, v.col[0], v.col[1], v.col[2], v.col[3]);
							}
						fprintf(stderr, "PZ %s first %u cnt %u z %g %g x %g %g y %g %g clip %08x maxz %g\n", name, pp.first, pp.count, zmin, zmax, xmin, xmax, ymin, ymax, pp.tileclip, maxZ());
						fprintf(stderr, "PD %s cnt %u tex %d addr %06x fmt %u vq %u mip %u scan %u stride %u u %u v %u clamp %u%u flip %u%u filt %u shad %u fog %u alpha %u ign %u src %u dst %u depth %u cull %u zwd %u type %d id %u\n",
								name, pp.count, pp.pcw.Texture, pp.tcw.TexAddr << 3, pp.tcw.PixelFmt, pp.tcw.VQ_Comp, pp.tcw.MipMapped,
								pp.tcw.ScanOrder, pp.tcw.StrideSel, pp.tsp.TexU, pp.tsp.TexV, pp.tsp.ClampU, pp.tsp.ClampV, pp.tsp.FlipU, pp.tsp.FlipV,
								pp.tsp.FilterMode, pp.tsp.ShadInstr, pp.tsp.FogCtrl, pp.tsp.UseAlpha, pp.tsp.IgnoreTexA, pp.tsp.SrcInstr, pp.tsp.DstInstr,
								pp.isp.DepthMode, pp.isp.CullMode, pp.isp.ZWriteDis, t ? (int)t->type : -1, t ? t->gpuId : 0);
					}
				};
				dump("OP", ctx->global_param_op);
				dump("TR", ctx->global_param_tr);
			}
		}
	}

	BaseTextureCacheData *GetTexture(TSP tsp, TCW tcw, int area) override
	{
		vnba::Texture *t = cache.get(tsp, tcw, area);
		// the polygon parameters keep an opaque pointer: only this renderer reads it
		return reinterpret_cast<BaseTextureCacheData *>(t);
	}

	bool Render() override
	{
		if (!ctx)
			return false;
		updateTables();
		const bool isRtt = ctx->isRTT;
		const int w = ctx->framebufferWidth, h = ctx->framebufferHeight;
		view.calc(ctx, w, h);
		Target& t = isRtt ? rtt : main;
		t.ensure(w, h);

		glBindFramebuffer(GL_FRAMEBUFFER, t.fbo);
		// the hardware has no near/far clipping: geometry beyond the depth range is clamped
		glEnable(GL_DEPTH_CLAMP);
		glClipControl(GL_LOWER_LEFT, GL_ZERO_TO_ONE);
		drawScene(w, h);
		glClipControl(GL_LOWER_LEFT, GL_NEGATIVE_ONE_TO_ONE);
		glDisable(GL_DEPTH_CLAMP);

		if (isRtt && config::RenderToTextureBuffer) {
			// the game reads its render to texture back: the picture goes into VRAM
			rttRead.ensure(w, h);
			resolve(t.color, rttRead.fbo, w, h, false);
			rttPixels.resize((size_t)w * h);
			glBindFramebuffer(GL_FRAMEBUFFER, rttRead.fbo);
			glPixelStorei(GL_PACK_ALIGNMENT, 1);
			glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, rttPixels.data());
			vnba::writeRenderToVram(*ctx, rttPixels.data(), w, h);
		}
		else if (isRtt) {
			// the picture stays on the GPU as the texture at the destination address
			Target tmp;
			tmp.ensure(w, h);
			resolve(t.color, tmp.fbo, w, h, false);
			int pw, ph;
			vnba::pvrFramebufferSize(*ctx, pw, ph);
			const u32 addr = ctx->fb_W_SOF1 & VRAM_MASK;
			vnba::Texture *tex = cache.getRTT(addr, ctx->fb_W_CTRL.fb_packmode, pw, ph);
			if (tex->gpuId) glDeleteTextures(1, &tex->gpuId);
			tex->gpuId = tmp.detachColor();
			tex->width = w;
			tex->height = h;
		}
		else {
			// the program's frame buffer, OpenGL orientation (bottom row first)
			resolve(t.color, glsm_get_current_framebuffer(), w, h, true);
			frameRendered = true;
		}
		cache.cleanup();
		return !isRtt;
	}

	void RenderFramebuffer(const FramebufferInfo& info) override
	{
		// the game drew the picture directly into the frame buffer (boot screens): show it
		std::vector<u32> pixels;
		int w, h;
		vnba::readFramebuffer(info, pixels, w, h);
		if (!fbTex) glGenTextures(1, &fbTex);
		glBindTexture(GL_TEXTURE_2D, fbTex);
		glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, pixels.data());
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
		glBindFramebuffer(GL_FRAMEBUFFER, glsm_get_current_framebuffer());
		glViewport(0, 0, w, h);
		glDisable(GL_DEPTH_TEST); glDisable(GL_STENCIL_TEST); glDisable(GL_BLEND); glDisable(GL_SCISSOR_TEST); glDisable(GL_CULL_FACE);
		glActiveTexture(GL_TEXTURE0);
		glBindTexture(GL_TEXTURE_2D, fbTex);
		glUseProgram(progCopy);
		glUniform1i(glGetUniformLocation(progCopy, "tex"), 0);
		if (info.fb_r_ctrl.fb_enable == 0 || info.vo_control.blank_video == 1) {
			glClearColor(info.vo_border_col.red(), info.vo_border_col.green(), info.vo_border_col.blue(), 1.f);
			glClear(GL_COLOR_BUFFER_BIT);
		}
		else
			fullscreen(progCopy, true);
		frameRendered = true;
	}

	bool Present() override
	{
		const bool r = frameRendered;
		frameRendered = false;
		return r;
	}
};

} // namespace

Renderer *rend_VnbaGL()
{
	return new VnbaGLRenderer();
}
