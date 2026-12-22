// NAOMI recompilation base: own PowerVR2 renderer, Direct3D 11 (graphics option "DirectX 11",
// Windows only; next to OpenGL 4.3 and Vulkan 1.3).
//
// The same renderer as vnba_gl.cpp, step by step: screen-space rasterisation with z = 1/w in a
// float depth buffer (no depth clipping), opaque list with the hardware's depth modes and culling,
// modifier volumes as stencil shadows, translucent list sorted per pixel in an A-buffer (per-pixel
// linked lists in unordered access views, sorted and blended back to front by the resolve pass) or
// the fast mode (polygons sorted by depth, fixed-function blending), the same textures, palettes,
// fog and render to texture. Shaders: HLSL below, compiled when the program starts (D3DCompile).
//
// Images keep the OpenGL renderer's memory layout (row 0 = the top of the picture): the vertex
// shaders negate y, so the same transform (vnba_view.cpp), scissors and pixel tests are used
// unchanged. Direct3D takes flat colours from the first vertex of a triangle, the PowerVR from the
// last: the triangle strips are turned into triangle lists with each triangle's last vertex first
// (the same winding).
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "types.h"
#include "hw/pvr/Renderer_if.h"
#include "hw/pvr/ta.h"
#include "hw/pvr/ta_ctx.h"
#include "hw/pvr/pvr_regs.h"
#include "rend/texconv.h"
#include "cfg/option.h"
#include "vnba_ta.h"
#include "vnba_tex.h"
#include "vnba_view.h"
#include "vnba_d3d11_api.h"
#include <d3dcompiler.h>
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>

extern bool vnba_renderer_per_pixel;

namespace {

const VnbaD3D11Host *host;		// set by the program (vnba_d3d11_set_host)

constexpr int kNodesPerPixel = 16;	// A-buffer pool size (average fragments per pixel)
constexpr float kLodBias[16] = { 0.f, -4.f, -2.f, -1.f, 0.f, 0.f, 0.f, 0.f, 0.f, 0.f, 0.f, 0.f, 0.f, 0.f, 0.f, 0.f };

// ------------------------------------------------------------------ shaders
const char *kHlsl = R"(
cbuffer Frame : register(b0) {
	float4x4 ndcMat;
	float4 fogColRam, fogColVert, fogClampMin, fogClampMax;
	float invMaxZ, fogDensity, shadeScale;
	uint maxNodes;
	float4 fogTable[64];	// 128 entries: (value, next value) pairs
};
cbuffer Poly : register(b1) {
	uint flags;	// texMode 0-1, palBilinear 2, clampU 3, clampV 4, shadInstr 5-6, useAlpha 7, ignoreTexA 8,
			// offsetOn 9, colorClamp 10, fogCtrl 11-12, gouraud 13, clipInside 14, nativeDepth 15
	int palOffset;
	uint blendMode;	// src | dst << 3 | shadow enable << 6 (translucent); mode (modifier volumes)
	int pad;
	float4 clipRect;	// x0 y0 x1 y1, pixels
};
cbuffer Quad : register(b2) { float4 qCol; };
struct Node { uint color; float depth; uint next; uint blend; uint seq; };
Texture2D tex : register(t0);
Texture2D palTex : register(t1);
Texture2D opaqueTex : register(t2);
SamplerState texSampler : register(s0);
RWStructuredBuffer<Node> nodes : register(u1);
RWByteAddressBuffer counter : register(u2);
RWTexture2D<uint> heads : register(u3);

struct VSIn {
	float3 pos : POSITION;
	float4 base : COLOR0;
	float4 offs : COLOR1;
	float2 uv : TEXCOORD0;
	uint vid : SV_VertexID;
};
struct PSIn {
	float4 pos : SV_Position;
	float4 baseZ : TEXCOORD0;	// attributes pre-multiplied by z (= 1/w), divided per pixel
	float4 offsZ : TEXCOORD1;
	float3 uvZ : TEXCOORD2;		// uv * z, z
	nointerpolation float4 baseF : TEXCOORD3;	// flat shading (the triangle's leading vertex = the PowerVR's last)
	nointerpolation float4 offsF : TEXCOORD4;
	nointerpolation uint seq : TEXCOORD5;		// vertices are numbered in submission order
	noperspective float z : TEXCOORD6;		// z = 1/w, linear in screen space (fog)
};
bool flag(uint bit) { return (flags & (1u << bit)) != 0; }

PSIn vsScene(VSIn i)
{
	PSIn o;
	float4 p = mul(ndcMat, float4(i.pos, 1.0));
	float z = p.z;
	o.z = z;
	o.baseF = i.base;
	o.offsF = i.offs;
	o.seq = i.vid;
	if (flag(15)) {
		// native depth interpolation: clip w = 1/z, the GPU corrects the perspective itself;
		// clip z = invMaxZ keeps the depth z/maxZ, linear in screen space
		o.baseZ = i.base;
		o.offsZ = i.offs;
		o.uvZ = float3(i.uv, 1.0);
		o.pos = float4(p.x / z, -p.y / z, invMaxZ, 1.0 / z);
	}
	else {
		o.baseZ = i.base * z;
		o.offsZ = i.offs * z;
		o.uvZ = float3(i.uv * z, z);
		o.pos = float4(p.x, -p.y, z * invMaxZ, 1.0);
	}
	return o;
}

float4 vsModvol(float3 pos : POSITION) : SV_Position
{
	float4 p = mul(ndcMat, float4(pos, 1.0));
	float z = p.z;
	// same arithmetic as the scene shader, so volume and scene depths compare exactly
	if (flag(15) && z > 1e-6)
		return float4(p.x / z, -p.y / z, invMaxZ, 1.0 / z);
	return float4(p.x, -p.y, z * invMaxZ, 1.0);
}

// a triangle covering the target
float4 vsFull(uint id : SV_VertexID) : SV_Position
{
	float2 t = float2((id << 1) & 2, id & 2);
	return float4(t * 2.0 - 1.0, 0.0, 1.0);
}

float fogT(int i) { return fogTable[i >> 2][i & 3]; }

float4 palFetch(int2 c, int2 sz)
{
	c.x = flag(3) ? clamp(c.x, 0, sz.x - 1) : (c.x & (sz.x - 1));
	c.y = flag(4) ? clamp(c.y, 0, sz.y - 1) : (c.y & (sz.y - 1));
	int idx = int(tex.Load(int3(c, 0)).r * 255.0 + 0.5);
	return palTex.Load(int3(palOffset + idx, 0, 0));
}

float4 palSample(float2 uv)
{
	uint w, h;
	tex.GetDimensions(w, h);
	int2 sz = int2(w, h);
	if (!flag(2))
		return palFetch(int2(floor(uv * float2(sz))), sz);
	float2 pc = uv * float2(sz) - 0.5;
	float2 o = floor(pc);
	float2 f = pc - o;
	int2 i = int2(o);
	float4 a = lerp(palFetch(i, sz), palFetch(i + int2(1, 0), sz), f.x);
	float4 b = lerp(palFetch(i + int2(0, 1), sz), palFetch(i + int2(1, 1), sz), f.x);
	return lerp(a, b, f.y);
}

float fogLookup(float z)
{
	float d = clamp(fogDensity * z, 1.0, 255.9999);
	float e = floor(log2(d));
	float m = d * 16.0 / exp2(e) - 16.0;	// mantissa, 0..16
	int i = int(floor(m) + e * 16.0);
	float f = m - floor(m);
	return lerp(fogT(i * 2), fogT(i * 2 + 1), f);
}

float4 shade(PSIn i)
{
	if (flag(14) && i.pos.x >= clipRect.x && i.pos.x <= clipRect.z && i.pos.y >= clipRect.y && i.pos.y <= clipRect.w)
		discard;
	uint texMode = flags & 3u, shadInstr = (flags >> 5) & 3u, fogCtrl = (flags >> 11) & 3u;
	// native depth: 1/w = z comes with the fragment (SV_Position.w is the clip w)
	float fragZ = flag(15) ? 1.0 / i.pos.w : i.z;
	float2 uv = i.uvZ.xy / i.uvZ.z;
	float4 vBase = flag(13) ? i.baseZ / i.uvZ.z : i.baseF;
	float4 vOffs = flag(13) ? i.offsZ / i.uvZ.z : i.offsF;
	float4 color = vBase;
	if (!flag(7))
		color.a = 1.0;
	if (fogCtrl == 3u)
		return float4(fogColRam.rgb, fogLookup(fragZ));
	if (texMode != 0u) {
		float4 t;
		if (texMode == 1u)
			t = tex.Sample(texSampler, uv);
		else
			t = palSample(uv);
		if (flag(8))
			t.a = 1.0;
		if (shadInstr == 0u) color = t;
		else if (shadInstr == 1u) { color.rgb *= t.rgb; color.a = t.a; }
		else if (shadInstr == 2u) color.rgb = lerp(color.rgb, t.rgb, t.a);
		else color *= t;
		if (flag(9))
			color.rgb += vOffs.rgb;
	}
	if (flag(10))
		color = clamp(color, fogClampMin, fogClampMax);
	if (fogCtrl == 0u)
		color.rgb = lerp(color.rgb, fogColRam.rgb, fogLookup(fragZ));
	else if (fogCtrl == 1u && flag(9))
		color.rgb = lerp(color.rgb, fogColVert.rgb, vOffs.a);
	return saturate(color);
}

float4 psOpaque(PSIn i) : SV_Target { return float4(shade(i).rgb, 1.0); }

// fast translucency: the shaded fragment, blended by the fixed function
float4 psTransFast(PSIn i) : SV_Target { return shade(i); }

uint packColor(float4 c)
{
	uint4 u = uint4(round(saturate(c) * 255.0));
	return u.r | (u.g << 8) | (u.b << 16) | (u.a << 24);
}
float4 unpackColor(uint c)
{
	return float4(c & 255u, (c >> 8) & 255u, (c >> 16) & 255u, c >> 24) / 255.0;
}

// translucent: store the shaded fragment in the pixel's list (depth tested against the opaque scene)
[earlydepthstencil]
void psTranslucent(PSIn i)
{
	float4 c = shade(i);
	uint n;
	counter.InterlockedAdd(0, 1u, n);
	if (n >= maxNodes)
		return;
	uint prev;
	InterlockedExchange(heads[uint2(i.pos.xy)], n, prev);
	Node nd;
	nd.color = packColor(c);
	nd.depth = i.pos.z;
	nd.next = prev;
	nd.blend = blendMode;
	nd.seq = i.seq;
	nodes[n] = nd;
}

// translucent modifier volumes: mark the fragments of shadow-enabled polygons inside a volume
void psTrModvol(float4 pos : SV_Position)
{
	const uint SHADOW_EN = 0x40u, STENCIL = 0x40000000u, ACC = 0x80000000u;
	int mode = int(blendMode);	// 0 xor (closed volume), 1 or (open volume), 2 inclusion, 3 exclusion
	int n = 0;
	uint i = heads[uint2(pos.xy)];
	[loop] while (i != 0xffffffffu && i < maxNodes && n < 64) {
		uint b = nodes[i].blend;
		uint prev;
		if ((b & SHADOW_EN) != 0u) {
			if (mode == 0) {
				if (pos.z >= nodes[i].depth) InterlockedXor(nodes[i].blend, STENCIL);
			}
			else if (mode == 1) {
				if (pos.z >= nodes[i].depth) InterlockedOr(nodes[i].blend, STENCIL);
			}
			else if (mode == 2) {
				InterlockedAnd(nodes[i].blend, ~STENCIL, prev);
				if ((prev & (STENCIL | ACC)) == STENCIL) InterlockedOr(nodes[i].blend, ACC);
			}
			else {
				InterlockedAnd(nodes[i].blend, ~(STENCIL | ACC), prev);
				if ((prev & (STENCIL | ACC)) == ACC) InterlockedOr(nodes[i].blend, ACC);
			}
		}
		i = nodes[i].next;
		n++;
	}
}

float4 factor(uint f, float4 s, float4 d, float4 other)
{
	switch (f) {
	case 0u: return 0.0;
	case 1u: return 1.0;
	case 2u: return other;
	case 3u: return 1.0 - other;
	case 4u: return s.a;
	case 5u: return 1.0 - s.a;
	case 6u: return d.a;
	default: return 1.0 - d.a;
	}
}

// resolve: sort each pixel's translucent fragments far to near and blend them over the opaque colour
float4 psResolve(float4 pos : SV_Position) : SV_Target
{
	const uint SHADOW_ACC = 0x80000000u;
	int2 p = int2(pos.xy);
	float4 color = opaqueTex.Load(int3(p, 0));
	uint idx[64];
	float dep[64];
	uint seq[64];
	int n = 0;
	uint i = heads[p];
	[loop] while (i != 0xffffffffu && i < maxNodes && n < 64) {
		idx[n] = i;
		dep[n] = nodes[i].depth;
		seq[n] = nodes[i].seq;
		n++;
		i = nodes[i].next;
	}
	// insertion sort: far (smaller depth) first; equal depths in submission order
	[loop] for (int k = 1; k < n; k++) {
		uint ki = idx[k], ks = seq[k];
		float kd = dep[k];
		int j = k - 1;
		// (HLSL does not short-circuit &&: test j first, then the entry)
		[loop] while (j >= 0) {
			if (!(dep[j] > kd || (dep[j] == kd && seq[j] > ks)))
				break;
			idx[j + 1] = idx[j]; dep[j + 1] = dep[j]; seq[j + 1] = seq[j];
			j--;
		}
		idx[j + 1] = ki; dep[j + 1] = kd; seq[j + 1] = ks;
	}
	[loop] for (int k2 = 0; k2 < n; k2++) {
		float4 s = unpackColor(nodes[idx[k2]].color);
		uint b = nodes[idx[k2]].blend;
		if ((b & SHADOW_ACC) != 0u)	// inside a modifier volume
			s.rgb *= shadeScale;
		color = saturate(s * factor(b & 7u, s, color, color) + color * factor((b >> 3) & 7u, s, color, s));
	}
	return float4(color.rgb, 1.0);
}

float4 psColor(float4 pos : SV_Position) : SV_Target { return qCol; }
)";

