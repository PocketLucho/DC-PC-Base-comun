// VIRTUA NBA - RECOMP: the runtime's entry point, as a libretro core (phase 2, milestone 6).
// Replaces Flycast's shell/libretro (libretro.cpp, option.cpp, audiostream.cpp, oslib.cpp,
// storage.cpp, LogManager.cpp, vmu_xhair.cpp) in the project's runtime.
//
// The program around it is the project's own (vnba/native) or the test host
// (vnba/host/lr_headless.cpp); RetroArch can load it too. What it provides:
//  - the game: a Virtua NBA zip (vnba_loader.cpp), NAOMI BIOS in the data folder;
//  - an OpenGL 4.3 core context for the renderer (vnba_gl.cpp), through libretro-common's glsm;
//  - controls: one NAOMI player per port (joypad: B/A/Y/X = buttons 1-4, R/L = 5/6,
//    R2/L2 = 7/8 with their analog value, SELECT = coin, START, R3 = service, L3 = test if
//    "reicast_allow_service_buttons" is on), read again at each Maple poll;
//  - sound: 44.1 kHz stereo, sent once per frame;
//  - options (the names Flycast used, so the programs' settings still apply):
//      reicast_internal_resolution  WxH (the height counts)
//      reicast_widescreen_hack, reicast_threaded_rendering, reicast_enable_rttb,
//      reicast_enable_dsp, reicast_delay_frame_swapping, reicast_allow_service_buttons
//      reicast_region               Japan / USA / Europe (Export) / Default (Korea)
//      reicast_anisotropic_filtering, reicast_analog_stick_deadzone, reicast_trigger_deadzone
//      reicast_texture_filtering    default / nearest / linear (linear: also what the game draws unfiltered)
//  - save states, the main RAM (cheats), and the AOT module's block count.
// Folders: data = $VNBA_DATA_DIR, or <system>/dc. Backup RAM and EEPROM: <save>/reicast/<zip
// name>.nvmem / .eeprom (or next to the zip when the save folder is the game's).
#include "vnba/game/vnba_game.h"
#include "types.h"
#include "emulator.h"
#include "serialize.h"
#include "cfg/option.h"
#include "hw/maple/maple_cfg.h"
#include "hw/maple/maple_devs.h"
#include "hw/mem/addrspace.h"
#include "hw/pvr/Renderer_if.h"
#include "hw/pvr/pvr_regs.h"
#include "hw/sh4/sh4_mem.h"
#include "hw/sh4/sh4_sched.h"
#include "oslib/oslib.h"
#include "log/Log.h"
#include "vnba_front.h"
#include <libretro.h>
#include <glsm/glsm.h>
#include <cmath>
#include <cstdarg>
#include <cstring>
#include <mutex>
#include <sys/stat.h>
#ifdef _WIN32
#include <direct.h>
#endif

bool vnba_use_vulkan();	// the program gave a Vulkan device (vnba_vk.cpp)
bool vnba_use_d3d11();	// the program gave a Direct3D 11 device (vnba_d3d11.cpp)
// the program owns the graphics device (Vulkan or Direct3D 11): no OpenGL context
static bool programDevice() { return vnba_use_vulkan() || vnba_use_d3d11(); }

