// NAOMI recompilation base: a board with an engine of its own, kept in the game's repository (Star
// Wars Racer Arcade: Sega Hikaru). The game's profile points to one of these tables
// (Profile::machine) and the program drives it instead of the runtime, through the same libretro
// calls: the window, the menus, the controls, the sound, the save states and the updater are the
// base's. The picture goes where the runtime leaves its own: the framebuffer of
// SET_HW_RENDER (OpenGL), or a view on the program's device (Vulkan, Direct3D 11).
#pragma once
#include "libretro.h"
#include <cstddef>
#include <cstdint>

struct VnbaVkHost;
struct VnbaD3D11Host;

namespace vnba::game {

struct Machine
{
	// ---- libretro (retro_<name>) ----
	void (*set_environment)(retro_environment_t);
	void (*set_video_refresh)(retro_video_refresh_t);
	void (*set_audio_sample_batch)(retro_audio_sample_batch_t);
	void (*set_input_state)(retro_input_state_t);	// controls 0-31 by id (not only the 16 of a joypad)
	bool (*load_game)(const retro_game_info *);
	void (*unload_game)();
	void (*run)();			// with VNBA_GENERATE set: writes the recompiled code there and ends the process
	void (*reset)();
	void (*get_system_av_info)(retro_system_av_info *);
	size_t (*serialize_size)();
	bool (*serialize)(void *, size_t);
	bool (*unserialize)(const void *, size_t);
	size_t (*block_count)();	// blocks of the game module (0: the builder has not been run)
	const char *(*load_error)(bool es);	// why load_game failed

	// ---- graphics options other than OpenGL (null: OpenGL only) ----
	// see vnba/render/vnba_vk_api.h and vnba_d3d11_api.h: the same contract as the runtime's renderers
	void (*vk_set_host)(const VnbaVkHost *);
	void *(*vk_frame)(uint32_t *imageW, uint32_t *imageH, uint32_t *w, uint32_t *h);		// VkImageView
	void (*d3d11_set_host)(const VnbaD3D11Host *);
	bool (*d3d11_prepare)(char *error, int errorSize);
	void *(*d3d11_frame)(uint32_t *imageW, uint32_t *imageH, uint32_t *w, uint32_t *h);	// ID3D11ShaderResourceView
};

} // namespace vnba::game