struct ShaderCode { std::string vsScene, vsModvol, vsFull, psOpaque, psTransFast, psTranslucent, psTrModvol, psResolve, psColor; };
ShaderCode code;
bool codeReady;
std::string codeError;

bool compileAll()
{
	if (codeReady)
		return true;
	if (host == nullptr || host->compile == nullptr) {
		codeError = "no shader compiler";
		return false;
	}
	auto one = [](const char *entry, const char *target, std::string& out) {
		ID3DBlob *blob = nullptr, *err = nullptr;
		const HRESULT hr = host->compile(kHlsl, strlen(kHlsl), "vnba_d3d11", nullptr, nullptr, entry, target,
				D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &blob, &err);
		if (FAILED(hr) || blob == nullptr) {
			codeError = std::string(entry) + ": " + (err ? std::string((const char *)err->GetBufferPointer(), err->GetBufferSize()) : "compile failed");
			if (err) err->Release();
			if (blob) blob->Release();
			return false;
		}
		out.assign((const char *)blob->GetBufferPointer(), blob->GetBufferSize());
		blob->Release();
		if (err) err->Release();
		return true;
	};
	ShaderCode c;
	const bool ok = one("vsScene", "vs_5_0", c.vsScene) && one("vsModvol", "vs_5_0", c.vsModvol) && one("vsFull", "vs_5_0", c.vsFull)
			&& one("psOpaque", "ps_5_0", c.psOpaque) && one("psTransFast", "ps_5_0", c.psTransFast)
			&& one("psTranslucent", "ps_5_0", c.psTranslucent) && one("psTrModvol", "ps_5_0", c.psTrModvol)
			&& one("psResolve", "ps_5_0", c.psResolve) && one("psColor", "ps_5_0", c.psColor);
	if (!ok)
		return false;
	code = std::move(c);
	codeReady = true;
	return true;
}

template<typename T> void release(T *&p) { if (p) { p->Release(); p = nullptr; } }

// the frame's constants (b0) and a polygon's (b1), as the HLSL
struct FrameCB {
	float ndcMat[16];
	float fogColRam[4], fogColVert[4], fogClampMin[4], fogClampMax[4];
	float invMaxZ, fogDensity, shadeScale;
	u32 maxNodes;
	float fogTable[256];
};
struct PolyCB {
	u32 flags;
	s32 palOffset;
	u32 blendMode;
	s32 pad;
	float clipRect[4];
};

struct Tex {
	ID3D11Texture2D *tex = nullptr;
	ID3D11ShaderResourceView *srv = nullptr;
	ID3D11RenderTargetView *rtv = nullptr;
	int w = 0, h = 0;
	void free() { release(rtv); release(srv); release(tex); w = h = 0; }
};

class VnbaD3D11Renderer;
VnbaD3D11Renderer *active;