namespace {

retro_environment_t environ_cb;
retro_video_refresh_t video_cb;
retro_audio_sample_batch_t audio_batch_cb;
retro_input_poll_t poll_cb;
retro_input_state_t input_cb;
retro_log_printf_t log_cb;

bool supportsBitmasks;
bool firstRun = true;
bool isDupe;					// no new frame this run
bool contextResetting;
std::mutex serializationMutex;

std::string gamePath;
std::string dataFolder;
std::string flashPath;			// backup RAM / EEPROM files, without the extension

int framebufferWidth = 640;
int framebufferHeight = 480;
int maxFramebufferWidth;
int maxFramebufferHeight;
float framebufferAspectRatio = 4.f / 3.f;
double fpsSpg;					// frame rate from the video timing registers
double fpsCurrent;

// controls: the NAOMI key bits per player (0 = pressed) and analog values
u32 kcode[4] = { ~0u, ~0u, ~0u, ~0u };
int gunX[4] = { -1, -1, -1, -1 }, gunY[4] = { -1, -1, -1, -1 };	// light gun, 640 x 480 (-1: off the screen)
u16 lt[4], rt[4];
s16 joyx[4], joyy[4], joyrx[4], joyry[4];
int stickDeadzone;
int triggerDeadzone;
bool allowServiceButtons;

// ---- logging ----

const char *const kLogNames[] = {
	"AICA", "AICA_ARM", "AUDIO", "BOOT", "COMMON", "DYNAREC", "FLASHROM", "GDROM", "HOLLY", "INPUT",
	"INTERPRETER", "JVS", "MAPLE", "MEMORY", "MODEM", "NAOMI", "NETWORK", "PROFILER", "PVR", "REIOS",
	"RENDERER", "SAVESTATE", "SH4", "VMEM",
};
static_assert(sizeof(kLogNames) / sizeof(kLogNames[0]) == LogTypes::NUMBER_OF_LOGS, "log names");

// ---- sound: the samples of a frame, sent at the end of retro_run ----

std::mutex audioMutex;
std::vector<s16> audioBuffer;
size_t audioIndex;
size_t audioBatchMax = ~(size_t)0;
bool dropSamples = true;

void audioInit()
{
	std::lock_guard<std::mutex> _(audioMutex);
	// 10 frames at 25 fps: the emulation may run several frames in one retro_run
	audioBuffer.assign((44100 / 25) * 2 * 10, 0);
	audioIndex = 0;
	audioBatchMax = ~(size_t)0;
	dropSamples = false;
}

void audioFlush()
{
	std::lock_guard<std::mutex> _(audioMutex);
	audioIndex = 0;
	dropSamples = false;
}

void audioUpload()
{
	std::vector<s16> out;
	{
		std::lock_guard<std::mutex> _(audioMutex);
		out.assign(audioBuffer.begin(), audioBuffer.begin() + audioIndex);
		audioIndex = 0;
		dropSamples = false;
	}
	size_t frames = out.size() / 2;
	const s16 *p = out.data();
	while (frames > 0) {
		const size_t n = std::min(frames, audioBatchMax);
		const size_t written = audio_batch_cb(p, n);
		if (written < n && written > 0)
			audioBatchMax = written;
		frames -= n;
		p += n * 2;
	}
}

// ---- options ----

const char *variable(const char *key)
{
	retro_variable var { key, nullptr };
	if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value != nullptr)
		return var.value;
	return nullptr;
}

bool enabled(const char *key, bool def)
{
	const char *v = variable(key);
	return v == nullptr ? def : strcmp(v, "enabled") == 0;
}

// the option's position in Flycast's list of values (how its options stored them)
int choice(const char *key, std::initializer_list<const char *> values, int def)
{
	const char *v = variable(key);
	if (v == nullptr)
		return def;
	int i = 0;
	for (const char *value : values) {
		if (strcmp(v, value) == 0)
			return i;
		i++;
	}
	return def;
}

