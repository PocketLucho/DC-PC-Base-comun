// NAOMI recompilation base: the Direct3D 11 entry points shared by the program and the renderer
// (graphics option "DirectX 11", Windows only).
//
// The program creates the device and the swap chain (program/d3d_present.cpp) and gives the
// device, its immediate context and D3DCompile (d3dcompiler_47.dll, part of Windows) to the
// renderer (vnba_d3d11.cpp). Both use the context on the program's thread: the renderer inside
// retro_run, the presentation after it; each sets all the state it needs.
#pragma once
#ifdef _WIN32
#include <d3d11.h>
#include <cstdint>

typedef HRESULT(WINAPI *VnbaD3DCompile)(LPCVOID data, SIZE_T size, LPCSTR name, const D3D_SHADER_MACRO *defines,
		ID3DInclude *include, LPCSTR entry, LPCSTR target, UINT flags1, UINT flags2, ID3DBlob **code, ID3DBlob **errors);

struct VnbaD3D11Host {
	ID3D11Device *device;
	ID3D11DeviceContext *context;
	D3D_FEATURE_LEVEL level;	// 11_0 or better (unordered access views in pixel shaders)
	VnbaD3DCompile compile;
};

extern "C" {
// called by the program before loading the game; null = OpenGL / Vulkan
void vnba_d3d11_set_host(const VnbaD3D11Host *host);
// compiles the renderer's shaders with the host's compiler (once); false and the reason if they
// cannot be built, so the program can fall back to OpenGL before loading the game
bool vnba_d3d11_prepare(char *error, int errorSize);
// the last picture: view (null if none yet), texture size and the picture's size within it.
// Row 0 is the top of the picture.
ID3D11ShaderResourceView *vnba_d3d11_frame(uint32_t *imageW, uint32_t *imageH, uint32_t *w, uint32_t *h);
}
#endif
