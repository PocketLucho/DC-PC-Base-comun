// NAOMI recompilation base: the program's Direct3D 11 presentation (graphics option "DirectX 11",
// Windows only). Creates the device and the swap chain for the window, gives the device to the
// renderer (vnba_d3d11_set_host) and draws each frame as the Vulkan presentation does: the game
// picture (copy or FXAA), the menus on top (the same Frame description, vk_present.h).
#pragma once
#include "vk_present.h"
#include <SDL.h>
#include <string>

namespace d3dp {

using Frame = vkp::Frame;

// window: an SDL window without an OpenGL or Vulkan surface. False (with a reason) if Direct3D 11
// (feature level 11_0) or the shader compiler is not usable: the program then uses OpenGL.
bool init(SDL_Window *window, bool vsync, std::string& error);
void setVsync(bool on);
void present(const Frame& f);
void shutdown();
std::string deviceName();
// the drawable size in pixels
void drawableSize(int *w, int *h);

} // namespace d3dp