void readOptions(bool startup)
{
	if (const char *v = variable("reicast_internal_resolution")) {
		const char *x = strchr(v, 'x');
		if (x != nullptr)
			config::RenderResolution = (int)strtoul(x + 1, nullptr, 10);
	}
	config::Widescreen = enabled("reicast_widescreen_hack", false);
	config::RenderToTextureBuffer = enabled("reicast_enable_rttb", false);
	config::DSPEnabled = enabled("reicast_enable_dsp", false);
	config::DelayFrameSwapping = enabled("reicast_delay_frame_swapping", false);
	config::AnisotropicFiltering = choice("reicast_anisotropic_filtering", { "off", "2", "4", "8", "16" }, 0);
	config::TextureFiltering = choice("reicast_texture_filtering", { "default", "nearest", "linear" }, 0);
	if (const char *v = variable("reicast_alpha_sorting"))	// per-pixel (accurate) or fast
		config::PerStripSorting = strncmp(v, "per-pixel", 9) != 0;
	config::NativeDepthInterpolation = enabled("reicast_native_depth_interpolation", true);
	if (startup) {
		// these take effect when the game starts
		config::ThreadedRendering = enabled("reicast_threaded_rendering", true);
		config::Region = choice("reicast_region", { "Japan", "USA", "Europe", "Default" }, 1);
	}
	auto percent = [](const char *key) {
		const char *v = variable(key);
		const int p = v != nullptr ? atoi(v) : 0;
		return p >= 0 && p <= 100 ? (int)(p * 0.01f * 0x8000) : 0;
	};
	stickDeadzone = percent("reicast_analog_stick_deadzone");
	triggerDeadzone = percent("reicast_trigger_deadzone");
	allowServiceButtons = enabled("reicast_allow_service_buttons", false);
}

// ---- video ----

bool setAvInfo(retro_system_av_info& info)
{
	const double fps = fpsSpg != 0 ? fpsSpg : SPG_CONTROL.isPAL() ? 50.0 : 59.945300;
	info.geometry.aspect_ratio = framebufferAspectRatio;
	info.geometry.max_width = std::max(maxFramebufferWidth, framebufferWidth);
	info.geometry.max_height = info.geometry.max_width;
	info.geometry.base_width = 640;
	info.geometry.base_height = 480;
	info.timing.sample_rate = 44100.0;
	info.timing.fps = fps;
	if (std::fabs(info.timing.fps - fpsCurrent) < 1e-6)
		return false;
	fpsCurrent = info.timing.fps;
	return true;
}

void contextReset()
{
	contextResetting = false;
	glsm_ctl(GLSM_CTL_STATE_CONTEXT_RESET, nullptr);
	glsm_ctl(GLSM_CTL_STATE_SETUP, nullptr);
	rend_term_renderer();
	rend_init_renderer();
}

void contextDestroy()
{
	contextResetting = true;
	rend_term_renderer();
	glsm_ctl(GLSM_CTL_STATE_CONTEXT_DESTROY, nullptr);
}

bool setGlRender(unsigned contextType, unsigned major, unsigned minor)
{
	glsm_ctx_params_t params {};
	params.context_reset = contextReset;
	params.context_destroy = contextDestroy;
	params.environ_cb = environ_cb;
	params.stencil = true;
	params.context_type = (retro_hw_context_type)contextType;
	params.major = major;
	params.minor = minor;
	return glsm_ctl(GLSM_CTL_STATE_CONTEXT_INIT, &params);
}

// ---- controls ----

// joypad button -> NAOMI key bit (B, Y, SELECT, START, UP, DOWN, LEFT, RIGHT, A, X, L, R, L2, R2, L3, R3)
const u32 kNaomiKeys[16] = {
	NAOMI_BTN0_KEY, NAOMI_BTN2_KEY, NAOMI_COIN_KEY, NAOMI_START_KEY,
	NAOMI_UP_KEY, NAOMI_DOWN_KEY, NAOMI_LEFT_KEY, NAOMI_RIGHT_KEY,
	NAOMI_BTN1_KEY, NAOMI_BTN3_KEY, NAOMI_BTN5_KEY, NAOMI_BTN4_KEY,
	NAOMI_BTN7_KEY, NAOMI_BTN6_KEY, NAOMI_TEST_KEY, NAOMI_SERVICE_KEY,
};

void setKey(u32 port, u32 key, bool down)
{
	if (down)
		kcode[port] &= ~key;
	else
		kcode[port] |= key;
}