class VnbaD3D11Renderer final : public Renderer
{
	ID3D11Device *dev = nullptr;
	ID3D11DeviceContext *dc = nullptr;
	ID3D11VertexShader *vsScene = nullptr, *vsModvol = nullptr, *vsFull = nullptr;
	ID3D11PixelShader *psOpaque = nullptr, *psTransFast = nullptr, *psTranslucent = nullptr, *psTrModvol = nullptr,
			*psResolve = nullptr, *psColor = nullptr;
	ID3D11InputLayout *sceneLayout = nullptr, *modvolLayout = nullptr;
	ID3D11Buffer *frameCB = nullptr, *polyCB = nullptr, *quadCB = nullptr;
	ID3D11Buffer *vbuf = nullptr, *ibuf = nullptr, *mvbuf = nullptr;
	UINT vbufSize = 0, ibufSize = 0, mvbufSize = 0;
	ID3D11RasterizerState *raster[3] {};	// cull none, back, front
	std::unordered_map<u64, ID3D11DepthStencilState *> dsStates;
	std::unordered_map<u32, ID3D11BlendState *> blendStates;
	std::unordered_map<u32, ID3D11SamplerState *> samplers;
	float maxAnisotropy = 16.f;
	bool fmt565 = false;

	// textures (Texture::gpuId - 1)
	std::vector<Tex> texSlots;
	std::vector<u32> freeTexSlots;
	Tex palTex, output, dummy;
	Tex rttRead;	// render to texture read back (config::RenderToTextureBuffer)
	ID3D11Texture2D *rttStaging = nullptr;
	std::vector<u32> rttPixels;
	u32 outW = 0, outH = 0;
	struct Target { Tex color; ID3D11Texture2D *depth = nullptr; ID3D11DepthStencilView *dsv = nullptr; int w = 0, h = 0; };
	Target main, rtt;
	ID3D11Texture2D *headTex = nullptr;
	ID3D11UnorderedAccessView *headUav = nullptr, *nodeUav = nullptr, *counterUav = nullptr;
	ID3D11Buffer *nodeBuf = nullptr, *counterBuf = nullptr;
	int abufW = 0, abufH = 0;
	u32 maxNodes = 0;

	vnba::TextureCache cache;
	u32 palette[1024] {};
	vnba::View view;
	rend_context *ctx = nullptr;
	float fogTable[256] {};
	bool frameRendered = false;
	bool pendingTranslucent = false;
	Rect baseScissor;
	bool baseScissorOn = false;
	int targetW = 0, targetH = 0;
	Target *cur = nullptr;
	PolyCB lastPoly {};
	bool lastPolyValid = false;

	// strips -> triangle lists (each triangle's last vertex first), per polygon
	struct Range { u32 first, count; };
	std::vector<u32> listIdx;
	std::unordered_map<u32, Range> ranges;	// by PolyParam::first

	// ------------------------------------------------------------ resources
	bool createTex(Tex& t, int w, int h, DXGI_FORMAT fmt, UINT bind, const D3D11_SUBRESOURCE_DATA *data = nullptr, UINT levels = 1)
	{
		t.free();
		D3D11_TEXTURE2D_DESC td {};
		td.Width = w; td.Height = h; td.MipLevels = levels; td.ArraySize = 1;
		td.Format = fmt; td.SampleDesc.Count = 1; td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = bind;
		if (FAILED(dev->CreateTexture2D(&td, data, &t.tex))) {
			ERROR_LOG(RENDERER, "VNBA D3D11: cannot create a %dx%d texture", w, h);
			return false;
		}
		if (bind & D3D11_BIND_SHADER_RESOURCE) dev->CreateShaderResourceView(t.tex, nullptr, &t.srv);
		if (bind & D3D11_BIND_RENDER_TARGET) dev->CreateRenderTargetView(t.tex, nullptr, &t.rtv);
		t.w = w; t.h = h;
		return true;
	}

	void ensureTarget(Target& t, int w, int h)
	{
		if (t.color.tex && t.w == w && t.h == h)
			return;
		t.color.free(); release(t.dsv); release(t.depth);
		createTex(t.color, w, h, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE);
		D3D11_TEXTURE2D_DESC td {};
		td.Width = w; td.Height = h; td.MipLevels = 1; td.ArraySize = 1;
		td.Format = DXGI_FORMAT_D32_FLOAT_S8X24_UINT; td.SampleDesc.Count = 1; td.BindFlags = D3D11_BIND_DEPTH_STENCIL;
		if (SUCCEEDED(dev->CreateTexture2D(&td, nullptr, &t.depth)))
			dev->CreateDepthStencilView(t.depth, nullptr, &t.dsv);
		t.w = w; t.h = h;
	}

	void ensureABuffer(int w, int h)
	{
		if (w <= abufW && h <= abufH && nodeBuf)
			return;
		abufW = std::max(w, abufW); abufH = std::max(h, abufH);
		release(headUav); release(headTex); release(nodeUav); release(nodeBuf);
		D3D11_TEXTURE2D_DESC td {};
		td.Width = abufW; td.Height = abufH; td.MipLevels = 1; td.ArraySize = 1;
		td.Format = DXGI_FORMAT_R32_UINT; td.SampleDesc.Count = 1; td.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
		dev->CreateTexture2D(&td, nullptr, &headTex);
		if (headTex) dev->CreateUnorderedAccessView(headTex, nullptr, &headUav);
		// pool: kNodesPerPixel per pixel, within the frontend's pixel buffer budget; smaller if the
		// GPU refuses the size (Direct3D 11 guarantees 128 MB per resource)
		u64 want = std::min<u64>((u64)abufW * abufH * kNodesPerPixel, (u64)config::PixelBufferSize / 20);
		want = std::min<u64>(want, (u64)2000 * 1024 * 1024 / 20);
		for (;;) {
			D3D11_BUFFER_DESC bd {};
			bd.ByteWidth = (UINT)(want * 20);
			bd.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
			bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
			bd.StructureByteStride = 20;
			if (SUCCEEDED(dev->CreateBuffer(&bd, nullptr, &nodeBuf)) || want <= 1024 * 1024)
				break;
			want /= 2;
		}
		maxNodes = nodeBuf ? (u32)want : 0;
		if (nodeBuf) dev->CreateUnorderedAccessView(nodeBuf, nullptr, &nodeUav);
		if (!counterBuf) {
			D3D11_BUFFER_DESC bd {};
			bd.ByteWidth = 16;
			bd.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
			bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
			dev->CreateBuffer(&bd, nullptr, &counterBuf);
			D3D11_UNORDERED_ACCESS_VIEW_DESC ud {};
			ud.Format = DXGI_FORMAT_R32_TYPELESS;
			ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
			ud.Buffer.NumElements = 4;
			ud.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
			if (counterBuf) dev->CreateUnorderedAccessView(counterBuf, &ud, &counterUav);
		}
	}

	void clearHeads()
	{
		const UINT ff[4] = { 0xffffffffu, 0xffffffffu, 0xffffffffu, 0xffffffffu }, zero[4] = {};
		if (headUav) dc->ClearUnorderedAccessViewUint(headUav, ff);
		if (counterUav) dc->ClearUnorderedAccessViewUint(counterUav, zero);
	}

