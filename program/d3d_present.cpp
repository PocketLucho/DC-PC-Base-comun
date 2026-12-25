// NAOMI recompilation base: the program's Direct3D 11 presentation (see d3d_present.h).
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "d3d_present.h"
#include "vnba/render/vnba_d3d11_api.h"
#include "vnba/game/vnba_game.h"
#include "vnba/game/vnba_machine.h"
#include <SDL_syswm.h>
#include <windows.h>
#include <d3d11.h>
#include <dxgi1_5.h>
#include <d3dcompiler.h>
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <vector>

namespace d3dp {
namespace {

SDL_Window *win;
HWND hwnd;
HMODULE d3d11Dll, compilerDll;
ID3D11Device *dev;
ID3D11DeviceContext *dc;
IDXGISwapChain *swap;
ID3D11RenderTargetView *rtv;
UINT bufW, bufH, swapFlags;
bool flipModel, tearing, vsyncOn = true;
VnbaD3D11Host hostInfo {};
// the renderer that uses the device: the runtime's, or the one of the game's own board
void setHost(const VnbaD3D11Host *h)
{
	if (const vnba::game::Machine *m = vnba::game::profile().machine) m->d3d11_set_host(h);
	else vnba_d3d11_set_host(h);
}
bool prepare(char *error, int size)
{
	const vnba::game::Machine *m = vnba::game::profile().machine;
	return m ? m->d3d11_prepare(error, size) : vnba_d3d11_prepare(error, size);
}
std::string gpuName;

ID3D11VertexShader *vsQuad;
ID3D11PixelShader *psCopy, *psFxaa, *psColor;
ID3D11Buffer *quadCB;
ID3D11SamplerState *linearSampler;
ID3D11BlendState *alphaBlend;
ID3D11RasterizerState *raster;
ID3D11Texture2D *shotTex;
UINT shotW, shotH;

struct Canvas {
	ID3D11Texture2D *tex = nullptr;
	ID3D11ShaderResourceView *srv = nullptr;
	int w = 0, h = 0;
	bool ready = false;
};
Canvas menuC, osdC;

template<typename T> void release(T *&p) { if (p) { p->Release(); p = nullptr; } }

const char *kHlsl = R"(
cbuffer Quad : register(b0) { float4 dst; float4 src; float4 col; float2 texel; float2 pad; };
Texture2D img : register(t0);
SamplerState smp : register(s0);
struct VO { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
// a rectangle: dst = x0 y0 x1 y1 (NDC, y up), src = u0 v0 u1 v1
VO vsQuad(uint id : SV_VertexID)
{
	float2 t = float2(id & 1, id >> 1);
	VO o;
	o.pos = float4(lerp(dst.xy, dst.zw, t), 0.0, 1.0);
	o.uv = lerp(src.xy, src.zw, t);
	return o;
}
float4 psCopy(VO i) : SV_Target { return img.Sample(smp, i.uv); }
float4 psColor(VO i) : SV_Target { return col; }
// FXAA 3.11 (quality preset ~12), as the OpenGL and Vulkan presentations. Row 0 at the top.
float lum(float3 c) { return dot(c, float3(0.299, 0.587, 0.114)); }
float4 psFxaa(VO i) : SV_Target
{
	float2 uv = i.uv;
	float3 rgbM = img.Sample(smp, uv).rgb;
	float lM = lum(rgbM);
	float lN = lum(img.Sample(smp, uv, int2(0, -1)).rgb), lS = lum(img.Sample(smp, uv, int2(0, 1)).rgb);
	float lE = lum(img.Sample(smp, uv, int2(1, 0)).rgb), lW = lum(img.Sample(smp, uv, int2(-1, 0)).rgb);
	float lMin = min(lM, min(min(lN, lS), min(lE, lW))), lMax = max(lM, max(max(lN, lS), max(lE, lW)));
	float range = lMax - lMin;
	if (range < max(0.0312, lMax * 0.125))
		return float4(rgbM, 1.0);
	float lNW = lum(img.Sample(smp, uv, int2(-1, -1)).rgb), lNE = lum(img.Sample(smp, uv, int2(1, -1)).rgb);
	float lSW = lum(img.Sample(smp, uv, int2(-1, 1)).rgb), lSE = lum(img.Sample(smp, uv, int2(1, 1)).rgb);
	float2 dir = float2(-((lNW + lNE) - (lSW + lSE)), ((lNW + lSW) - (lNE + lSE)));
	dir.y = -dir.y;	// texture rows go down
	float reduce = max((lNW + lNE + lSW + lSE) * 0.03125, 1.0 / 128.0);
	float rcp = 1.0 / (min(abs(dir.x), abs(dir.y)) + reduce);
	dir = clamp(dir * rcp, -8.0, 8.0) * texel;
	float3 a = 0.5 * (img.Sample(smp, uv + dir * (1.0 / 3.0 - 0.5)).rgb + img.Sample(smp, uv + dir * (2.0 / 3.0 - 0.5)).rgb);
	float3 b = a * 0.5 + 0.25 * (img.Sample(smp, uv - dir * 0.5).rgb + img.Sample(smp, uv + dir * 0.5).rgb);
	float lB = lum(b);
	return float4((lB < lMin || lB > lMax) ? a : b, 1.0);
}
)";

bool compileShader(const char *entry, const char *target, std::vector<char>& out, std::string& error)
{
	ID3DBlob *blob = nullptr, *err = nullptr;
	const HRESULT hr = hostInfo.compile(kHlsl, strlen(kHlsl), "present", nullptr, nullptr, entry, target, D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &blob, &err);
	if (FAILED(hr) || !blob) {
		error = std::string(entry) + ": " + (err ? std::string((const char *)err->GetBufferPointer(), err->GetBufferSize()) : "compile failed");
		release(err); release(blob);
		return false;
	}
	out.assign((const char *)blob->GetBufferPointer(), (const char *)blob->GetBufferPointer() + blob->GetBufferSize());
	release(err); release(blob);
	return true;
}

void clientSize(UINT& w, UINT& h)
{
	RECT r {};
	GetClientRect(hwnd, &r);
	w = (UINT)std::max<LONG>(r.right - r.left, 0);
	h = (UINT)std::max<LONG>(r.bottom - r.top, 0);
}

bool makeTarget()
{
	release(rtv);
	ID3D11Texture2D *back = nullptr;
	if (FAILED(swap->GetBuffer(0, __uuidof(ID3D11Texture2D), (void **)&back)) || !back)
		return false;
	dev->CreateRenderTargetView(back, nullptr, &rtv);
	D3D11_TEXTURE2D_DESC d;
	back->GetDesc(&d);
	bufW = d.Width; bufH = d.Height;
	back->Release();
	return rtv != nullptr;
}

bool createSwapChain(std::string& error)
{
	IDXGIDevice *xdev = nullptr;
	IDXGIAdapter *adapter = nullptr;
	IDXGIFactory1 *factory = nullptr;
	dev->QueryInterface(__uuidof(IDXGIDevice), (void **)&xdev);
	if (xdev) xdev->GetAdapter(&adapter);
	if (adapter) {
		adapter->GetParent(__uuidof(IDXGIFactory1), (void **)&factory);
		DXGI_ADAPTER_DESC ad;
		if (SUCCEEDED(adapter->GetDesc(&ad))) {
			char name[256];
			WideCharToMultiByte(CP_UTF8, 0, ad.Description, -1, name, sizeof(name), nullptr, nullptr);
			gpuName = name;
		}
	}
	release(xdev);
	release(adapter);
	if (!factory) { error = "no DXGI factory"; return false; }
	UINT w, h;
	clientSize(w, h);
	w = std::max(w, 1u); h = std::max(h, 1u);
	// the flip model (Windows 10), with tearing allowed when the system supports it (vsync off)
	IDXGIFactory2 *f2 = nullptr;
	factory->QueryInterface(__uuidof(IDXGIFactory2), (void **)&f2);
	if (f2) {
		// Windows 10: unlocked frame rate with the flip model
		IDXGIFactory5 *f5 = nullptr;
		BOOL allow = FALSE;
		if (SUCCEEDED(factory->QueryInterface(__uuidof(IDXGIFactory5), (void **)&f5)) && f5) {
			if (FAILED(f5->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &allow, sizeof(allow))))
				allow = FALSE;
			f5->Release();
		}
		tearing = allow != FALSE;
		DXGI_SWAP_CHAIN_DESC1 d {};
		d.Width = w; d.Height = h;
		d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		d.SampleDesc.Count = 1;
		d.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
		d.BufferCount = 2;
		d.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
		d.Scaling = DXGI_SCALING_STRETCH;
		d.AlphaMode = DXGI_ALPHA_MODE_UNSPECIFIED;
		d.Flags = tearing ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0;
		IDXGISwapChain1 *s1 = nullptr;
		if (SUCCEEDED(f2->CreateSwapChainForHwnd(dev, hwnd, &d, nullptr, nullptr, &s1)) && s1) {
			swap = s1;
			flipModel = true;
			swapFlags = d.Flags;
		}
		f2->Release();
	}
	if (!swap) {	// older Windows: the blit model
		tearing = false;
		DXGI_SWAP_CHAIN_DESC d {};
		d.BufferDesc.Width = w; d.BufferDesc.Height = h;
		d.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		d.SampleDesc.Count = 1;
		d.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
		d.BufferCount = 1;
		d.OutputWindow = hwnd;
		d.Windowed = TRUE;
		d.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
		if (FAILED(factory->CreateSwapChain(dev, &d, &swap)))
			swap = nullptr;
		swapFlags = 0;
	}
	// the program switches full screen itself (SDL): no Alt+Enter from DXGI
	if (swap) factory->MakeWindowAssociation(hwnd, DXGI_MWA_NO_ALT_ENTER);
	factory->Release();
	if (!swap) { error = "swap chain creation failed"; return false; }
	return makeTarget();
}

void ensureCanvas(Canvas& c, const uint32_t *px, int w, int h)
{
	if (!px || w <= 0 || h <= 0)
		return;
	if (!c.tex || c.w != w || c.h != h) {
		release(c.srv); release(c.tex);
		D3D11_TEXTURE2D_DESC td {};
		td.Width = w; td.Height = h; td.MipLevels = 1; td.ArraySize = 1;
		td.Format = DXGI_FORMAT_R8G8B8A8_UNORM; td.SampleDesc.Count = 1; td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
		if (FAILED(dev->CreateTexture2D(&td, nullptr, &c.tex)))
			return;
		dev->CreateShaderResourceView(c.tex, nullptr, &c.srv);
		c.w = w; c.h = h;
	}
	dc->UpdateSubresource(c.tex, 0, nullptr, px, w * 4, 0);
	c.ready = true;
}

struct QuadCB { float dst[4], src[4], col[4], texel[2], pad[2]; };

void quad(const float r[4], float u0, float v0, float u1, float v1, const float col[4], float tx = 0, float ty = 0)
{
	QuadCB q {};
	memcpy(q.dst, r, sizeof(q.dst));
	q.src[0] = u0; q.src[1] = v0; q.src[2] = u1; q.src[3] = v1;
	if (col) memcpy(q.col, col, sizeof(q.col));
	q.texel[0] = tx; q.texel[1] = ty;
	D3D11_MAPPED_SUBRESOURCE m;
	if (SUCCEEDED(dc->Map(quadCB, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
		memcpy(m.pData, &q, sizeof(q));
		dc->Unmap(quadCB, 0);
	}
	dc->Draw(4, 0);
}

void screenshot(const std::string& file)
{
	ID3D11Texture2D *back = nullptr;
	if (FAILED(swap->GetBuffer(0, __uuidof(ID3D11Texture2D), (void **)&back)) || !back)
		return;
	if (!shotTex || shotW != bufW || shotH != bufH) {
		release(shotTex);
		D3D11_TEXTURE2D_DESC td {};
		td.Width = bufW; td.Height = bufH; td.MipLevels = 1; td.ArraySize = 1;
		td.Format = DXGI_FORMAT_R8G8B8A8_UNORM; td.SampleDesc.Count = 1;
		td.Usage = D3D11_USAGE_STAGING; td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
		dev->CreateTexture2D(&td, nullptr, &shotTex);
		shotW = bufW; shotH = bufH;
	}
	if (shotTex) {
		dc->CopyResource(shotTex, back);
		D3D11_MAPPED_SUBRESOURCE m;
		if (SUCCEEDED(dc->Map(shotTex, 0, D3D11_MAP_READ, 0, &m))) {
			FILE *fp = fopen(file.c_str(), "wb");
			if (fp) {
				fprintf(fp, "P6\n%u %u\n255\n", shotW, shotH);
				std::vector<uint8_t> row(shotW * 3);
				for (UINT y = 0; y < shotH; y++) {
					const uint8_t *p = (const uint8_t *)m.pData + (size_t)y * m.RowPitch;
					for (UINT x = 0; x < shotW; x++) {
						row[x * 3] = p[x * 4]; row[x * 3 + 1] = p[x * 4 + 1]; row[x * 3 + 2] = p[x * 4 + 2];
					}
					fwrite(row.data(), 1, row.size(), fp);
				}
				fclose(fp);
			}
			dc->Unmap(shotTex, 0);
		}
	}
	back->Release();
}

} // namespace

bool init(SDL_Window *window, bool vsync, std::string& error)
{
	win = window;
	vsyncOn = vsync;
	SDL_SysWMinfo wm;
	SDL_VERSION(&wm.version);
	if (!SDL_GetWindowWMInfo(window, &wm) || wm.subsystem != SDL_SYSWM_WINDOWS) { error = "no window handle"; return false; }
	hwnd = wm.info.win.window;

	compilerDll = LoadLibraryA("d3dcompiler_47.dll");
	if (!compilerDll) { error = "d3dcompiler_47.dll not found"; return false; }
	hostInfo.compile = (VnbaD3DCompile)(void *)GetProcAddress(compilerDll, "D3DCompile");
	d3d11Dll = LoadLibraryA("d3d11.dll");
	auto create = d3d11Dll ? (PFN_D3D11_CREATE_DEVICE)(void *)GetProcAddress(d3d11Dll, "D3D11CreateDevice") : nullptr;
	if (!create || !hostInfo.compile) { error = "Direct3D 11 not available"; return false; }

	UINT flags = 0;
	if (getenv("VNBA_D3D_DEBUG")) flags |= D3D11_CREATE_DEVICE_DEBUG;
	const D3D_FEATURE_LEVEL levels[2] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
	D3D_FEATURE_LEVEL got = D3D_FEATURE_LEVEL_11_0;
	HRESULT hr = create(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags, levels, 2, D3D11_SDK_VERSION, &dev, &got, &dc);
	if (hr == E_INVALIDARG)	// Windows 7 without the platform update: no 11_1
		hr = create(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags, levels + 1, 1, D3D11_SDK_VERSION, &dev, &got, &dc);
	if (FAILED(hr) || !dev) {
		char b[64];
		snprintf(b, sizeof(b), "no Direct3D 11 GPU (0x%08lx)", (unsigned long)hr);
		error = b;
		return false;
	}
	hostInfo.device = dev;
	hostInfo.context = dc;
	hostInfo.level = got;
	if (!createSwapChain(error))
		return false;

	// the renderer's shaders first: if they cannot be built, OpenGL is used instead
	setHost(&hostInfo);
	char why[2048] = "";
	if (!prepare(why, sizeof(why))) {
		error = std::string("shaders: ") + why;
		setHost(nullptr);
		return false;
	}
	std::vector<char> vs, ps1, ps2, ps3;
	if (!compileShader("vsQuad", "vs_5_0", vs, error) || !compileShader("psCopy", "ps_5_0", ps1, error)
			|| !compileShader("psFxaa", "ps_5_0", ps2, error) || !compileShader("psColor", "ps_5_0", ps3, error)) {
		setHost(nullptr);
		return false;
	}
	dev->CreateVertexShader(vs.data(), vs.size(), nullptr, &vsQuad);
	dev->CreatePixelShader(ps1.data(), ps1.size(), nullptr, &psCopy);
	dev->CreatePixelShader(ps2.data(), ps2.size(), nullptr, &psFxaa);
	dev->CreatePixelShader(ps3.data(), ps3.size(), nullptr, &psColor);
	D3D11_BUFFER_DESC bd {};
	bd.ByteWidth = sizeof(QuadCB);
	bd.Usage = D3D11_USAGE_DYNAMIC;
	bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
	bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
	dev->CreateBuffer(&bd, nullptr, &quadCB);
	D3D11_SAMPLER_DESC sd {};
	sd.Filter = D3D11_FILTER_MIN_MAG_LINEAR_MIP_POINT;
	sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
	sd.MaxLOD = D3D11_FLOAT32_MAX;
	dev->CreateSamplerState(&sd, &linearSampler);
	D3D11_BLEND_DESC bl {};
	bl.RenderTarget[0].BlendEnable = TRUE;
	bl.RenderTarget[0].SrcBlend = bl.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_SRC_ALPHA;
	bl.RenderTarget[0].DestBlend = bl.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
	bl.RenderTarget[0].BlendOp = bl.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
	bl.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
	dev->CreateBlendState(&bl, &alphaBlend);
	D3D11_RASTERIZER_DESC rd {};
	rd.FillMode = D3D11_FILL_SOLID;
	rd.CullMode = D3D11_CULL_NONE;
	rd.DepthClipEnable = TRUE;
	dev->CreateRasterizerState(&rd, &raster);
	if (!vsQuad || !psCopy || !psFxaa || !psColor || !quadCB || !linearSampler || !alphaBlend || !raster) {
		error = "presentation resources";
		setHost(nullptr);
		return false;
	}
	return true;
}

void setVsync(bool on) { vsyncOn = on; }

std::string deviceName() { return gpuName; }

void drawableSize(int *w, int *h)
{
	UINT cw = 0, ch = 0;
	if (hwnd) clientSize(cw, ch);
	*w = (int)cw; *h = (int)ch;
}

void present(const Frame& f)
{
	if (!dev || !swap)
		return;
	UINT cw, ch;
	clientSize(cw, ch);
	if (cw == 0 || ch == 0)
		return;	// minimised
	if (cw != bufW || ch != bufH) {
		release(rtv);
		dc->ClearState();
		if (FAILED(swap->ResizeBuffers(0, cw, ch, DXGI_FORMAT_UNKNOWN, swapFlags)) || !makeTarget())
			return;
	}
	dc->ClearState();
	dc->OMSetRenderTargets(1, &rtv, nullptr);
	const float black[4] = { 0.f, 0.f, 0.f, 1.f };
	dc->ClearRenderTargetView(rtv, black);
	D3D11_VIEWPORT vp { 0.f, 0.f, (float)bufW, (float)bufH, 0.f, 1.f };
	dc->RSSetViewports(1, &vp);
	dc->RSSetState(raster);
	dc->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
	dc->VSSetShader(vsQuad, nullptr, 0);
	dc->VSSetConstantBuffers(0, 1, &quadCB);
	dc->PSSetConstantBuffers(0, 1, &quadCB);
	dc->PSSetSamplers(0, 1, &linearSampler);

	// the menu canvas and the label, when they changed
	if (f.menu) ensureCanvas(menuC, f.menuPixels, f.menuW, f.menuH);
	if (f.osd) ensureCanvas(osdC, f.osdPixels, f.osdW, f.osdH);

	if (f.game) {
		uint32_t iw, ih, w, h;
		const vnba::game::Machine *m = vnba::game::profile().machine;
		ID3D11ShaderResourceView *v = m ? (ID3D11ShaderResourceView *)m->d3d11_frame(&iw, &ih, &w, &h) : vnba_d3d11_frame(&iw, &ih, &w, &h);
		if (v && iw && ih) {
			dc->OMSetBlendState(nullptr, nullptr, 0xffffffff);
			dc->PSSetShader(f.fxaa ? psFxaa : psCopy, nullptr, 0);
			dc->PSSetShaderResources(0, 1, &v);
			// the picture's row 0 is its top: the top of the rectangle (y1)
			quad(f.gameRect, 0.f, (float)h / ih, (float)w / iw, 0.f, nullptr, 1.f / iw, 1.f / ih);
		}
	}
	dc->OMSetBlendState(alphaBlend, nullptr, 0xffffffff);
	if (f.menu) {
		static const float full[4] = { -1, -1, 1, 1 };
		if (f.darken) {
			const float col[4] = { 0.01f, 0.02f, 0.05f, 0.7f };
			dc->PSSetShader(psColor, nullptr, 0);
			quad(full, 0, 0, 1, 1, col);
		}
		if (menuC.ready) {
			dc->PSSetShader(psCopy, nullptr, 0);
			dc->PSSetShaderResources(0, 1, &menuC.srv);
			quad(full, 0, 1, 1, 0, nullptr);	// canvas rows go top to bottom
			const float col[4] = { f.pulseCol[0], f.pulseCol[1], f.pulseCol[2], f.pulseAlpha };
			dc->PSSetShader(psColor, nullptr, 0);
			quad(f.pulseRect, 0, 0, 1, 1, col);
		}
	}
	if (f.osd && osdC.ready) {
		dc->PSSetShader(psCopy, nullptr, 0);
		dc->PSSetShaderResources(0, 1, &osdC.srv);
		quad(f.osdRect, 0, 1, 1, 0, nullptr);	// rows top to bottom
	}
	if (f.quads > 0) {
		dc->PSSetShader(psColor, nullptr, 0);
		for (int i = 0; i < f.quads && i < 24; i++)
			quad(f.quadRect[i], 0, 0, 1, 1, f.quadCol[i]);
	}
	if (!f.screenshot.empty())
		screenshot(f.screenshot);
	const bool unlocked = !vsyncOn && tearing && flipModel;
	swap->Present(vsyncOn ? 1 : 0, unlocked ? DXGI_PRESENT_ALLOW_TEARING : 0);
	dc->ClearState();
}

void shutdown()
{
	setHost(nullptr);
	release(menuC.srv); release(menuC.tex); menuC = Canvas();
	release(osdC.srv); release(osdC.tex); osdC = Canvas();
	release(shotTex);
	release(vsQuad); release(psCopy); release(psFxaa); release(psColor);
	release(quadCB); release(linearSampler); release(alphaBlend); release(raster);
	release(rtv);
	if (dc) dc->ClearState();
	release(swap);
	release(dc);
	release(dev);
	hwnd = nullptr;
}

} // namespace d3dp

#endif