void readStick(u32 port, unsigned index, s16& outX, s16& outY)
{
	int x = input_cb(port, RETRO_DEVICE_ANALOG, index, RETRO_DEVICE_ID_ANALOG_X);
	int y = input_cb(port, RETRO_DEVICE_ANALOG, index, RETRO_DEVICE_ID_ANALOG_Y);
	if (stickDeadzone > 0)
	{
		double radius = std::sqrt((double)x * x + (double)y * y);
		const double angle = std::atan2((double)y, (double)x);
		if (radius > stickDeadzone) {
			radius = (radius - stickDeadzone) * ((float)0x8000 / (0x8000 - stickDeadzone));
			x = std::clamp((int)std::round(radius * std::cos(angle)), -32767, 32767);
			y = std::clamp((int)std::round(radius * std::sin(angle)), -32767, 32767);
		}
		else
			x = y = 0;
	}
	outX = (s16)x;
	outY = (s16)y;
}

u16 readTrigger(u32 port, int16_t buttons, unsigned id)
{
	u16 v = input_cb(port, RETRO_DEVICE_ANALOG, RETRO_DEVICE_INDEX_ANALOG_BUTTON, id);
	if (v == 0)		// digital only, or not pressed
		return (buttons & (1 << id)) ? 0x7fff : 0;
	if (triggerDeadzone > 0) {
		if (v > triggerDeadzone)
			v = std::min((int)std::round((v - triggerDeadzone) * ((float)0x8000 / (0x8000 - triggerDeadzone))), 32767);
		else
			v = 0;
	}
	return v;
}

void readPort(u32 port)
{
	if (contextResetting)
		return;
	int16_t buttons = 0;
	if (supportsBitmasks)
		buttons = input_cb(port, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_MASK);
	else
		for (int id = RETRO_DEVICE_ID_JOYPAD_B; id <= RETRO_DEVICE_ID_JOYPAD_R3; id++)
			if (input_cb(port, RETRO_DEVICE_JOYPAD, 0, id))
				buttons |= 1 << id;
	for (int id = RETRO_DEVICE_ID_JOYPAD_B; id <= RETRO_DEVICE_ID_JOYPAD_R3; id++)
	{
		if (id == RETRO_DEVICE_ID_JOYPAD_L3 && !allowServiceButtons)
			continue;	// the test switch only on request
		setKey(port, kNaomiKeys[id], buttons & (1 << id));
	}
	static const bool inputLog = getenv("VNBA_INPUT_LOG") != nullptr;	// tests
	if (inputLog) {
		static int16_t last[4];
		if (buttons != last[port & 3]) { fprintf(stderr, "input %u: %04x kcode %08x\n", port, (u16)buttons, kcode[port]); last[port & 3] = buttons; }
	}
	// light gun (the game's profile): screen position -0x7fff..0x7fff over the game's picture
	if ((int)port < vnba::game::profile().lightGuns)
	{
		const int gx = input_cb(port, RETRO_DEVICE_LIGHTGUN, 0, RETRO_DEVICE_ID_LIGHTGUN_SCREEN_X);
		const int gy = input_cb(port, RETRO_DEVICE_LIGHTGUN, 0, RETRO_DEVICE_ID_LIGHTGUN_SCREEN_Y);
		if (input_cb(port, RETRO_DEVICE_LIGHTGUN, 0, RETRO_DEVICE_ID_LIGHTGUN_IS_OFFSCREEN))
			gunX[port] = gunY[port] = -1;
		else {
			gunX[port] = (gx + 0x7fff) * 640 / 0xfffe;
			gunY[port] = (gy + 0x7fff) * 480 / 0xfffe;
		}
		if (input_cb(port, RETRO_DEVICE_LIGHTGUN, 0, RETRO_DEVICE_ID_LIGHTGUN_TRIGGER))
			setKey(port, NAOMI_BTN0_KEY, true);
		setKey(port, NAOMI_RELOAD_KEY, input_cb(port, RETRO_DEVICE_LIGHTGUN, 0, RETRO_DEVICE_ID_LIGHTGUN_RELOAD) != 0);
	}
	readStick(port, RETRO_DEVICE_INDEX_ANALOG_LEFT, joyx[port], joyy[port]);
	readStick(port, RETRO_DEVICE_INDEX_ANALOG_RIGHT, joyrx[port], joyry[port]);
	lt[port] = readTrigger(port, buttons, RETRO_DEVICE_ID_JOYPAD_L2) * 2;
	rt[port] = readTrigger(port, buttons, RETRO_DEVICE_ID_JOYPAD_R2) * 2;
	// opposite directions together confuse some games
	if ((kcode[port] & (NAOMI_UP_KEY | NAOMI_DOWN_KEY)) == 0)
		kcode[port] |= NAOMI_UP_KEY | NAOMI_DOWN_KEY;
	if ((kcode[port] & (NAOMI_LEFT_KEY | NAOMI_RIGHT_KEY)) == 0)
		kcode[port] |= NAOMI_LEFT_KEY | NAOMI_RIGHT_KEY;
}

