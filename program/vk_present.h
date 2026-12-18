// VIRTUA NBA - RECOMP: the program's Vulkan presentation (graphics option "Vulkan").
// Creates the instance, device and swapchain for the window, gives the device to the renderer
// (vnba_vk_set_host) and draws each frame: the game picture (copy or FXAA), the menus on top.
#pragma once
#include <SDL.h>
#include <cstdint>
#include <string>

namespace vkp {

struct Frame {
	bool game = false;		// draw the game picture
	float gameRect[4];		// x0 y0 x1 y1, OpenGL NDC (y up)
	bool fxaa = false;
	bool menu = false;
	bool darken = false;	// dim the game behind the pause menu
	const uint32_t *menuPixels = nullptr;	// new canvas (RGBA, rows top to bottom), null = unchanged
	int menuW = 0, menuH = 0;
	float pulseRect[4];	// the selected item's highlight, OpenGL NDC
	float pulseAlpha = 0.f;
	float pulseCol[3] = { 1.f, 0.63f, 0.24f };
	bool osd = false;		// a label in a corner (FPS)
	const uint32_t *osdPixels = nullptr;	// new label (RGBA), null = unchanged
	int osdW = 0, osdH = 0;
	float osdRect[4];		// OpenGL NDC
	int quads = 0;			// solid rectangles drawn last (light gun crosshairs)
	float quadRect[24][4];	// OpenGL NDC
	float quadCol[24][4];	// RGBA
	std::string screenshot;	// write the window to this .ppm
};

// window: created with SDL_WINDOW_VULKAN. False (with a reason) if Vulkan 1.3 is not usable.
bool init(SDL_Window *window, bool vsync, std::string& error);
void setVsync(bool on);
void present(const Frame& f);
void shutdown();
std::string deviceName();

} // namespace vkp