	// a dynamic buffer holding at least size bytes, with the data
	void upload(ID3D11Buffer *&buf, UINT& cap, UINT bind, const void *data, size_t size)
	{
		if (size == 0)
			return;
		if (!buf || cap < size) {
			release(buf);
			cap = (UINT)std::max<size_t>(size * 3 / 2, 64 * 1024);
			D3D11_BUFFER_DESC bd {};
			bd.ByteWidth = cap;
			bd.Usage = D3D11_USAGE_DYNAMIC;
			bd.BindFlags = bind;
			bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
			if (FAILED(dev->CreateBuffer(&bd, nullptr, &buf))) { cap = 0; return; }
		}
		D3D11_MAPPED_SUBRESOURCE m;
		if (SUCCEEDED(dc->Map(buf, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
			memcpy(m.pData, data, size);
			dc->Unmap(buf, 0);
		}
	}
	template<typename T> void setCB(ID3D11Buffer *buf, const T& v)
	{
		D3D11_MAPPED_SUBRESOURCE m;
		if (SUCCEEDED(dc->Map(buf, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
			memcpy(m.pData, &v, sizeof(v));
			dc->Unmap(buf, 0);
		}
	}
	ID3D11Buffer *makeCB(UINT size)
	{
		D3D11_BUFFER_DESC bd {};
		bd.ByteWidth = (size + 15) & ~15u;
		bd.Usage = D3D11_USAGE_DYNAMIC;
		bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
		bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
		ID3D11Buffer *b = nullptr;
		dev->CreateBuffer(&bd, nullptr, &b);
		return b;
	}

	// ------------------------------------------------------------ state objects
	struct DS {
		bool depth = true, depthWrite = true;
		D3D11_COMPARISON_FUNC depthFunc = D3D11_COMPARISON_GREATER;
		bool stencil = false;
		u8 readMask = 0xff, writeMask = 0xff;
		D3D11_COMPARISON_FUNC stencilFunc = D3D11_COMPARISON_ALWAYS;
		D3D11_STENCIL_OP pass = D3D11_STENCIL_OP_KEEP, fail = D3D11_STENCIL_OP_KEEP, depthFail = D3D11_STENCIL_OP_KEEP;
		u32 ref = 0;
	};
	void setDS(const DS& s)
	{
		const u64 key = (u64)s.depth | (u64)s.depthWrite << 1 | (u64)s.depthFunc << 2 | (u64)s.stencil << 6 | (u64)s.readMask << 7
				| (u64)s.writeMask << 15 | (u64)s.stencilFunc << 23 | (u64)s.pass << 27 | (u64)s.fail << 31 | (u64)s.depthFail << 35;
		ID3D11DepthStencilState *&st = dsStates[key];
		if (!st) {
			D3D11_DEPTH_STENCIL_DESC d {};
			d.DepthEnable = s.depth;
			d.DepthWriteMask = s.depthWrite ? D3D11_DEPTH_WRITE_MASK_ALL : D3D11_DEPTH_WRITE_MASK_ZERO;
			d.DepthFunc = s.depthFunc;
			d.StencilEnable = s.stencil;
			d.StencilReadMask = s.readMask;
			d.StencilWriteMask = s.writeMask;
			d.FrontFace.StencilFunc = s.stencilFunc;
			d.FrontFace.StencilPassOp = s.pass;
			d.FrontFace.StencilFailOp = s.fail;
			d.FrontFace.StencilDepthFailOp = s.depthFail;
			d.BackFace = d.FrontFace;
			dev->CreateDepthStencilState(&d, &st);
		}
		dc->OMSetDepthStencilState(st, s.ref);
	}
	// blend: 0 none, 1 no colour writes, 2 alpha blending, 0x100 | src | dst << 3: a PowerVR pair
	void setBlend(u32 key)
	{
		ID3D11BlendState *&st = blendStates[key];
		if (!st) {
			D3D11_BLEND_DESC d {};
			D3D11_RENDER_TARGET_BLEND_DESC& r = d.RenderTarget[0];
			r.RenderTargetWriteMask = key == 1 ? 0 : D3D11_COLOR_WRITE_ENABLE_ALL;
			r.BlendOp = r.BlendOpAlpha = D3D11_BLEND_OP_ADD;
			r.SrcBlend = r.SrcBlendAlpha = D3D11_BLEND_ONE;
			r.DestBlend = r.DestBlendAlpha = D3D11_BLEND_ZERO;
			if (key == 2) {
				r.BlendEnable = TRUE;
				r.SrcBlend = r.SrcBlendAlpha = D3D11_BLEND_SRC_ALPHA;
				r.DestBlend = r.DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
			}
			else if (key & 0x100) {	// "other colour" is the destination for the source factor and vice versa
				static const D3D11_BLEND kSrc[8] = { D3D11_BLEND_ZERO, D3D11_BLEND_ONE, D3D11_BLEND_DEST_COLOR, D3D11_BLEND_INV_DEST_COLOR,
					D3D11_BLEND_SRC_ALPHA, D3D11_BLEND_INV_SRC_ALPHA, D3D11_BLEND_DEST_ALPHA, D3D11_BLEND_INV_DEST_ALPHA };
				static const D3D11_BLEND kDst[8] = { D3D11_BLEND_ZERO, D3D11_BLEND_ONE, D3D11_BLEND_SRC_COLOR, D3D11_BLEND_INV_SRC_COLOR,
					D3D11_BLEND_SRC_ALPHA, D3D11_BLEND_INV_SRC_ALPHA, D3D11_BLEND_DEST_ALPHA, D3D11_BLEND_INV_DEST_ALPHA };
				// the alpha channel takes the alpha versions of the colour factors
				static const D3D11_BLEND kSrcA[8] = { D3D11_BLEND_ZERO, D3D11_BLEND_ONE, D3D11_BLEND_DEST_ALPHA, D3D11_BLEND_INV_DEST_ALPHA,
					D3D11_BLEND_SRC_ALPHA, D3D11_BLEND_INV_SRC_ALPHA, D3D11_BLEND_DEST_ALPHA, D3D11_BLEND_INV_DEST_ALPHA };
				static const D3D11_BLEND kDstA[8] = { D3D11_BLEND_ZERO, D3D11_BLEND_ONE, D3D11_BLEND_SRC_ALPHA, D3D11_BLEND_INV_SRC_ALPHA,
					D3D11_BLEND_SRC_ALPHA, D3D11_BLEND_INV_SRC_ALPHA, D3D11_BLEND_DEST_ALPHA, D3D11_BLEND_INV_DEST_ALPHA };
				r.BlendEnable = TRUE;
				r.SrcBlend = kSrc[key & 7]; r.SrcBlendAlpha = kSrcA[key & 7];
				r.DestBlend = kDst[(key >> 3) & 7]; r.DestBlendAlpha = kDstA[(key >> 3) & 7];
			}
			dev->CreateBlendState(&d, &st);
		}
		dc->OMSetBlendState(st, nullptr, 0xffffffff);
	}
	// sampler: linear, mip, wrap modes (0 clamp, 1 mirror, 2 repeat), LoD bias index, anisotropy
	ID3D11SamplerState *sampler(bool linear, bool mip, int wu, int wv, u32 lod, bool aniso)
	{
		const u32 key = linear | mip << 1 | wu << 2 | wv << 4 | lod << 6 | aniso << 10 | (u32)config::AnisotropicFiltering << 11;
		ID3D11SamplerState *&s = samplers[key];
		if (!s) {
			static const D3D11_TEXTURE_ADDRESS_MODE kWrap[3] = { D3D11_TEXTURE_ADDRESS_CLAMP, D3D11_TEXTURE_ADDRESS_MIRROR, D3D11_TEXTURE_ADDRESS_WRAP };
			D3D11_SAMPLER_DESC d {};
			d.Filter = !linear ? D3D11_FILTER_MIN_MAG_MIP_POINT : aniso ? D3D11_FILTER_ANISOTROPIC
					: mip ? D3D11_FILTER_MIN_MAG_MIP_LINEAR : D3D11_FILTER_MIN_MAG_LINEAR_MIP_POINT;
			d.AddressU = kWrap[wu]; d.AddressV = kWrap[wv]; d.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
			d.MipLODBias = mip ? kLodBias[lod & 15] : 0.f;
			d.MaxAnisotropy = aniso ? (UINT)std::clamp<int>(config::AnisotropicFiltering, 1, (int)maxAnisotropy) : 1;
			d.ComparisonFunc = D3D11_COMPARISON_NEVER;
			d.MinLOD = 0;
			d.MaxLOD = mip ? D3D11_FLOAT32_MAX : 0.f;	// without mipmaps: level 0, as OpenGL's non-mip filters
			dev->CreateSamplerState(&d, &s);
		}
		return s;
	}

	// ------------------------------------------------------------ textures
	Tex *texSlot(u32 gpuId) { return gpuId && gpuId <= texSlots.size() && texSlots[gpuId - 1].srv ? &texSlots[gpuId - 1] : nullptr; }
	u32 newTexSlot(Tex t)
	{
		if (!freeTexSlots.empty()) {
			const u32 s = freeTexSlots.back();
			freeTexSlots.pop_back();
			texSlots[s] = t;
			return s + 1;
		}
		texSlots.push_back(t);
		return (u32)texSlots.size();
	}
	void releaseTex(vnba::Texture& t)
	{
		if (t.gpuId && t.gpuId <= texSlots.size()) {
			texSlots[t.gpuId - 1].free();
			freeTexSlots.push_back(t.gpuId - 1);
		}
		t.gpuId = 0;
	}

	void uploadTexture(vnba::Texture& tex, const vnba::Decoded& d)
	{
		DXGI_FORMAT fmt;
		u32 bpp;
		bool toRgba = false;
		switch (d.type) {
		case TextureType::_565: fmt = DXGI_FORMAT_B5G6R5_UNORM; bpp = 2; toRgba = !fmt565; break;	// same bit layout as OpenGL's 5_6_5
		case TextureType::_5551: fmt = DXGI_FORMAT_R8G8B8A8_UNORM; bpp = 2; toRgba = true; break;
		case TextureType::_4444: fmt = DXGI_FORMAT_R8G8B8A8_UNORM; bpp = 2; toRgba = true; break;
		case TextureType::_8: fmt = DXGI_FORMAT_R8_UNORM; bpp = 1; break;
		default: fmt = DXGI_FORMAT_R8G8B8A8_UNORM; bpp = 4; break;
		}
		if (toRgba) fmt = DXGI_FORMAT_R8G8B8A8_UNORM;
		u32 levels = 1;
		if (d.mipmaps)
			for (levels = 0; (d.width >> levels) != 0; levels++);
		releaseTex(tex);
		// 16-bit formats in another bit order: widened to RGBA8
		std::vector<u8> wide;
		const u8 *src = d.data.data();
		u32 outBpp = bpp;
		if (toRgba) {
			const size_t texels = d.data.size() / bpp;
			wide.resize(texels * 4);
			const u16 *s = (const u16 *)d.data.data();
			u8 *p = wide.data();
			for (size_t i = 0; i < texels; i++, p += 4) {
				const u16 c = s[i];
				if (d.type == TextureType::_5551) {
					p[0] = ((c >> 11) & 31) * 255 / 31; p[1] = ((c >> 6) & 31) * 255 / 31;
					p[2] = ((c >> 1) & 31) * 255 / 31; p[3] = (c & 1) * 255;
				}
				else if (d.type == TextureType::_4444) {
					p[0] = ((c >> 12) & 15) * 17; p[1] = ((c >> 8) & 15) * 17;
					p[2] = ((c >> 4) & 15) * 17; p[3] = (c & 15) * 17;
				}
				else {	// 565
					p[0] = ((c >> 11) & 31) * 255 / 31; p[1] = ((c >> 5) & 63) * 255 / 63;
					p[2] = (c & 31) * 255 / 31; p[3] = 255;
				}
			}
			src = wide.data();
			outBpp = 4;
		}
		std::vector<D3D11_SUBRESOURCE_DATA> init(levels);
		if (d.mipmaps) {
			const u8 *p = src;
			for (u32 i = 0; i < levels; i++) {	// smallest level first in the buffer
				D3D11_SUBRESOURCE_DATA& s = init[levels - i - 1];
				s.pSysMem = p;
				s.SysMemPitch = (1u << i) * outBpp;
				p += (size_t)(1u << (2 * i)) * outBpp;
			}
		}
		else {
			init[0].pSysMem = src;
			init[0].SysMemPitch = d.width * outBpp;
		}
		Tex t;
		if (!createTex(t, d.width, d.height, fmt, D3D11_BIND_SHADER_RESOURCE, init.data(), levels))
			return;
		tex.gpuId = newTexSlot(t);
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
			vnba::decodePalette(palette);
			if (palTex.tex)
				dc->UpdateSubresource(palTex.tex, 0, nullptr, palette, sizeof(palette), 0);
			updatePalette = false;
		}
	}

	// depth range: the largest 1/w of the frame (sanitised), with a margin so the nearest vertices are not clipped
	float maxZ() const
	{
		float z = ctx->fZ_max;
		if (!(z > 0.f) || z > 1024.f * 1024.f)
			z = 10 * 1024;
		return z * 1.001f;
	}

	// native depth interpolation needs every vertex in front (z = 1/w > 0)
	bool nativeDepthFor(const PolyParam& pp) const
	{
		if (!config::NativeDepthInterpolation)
			return false;
		for (u32 k = pp.first; k < pp.first + pp.count && k < ctx->idx.size(); k++) {
			const u32 v = ctx->idx[k];
			if (v < ctx->verts.size() && !(ctx->verts[v].z > 1e-6f && ctx->verts[v].z < 1e30f))
				return false;
		}
		return true;
	}

	// ------------------------------------------------------------ geometry
	void convertPoly(const PolyParam& pp)
	{
		if (pp.count < 3 || ranges.count(pp.first))
			return;
		Range r { (u32)listIdx.size(), 0 };
		u32 a = 0, b = 0;
		int n = 0;
		for (u32 k = pp.first; k < pp.first + pp.count && k < ctx->idx.size(); k++) {
			const u32 v = ctx->idx[k];
			if (v == 0xffffffffu) { n = 0; continue; }	// strip restart
			if (n >= 2 && a != b && b != v && a != v) {
				// triangle n-2 of the strip: (a, b, v) when even, (b, a, v) when odd; the last vertex first
				listIdx.push_back(v);
				if (((n - 2) & 1) == 0) { listIdx.push_back(a); listIdx.push_back(b); }
				else { listIdx.push_back(b); listIdx.push_back(a); }
			}
			a = b; b = v;
			n++;
		}
		r.count = (u32)listIdx.size() - r.first;
		ranges[pp.first] = r;
	}

	void uploadGeometry()
	{
		listIdx.clear();
		ranges.clear();
		for (const auto *l : { &ctx->global_param_op, &ctx->global_param_pt, &ctx->global_param_tr })
			for (const PolyParam& pp : *l)
				convertPoly(pp);
		upload(vbuf, vbufSize, D3D11_BIND_VERTEX_BUFFER, ctx->verts.data(), ctx->verts.size() * sizeof(Vertex));
		upload(ibuf, ibufSize, D3D11_BIND_INDEX_BUFFER, listIdx.data(), listIdx.size() * sizeof(u32));
		upload(mvbuf, mvbufSize, D3D11_BIND_VERTEX_BUFFER, ctx->modtrig.data(), ctx->modtrig.size() * sizeof(ModTriangle));
	}

	void bindScene()
	{
		const UINT stride = sizeof(Vertex), offset = 0;
		dc->IASetInputLayout(sceneLayout);
		dc->IASetVertexBuffers(0, 1, &vbuf, &stride, &offset);
		dc->IASetIndexBuffer(ibuf, DXGI_FORMAT_R32_UINT, 0);
		dc->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		dc->VSSetShader(vsScene, nullptr, 0);
	}
	void bindModvol()
	{
		const UINT stride = 3 * sizeof(float), offset = 0;
		dc->IASetInputLayout(modvolLayout);
		dc->IASetVertexBuffers(0, 1, &mvbuf, &stride, &offset);
		dc->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		dc->VSSetShader(vsModvol, nullptr, 0);
	}
	void bindFull()
	{
		dc->IASetInputLayout(nullptr);
		dc->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		dc->VSSetShader(vsFull, nullptr, 0);
	}

	// ------------------------------------------------------------ drawing
	void scissor(const Rect *r)
	{
		D3D11_RECT s { 0, 0, targetW, targetH };
		if (r != nullptr) {
			s.left = std::clamp(r->origin.x, 0, targetW); s.top = std::clamp(r->origin.y, 0, targetH);
			s.right = std::clamp(r->origin.x + r->size.x, 0, targetW); s.bottom = std::clamp(r->origin.y + r->size.y, 0, targetH);
			if (s.right < s.left) s.right = s.left;
			if (s.bottom < s.top) s.bottom = s.top;
		}
		dc->RSSetScissorRects(1, &s);
	}
	void baseClipping() { scissor(baseScissorOn ? &baseScissor : nullptr); }

	void setPoly(const PolyCB& p)
	{
		if (lastPolyValid && !memcmp(&p, &lastPoly, sizeof(p)))
			return;
		setCB(polyCB, p);
		lastPoly = p;
		lastPolyValid = true;
	}

	// one polygon's texture, shading flags, clipping, culling and depth function
	void polyState(const PolyParam& pp, PolyCB& pc, DS& ds, int& cull)
	{
		pc = PolyCB();
		vnba::Texture *t = pp.pcw.Texture && pp.texture != nullptr ? reinterpret_cast<vnba::Texture *>(pp.texture) : nullptr;
		Tex *tx = t ? texSlot(t->gpuId) : nullptr;
		u32 mode = 0;
		ID3D11ShaderResourceView *srv = dummy.srv;
		ID3D11SamplerState *smp = sampler(false, false, 2, 2, 0, false);
		if (t && tx) {
			mode = t->type == TextureType::_8 ? 2 : 1;
			// the game's filter, or the option (2: also the images it draws unfiltered, 1: none)
			const bool filtered = config::TextureFiltering == 2 || (config::TextureFiltering == 0 && pp.tsp.FilterMode != 0);
			const bool linear = filtered && mode == 1;
			const bool mip = t->mipmapped && mode == 1 && linear;
			auto wrap = [](u32 clamp, u32 flip) { return clamp ? 0 : flip ? 1 : 2; };
			const bool aniso = linear && config::AnisotropicFiltering > 1;
			srv = tx->srv;
			smp = sampler(linear, mip, wrap(pp.tsp.ClampU, pp.tsp.FlipU), wrap(pp.tsp.ClampV, pp.tsp.FlipV), mip ? pp.tsp.MipMapD : 0, aniso);
			if (filtered) pc.flags |= 1 << 2;
			if (pp.tsp.ClampU) pc.flags |= 1 << 3;
			if (pp.tsp.ClampV) pc.flags |= 1 << 4;
			if (mode == 2)
				pc.palOffset = pp.tcw.PixelFmt == PixelPal4 ? (pp.tcw.PalSelect << 4) : ((pp.tcw.PalSelect >> 4) << 8);
		}
		dc->PSSetShaderResources(0, 1, &srv);
		dc->PSSetSamplers(0, 1, &smp);
		pc.flags |= mode;
		Rect r;
		const vnba::Clip clip = view.tileClip(pp.tileclip, r);
		if (clip == vnba::Clip::Inside) {
			pc.flags |= 1 << 14;
			pc.clipRect[0] = (float)r.origin.x; pc.clipRect[1] = (float)r.origin.y;
			pc.clipRect[2] = (float)r.bottomRight().x; pc.clipRect[3] = (float)r.bottomRight().y;
		}
		if (clip == vnba::Clip::Outside)
			scissor(&r);
		else
			baseClipping();
		pc.flags |= (pp.tsp.ShadInstr & 3) << 5;
		if (pp.tsp.UseAlpha) pc.flags |= 1 << 7;
		if (pp.tsp.IgnoreTexA) pc.flags |= 1 << 8;
		if (pp.pcw.Offset) pc.flags |= 1 << 9;
		if (pp.tsp.ColorClamp) pc.flags |= 1 << 10;
		pc.flags |= (pp.tsp.FogCtrl & 3) << 11;
		if (pp.pcw.Gouraud) pc.flags |= 1 << 13;
		if (nativeDepthFor(pp)) pc.flags |= 1 << 15;
		// culling: 2 = cull if negative, 3 = cull if positive (the screen transform flips Y)
		cull = pp.isp.CullMode >= 2 ? (pp.isp.CullMode == 2 ? 1 : 2) : 0;
		static const D3D11_COMPARISON_FUNC kDepth[8] = { D3D11_COMPARISON_NEVER, D3D11_COMPARISON_LESS, D3D11_COMPARISON_EQUAL,
			D3D11_COMPARISON_LESS_EQUAL, D3D11_COMPARISON_GREATER, D3D11_COMPARISON_NOT_EQUAL, D3D11_COMPARISON_GREATER_EQUAL,
			D3D11_COMPARISON_ALWAYS };
		ds.depthFunc = kDepth[pp.isp.DepthMode & 7];
	}

	void drawPoly(const PolyParam& pp)
	{
		auto it = ranges.find(pp.first);
		if (it != ranges.end() && it->second.count)
			dc->DrawIndexed(it->second.count, it->second.first, 0);
	}

	void drawList(const std::vector<PolyParam>& list, u32 first, u32 count, bool translucent)
	{
		for (u32 i = first; i < first + count && i < list.size(); i++) {
			const PolyParam& pp = list[i];
			if (pp.count < 3)
				continue;
			PolyCB pc;
			DS ds;
			int cull;
			polyState(pp, pc, ds, cull);
			if (translucent) {
				pc.blendMode = pp.tsp.SrcInstr | (pp.tsp.DstInstr << 3) | (pp.pcw.Shadow << 6);
				ds.depthFunc = D3D11_COMPARISON_GREATER_EQUAL;	// auto-sorted: only tested against the opaque scene
				ds.depthWrite = false;
			}
			else {
				// stencil bit 7: this pixel can be shadowed by modifier volumes
				ds.stencil = true;
				ds.stencilFunc = D3D11_COMPARISON_ALWAYS;
				ds.pass = D3D11_STENCIL_OP_REPLACE;
				ds.ref = pp.pcw.Shadow ? 0x80 : 0;
				ds.readMask = 0x80;
				ds.writeMask = 0x80;
				ds.depthWrite = !pp.isp.ZWriteDis;
			}
			setDS(ds);
			dc->RSSetState(raster[cull]);
			setPoly(pc);
			drawPoly(pp);
		}
	}

	static bool ppOr(const ModifierVolumeParam& mv) { return !mv.isp.VolumeLast && mv.isp.DepthMode > 0; }
	static int mvCull(const ModifierVolumeParam& mv) { return mv.isp.CullMode >= 2 ? (mv.isp.CullMode == 2 ? 2 : 1) : 0; }

	void drawModifierVolumes(u32 first, u32 count)
	{
		if (count == 0 || ctx->modtrig.empty())
			return;
		baseClipping();
		bindModvol();
		dc->PSSetShader(nullptr, nullptr, 0);	// depth and stencil only
		setBlend(1);
		PolyCB pc {};
		if (config::NativeDepthInterpolation) pc.flags = 1u << 15;
		setPoly(pc);
		int groupStart = -1;
		for (u32 i = first; i < first + count && i < ctx->global_param_mvo.size(); i++) {
			const ModifierVolumeParam& mv = ctx->global_param_mvo[i];
			if (mv.count == 0 || mv.first + mv.count > ctx->modtrig.size())
				continue;
			if (groupStart < 0)
				groupStart = mv.first;
			const u32 mode = mv.isp.DepthMode;	// 0 normal, 1 inclusion (last), 2 exclusion (last)
			DS s;
			s.depthWrite = false;
			s.depthFunc = D3D11_COMPARISON_GREATER;	// volume surface nearer than the scene
			s.stencil = true;
			s.readMask = s.writeMask = 2;
			if (ppOr(mv)) { s.ref = 2; s.pass = D3D11_STENCIL_OP_REPLACE; }
			else { s.ref = 0; s.pass = D3D11_STENCIL_OP_INVERT; }	// parity: inside a closed volume
			setDS(s);
			dc->RSSetState(raster[mvCull(mv)]);
			dc->Draw(mv.count * 3, mv.first * 3);
			if (mode == 1 || mode == 2) {
				// fold the volume's result (bit 1) into the summary (bit 0)
				DS f;
				f.depth = false;
				f.depthWrite = false;
				f.stencil = true;
				f.readMask = f.writeMask = 3;
				f.ref = 1;
				f.fail = f.depthFail = D3D11_STENCIL_OP_ZERO;
				if (mode == 1) { f.stencilFunc = D3D11_COMPARISON_LESS_EQUAL; f.pass = D3D11_STENCIL_OP_REPLACE; }
				else { f.stencilFunc = D3D11_COMPARISON_EQUAL; f.pass = D3D11_STENCIL_OP_KEEP; }
				setDS(f);
				dc->RSSetState(raster[0]);
				dc->Draw((mv.first + mv.count - groupStart) * 3, groupStart * 3);
				groupStart = -1;
			}
		}
		// darken the shadowable pixels inside a volume
		DS d;
		d.depth = false;
		d.depthWrite = false;
		d.stencil = true;
		d.stencilFunc = D3D11_COMPARISON_EQUAL;
		d.ref = 0x81;
		d.readMask = 0x81;
		d.writeMask = 3;
		d.fail = d.depthFail = d.pass = D3D11_STENCIL_OP_ZERO;
		setDS(d);
		dc->RSSetState(raster[0]);
		setBlend(2);
		const float col[4] = { 0, 0, 0, 1.f - FPU_SHAD_SCALE.scale_factor / 256.f };
		setCB(quadCB, col);
		bindFull();
		dc->PSSetShader(psColor, nullptr, 0);
		dc->Draw(3, 0);
		setBlend(0);
		bindScene();
	}

	// fast translucency (weak GPUs): polygons sorted far to near by their average depth (unless the
	// game presorted them) and blended straight into the colour; translucent modifier volumes left out
	std::vector<u32> trOrder;
	std::vector<float> trDepth;
	void drawTranslucentFast(u32 first, u32 count, bool autosort)
	{
		const auto& list = ctx->global_param_tr;
		trOrder.clear();
		for (u32 i = first; i < first + count && i < list.size(); i++)
			if (list[i].count >= 3)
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
		bindScene();
		dc->PSSetShader(psTransFast, nullptr, 0);
		for (u32 i : trOrder) {
			const PolyParam& pp = list[i];
			PolyCB pc;
			DS ds;
			int cull;
			polyState(pp, pc, ds, cull);
			if (autosort)
				ds.depthFunc = D3D11_COMPARISON_GREATER_EQUAL;
			ds.depthWrite = false;
			setDS(ds);
			dc->RSSetState(raster[cull]);
			setBlend(0x100 | (pp.tsp.SrcInstr & 7) | ((pp.tsp.DstInstr & 7) << 3));
			setPoly(pc);
			drawPoly(pp);
		}
		setBlend(0);
	}

	void bindTarget(bool uavs)
	{
		if (uavs) {
			ID3D11UnorderedAccessView *u[3] = { nodeUav, counterUav, headUav };
			dc->OMSetRenderTargetsAndUnorderedAccessViews(1, &cur->color.rtv, cur->dsv, 1, 3, u, nullptr);
		}
		else
			dc->OMSetRenderTargets(1, &cur->color.rtv, cur->dsv);
	}

	void drawTranslucent(u32 first, u32 count, const std::vector<ModifierVolumeParam>& mvList, u32 mvFirst, u32 mvCount)
	{
		clearHeads();
		bindTarget(true);
		bindScene();
		dc->PSSetShader(psTranslucent, nullptr, 0);
		setBlend(1);
		drawList(ctx->global_param_tr, first, count, true);
		if (mvCount > 0 && !ctx->modtrig.empty())
			drawTranslucentModifierVolumes(mvList, mvFirst, mvCount);
		setBlend(0);
		bindTarget(false);
		bindScene();
		pendingTranslucent = true;
	}

	void drawTranslucentModifierVolumes(const std::vector<ModifierVolumeParam>& list, u32 first, u32 count)
	{
		baseClipping();
		bindModvol();
		dc->PSSetShader(psTrModvol, nullptr, 0);
		DS s;
		s.depth = false;
		s.depthWrite = false;
		setDS(s);
		int groupStart = -1;
		// each draw sees the previous one's results (Direct3D 11 orders unordered access between draws)
		auto draw = [&](u32 vfirst, u32 vcount, int mode, int cull) {
			PolyCB pc {};
			pc.blendMode = (u32)mode;
			if (config::NativeDepthInterpolation) pc.flags = 1u << 15;
			setPoly(pc);
			dc->RSSetState(raster[cull]);
			dc->Draw(vcount * 3, vfirst * 3);
		};
		for (u32 i = first; i < first + count && i < list.size(); i++) {
			const ModifierVolumeParam& mv = list[i];
			if (mv.count == 0 || mv.first + mv.count > ctx->modtrig.size())
				continue;
			if (groupStart < 0)
				groupStart = mv.first;
			const u32 mode = mv.isp.DepthMode;
			draw(mv.first, mv.count, ppOr(mv) ? 1 : 0, mvCull(mv));
			if (mode == 1 || mode == 2) {
				draw(groupStart, mv.first + mv.count - groupStart, mode == 1 ? 2 : 3, 0);
				groupStart = -1;
			}
		}
	}

	void setFrameConstants()
	{
		FrameCB f {};
		memcpy(f.ndcMat, &view.ndc()[0][0], sizeof(f.ndcMat));
		FOG_COL_RAM.getRGBColor(f.fogColRam);
		FOG_COL_VERT.getRGBColor(f.fogColVert);
		ctx->fog_clamp_min.getRGBAColor(f.fogClampMin);
		ctx->fog_clamp_max.getRGBAColor(f.fogClampMax);
		f.invMaxZ = 1.f / maxZ();
		f.fogDensity = FOG_DENSITY.get();
		f.shadeScale = FPU_SHAD_SCALE.scale_factor / 256.f;
		f.maxNodes = maxNodes;
		memcpy(f.fogTable, fogTable, sizeof(fogTable));
		setCB(frameCB, f);
	}

	void bindCommon()
	{
		ID3D11Buffer *cbs[3] = { frameCB, polyCB, quadCB };
		dc->VSSetConstantBuffers(0, 3, cbs);
		dc->PSSetConstantBuffers(0, 3, cbs);
		dc->PSSetShaderResources(1, 1, &palTex.srv);
		lastPolyValid = false;
	}

	// the frame's lists into the target
	void drawScene(Target& t)
	{
		cur = &t;
		targetW = t.w; targetH = t.h;
		const float bc[4] = { ctx->isRTT ? 0.f : VO_BORDER_COL.red(), ctx->isRTT ? 0.f : VO_BORDER_COL.green(),
			ctx->isRTT ? 0.f : VO_BORDER_COL.blue(), 1.f };
		dc->ClearRenderTargetView(t.color.rtv, bc);
		if (t.dsv) dc->ClearDepthStencilView(t.dsv, D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 0.f, 0);
		bindTarget(false);
		D3D11_VIEWPORT vp { 0.f, 0.f, (float)targetW, (float)targetH, 0.f, 1.f };
		dc->RSSetViewports(1, &vp);
		baseScissor = view.baseScissor();
		baseScissorOn = ctx->isRTT || baseScissor.origin.x != 0 || baseScissor.origin.y != 0
				|| baseScissor.size.x < targetW || baseScissor.size.y < targetH;
		baseClipping();
		bindCommon();
		bindScene();
		setBlend(0);

		u32 op = 0, mvo = 0, tr = 0, mvoTr = 0;
		for (const RenderPass& pass : ctx->render_passes) {
			// opaque (punch-through is not used by the game: drawn as opaque if present)
			bindScene();
			dc->PSSetShader(psOpaque, nullptr, 0);
			drawList(ctx->global_param_op, op, pass.op_count - op, false);
			drawList(ctx->global_param_pt, 0, ctx->global_param_pt.size(), false);
			drawModifierVolumes(mvo, pass.mvo_count - mvo);
			if (pass.tr_count > tr && config::PerStripSorting)
				drawTranslucentFast(tr, pass.tr_count - tr, pass.autosort);
			else if (pass.tr_count > tr) {
				// translucent modifier volumes: the opaque list's when shared, else their own
				const bool shared = pass.mv_op_tr_shared;
				drawTranslucent(tr, pass.tr_count - tr,
						shared ? ctx->global_param_mvo : ctx->global_param_mvo_tr,
						shared ? mvo : mvoTr, shared ? pass.mvo_count - mvo : pass.mvo_tr_count - mvoTr);
			}
			op = pass.op_count; mvo = pass.mvo_count; tr = pass.tr_count; mvoTr = pass.mvo_tr_count;
			if (pass.z_clear && t.dsv)
				dc->ClearDepthStencilView(t.dsv, D3D11_CLEAR_DEPTH, 0.f, 0);
		}
	}

	// target colour + translucent layers -> dst (same size, same orientation)
	void resolve(Target& t, Tex& dst)
	{
		if (!pendingTranslucent && config::PerStripSorting) {	// fast mode: nothing to sort, a plain copy
			dc->OMSetRenderTargets(0, nullptr, nullptr);
			dc->CopyResource(dst.tex, t.color.tex);
			return;
		}
		if (!pendingTranslucent)
			clearHeads();
		ID3D11UnorderedAccessView *u[3] = { nodeUav, counterUav, headUav };
		dc->OMSetRenderTargetsAndUnorderedAccessViews(1, &dst.rtv, nullptr, 1, 3, u, nullptr);
		D3D11_VIEWPORT vp { 0.f, 0.f, (float)dst.w, (float)dst.h, 0.f, 1.f };
		dc->RSSetViewports(1, &vp);
		targetW = dst.w; targetH = dst.h;
		scissor(nullptr);
		DS s;
		s.depth = false;
		s.depthWrite = false;
		setDS(s);
		dc->RSSetState(raster[0]);
		setBlend(0);
		dc->PSSetShaderResources(2, 1, &t.color.srv);
		bindFull();
		dc->PSSetShader(psResolve, nullptr, 0);
		dc->Draw(3, 0);
		ID3D11ShaderResourceView *none = nullptr;
		dc->PSSetShaderResources(2, 1, &none);
		dc->OMSetRenderTargets(0, nullptr, nullptr);
		pendingTranslucent = false;
	}

	void ensureOutput(int w, int h)
	{
		// exactly the picture's size: the program's filtering clamps at its edges
		if (output.tex && output.w == w && output.h == h)
			return;
		createTex(output, w, h, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE);
	}

public:
	ID3D11ShaderResourceView *frame(u32 *iw, u32 *ih, u32 *w, u32 *h)
	{
		*iw = output.w; *ih = output.h; *w = outW; *h = outH;
		return outW ? output.srv : nullptr;
	}

	bool Init() override
	{
		if (host == nullptr || !compileAll())
			return false;
		dev = host->device;
		dc = host->context;
		auto vs = [&](const std::string& c, ID3D11VertexShader *&s) { return SUCCEEDED(dev->CreateVertexShader(c.data(), c.size(), nullptr, &s)); };
		auto ps = [&](const std::string& c, ID3D11PixelShader *&s) { return SUCCEEDED(dev->CreatePixelShader(c.data(), c.size(), nullptr, &s)); };
		if (!vs(code.vsScene, vsScene) || !vs(code.vsModvol, vsModvol) || !vs(code.vsFull, vsFull)
				|| !ps(code.psOpaque, psOpaque) || !ps(code.psTransFast, psTransFast) || !ps(code.psTranslucent, psTranslucent)
				|| !ps(code.psTrModvol, psTrModvol) || !ps(code.psResolve, psResolve) || !ps(code.psColor, psColor)) {
			ERROR_LOG(RENDERER, "VNBA D3D11: cannot create the shaders");
			return false;
		}
		const D3D11_INPUT_ELEMENT_DESC scene[4] = {
			{ "POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, (UINT)offsetof(Vertex, x), D3D11_INPUT_PER_VERTEX_DATA, 0 },
			{ "COLOR", 0, DXGI_FORMAT_R8G8B8A8_UNORM, 0, (UINT)offsetof(Vertex, col), D3D11_INPUT_PER_VERTEX_DATA, 0 },
			{ "COLOR", 1, DXGI_FORMAT_R8G8B8A8_UNORM, 0, (UINT)offsetof(Vertex, spc), D3D11_INPUT_PER_VERTEX_DATA, 0 },
			{ "TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, (UINT)offsetof(Vertex, u), D3D11_INPUT_PER_VERTEX_DATA, 0 },
		};
		const D3D11_INPUT_ELEMENT_DESC mv[1] = { { "POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0 } };
		if (FAILED(dev->CreateInputLayout(scene, 4, code.vsScene.data(), code.vsScene.size(), &sceneLayout))
				|| FAILED(dev->CreateInputLayout(mv, 1, code.vsModvol.data(), code.vsModvol.size(), &modvolLayout))) {
			ERROR_LOG(RENDERER, "VNBA D3D11: cannot create the input layouts");
			return false;
		}
		frameCB = makeCB(sizeof(FrameCB));
		polyCB = makeCB(sizeof(PolyCB));
		quadCB = makeCB(16);
		for (int i = 0; i < 3; i++) {
			D3D11_RASTERIZER_DESC r {};
			r.FillMode = D3D11_FILL_SOLID;
			r.CullMode = i == 0 ? D3D11_CULL_NONE : i == 1 ? D3D11_CULL_BACK : D3D11_CULL_FRONT;
			r.FrontCounterClockwise = FALSE;	// = OpenGL's counter-clockwise (same window numbers, y down)
			r.DepthClipEnable = FALSE;		// no near/far clipping, like the hardware
			r.ScissorEnable = TRUE;
			dev->CreateRasterizerState(&r, &raster[i]);
		}
		UINT support = 0;
		fmt565 = SUCCEEDED(dev->CheckFormatSupport(DXGI_FORMAT_B5G6R5_UNORM, &support)) && (support & D3D11_FORMAT_SUPPORT_SHADER_SAMPLE);
		createTex(palTex, 1024, 1, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_SHADER_RESOURCE);
		const u32 black = 0;
		D3D11_SUBRESOURCE_DATA dd { &black, 4, 0 };
		createTex(dummy, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_SHADER_RESOURCE, &dd);
		cache.upload = [this](vnba::Texture& t, const vnba::Decoded& d) { uploadTexture(t, d); };
		cache.release = [this](vnba::Texture& t) { releaseTex(t); };
		updatePalette = true;
		updateFogTable = true;
		vnba_renderer_per_pixel = true;
		NOTICE_LOG(RENDERER, "VNBA renderer (Direct3D 11)");
		return true;
	}

	void Term() override
	{
		vnba_renderer_per_pixel = false;
		cache.clear();
		if (dc) dc->ClearState();
		for (Tex& t : texSlots) t.free();
		texSlots.clear();
		freeTexSlots.clear();
		palTex.free(); output.free(); dummy.free(); rttRead.free(); release(rttStaging);
		for (Target *t : { &main, &rtt }) { t->color.free(); release(t->dsv); release(t->depth); t->w = t->h = 0; }
		release(headUav); release(headTex); release(nodeUav); release(nodeBuf); release(counterUav); release(counterBuf);
		release(vbuf); release(ibuf); release(mvbuf);
		release(frameCB); release(polyCB); release(quadCB);
		for (auto& r : raster) release(r);
		for (auto& s : dsStates) release(s.second);
		for (auto& s : blendStates) release(s.second);
		for (auto& s : samplers) release(s.second);
		dsStates.clear(); blendStates.clear(); samplers.clear();
		release(sceneLayout); release(modvolLayout);
		release(vsScene); release(vsModvol); release(vsFull);
		release(psOpaque); release(psTransFast); release(psTranslucent); release(psTrModvol); release(psResolve); release(psColor);
		outW = outH = 0;
		if (active == this) active = nullptr;
	}

	void Process(TA_context *taCtx) override
	{
		if (resetTextureCache) {
			cache.clear();
			resetTextureCache = false;
		}
		cache.newFrame();
		ctx = &taCtx->rend;
		const vnba::TextureGetter getTex = [this](TSP tsp, TCW tcw, int area) { return GetTexture(tsp, tcw, area); };
		vnba::taParse(taCtx, getTex);
	}

	BaseTextureCacheData *GetTexture(TSP tsp, TCW tcw, int area) override
	{
		return reinterpret_cast<BaseTextureCacheData *>(cache.get(tsp, tcw, area));
	}

	bool Render() override
	{
		if (!ctx || !dc)
			return false;
		const bool isRtt = ctx->isRTT;
		const int w = ctx->framebufferWidth, h = ctx->framebufferHeight;
		if (w <= 0 || h <= 0)
			return false;
		dc->ClearState();	// the program's presentation shares the context
		updateTables();
		view.calc(ctx, w, h);
		Target& t = isRtt ? rtt : main;
		ensureTarget(t, w, h);
		ensureABuffer(w, h);
		if (!t.color.rtv || !t.dsv)
			return false;
		uploadGeometry();
		setFrameConstants();
		drawScene(t);

		if (isRtt && config::RenderToTextureBuffer) {
			// the game reads its render to texture back: the picture goes into VRAM
			if (!rttRead.tex || rttRead.w != w || rttRead.h != h) {
				createTex(rttRead, w, h, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE);
				release(rttStaging);
				D3D11_TEXTURE2D_DESC td {};
				td.Width = w; td.Height = h; td.MipLevels = 1; td.ArraySize = 1;
				td.Format = DXGI_FORMAT_R8G8B8A8_UNORM; td.SampleDesc.Count = 1;
				td.Usage = D3D11_USAGE_STAGING; td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
				dev->CreateTexture2D(&td, nullptr, &rttStaging);
			}
			if (rttRead.tex && rttStaging) {
				resolve(t, rttRead);
				dc->CopyResource(rttStaging, rttRead.tex);
				D3D11_MAPPED_SUBRESOURCE m;
				if (SUCCEEDED(dc->Map(rttStaging, 0, D3D11_MAP_READ, 0, &m))) {
					rttPixels.resize((size_t)w * h);
					for (int y = 0; y < h; y++)
						memcpy(&rttPixels[(size_t)y * w], (const u8 *)m.pData + (size_t)y * m.RowPitch, (size_t)w * 4);
					dc->Unmap(rttStaging, 0);
					vnba::writeRenderToVram(*ctx, rttPixels.data(), w, h);
				}
			}
		}
		else if (isRtt) {
			// the picture stays on the GPU as the texture at the destination address
			int pw, ph;
			vnba::pvrFramebufferSize(*ctx, pw, ph);
			const u32 addr = ctx->fb_W_SOF1 & VRAM_MASK;
			vnba::Texture *tex = cache.getRTT(addr, ctx->fb_W_CTRL.fb_packmode, pw, ph);
			releaseTex(*tex);
			Tex im;
			if (createTex(im, w, h, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE)) {
				resolve(t, im);
				tex->gpuId = newTexSlot(im);
			}
			tex->width = w;
			tex->height = h;
		}
		else {
			ensureOutput(w, h);
			resolve(t, output);
			outW = w; outH = h;
			frameRendered = true;
		}
		dc->ClearState();
		cache.cleanup();
		return !isRtt;
	}

	void RenderFramebuffer(const FramebufferInfo& info) override
	{
		// the game drew the picture directly into the frame buffer (boot screens): show it
		if (!dc)
			return;
		std::vector<u32> pixels;
		int w, h;
		vnba::readFramebuffer(info, pixels, w, h);
		if (w <= 0 || h <= 0)
			return;
		ensureOutput(w, h);
		if (!output.tex)
			return;
		if (info.fb_r_ctrl.fb_enable == 0 || info.vo_control.blank_video == 1) {
			const float c[4] = { info.vo_border_col.red(), info.vo_border_col.green(), info.vo_border_col.blue(), 1.f };
			dc->ClearRenderTargetView(output.rtv, c);
		}
		else
			dc->UpdateSubresource(output.tex, 0, nullptr, pixels.data(), w * 4, 0);
		outW = w; outH = h;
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

bool vnba_use_d3d11() { return host != nullptr; }

Renderer *rend_VnbaD3D11()
{
	active = new VnbaD3D11Renderer();
	return active;
}

extern "C" void vnba_d3d11_set_host(const VnbaD3D11Host *h)
{
	host = h;
	if (!h) codeReady = false;
}

extern "C" bool vnba_d3d11_prepare(char *error, int errorSize)
{
	if (compileAll())
		return true;
	if (error && errorSize > 0)
		snprintf(error, errorSize, "%s", codeError.c_str());
	return false;
}

extern "C" ID3D11ShaderResourceView *vnba_d3d11_frame(uint32_t *imageW, uint32_t *imageH, uint32_t *w, uint32_t *h)
{
	*imageW = *imageH = *w = *h = 0;
	return active ? active->frame(imageW, imageH, w, h) : nullptr;
}

#else	// not Windows: no Direct3D

class Renderer;
bool vnba_use_d3d11() { return false; }
Renderer *rend_VnbaD3D11() { return nullptr; }

#endif