void readControls()
{
	for (u32 port = 0; port < 4; port++)
		readPort(port);
}

std::string folderOf(const std::string& path)
{
	const size_t slash = path.find_last_of("/\\");
	return slash == std::string::npos ? std::string() : path.substr(0, slash + 1);
}

std::string fileNameOf(const std::string& path)
{
	const size_t slash = path.find_last_of("/\\");
	return slash == std::string::npos ? path : path.substr(slash + 1);
}

void makeDir(const std::string& path)
{
#ifdef _WIN32
	_mkdir(path.c_str());
#else
	mkdir(path.c_str(), 0755);
#endif
}

} // namespace

// ---- services for the emulated board ----

namespace vnba::front {

void pollInput(MapleInputState state[4])
{
	if (!config::ThreadedRendering)
		readControls();
	for (int p = 0; p < 4; p++)
	{
		MapleInputState& s = state[p];
		s.kcode = kcode[p];
		s.halfAxes[PJTI_L] = lt[p];
		s.halfAxes[PJTI_R] = rt[p];
		s.halfAxes[PJTI_L2] = 0;
		s.halfAxes[PJTI_R2] = 0;
		s.fullAxes[PJAI_X1] = joyx[p];
		s.fullAxes[PJAI_Y1] = joyy[p];
		s.fullAxes[PJAI_X2] = joyrx[p];
		s.fullAxes[PJAI_Y2] = joyry[p];
		s.fullAxes[PJAI_X3] = 0;
		s.fullAxes[PJAI_Y3] = 0;
		s.absPos.x = p < vnba::game::profile().lightGuns ? gunX[p] : 0;
		s.absPos.y = p < vnba::game::profile().lightGuns ? gunY[p] : 0;
	}
}

const std::string& dataDir()
{
	return dataFolder;
}

} // namespace vnba::front

namespace hostfs {
std::string getArcadeFlashPath()
{
	return flashPath;
}
}

void GenericLog(LogTypes::LOG_LEVELS level, LogTypes::LOG_TYPE type, const char *, int, const char *fmt, ...)
{
	if (log_cb == nullptr)
		return;
	char text[1024 + 32];
	int n = snprintf(text, 32, "[%s] ", kLogNames[type]);
	va_list args;
	va_start(args, fmt);
	vsnprintf(text + n, sizeof(text) - n - 2, fmt, args);
	va_end(args);
	strcat(text, "\n");
	const retro_log_level l = level == LogTypes::LERROR ? RETRO_LOG_ERROR
			: level == LogTypes::LWARNING ? RETRO_LOG_WARN
			: level == LogTypes::LDEBUG ? RETRO_LOG_DEBUG : RETRO_LOG_INFO;
	log_cb(l, "%s", text);
}

void os_notify(const char *msg, int durationMs, const char *)
{
	if (environ_cb == nullptr)
		return;
	retro_message m { msg, (unsigned)(durationMs * 60 / 1000) };
	environ_cb(RETRO_ENVIRONMENT_SET_MESSAGE, &m);
}

void fatal_error(const char *text, ...)
{
	va_list args;
	va_start(args, text);
	char msg[512];
	vsnprintf(msg, sizeof(msg), text, args);
	va_end(args);
	ERROR_LOG(COMMON, "%s", msg);
}

// sound from the AICA
void WriteSample(s16 r, s16 l)
{
	std::lock_guard<std::mutex> _(audioMutex);
	if (dropSamples)
		return;
	if (audioBuffer.size() < audioIndex + 2) {
		// too many: drop until the next upload
		audioIndex = 0;
		dropSamples = true;
		return;
	}
	audioBuffer[audioIndex++] = l;
	audioBuffer[audioIndex++] = r;
}
void InitAudio() {}
void TermAudio() {}

// renderer events
void retro_rend_present()
{
	if (!config::ThreadedRendering)
		isDupe = false;
}

void retro_setfps(double fps)
{
	if (fps > 0 && fps < 100)
		fpsSpg = fps;
}

void retro_resize_renderer(int w, int h, float aspectRatio)
{
	if ((w == framebufferWidth && h == framebufferHeight && aspectRatio == framebufferAspectRatio) || w < 4 || h < 4)
		return;
	framebufferWidth = w;
	framebufferHeight = h;
	framebufferAspectRatio = aspectRatio;
	const bool bigger = h > maxFramebufferHeight || w > maxFramebufferWidth;
	maxFramebufferHeight = std::max(maxFramebufferHeight, h);
	maxFramebufferWidth = std::max(maxFramebufferWidth, w);
	retro_system_av_info info;
	if (setAvInfo(info) && !firstRun)
		environ_cb(RETRO_ENVIRONMENT_SET_SYSTEM_AV_INFO, &info);
	else if (bigger)
		environ_cb(RETRO_ENVIRONMENT_SET_SYSTEM_AV_INFO, &info);
	else
		environ_cb(RETRO_ENVIRONMENT_SET_GEOMETRY, &info.geometry);
}

// ---- libretro API ----

void retro_set_environment(retro_environment_t cb) { environ_cb = cb; }
void retro_set_video_refresh(retro_video_refresh_t cb) { video_cb = cb; }
void retro_set_audio_sample(retro_audio_sample_t) {}
void retro_set_audio_sample_batch(retro_audio_sample_batch_t cb) { audio_batch_cb = cb; }
void retro_set_input_poll(retro_input_poll_t cb) { poll_cb = cb; }
void retro_set_input_state(retro_input_state_t cb) { input_cb = cb; }
void retro_set_controller_port_device(unsigned, unsigned) {}
unsigned retro_api_version() { return RETRO_API_VERSION; }
unsigned retro_get_region() { return RETRO_REGION_NTSC; }
void retro_cheat_reset() {}
void retro_cheat_set(unsigned, bool, const char *) {}
bool retro_load_game_special(unsigned, const retro_game_info *, size_t) { return false; }

void retro_get_system_info(retro_system_info *info)
{
	info->library_name = vnba::game::profile().libraryName;
	info->library_version = "phase 2";
	info->valid_extensions = "zip";
	info->need_fullpath = true;
	info->block_extract = true;
}

void retro_get_system_av_info(retro_system_av_info *info)
{
	framebufferWidth = config::RenderResolution * 16 / 9;
	framebufferHeight = config::RenderResolution;
	maxFramebufferWidth = std::max(maxFramebufferWidth, framebufferWidth);
	maxFramebufferHeight = std::max(maxFramebufferHeight, framebufferHeight);
	fpsCurrent = 0;
	setAvInfo(*info);
}

void retro_init()
{
	firstRun = true;
	retro_log_callback log;
	log_cb = environ_cb(RETRO_ENVIRONMENT_GET_LOG_INTERFACE, &log) ? log.log : nullptr;
	unsigned format = RETRO_PIXEL_FORMAT_XRGB8888;
	environ_cb(RETRO_ENVIRONMENT_SET_PIXEL_FORMAT, &format);
	supportsBitmasks = environ_cb(RETRO_ENVIRONMENT_GET_INPUT_BITMASKS, nullptr);
	audioInit();
	if (!addrspace::reserve())
		ERROR_LOG(VMEM, "Cannot reserve memory space");
#if defined(__linux__)
	setenv("SDL_NO_SIGNAL_HANDLERS", "1", 1);	// keep our fault handler
#endif
	os_InstallFaultHandler();
	static bool emuInited;
	if (!emuInited)
		emu.init();
	emuInited = true;
}

void retro_deinit()
{
	firstRun = true;
	{
		std::lock_guard<std::mutex> _(serializationMutex);
	}
	os_UninstallFaultHandler();
	addrspace::release();
	supportsBitmasks = false;
	std::lock_guard<std::mutex> _(audioMutex);
	audioBuffer.clear();
	dropSamples = true;
}

bool retro_load_game(const retro_game_info *game)
{
	if (game == nullptr || game->path == nullptr || game->path[0] == '\0')
		return false;	// the BIOS alone: not supported
	NOTICE_LOG(BOOT, "retro_load_game: %s", game->path);
	gamePath = game->path;
	const std::string romsDir = folderOf(gamePath);

	// data folder (BIOS, boot snapshots)
	const char *dir = nullptr;
	if (!environ_cb(RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY, &dir) || dir == nullptr)
		dir = romsDir.c_str();
	dataFolder = std::string(dir) + "/dc/";
	if (const char *d = getenv("VNBA_DATA_DIR"))
		dataFolder = std::string(d) + "/";
	makeDir(dataFolder);
	makeDir(dataFolder + "data");

	// backup RAM / EEPROM: <save>/reicast/<zip name>
	const char *saveDir = nullptr;
	if (environ_cb(RETRO_ENVIRONMENT_GET_SAVE_DIRECTORY, &saveDir) && saveDir != nullptr
			&& std::string(saveDir) + "/" != romsDir) {
		const std::string reicast = std::string(saveDir) + "/reicast/";
		makeDir(reicast);
		flashPath = reicast + fileNameOf(gamePath);
	}
	else
		flashPath = romsDir + fileNameOf(gamePath);

	readOptions(true);

	// Vulkan / Direct3D 11: the program owns the device (vnba_vk_set_host / vnba_d3d11_set_host), no context to negotiate.
	// OpenGL: 4.3 core profile for the renderer (the frontend's choice otherwise)
	unsigned preferred = RETRO_HW_CONTEXT_OPENGL_CORE;
	if (!environ_cb(RETRO_ENVIRONMENT_GET_PREFERRED_HW_RENDER, &preferred)
			|| (preferred != RETRO_HW_CONTEXT_OPENGL && preferred != RETRO_HW_CONTEXT_OPENGL_CORE))
		preferred = RETRO_HW_CONTEXT_OPENGL_CORE;
	if (!programDevice() && !setGlRender(preferred, preferred == RETRO_HW_CONTEXT_OPENGL_CORE ? 4 : 0, preferred == RETRO_HW_CONTEXT_OPENGL_CORE ? 3 : 0)
			&& !setGlRender(RETRO_HW_CONTEXT_OPENGL_CORE, 3, 2))
		return false;

	config::ScreenStretching = 100;
	try {
		emu.loadGame(gamePath.c_str());
	} catch (const FlycastException& e) {
		ERROR_LOG(BOOT, "%s", e.what());
		os_notify(e.what(), 5000);
		retro_unload_game();
		return false;
	}
	config::Rotate90 = false;	// rotation would be the frontend's
	if (programDevice()) {	// no context reset will come: the renderer starts now
		rend_term_renderer();
		rend_init_renderer();
	}
	return true;
}

void retro_unload_game()
{
	if (programDevice())
		rend_term_renderer();	// before the program destroys its device
	emu.unloadGame();
	gamePath.clear();
}

void retro_reset()
{
	std::lock_guard<std::mutex> _(serializationMutex);
	emu.unloadGame();
	config::ScreenStretching = 100;
	try {
		emu.loadGame(gamePath.c_str());
	} catch (const FlycastException& e) {
		ERROR_LOG(BOOT, "%s", e.what());
		os_notify(e.what(), 5000);
		return;
	}
	config::Rotate90 = false;
	audioFlush();
	emu.start();
}

void retro_run()
{
	bool updated = false;
	if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE_UPDATE, &updated) && updated)
		readOptions(false);

	if (!programDevice())
		glsm_ctl(GLSM_CTL_STATE_BIND, nullptr);
	if (firstRun)
		emu.start();

	poll_cb();
	readControls();
	bool fastForward = false;
	if (environ_cb(RETRO_ENVIRONMENT_GET_FASTFORWARDING, &fastForward))
		settings.input.fastForwardMode = fastForward;

	isDupe = true;
	try {
		if (config::ThreadedRendering) {
			for (int i = 0; i < 5 && isDupe; i++)
				isDupe = !emu.render();
		}
		else
			emu.render();
	} catch (const FlycastException& e) {
		ERROR_LOG(COMMON, "%s", e.what());
		os_notify(e.what(), 5000);
		environ_cb(RETRO_ENVIRONMENT_SHUTDOWN, nullptr);
	}
	if (!programDevice())
		glsm_ctl(GLSM_CTL_STATE_UNBIND, nullptr);

	video_cb(isDupe ? nullptr : RETRO_HW_FRAME_BUFFER_VALID, framebufferWidth, framebufferHeight, 0);
	audioUpload();
	firstRun = false;
}

void *retro_get_memory_data(unsigned type)
{
	return type == RETRO_MEMORY_SYSTEM_RAM ? &mem_b[0] : nullptr;
}

size_t retro_get_memory_size(unsigned type)
{
	return type == RETRO_MEMORY_SYSTEM_RAM ? RAM_SIZE : 0;
}

// generous: the state varies with the TA lists of the frames being drawn
size_t retro_serialize_size()
{
	return settings.platform.ram_size + settings.platform.vram_size + settings.platform.aram_size + 20_MB;
}

bool retro_serialize(void *data, size_t size)
{
	std::lock_guard<std::mutex> _(serializationMutex);
	if (!firstRun)
		try {
			emu.stop();
		} catch (const FlycastException& e) {
			ERROR_LOG(COMMON, "%s", e.what());
			return false;
		}
	bool ok = false;
	try {
		Serializer ser(data, size);
		dc_serialize(ser);
		ok = true;
	} catch (const Serializer::Exception& e) {
		ERROR_LOG(SAVESTATE, "Saving state failed: %s", e.what());
	}
	if (!firstRun)
		emu.start();
	return ok;
}

bool retro_unserialize(const void *data, size_t size)
{
	std::lock_guard<std::mutex> _(serializationMutex);
	if (!firstRun)
		try {
			emu.stop();
		} catch (const FlycastException& e) {
			ERROR_LOG(COMMON, "%s", e.what());
			return false;
		}
	try {
		Deserializer deser(data, size);
		emu.loadstate(deser);
		audioFlush();
		if (!firstRun)
			emu.start();
		return true;
	} catch (const Deserializer::Exception& e) {
		ERROR_LOG(SAVESTATE, "Loading state failed: %s", e.what());
		return false;
	}
}

size_t aot_table_count();
extern "C" RETRO_API size_t retro_vnba_block_count()
{
	return aot_table_count();
}

// Online play (vnba/native/netplay.cpp): the emulation must be deterministic, so the CPU runs in
// the frontend's thread (threaded rendering off) while a session lasts.
extern "C" RETRO_API void retro_vnba_set_threaded(bool on)
{
	if (config::ThreadedRendering == on)
		return;
	if (firstRun) {
		config::ThreadedRendering = on;
		return;
	}
	std::lock_guard<std::mutex> _(serializationMutex);
	try {
		emu.stop();
	} catch (const FlycastException& e) {
		ERROR_LOG(COMMON, "%s", e.what());
	}
	config::ThreadedRendering = on;
	emu.start();
}
