// VIRTUA NBA - RECOMP: the project's own program (phase 2, milestone 1).
//
// Owns everything the player touches: window, OpenGL or Vulkan presentation (aspect, widescreen, FXAA),
// audio, keyboard and gamepad, configuration file, save states, cheats and the menus (shared
// with the current program, see core/ui/vnba/vnba_menu.h). The emulation of the NAOMI board is
// the project's runtime (vnba/runtime), linked into the program and driven through the libretro
// interface (or, built with VNBA_STATIC_RUNTIME off, loaded as a library: vnba_core).
//
// Layout next to the program:
//   libvnba_game.so / vnba_game.dll  game code recompiled from YOUR ROM by the builder
//   roms/virnba.zip  data/naomi.zip  data/vnba_boot_*.state  data/saves/  data/states/  vnba.ini
#include <SDL.h>
#include <SDL_vulkan.h>
#include "libretro.h"
#include "ui/vnba/vnba_menu.h"
#include "vk_present.h"
#ifdef _WIN32
#include "d3d_present.h"
#endif
#include "updater.h"
#include "vnba/gen/vnba_gen_version.h"
#ifdef VNBA_STATIC_RUNTIME
extern "C" unsigned vnba_module_gen_version();
#endif
#ifdef VNBA_NETPLAY
#include "netplay.h"
extern "C" void retro_vnba_set_threaded(bool on);
#endif
#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <map>
#include <string>
#include <vector>
#include <sys/stat.h>
#ifdef _WIN32
#include <windows.h>
#include <direct.h>
#define mkdir_p(p) _mkdir(p)
#else
#include <dlfcn.h>
#include <unistd.h>
#define mkdir_p(p) mkdir(p, 0755)
#endif

#include "vnba/game/vnba_game.h"
#include "vnba/game/vnba_machine.h"
#define GAME (vnba::game::profile())
#define VNBA_TITLE (GAME.title)

// ============================================================ paths and config
static std::string exeDir;
static std::string path(const std::string& rel) { return exeDir + "/" + rel; }
static bool exists(const std::string& p) { struct stat st; return stat(p.c_str(), &st) == 0; }
static void makeDir(const std::string& p) { mkdir_p(p.c_str()); }
#ifdef _WIN32
static std::wstring utf8ToWide(const std::string& s)
{
	std::wstring w(MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0), 0);
	MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, &w[0], (int)w.size());
	if (!w.empty()) w.pop_back();
	return w;
}
#endif
static long long fileSize(const std::string& p) { struct stat st; return stat(p.c_str(), &st) == 0 ? (long long)st.st_size : 0; }

struct Config
{
	std::map<std::string, std::string> kv;
	std::string file;
	void load(const std::string& f)
	{
		file = f;
		FILE *fp = fopen(f.c_str(), "r");
		if (!fp) return;
		char line[512];
		while (fgets(line, sizeof(line), fp)) {
			std::string s(line);
			while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) s.pop_back();
			size_t eq = s.find('=');
			if (s.empty() || s[0] == '#' || eq == std::string::npos) continue;
			kv[s.substr(0, eq)] = s.substr(eq + 1);
		}
		fclose(fp);
	}
	void save()
	{
		FILE *fp = fopen(file.c_str(), "w");
		if (!fp) return;
		fprintf(fp, "# %s settings\n", vnba::game::profile().title);
		for (auto& [k, v] : kv) fprintf(fp, "%s=%s\n", k.c_str(), v.c_str());
		fclose(fp);
	}
	int geti(const char *k, int def) { auto it = kv.find(k); return it == kv.end() ? def : atoi(it->second.c_str()); }
	bool getb(const char *k, bool def) { return geti(k, def) != 0; }
	std::string gets(const char *k, const char *def) { auto it = kv.find(k); return it == kv.end() ? def : it->second; }
	void set(const char *k, int v) { kv[k] = std::to_string(v); }
	void set(const char *k, const std::string& v) { kv[k] = v; }
} cfg;

static const float kScales[] = { 1.f, 1.5f, 2.f, 3.f, 4.f, 5.f, 6.f, 8.f };
static const char *kResOpt[] = { "640x480", "960x720", "1280x960", "1920x1440", "2560x1920", "3200x2400", "3840x2880", "5120x3840" };
static const char *kRegionOpt[] = { "Japan", "USA", "Europe", "Default" };	// NAOMI: Japan, USA, Export, Korea
static const int kLatency[] = { 32, 48, 64, 96, 128 };	// ms of queued audio

// ============================================================ core (libretro)
#ifdef VNBA_STATIC_RUNTIME
extern "C" size_t retro_vnba_block_count();
#endif
struct Core
{
	void *lib = nullptr;
#define CORE_FN(ret, name, args) ret (*name) args = nullptr;
	CORE_FN(void, retro_set_environment, (retro_environment_t))
	CORE_FN(void, retro_set_video_refresh, (retro_video_refresh_t))
	CORE_FN(void, retro_set_audio_sample, (retro_audio_sample_t))
	CORE_FN(void, retro_set_audio_sample_batch, (retro_audio_sample_batch_t))
	CORE_FN(void, retro_set_input_poll, (retro_input_poll_t))
	CORE_FN(void, retro_set_input_state, (retro_input_state_t))
	CORE_FN(void, retro_init, (void))
	CORE_FN(void, retro_deinit, (void))
	CORE_FN(bool, retro_load_game, (const retro_game_info *))
	CORE_FN(void, retro_unload_game, (void))
	CORE_FN(void, retro_run, (void))
	CORE_FN(void, retro_reset, (void))
	CORE_FN(void, retro_get_system_av_info, (retro_system_av_info *))
	CORE_FN(size_t, retro_serialize_size, (void))
	CORE_FN(bool, retro_serialize, (void *, size_t))
	CORE_FN(bool, retro_unserialize, (const void *, size_t))
	CORE_FN(void *, retro_get_memory_data, (unsigned))
	CORE_FN(size_t, retro_get_memory_size, (unsigned))
	CORE_FN(size_t, retro_vnba_block_count, (void))
#undef CORE_FN
	void *sym(const char *n)
	{
#ifdef _WIN32
		return (void *)GetProcAddress((HMODULE)lib, n);
#else
		return dlsym(lib, n);
#endif
	}
#ifdef VNBA_STATIC_RUNTIME
	// the runtime is part of the program
	bool load(const std::string&)
	{
		if (const vnba::game::Machine *m = vnba::game::profile().machine) {	// another board, with its own engine
			retro_set_environment = m->set_environment;
			retro_set_video_refresh = m->set_video_refresh;
			retro_set_audio_sample = [](retro_audio_sample_t) {};
			retro_set_audio_sample_batch = m->set_audio_sample_batch;
			retro_set_input_poll = [](retro_input_poll_t) {};
			retro_set_input_state = m->set_input_state;
			retro_init = retro_deinit = [] {};
			retro_load_game = m->load_game; retro_unload_game = m->unload_game;
			retro_run = m->run; retro_reset = m->reset;
			retro_get_system_av_info = m->get_system_av_info;
			retro_serialize_size = m->serialize_size; retro_serialize = m->serialize; retro_unserialize = m->unserialize;
			retro_get_memory_data = [](unsigned) -> void * { return nullptr; };
			retro_get_memory_size = [](unsigned) -> size_t { return 0; };
			retro_vnba_block_count = m->block_count;
			return true;
		}
#define SET(name) name = &::name;
		SET(retro_set_environment) SET(retro_set_video_refresh) SET(retro_set_audio_sample) SET(retro_set_audio_sample_batch)
		SET(retro_set_input_poll) SET(retro_set_input_state) SET(retro_init) SET(retro_deinit) SET(retro_load_game)
		SET(retro_unload_game) SET(retro_run) SET(retro_reset) SET(retro_get_system_av_info) SET(retro_serialize_size)
		SET(retro_serialize) SET(retro_unserialize) SET(retro_get_memory_data) SET(retro_get_memory_size) SET(retro_vnba_block_count)
#undef SET
		return true;
	}
#else
	bool load(const std::string& file)
	{
#ifdef _WIN32
		lib = LoadLibraryA(file.c_str());
#else
		lib = dlopen(file.c_str(), RTLD_NOW | RTLD_LOCAL);
#endif
		if (!lib) return false;
#define GET(name) name = (decltype(name))sym(#name); if (!name && strcmp(#name, "retro_vnba_block_count")) return false;
		GET(retro_set_environment) GET(retro_set_video_refresh) GET(retro_set_audio_sample) GET(retro_set_audio_sample_batch)
		GET(retro_set_input_poll) GET(retro_set_input_state) GET(retro_init) GET(retro_deinit) GET(retro_load_game)
		GET(retro_unload_game) GET(retro_run) GET(retro_reset) GET(retro_get_system_av_info) GET(retro_serialize_size)
		GET(retro_serialize) GET(retro_unserialize) GET(retro_get_memory_data) GET(retro_get_memory_size) GET(retro_vnba_block_count)
#undef GET
		return true;
	}
#endif
} core;

static bool optionsChanged;
static retro_hw_render_callback hw {};
static uint16_t netIn[2];	// online: this frame's inputs of both players (0 = host)
static bool netSession;		// an online session is running
static bool netZero;		// online: no local input (the host's fresh start)
static int editing = -1;	// online page: the text row being typed (VR_NET_ADDR / VR_NET_PORT)
static std::string editBuf;
static std::string pendingNotice;	// shown in the menu when it is open
static bool noticeShown;
static std::string osdNotice;	// a message over the game for a few seconds
static Uint32 osdNoticeUntil;
static bool useVk;	// graphics option "Vulkan" (vk_present.cpp), OpenGL otherwise
static bool useD3D;	// graphics option "DirectX 11" (d3d_present.cpp, Windows)
static bool useGL() { return !useVk && !useD3D; }
// the graphics option: "opengl", "vulkan" or (Windows) "d3d11"
static const char *gfxName(const std::string& g) { return g == "vulkan" ? "Vulkan" : g == "d3d11" ? "DirectX 11" : "OpenGL"; }
static bool restartRequested;	// quit, then start the program again (another title)
static char **programArgv;
static bool gameLoaded, running;	// running = the game has been started from the launcher
static std::string romPath;

// ============================================================ OpenGL
#define GLFN(ret, name, args) typedef ret (APIENTRY *PFN_##name) args; static PFN_##name name;
typedef unsigned int GLenum; typedef unsigned int GLuint; typedef int GLint; typedef int GLsizei; typedef float GLfloat;
typedef unsigned int GLbitfield; typedef char GLchar; typedef unsigned char GLboolean; typedef ptrdiff_t GLsizeiptr;
#ifndef APIENTRY
#define APIENTRY
#endif
GLFN(void, glGenFramebuffers, (GLsizei, GLuint *)) GLFN(void, glBindFramebuffer, (GLenum, GLuint))
GLFN(void, glFramebufferTexture2D, (GLenum, GLenum, GLenum, GLuint, GLint)) GLFN(void, glFramebufferRenderbuffer, (GLenum, GLenum, GLenum, GLuint))
GLFN(void, glGenRenderbuffers, (GLsizei, GLuint *)) GLFN(void, glBindRenderbuffer, (GLenum, GLuint))
GLFN(void, glRenderbufferStorage, (GLenum, GLenum, GLsizei, GLsizei)) GLFN(GLenum, glCheckFramebufferStatus, (GLenum))
GLFN(void, glDeleteFramebuffers, (GLsizei, const GLuint *)) GLFN(void, glDeleteRenderbuffers, (GLsizei, const GLuint *))
GLFN(void, glGenTextures, (GLsizei, GLuint *)) GLFN(void, glBindTexture, (GLenum, GLuint)) GLFN(void, glDeleteTextures, (GLsizei, const GLuint *))
GLFN(void, glTexImage2D, (GLenum, GLint, GLint, GLsizei, GLsizei, GLint, GLenum, GLenum, const void *))
GLFN(void, glTexParameteri, (GLenum, GLenum, GLint)) GLFN(void, glViewport, (GLint, GLint, GLsizei, GLsizei))
GLFN(void, glClearColor, (GLfloat, GLfloat, GLfloat, GLfloat)) GLFN(void, glClear, (GLbitfield))
GLFN(GLuint, glCreateShader, (GLenum)) GLFN(void, glShaderSource, (GLuint, GLsizei, const GLchar *const *, const GLint *))
GLFN(void, glCompileShader, (GLuint)) GLFN(void, glGetShaderiv, (GLuint, GLenum, GLint *)) GLFN(void, glGetShaderInfoLog, (GLuint, GLsizei, GLsizei *, GLchar *))
GLFN(GLuint, glCreateProgram, (void)) GLFN(void, glAttachShader, (GLuint, GLuint)) GLFN(void, glLinkProgram, (GLuint))
GLFN(void, glUseProgram, (GLuint)) GLFN(GLint, glGetUniformLocation, (GLuint, const GLchar *))
GLFN(void, glUniform1i, (GLint, GLint)) GLFN(void, glUniform2f, (GLint, GLfloat, GLfloat)) GLFN(void, glUniform4f, (GLint, GLfloat, GLfloat, GLfloat, GLfloat))
GLFN(void, glGenVertexArrays, (GLsizei, GLuint *)) GLFN(void, glBindVertexArray, (GLuint)) GLFN(void, glDrawArrays, (GLenum, GLint, GLsizei))
GLFN(void, glEnable, (GLenum)) GLFN(void, glDisable, (GLenum)) GLFN(void, glBlendFunc, (GLenum, GLenum)) GLFN(void, glActiveTexture, (GLenum))
GLFN(void, glPixelStorei, (GLenum, GLint)) GLFN(void, glReadPixels, (GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, void *))
GLFN(void, glColorMask, (GLboolean, GLboolean, GLboolean, GLboolean))
#undef GLFN
enum : GLenum {
	GL_FRAMEBUFFER = 0x8D40, GL_RENDERBUFFER = 0x8D41, GL_COLOR_ATTACHMENT0 = 0x8CE0, GL_DEPTH_STENCIL_ATTACHMENT = 0x821A,
	GL_DEPTH24_STENCIL8 = 0x88F0, GL_FRAMEBUFFER_COMPLETE = 0x8CD5, GL_TEXTURE_2D = 0x0DE1, GL_RGBA = 0x1908, GL_RGBA8 = 0x8058,
	GL_UNSIGNED_BYTE = 0x1401, GL_TEXTURE_MIN_FILTER = 0x2801, GL_TEXTURE_MAG_FILTER = 0x2800, GL_LINEAR = 0x2601,
	GL_TEXTURE_WRAP_S = 0x2802, GL_TEXTURE_WRAP_T = 0x2803, GL_CLAMP_TO_EDGE = 0x812F, GL_COLOR_BUFFER_BIT = 0x4000,
	GL_VERTEX_SHADER = 0x8B31, GL_FRAGMENT_SHADER = 0x8B30, GL_COMPILE_STATUS = 0x8B81, GL_TRIANGLE_STRIP = 0x0005,
	GL_BLEND = 0x0BE2, GL_SRC_ALPHA = 0x0302, GL_ONE_MINUS_SRC_ALPHA = 0x0303, GL_TEXTURE0 = 0x84C0, GL_SCISSOR_TEST = 0x0C11,
	GL_DEPTH_TEST = 0x0B71, GL_STENCIL_TEST = 0x0B90, GL_CULL_FACE = 0x0B44, GL_UNPACK_ROW_LENGTH = 0x0CF2, GL_PACK_ALIGNMENT = 0x0D05,
	GL_UNPACK_ALIGNMENT = 0x0CF5, GL_TRUE = 1,
};
static bool loadGL()
{
#define L(name) name = (PFN_##name)SDL_GL_GetProcAddress(#name); if (!name) { fprintf(stderr, "GL: missing %s\n", #name); return false; }
	L(glGenFramebuffers) L(glBindFramebuffer) L(glFramebufferTexture2D) L(glFramebufferRenderbuffer) L(glGenRenderbuffers)
	L(glBindRenderbuffer) L(glRenderbufferStorage) L(glCheckFramebufferStatus) L(glDeleteFramebuffers) L(glDeleteRenderbuffers)
	L(glGenTextures) L(glBindTexture) L(glDeleteTextures) L(glTexImage2D) L(glTexParameteri) L(glViewport) L(glClearColor) L(glClear)
	L(glCreateShader) L(glShaderSource) L(glCompileShader) L(glGetShaderiv) L(glGetShaderInfoLog) L(glCreateProgram) L(glAttachShader)
	L(glLinkProgram) L(glUseProgram) L(glGetUniformLocation) L(glUniform1i) L(glUniform2f) L(glUniform4f) L(glGenVertexArrays)
	L(glBindVertexArray) L(glDrawArrays) L(glEnable) L(glDisable) L(glBlendFunc) L(glActiveTexture) L(glPixelStorei) L(glReadPixels)
	L(glColorMask)
#undef L
	return true;
}

static SDL_Window *window;
static SDL_GLContext glctx;
static GLuint fbo, fboTex, fboDepth, vao, progCopy, progFxaa, progColor, menuTex;
static int fboW, fboH, frameW = 640, frameH = 480;

static const char *kVS = R"(#version 330 core
uniform vec4 dst;	// x0 y0 x1 y1 in NDC
uniform vec4 src;	// u0 v0 u1 v1
out vec2 uv;
void main() {
	vec2 t = vec2(float(gl_VertexID & 1), float(gl_VertexID >> 1));
	gl_Position = vec4(mix(dst.xy, dst.zw, t), 0.0, 1.0);
	uv = mix(src.xy, src.zw, t);
})";
static const char *kFSCopy = R"(#version 330 core
uniform sampler2D tex; uniform vec2 uvMax; in vec2 uv; out vec4 color;
void main() { color = texture(tex, min(uv, uvMax)); })";
// FXAA 3.11 (quality preset ~12), as in the current program's final blit
static const char *kFSFxaa = R"(#version 330 core
uniform sampler2D tex; uniform vec2 texel; uniform vec2 uvMax; in vec2 uv; out vec4 color;
float lum(vec3 c) { return dot(c, vec3(0.299, 0.587, 0.114)); }
void main() {
	vec2 uvc = min(uv, uvMax);	// the picture is smaller than its buffer: stay inside it
	vec3 rgbM = texture(tex, uvc).rgb;
	float lM = lum(rgbM);
	float lN = lum(textureOffset(tex, uvc, ivec2(0, 1)).rgb), lS = lum(textureOffset(tex, uvc, ivec2(0, -1)).rgb);
	float lE = lum(textureOffset(tex, uvc, ivec2(1, 0)).rgb), lW = lum(textureOffset(tex, uvc, ivec2(-1, 0)).rgb);
	float lMin = min(lM, min(min(lN, lS), min(lE, lW))), lMax = max(lM, max(max(lN, lS), max(lE, lW)));
	float range = lMax - lMin;
	if (range < max(0.0312, lMax * 0.125)) { color = vec4(rgbM, 1.0); return; }
	float lNW = lum(textureOffset(tex, uvc, ivec2(-1, 1)).rgb), lNE = lum(textureOffset(tex, uvc, ivec2(1, 1)).rgb);
	float lSW = lum(textureOffset(tex, uvc, ivec2(-1, -1)).rgb), lSE = lum(textureOffset(tex, uvc, ivec2(1, -1)).rgb);
	vec2 dir = vec2(-((lNW + lNE) - (lSW + lSE)), ((lNW + lSW) - (lNE + lSE)));
	float reduce = max((lNW + lNE + lSW + lSE) * 0.03125, 1.0 / 128.0);
	float rcp = 1.0 / (min(abs(dir.x), abs(dir.y)) + reduce);
	dir = clamp(dir * rcp, vec2(-8.0), vec2(8.0)) * texel;
	vec3 a = 0.5 * (texture(tex, uvc + dir * (1.0 / 3.0 - 0.5)).rgb + texture(tex, uvc + dir * (2.0 / 3.0 - 0.5)).rgb);
	vec3 b = a * 0.5 + 0.25 * (texture(tex, uvc - dir * 0.5).rgb + texture(tex, uvc + dir * 0.5).rgb);
	float lB = lum(b);
	color = vec4((lB < lMin || lB > lMax) ? a : b, 1.0);
})";

static GLuint compile(const char *fs)
{
	auto sh = [](GLenum type, const char *src) {
		GLuint s = glCreateShader(type);
		glShaderSource(s, 1, &src, nullptr);
		glCompileShader(s);
		GLint ok = 0; glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
		if (!ok) { char log[1024]; glGetShaderInfoLog(s, sizeof(log), nullptr, log); fprintf(stderr, "shader: %s\n", log); }
		return s;
	};
	GLuint p = glCreateProgram();
	glAttachShader(p, sh(GL_VERTEX_SHADER, kVS));
	glAttachShader(p, sh(GL_FRAGMENT_SHADER, fs));
	glLinkProgram(p);
	return p;
}

static void ensureFbo(int w, int h)
{
	if (w <= fboW && h <= fboH && fbo) return;
	w = std::max(w, fboW); h = std::max(h, fboH);
	if (fbo) { glDeleteFramebuffers(1, &fbo); glDeleteTextures(1, &fboTex); glDeleteRenderbuffers(1, &fboDepth); }
	glGenTextures(1, &fboTex);
	glBindTexture(GL_TEXTURE_2D, fboTex);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
	glGenRenderbuffers(1, &fboDepth);
	glBindRenderbuffer(GL_RENDERBUFFER, fboDepth);
	glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, w, h);
	glGenFramebuffers(1, &fbo);
	glBindFramebuffer(GL_FRAMEBUFFER, fbo);
	glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, fboTex, 0);
	glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, fboDepth);
	if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) fprintf(stderr, "FBO incomplete\n");
	glBindFramebuffer(GL_FRAMEBUFFER, 0);
	fboW = w; fboH = h;
}

static void quad(GLuint prog, float x0, float y0, float x1, float y1, float u0, float v0, float u1, float v1)
{
	glUseProgram(prog);
	glUniform4f(glGetUniformLocation(prog, "dst"), x0, y0, x1, y1);
	glUniform4f(glGetUniformLocation(prog, "src"), u0, v0, u1, v1);
	glBindVertexArray(vao);
	glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
}

// ============================================================ audio
static SDL_AudioDeviceID audioDev;
static std::vector<int16_t> audioBuf;
static void audioSample(int16_t l, int16_t r) { audioBuf.push_back(l); audioBuf.push_back(r); }
static size_t audioBatch(const int16_t *d, size_t frames) { audioBuf.insert(audioBuf.end(), d, d + frames * 2); return frames; }

// ============================================================ input
static SDL_GameController *pad;
static uint32_t padBits;	// libretro joypad bitmask (keyboard | gamepad)

// ---- light guns (games whose profile has lightGuns): player 1 aims with the mouse (left button
// fires, right button reloads, middle button = START) or a gamepad stick (A / R2 fire, B / L2 reload)
struct Gun { float x = 0.5f, y = 0.5f; bool in = false, trigger = false, reload = false, start = false; };
static Gun guns[2];
static Uint32 gunPadUsed;	// last time the gamepad aimed (the mouse takes over when it moves)
static float gamePictureAspect();
// the game picture's rectangle in window coordinates (points)
static void gamePictureRect(float& x0, float& y0, float& w, float& h);
static SDL_GameController *pad2;	// a second gamepad (player 2's light gun)
static bool gun2FirstPad();		// setting: player 2 aims with the first gamepad (player 1: the mouse)
// the gamepad that aims player 'p''s gun (nullptr: none)
static SDL_GameController *gunPad(int p)
{
	if (vnba::game::profile().lightGuns <= p) return nullptr;
	if (p == 0) return pad2 || !gun2FirstPad() || vnba::game::profile().lightGuns < 2 ? pad : nullptr;
	return pad2 ? pad2 : gun2FirstPad() ? pad : nullptr;
}
// a gamepad aims a gun: either stick moves the crosshair, A / R2 fire, B / L2 reload
static bool aimWithPad(Gun& g, SDL_GameController *c, bool& trig, bool& reload)
{
	trig = reload = false;
	if (!c) return false;
	float ax = SDL_GameControllerGetAxis(c, SDL_CONTROLLER_AXIS_LEFTX) / 32767.f;
	float ay = SDL_GameControllerGetAxis(c, SDL_CONTROLLER_AXIS_LEFTY) / 32767.f;
	const float rx = SDL_GameControllerGetAxis(c, SDL_CONTROLLER_AXIS_RIGHTX) / 32767.f;
	const float ry = SDL_GameControllerGetAxis(c, SDL_CONTROLLER_AXIS_RIGHTY) / 32767.f;
	if (std::fabs(rx) + std::fabs(ry) > std::fabs(ax) + std::fabs(ay)) { ax = rx; ay = ry; }
	auto dz = [](float v) { return std::fabs(v) < 0.18f ? 0.f : v; };
	bool moved = false;
	if (dz(ax) != 0 || dz(ay) != 0) {
		g.x = std::clamp(std::clamp(g.x, 0.f, 1.f) + dz(ax) * std::fabs(ax) * 0.03f, 0.f, 1.f);
		g.y = std::clamp(std::clamp(g.y, 0.f, 1.f) + dz(ay) * std::fabs(ay) * 0.04f, 0.f, 1.f);
		g.in = true;
		moved = true;
	}
	trig = SDL_GameControllerGetAxis(c, SDL_CONTROLLER_AXIS_TRIGGERRIGHT) > 16000 || SDL_GameControllerGetButton(c, SDL_CONTROLLER_BUTTON_A);
	reload = SDL_GameControllerGetAxis(c, SDL_CONTROLLER_AXIS_TRIGGERLEFT) > 16000 || SDL_GameControllerGetButton(c, SDL_CONTROLLER_BUTTON_B);
	return moved;
}
static uint16_t padBits2;	// player 2's buttons (START, coin) from its gamepad
static void updateGuns(bool active)
{
	if (vnba::game::profile().lightGuns <= 0) return;
	Gun& g = guns[0];
	float x0, y0, w, h;
	gamePictureRect(x0, y0, w, h);
	int mx, my;
	const Uint32 mb = SDL_GetMouseState(&mx, &my);
	static int lastMx = -1, lastMy = -1;
	const bool mouseMoved = mx != lastMx || my != lastMy;
	lastMx = mx; lastMy = my;
	bool padTrig = false, padReload = false;
	if (aimWithPad(g, gunPad(0), padTrig, padReload))
		gunPadUsed = SDL_GetTicks();
	if (w > 0 && h > 0 && (mouseMoved || SDL_GetTicks() - gunPadUsed > 1000) && (SDL_GetWindowFlags(window) & SDL_WINDOW_MOUSE_FOCUS)) {
		g.x = (mx - x0) / w;
		g.y = (my - y0) / h;
		g.in = g.x >= 0 && g.x < 1 && g.y >= 0 && g.y < 1;
	}
	g.trigger = active && ((mb & SDL_BUTTON(SDL_BUTTON_LEFT)) || padTrig);
	g.reload = active && ((mb & SDL_BUTTON(SDL_BUTTON_RIGHT)) || padReload);
	g.start = active && (mb & SDL_BUTTON(SDL_BUTTON_MIDDLE));
	// player 2: a gamepad
	padBits2 = 0;
	if (vnba::game::profile().lightGuns >= 2) {
		Gun& g2 = guns[1];
		SDL_GameController *c = gunPad(1);
		bool t = false, r = false;
		aimWithPad(g2, c, t, r);
		if (!c) g2.in = false;
		g2.trigger = active && t;
		g2.reload = active && r;
		if (active && c) {
			if (SDL_GameControllerGetButton(c, SDL_CONTROLLER_BUTTON_START)) padBits2 |= 1 << RETRO_DEVICE_ID_JOYPAD_START;
			if (SDL_GameControllerGetButton(c, SDL_CONTROLLER_BUTTON_BACK)) padBits2 |= 1 << RETRO_DEVICE_ID_JOYPAD_SELECT;
		}
	}
	// no system cursor over the game: the crosshair shows where the gun points
	SDL_ShowCursor(active && g.in ? SDL_DISABLE : SDL_ENABLE);
}
static uint32_t keyBits;
static bool menuOpen;
static void openPad()
{
	for (int i = 0; i < SDL_NumJoysticks(); i++) {
		if (!SDL_IsGameController(i)) continue;
		const SDL_JoystickID id = SDL_JoystickGetDeviceInstanceID(i);
		auto isOpen = [&](SDL_GameController *c) { return c && SDL_JoystickInstanceID(SDL_GameControllerGetJoystick(c)) == id; };
		if (isOpen(pad) || isOpen(pad2)) continue;
		if (!pad) pad = SDL_GameControllerOpen(i);
		else if (!pad2 && vnba::game::profile().lightGuns >= 2) pad2 = SDL_GameControllerOpen(i);	// player 2's gun
	}
}
static uint16_t readPad()
{
	if (!pad) return 0;
	uint16_t b = 0;
	auto btn = [](SDL_GameControllerButton x) { return SDL_GameControllerGetButton(pad, x) != 0; };
	auto bit = [&](int id, bool on) { if (on) b |= 1 << id; };
	// face buttons in arcade order: A = button 1 (shoot), B = 2 (pass), X = 3, Y = 4
	bit(RETRO_DEVICE_ID_JOYPAD_B, btn(SDL_CONTROLLER_BUTTON_A));
	bit(RETRO_DEVICE_ID_JOYPAD_A, btn(SDL_CONTROLLER_BUTTON_B));
	bit(RETRO_DEVICE_ID_JOYPAD_Y, btn(SDL_CONTROLLER_BUTTON_X));
	bit(RETRO_DEVICE_ID_JOYPAD_X, btn(SDL_CONTROLLER_BUTTON_Y));
	bit(RETRO_DEVICE_ID_JOYPAD_L, btn(SDL_CONTROLLER_BUTTON_LEFTSHOULDER));
	bit(RETRO_DEVICE_ID_JOYPAD_R, btn(SDL_CONTROLLER_BUTTON_RIGHTSHOULDER));
	bit(RETRO_DEVICE_ID_JOYPAD_START, btn(SDL_CONTROLLER_BUTTON_START));
	bit(RETRO_DEVICE_ID_JOYPAD_SELECT, btn(SDL_CONTROLLER_BUTTON_BACK));	// coin
	const int ax = SDL_GameControllerGetAxis(pad, SDL_CONTROLLER_AXIS_LEFTX), ay = SDL_GameControllerGetAxis(pad, SDL_CONTROLLER_AXIS_LEFTY);
	bit(RETRO_DEVICE_ID_JOYPAD_UP, btn(SDL_CONTROLLER_BUTTON_DPAD_UP) || ay < -16000);
	bit(RETRO_DEVICE_ID_JOYPAD_DOWN, btn(SDL_CONTROLLER_BUTTON_DPAD_DOWN) || ay > 16000);
	bit(RETRO_DEVICE_ID_JOYPAD_LEFT, btn(SDL_CONTROLLER_BUTTON_DPAD_LEFT) || ax < -16000);
	bit(RETRO_DEVICE_ID_JOYPAD_RIGHT, btn(SDL_CONTROLLER_BUTTON_DPAD_RIGHT) || ax > 16000);
	bit(RETRO_DEVICE_ID_JOYPAD_L2, SDL_GameControllerGetAxis(pad, SDL_CONTROLLER_AXIS_TRIGGERLEFT) > 16000);
	bit(RETRO_DEVICE_ID_JOYPAD_R2, SDL_GameControllerGetAxis(pad, SDL_CONTROLLER_AXIS_TRIGGERRIGHT) > 16000);
	return b;
}
// ---- reassignable game inputs (Settings > Controls): one key and one gamepad button each,
// vnba.ini key_<id> (SDL scancode) and pad_<id> (SDL button, or 100 + axis for the triggers)
using Bind = vnba::game::Control;
static const Bind kDefaultBinds[] = {
	{ "b1", "Botón 1", "Button 1", RETRO_DEVICE_ID_JOYPAD_B, SDL_SCANCODE_Z, SDL_CONTROLLER_BUTTON_A },
	{ "b2", "Botón 2", "Button 2", RETRO_DEVICE_ID_JOYPAD_A, SDL_SCANCODE_X, SDL_CONTROLLER_BUTTON_B },
	{ "b3", "Botón 3", "Button 3", RETRO_DEVICE_ID_JOYPAD_Y, SDL_SCANCODE_C, SDL_CONTROLLER_BUTTON_X },
	{ "b4", "Botón 4", "Button 4", RETRO_DEVICE_ID_JOYPAD_X, SDL_SCANCODE_V, SDL_CONTROLLER_BUTTON_Y },
	{ "start", "Start", "Start", RETRO_DEVICE_ID_JOYPAD_START, SDL_SCANCODE_RETURN, SDL_CONTROLLER_BUTTON_START },
	{ "coin", "Moneda", "Coin", RETRO_DEVICE_ID_JOYPAD_SELECT, SDL_SCANCODE_5, SDL_CONTROLLER_BUTTON_BACK },
	{ "up", "Arriba", "Up", RETRO_DEVICE_ID_JOYPAD_UP, SDL_SCANCODE_UP, SDL_CONTROLLER_BUTTON_DPAD_UP },
	{ "down", "Abajo", "Down", RETRO_DEVICE_ID_JOYPAD_DOWN, SDL_SCANCODE_DOWN, SDL_CONTROLLER_BUTTON_DPAD_DOWN },
	{ "left", "Izquierda", "Left", RETRO_DEVICE_ID_JOYPAD_LEFT, SDL_SCANCODE_LEFT, SDL_CONTROLLER_BUTTON_DPAD_LEFT },
	{ "right", "Derecha", "Right", RETRO_DEVICE_ID_JOYPAD_RIGHT, SDL_SCANCODE_RIGHT, SDL_CONTROLLER_BUTTON_DPAD_RIGHT },
	// the cabinet's switches: the game's own test menu (difficulty, lives, gun calibration...)
	{ "test", "Test", "Test", RETRO_DEVICE_ID_JOYPAD_L3, SDL_SCANCODE_F2, -1 },
	{ "service", "Servicio", "Service", RETRO_DEVICE_ID_JOYPAD_R3, SDL_SCANCODE_F3, -1 },
};
// the list in use: the game's own (its profile) or the base's
constexpr int kMaxBinds = 24;
static const Bind *kBinds = kDefaultBinds;
static int kNumBinds = (int)(sizeof(kDefaultBinds) / sizeof(kDefaultBinds[0]));
constexpr int kNone = -1, kTrigger = 100;
static int bindKey[kMaxBinds], bindPad[kMaxBinds];
static int capturing = -1;	// waiting for a key or button for this input
static Uint32 capturedAt;	// when the last one came (the menu ignores the pad briefly)

static bool padPressed(int code)
{
	if (!pad || code == kNone) return false;
	if (code >= kTrigger) return SDL_GameControllerGetAxis(pad, (SDL_GameControllerAxis)(code - kTrigger)) > 16000;
	return SDL_GameControllerGetButton(pad, (SDL_GameControllerButton)code) != 0;
}
// the game's inputs from the gamepad, with the player's assignment (the left stick always moves)
static uint32_t readPadGame()
{
	if (!pad || (vnba::game::profile().lightGuns >= 2 && gunPad(1) == pad)) return 0;	// the pad is player 2's gun
	uint32_t b = 0;
	for (int i = 0; i < kNumBinds; i++)
		if (padPressed(bindPad[i])) b |= 1u << kBinds[i].input;
	if (GAME.analogSticks) return b;	// the sticks go to the game as they are
	const int ax = SDL_GameControllerGetAxis(pad, SDL_CONTROLLER_AXIS_LEFTX), ay = SDL_GameControllerGetAxis(pad, SDL_CONTROLLER_AXIS_LEFTY);
	if (ay < -16000) b |= 1 << RETRO_DEVICE_ID_JOYPAD_UP;
	if (ay > 16000) b |= 1 << RETRO_DEVICE_ID_JOYPAD_DOWN;
	if (ax < -16000) b |= 1 << RETRO_DEVICE_ID_JOYPAD_LEFT;
	if (ax > 16000) b |= 1 << RETRO_DEVICE_ID_JOYPAD_RIGHT;
	return b;
}
static int keyToJoy(SDL_Scancode s)
{
	for (int i = 0; i < kNumBinds; i++)
		if (bindKey[i] == (int)s) return kBinds[i].input;
	switch (s) {
	case SDL_SCANCODE_F2: return RETRO_DEVICE_ID_JOYPAD_L3;	// test
	case SDL_SCANCODE_F3: return RETRO_DEVICE_ID_JOYPAD_R3;	// service
	default: return -1;
	}
}
static std::string padName(int code, bool en)
{
	if (code == kNone) return "-";
	if (code == kTrigger + SDL_CONTROLLER_AXIS_TRIGGERLEFT) return "LT";
	if (code == kTrigger + SDL_CONTROLLER_AXIS_TRIGGERRIGHT) return "RT";
	switch (code) {
	case SDL_CONTROLLER_BUTTON_A: return "A";
	case SDL_CONTROLLER_BUTTON_B: return "B";
	case SDL_CONTROLLER_BUTTON_X: return "X";
	case SDL_CONTROLLER_BUTTON_Y: return "Y";
	case SDL_CONTROLLER_BUTTON_BACK: return "Back";
	case SDL_CONTROLLER_BUTTON_START: return "Start";
	case SDL_CONTROLLER_BUTTON_LEFTSTICK: return "L3";
	case SDL_CONTROLLER_BUTTON_RIGHTSTICK: return "R3";
	case SDL_CONTROLLER_BUTTON_LEFTSHOULDER: return "LB";
	case SDL_CONTROLLER_BUTTON_RIGHTSHOULDER: return "RB";
	case SDL_CONTROLLER_BUTTON_DPAD_UP: return en ? "D-pad up" : "Cruceta arriba";
	case SDL_CONTROLLER_BUTTON_DPAD_DOWN: return en ? "D-pad down" : "Cruceta abajo";
	case SDL_CONTROLLER_BUTTON_DPAD_LEFT: return en ? "D-pad left" : "Cruceta izq.";
	case SDL_CONTROLLER_BUTTON_DPAD_RIGHT: return en ? "D-pad right" : "Cruceta der.";
	default: return "#" + std::to_string(code);
	}
}
static std::string keyName(int sc, bool en)
{
	if (sc == kNone) return "-";
	switch (sc) {	// the names a Spanish keyboard user expects
	case SDL_SCANCODE_RETURN: return en ? "Enter" : "Intro";
	case SDL_SCANCODE_SPACE: return en ? "Space" : "Espacio";
	case SDL_SCANCODE_UP: return en ? "Up" : "Arriba";
	case SDL_SCANCODE_DOWN: return en ? "Down" : "Abajo";
	case SDL_SCANCODE_LEFT: return en ? "Left" : "Izquierda";
	case SDL_SCANCODE_RIGHT: return en ? "Right" : "Derecha";
	default: break;
	}
	const char *n = SDL_GetKeyName(SDL_GetKeyFromScancode((SDL_Scancode)sc));
	return n && *n ? n : "#" + std::to_string(sc);
}
static void loadBinds()
{
	if (GAME.controls) { kBinds = GAME.controls; kNumBinds = std::min(GAME.controlCount, kMaxBinds); }
	for (int i = 0; i < kNumBinds; i++) {
		bindKey[i] = cfg.geti(("key_" + std::string(kBinds[i].id)).c_str(), kBinds[i].key);
		bindPad[i] = cfg.geti(("pad_" + std::string(kBinds[i].id)).c_str(), kBinds[i].pad);
	}
}
static void saveBinds()
{
	for (int i = 0; i < kNumBinds; i++) {
		cfg.set(("key_" + std::string(kBinds[i].id)).c_str(), bindKey[i]);
		cfg.set(("pad_" + std::string(kBinds[i].id)).c_str(), bindPad[i]);
	}
	cfg.save();	// kept even if the program is closed abruptly
}
// give input i this key / button; an input that had it takes i's old one (swap)
static void assign(int *table, int i, int code)
{
	for (int j = 0; j < kNumBinds; j++)
		if (j != i && table[j] == code) table[j] = table[i];
	table[i] = code;
	saveBinds();
	capturing = -1;
	capturedAt = SDL_GetTicks();
}

// ============================================================ libretro callbacks
static void logCb(enum retro_log_level level, const char *fmt, ...)
{
	if (level < RETRO_LOG_WARN && !getenv("VNBA_VERBOSE")) return;
	va_list ap; va_start(ap, fmt); vfprintf(stderr, fmt, ap); va_end(ap);
}
static uintptr_t getFb() { return fbo; }
static retro_proc_address_t getProc(const char *s) { return (retro_proc_address_t)SDL_GL_GetProcAddress(s); }

static std::string dataDir, saveDir;
// a start with Vulkan or DirectX 11 in progress: if the program dies before showing the game, the next
// start uses OpenGL (otherwise a crashing driver would need vnba.ini edited by hand)
static std::string gfxMarker() { return dataDir + "/graphics_starting"; }
// why a graphics option could not be used (data/graphics.log, and the console)
static void graphicsLog(const std::string& line)
{
	fprintf(stderr, "%s\n", line.c_str());
	if (FILE *f = fopen((dataDir + "/graphics.log").c_str(), "a")) {
		fprintf(f, "%s\n", line.c_str());
		fclose(f);
	}
}
static std::map<std::string, std::string> coreOptions()
{
	std::map<std::string, std::string> o;
	o["reicast_internal_resolution"] = kResOpt[std::clamp(cfg.geti("res", 2), 0, 7)];
	// (wideNow: the game itself fits the wider view in its 640 pixels, the renderer adds nothing at the sides)
	o["reicast_widescreen_hack"] = cfg.getb("widescreen", true) && !GAME.wideNow ? "enabled" : "disabled";
	o["reicast_enable_rttb"] = GAME.rttToVram && !getenv("VNBA_NO_RTTB") ? "enabled" : "disabled";	// (VNBA_NO_RTTB: testing)
	o["reicast_alpha_sorting"] = cfg.getb("per_pixel", true) ? "per-pixel (accurate)" : "per-strip (fast)";
	o["reicast_native_depth_interpolation"] = cfg.getb("native_depth", true) ? "enabled" : "disabled";
	o["reicast_oit_layers"] = "64";
	o["reicast_region"] = kRegionOpt[std::clamp(cfg.geti("region", 1), 0, 3)];
	o["reicast_threaded_rendering"] = getenv("VNBA_SYNC_RENDER") ? "disabled" : "enabled";	// tests: deterministic frames
	o["reicast_anisotropic_filtering"] = "4";
	o["reicast_texture_filtering"] = cfg.getb("smooth_2d", false) ? "linear" : "default";	// "Smooth 2D images"
	o["reicast_enable_dsp"] = cfg.getb("dsp", true) ? "enabled" : "disabled";	// the sound chip's effects
	return o;
}
static bool envCb(unsigned cmd, void *data)
{
	switch (cmd) {
	case RETRO_ENVIRONMENT_GET_LOG_INTERFACE: ((retro_log_callback *)data)->log = logCb; return true;
	case RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY: *(const char **)data = dataDir.c_str(); return true;
	case RETRO_ENVIRONMENT_GET_SAVE_DIRECTORY: *(const char **)data = saveDir.c_str(); return true;
	case RETRO_ENVIRONMENT_SET_PIXEL_FORMAT: return true;
	case RETRO_ENVIRONMENT_GET_PREFERRED_HW_RENDER: *(unsigned *)data = useVk ? RETRO_HW_CONTEXT_VULKAN : RETRO_HW_CONTEXT_OPENGL_CORE; return true;
	case RETRO_ENVIRONMENT_SET_HW_RENDER: {
		auto *h = (retro_hw_render_callback *)data;
		if (h->context_type != RETRO_HW_CONTEXT_OPENGL_CORE && h->context_type != RETRO_HW_CONTEXT_OPENGL) return false;
		h->get_current_framebuffer = getFb;
		h->get_proc_address = getProc;
		hw = *h;
		return true; }
	case RETRO_ENVIRONMENT_GET_VARIABLE: {
		auto *v = (retro_variable *)data;
		static std::map<std::string, std::string> o;
		o = coreOptions();
		auto it = o.find(v->key);
		if (it == o.end()) return false;
		v->value = it->second.c_str();
		return true; }
	case RETRO_ENVIRONMENT_GET_VARIABLE_UPDATE: *(bool *)data = optionsChanged; optionsChanged = false; return true;
	case RETRO_ENVIRONMENT_GET_INPUT_BITMASKS: return true;
	case RETRO_ENVIRONMENT_SET_GEOMETRY: return true;
	case RETRO_ENVIRONMENT_SET_SYSTEM_AV_INFO: {
		auto *av = (retro_system_av_info *)data;
		if (useGL()) ensureFbo(av->geometry.max_width, av->geometry.max_height);
		return true; }
	case RETRO_ENVIRONMENT_GET_CORE_OPTIONS_VERSION: *(unsigned *)data = 0; return true;
	case RETRO_ENVIRONMENT_GET_LANGUAGE: *(unsigned *)data = RETRO_LANGUAGE_ENGLISH; return true;
	default: return false;
	}
}
static void videoCb(const void *data, unsigned w, unsigned h, size_t)
{
	if (data == RETRO_HW_FRAME_BUFFER_VALID) { frameW = (int)w; frameH = (int)h; }
}
static void inputPoll() {}
// analog sticks and triggers (games with analogSticks): the gamepad, or the keys of the stick's
// directions (controls 16-19), which push it gradually
static int16_t analogState(unsigned index, unsigned id)
{
	auto axis = [](SDL_GameControllerAxis a) { return pad ? (int)SDL_GameControllerGetAxis(pad, a) : 0; };
	auto dead = [](int v) { return std::abs(v) < 4000 ? 0 : (int)((std::abs(v) - 4000) * (32767.0 / (32767 - 4000))) * (v < 0 ? -1 : 1); };
	if (index == RETRO_DEVICE_INDEX_ANALOG_BUTTON) {
		// a trigger assigned to its own axis keeps its travel
		const int joy = (int)id;
		for (int i = 0; i < kNumBinds; i++)
			if (kBinds[i].input == joy)
				return bindPad[i] >= kTrigger ? (int16_t)std::clamp(axis((SDL_GameControllerAxis)(bindPad[i] - kTrigger)), 0, 32767) : 0;
		// not one of the game's controls: the trigger itself
		return joy == RETRO_DEVICE_ID_JOYPAD_L2 ? (int16_t)axis(SDL_CONTROLLER_AXIS_TRIGGERLEFT)
				: joy == RETRO_DEVICE_ID_JOYPAD_R2 ? (int16_t)axis(SDL_CONTROLLER_AXIS_TRIGGERRIGHT) : 0;
	}
	const bool x = id == RETRO_DEVICE_ID_ANALOG_X;
	if (index == RETRO_DEVICE_INDEX_ANALOG_RIGHT)
		return (int16_t)dead(axis(x ? SDL_CONTROLLER_AXIS_RIGHTX : SDL_CONTROLLER_AXIS_RIGHTY));
	static float key[2];
	const float want = x ? (float)(padBits >> 19 & 1) - (float)(padBits >> 18 & 1) : (float)(padBits >> 17 & 1) - (float)(padBits >> 16 & 1);
	float& k = key[x ? 0 : 1];
	k += std::clamp(want - k, -0.2f, 0.2f);	// about five frames from side to side
	const int v = dead(axis(x ? SDL_CONTROLLER_AXIS_LEFTX : SDL_CONTROLLER_AXIS_LEFTY)) + (int)(k * 32767);
	return (int16_t)std::clamp(v, -32767, 32767);
}
static int16_t inputState(unsigned port, unsigned device, unsigned index, unsigned id)
{
#ifdef VNBA_NETPLAY
	if (device == RETRO_DEVICE_JOYPAD && (netplay::running() || netZero)) {	// online: both players, the same on both sides
		const uint16_t b = port < 2 && !netZero ? netIn[port] : 0;
		return id == RETRO_DEVICE_ID_JOYPAD_MASK ? (int16_t)b : (b >> id) & 1;
	}
#endif
	if (device == RETRO_DEVICE_LIGHTGUN && port < 2 && (int)port < vnba::game::profile().lightGuns) {
		const Gun& g = guns[port];
		switch (id) {
		case RETRO_DEVICE_ID_LIGHTGUN_SCREEN_X: return (int16_t)std::clamp((g.x * 2 - 1) * 0x7fff, -32767.f, 32767.f);
		case RETRO_DEVICE_ID_LIGHTGUN_SCREEN_Y: return (int16_t)std::clamp((g.y * 2 - 1) * 0x7fff, -32767.f, 32767.f);
		case RETRO_DEVICE_ID_LIGHTGUN_IS_OFFSCREEN: return !g.in;
		case RETRO_DEVICE_ID_LIGHTGUN_TRIGGER: return !menuOpen && g.trigger;
		case RETRO_DEVICE_ID_LIGHTGUN_RELOAD: return !menuOpen && g.reload;
		default: return 0;
		}
	}
	if (port == 1 && device == RETRO_DEVICE_JOYPAD && !menuOpen && vnba::game::profile().lightGuns >= 2) {	// (no online play in light gun games)
		if (id == RETRO_DEVICE_ID_JOYPAD_MASK) return (int16_t)padBits2;
		return (padBits2 >> id) & 1;
	}
	if (port == 0 && device == RETRO_DEVICE_ANALOG && GAME.analogSticks && !menuOpen) return analogState(index, id);
	if (port != 0 || device != RETRO_DEVICE_JOYPAD || menuOpen) return 0;
	if (id == RETRO_DEVICE_ID_JOYPAD_MASK) return (int16_t)padBits;
	return (padBits >> id) & 1;
}

// online: a hash of the main RAM, compared by both sides every few seconds
static uint64_t ramHash()
{
	const uint8_t *p = (const uint8_t *)core.retro_get_memory_data(RETRO_MEMORY_SYSTEM_RAM);
	const size_t n = core.retro_get_memory_size(RETRO_MEMORY_SYSTEM_RAM);
	uint64_t h = 1469598103934665603ull;
	if (p)
		for (size_t i = 0; i + 8 <= n; i += 8) {
			uint64_t w;
			memcpy(&w, p + i, 8);
			h = (h ^ w) * 1099511628211ull;
		}
	return h;
}

// ============================================================ game control
static void applyWidescreenEnv()
{
	// the recompiled game's native widescreen ("stretch": camera 16:9, scoreboard 4:3)
#ifdef _WIN32
	_putenv_s("VNBA_WS_MODE", cfg.getb("widescreen", true) ? "stretch" : "off");
#else
	setenv("VNBA_WS_MODE", cfg.getb("widescreen", true) ? "stretch" : "off", 1);
#endif
}
static void resetGame()
{
	applyWidescreenEnv();
	optionsChanged = true;
	core.retro_reset();
}
// (games with several titles: each title its own slots)
static std::string statePath(int slot)
{
	return saveDir + "/states/" + (GAME.titleCount > 1 ? std::string(GAME.id) + "_" : std::string()) + "slot" + std::to_string(slot + 1) + ".state";
}
static bool saveState(int slot)
{
	size_t n = core.retro_serialize_size();
	std::vector<uint8_t> buf(n);
	if (!n || !core.retro_serialize(buf.data(), n)) return false;
	mkdir_p((saveDir + "/states").c_str());
	FILE *f = fopen(statePath(slot).c_str(), "wb");
	if (!f) return false;
	fwrite(buf.data(), 1, n, f); fclose(f);
	return true;
}
static bool loadState(int slot)
{
	FILE *f = fopen(statePath(slot).c_str(), "rb");
	if (!f) return false;
	std::vector<uint8_t> buf;
	uint8_t tmp[65536]; size_t r;
	while ((r = fread(tmp, 1, sizeof(tmp), f)) > 0) buf.insert(buf.end(), tmp, tmp + r);
	fclose(f);
	return core.retro_unserialize(buf.data(), buf.size());
}
static time_t stateTime(int slot) { struct stat st; return stat(statePath(slot).c_str(), &st) == 0 ? st.st_mtime : 0; }

// built-in cheats (the game's profile): values kept in place every frame
static void applyCheats()
{
	if (GAME.machine) {	// another board: its engine applies them
		for (int i = 0; i < GAME.cheatCount; i++) vnba::game::setCheat(i, cfg.getb(("cheat" + std::to_string(i)).c_str(), false));
		return;
	}
	uint8_t *ram = (uint8_t *)core.retro_get_memory_data(RETRO_MEMORY_SYSTEM_RAM);
	size_t sz = core.retro_get_memory_size(RETRO_MEMORY_SYSTEM_RAM);
	if (!ram) return;
	for (int i = 0; i < GAME.cheatCount; i++) {
		if (!cfg.getb(("cheat" + std::to_string(i)).c_str(), false)) continue;
		const vnba::game::Cheat& c = GAME.cheats[i];
		if (c.addr + c.size > sz) continue;
		uint32_t cur = 0; memcpy(&cur, ram + c.addr, c.size);
		if (cur == 0 && c.whileNonZero) continue;
		for (int k = 0; k < std::max(1, c.repeat); k++) {
			const uint32_t a = c.addr + k * c.stride;
			if (a + c.size <= sz) memcpy(ram + a, &c.value, c.size);
		}
	}
}

static bool quitRequested;
static void setFullscreen(bool on)
{
	SDL_SetWindowFullscreen(window, on ? SDL_WINDOW_FULLSCREEN_DESKTOP : 0);
	SDL_ShowCursor(on ? SDL_DISABLE : SDL_ENABLE);
	cfg.set("fullscreen", on); cfg.save();
}

static void messageBox(const char *text)
{
	fprintf(stderr, "%s\n", text);
	if (!getenv("VNBA_SHOT")) SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_WARNING, VNBA_TITLE, text, window);
}

// ============================================================ updates, building the game code
static void startUpdateCheck()
{
	makeDir(path("update"));
	updater::setDownloadDir(path("update/"));
	updater::check();
}

// runs the builder in its own window (the program closes so the game module can be replaced)
static bool startBuilder()
{
#ifdef _WIN32
	const std::string bat = path(GAME.builderWin);
	if (!exists(bat)) return false;
	std::wstring cmd = L"cmd.exe /c start \"\" \"" + utf8ToWide(bat) + L"\"";
	STARTUPINFOW si {};
	si.cb = sizeof(si);
	PROCESS_INFORMATION pi {};
	const std::wstring dir = utf8ToWide(path(""));
	if (!CreateProcessW(nullptr, &cmd[0], nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, dir.c_str(), &si, &pi)) return false;
	CloseHandle(pi.hThread);
	CloseHandle(pi.hProcess);
	return true;
#else
	const std::string sh = path(GAME.builderLinux);
	if (!exists(sh)) return false;
	const std::string q = "'" + sh + "'";
	for (const char *t : { "konsole -e", "gnome-terminal --", "xfce4-terminal -x", "x-terminal-emulator -e", "xterm -e" }) {
		const std::string prog = std::string(t).substr(0, std::string(t).find(' '));
		if (system(("command -v " + prog + " >/dev/null 2>&1").c_str()) == 0)
			return system(("cd '" + path("") + "' && setsid " + std::string(t) + " bash " + q + " >/dev/null 2>&1 &").c_str()) == 0;
	}
	return false;
#endif
}

// ============================================================ menu host
class NativeHost : public VnbaMenuHost
{
public:
	std::string T(const char *es, const char *en) { return english() ? en : es; }
	bool english() override
	{
		std::string l = cfg.gets("lang", "");
		if (l.empty()) {
			char **loc = nullptr;
#if SDL_VERSION_ATLEAST(2, 0, 14)
			SDL_Locale *ls = SDL_GetPreferredLocales();
			if (ls) { l = ls[0].language ? ls[0].language : ""; SDL_free(ls); }
#endif
			(void)loc;
		}
		return l.rfind("es", 0) != 0;
	}
	// one renderer (the project's own, always sorting per pixel): no API or sorting choice
	bool hasRow(VnbaRow row) override 
	{
		const uint32_t h = GAME.hidden;
		return row != VR_ADVANCED && row != VR_SORT && !(row == VR_REGION && (h & vnba::game::HideRegion))
				&& !(row == VR_TEXFILTER && (h & vnba::game::HideSmooth2d)) && !(row == VR_DSP && (h & vnba::game::HideDsp));
	}
	int cheatCount() override { return GAME.cheatCount; }
	std::string cheatName(int i) override { return english() ? GAME.cheats[i].en : GAME.cheats[i].es; }
	std::string value(VnbaRow row) override
	{
		char v[96] = "";
		switch (row) {
		case VR_SLOT: {
			int s = cfg.geti("slot", 0);
			time_t t = stateTime(s);
			char d[32] = "";
			if (t) strftime(d, sizeof(d), "%d/%m %H:%M", localtime(&t));
			snprintf(v, sizeof(v), "%d  ·  %s", s + 1, t ? d : T("vacía", "empty").c_str());
			break; }
		case VR_RES: {
			float k = kScales[std::clamp(cfg.geti("res", 2), 0, 7)];
			snprintf(v, sizeof(v), "%gx  ·  %dx%d", k, (int)((vnba::game::profile().widescreen && cfg.getb("widescreen", true) ? 854 : 640) * k), (int)(480 * k));
			break; }
		case VR_API: snprintf(v, sizeof(v), "%s", gfxName(cfg.gets("gfx", "opengl"))); break;
		case VR_LATENCY: snprintf(v, sizeof(v), "%d ms", kLatency[std::clamp(cfg.geti("latency", 2), 0, 4)]); break;
		case VR_REGION: {
			static const char *es[4] = { "Japón", "EE. UU.", "Exportación", "Corea" }, *e[4] = { "Japan", "USA", "Export", "Korea" };
			snprintf(v, sizeof(v), "%s", (english() ? e : es)[std::clamp(cfg.geti("region", 1), 0, 3)]);
			break; }
		case VR_UPDATE: return updater::status(english());
		case VR_LANG: {
			std::string l = cfg.gets("lang", "");
			snprintf(v, sizeof(v), "%s", l.empty() ? "Auto" : l == "es" ? "Español" : "English");
			break; }
		case VR_NET_ADDR:
			if (editing == VR_NET_ADDR) return editBuf + "_";
			return cfg.gets("net_addr", "").empty() ? T("(escribe la IP)", "(type the IP)") : cfg.gets("net_addr", "");
		case VR_NET_PORT:
			if (editing == VR_NET_PORT) return editBuf + "_";
			snprintf(v, sizeof(v), "%d", cfg.geti("net_port", 19713));
			break;
		case VR_NET_DELAY: snprintf(v, sizeof(v), "%d", std::clamp(cfg.geti("net_delay", 2), 1, 8)); break;
		default: break;
		}
		return v;
	}
#ifdef VNBA_NETPLAY
	bool netAvailable() override { return vnba::game::profile().lightGuns == 0 && !(GAME.hidden & vnba::game::HideOnline); }	// (gun positions are not sent yet)
	bool netActive() override { return netplay::active(); }
	std::string netStatus() override
	{
		const int port = cfg.geti("net_port", netplay::kDefaultPort);
		const std::string ips = netplay::localAddresses();
		switch (netplay::phase()) {
		case netplay::Phase::Off:
			return T("Sin conexión", "Not connected") + (ips.empty() ? "" : T(" · tu IP local: ", " · your local IP: ") + ips);
		case netplay::Phase::Waiting:
			return T("Esperando jugador en el puerto ", "Waiting for a player on port ") + std::to_string(port)
					+ (ips.empty() ? "" : " · IP: " + ips);
		default:
			return netplay::status(english());
		}
	}
#endif
	int bindCount() override { return kNumBinds; }
	std::string bindName(int i) override { return english() ? kBinds[i].en : kBinds[i].es; }
	std::string bindValue(int i) override
	{
		if (i == capturing) return english() ? "Press a key or button..." : "Pulsa una tecla o botón...";
		return keyName(bindKey[i], english()) + "  ·  " + padName(bindPad[i], english());
	}
	bool toggled(VnbaRow row, int arg) override
	{
		switch (row) {
		case VR_WIDE: return cfg.getb("widescreen", true);
		case VR_DSP: return cfg.getb("dsp", true);
		case VR_FXAA: return cfg.getb("fxaa", false);
		case VR_TEXFILTER: return cfg.getb("smooth_2d", false);
		case VR_FPS: return cfg.getb("show_fps", false);
		case VR_SORT: return cfg.getb("per_pixel", true);
		case VR_VSYNC: return cfg.getb("vsync", true);
		case VR_FULL: return (SDL_GetWindowFlags(window) & SDL_WINDOW_FULLSCREEN) != 0;
		case VR_CHEAT: return cfg.getb(("cheat" + std::to_string(arg)).c_str(), false);
		case VR_GAMEOPT: return vnba::game::option(arg) != 0;
		case VR_GUN2: return gun2FirstPad();
		case VR_SHOWL: return cfg.getb("show_launcher", true);
		case VR_UPDATE_AUTO: return cfg.getb("update_check", true);
		default: return false;
		}
	}
	int slider(VnbaRow) override { return cfg.geti("volume", 100); }
	std::string change(VnbaRow row, int arg, int d) override
	{
		int fwd = d ? d : 1;
		auto onOff = [&](bool cur) { return d ? d > 0 : !cur; };
		std::string msg;
#ifdef VNBA_NETPLAY
		if (netplay::active() && (row == VR_WIDE || row == VR_REGION || row == VR_CHEAT))	// would desync the two games
			return T("No disponible en una partida online", "Not available in an online game");
#endif
		switch (row) {
		case VR_NET_ADDR: case VR_NET_PORT:	// type it (Enter keeps it, Esc cancels)
			if (d == 0) {
				editing = row;
				editBuf = row == VR_NET_ADDR ? cfg.gets("net_addr", "") : std::to_string(cfg.geti("net_port", 19713));
				SDL_StartTextInput();
			}
			return "";
		case VR_NET_DELAY: cfg.set("net_delay", (std::clamp(cfg.geti("net_delay", 2), 1, 8) - 1 + fwd + 8) % 8 + 1); break;
		case VR_SLOT: cfg.set("slot", (cfg.geti("slot", 0) + fwd + 10) % 10); break;
		case VR_BIND: if (!d) capturing = arg; break;	// the next key or button goes to this input
		case VR_RES: {
			int i = cfg.geti("res", 2), n = std::clamp(i + fwd, 0, 7);
			if (!d && n == i) n = 0;
			cfg.set("res", n); optionsChanged = true;
			break; }
		case VR_WIDE:
			cfg.set("widescreen", onOff(cfg.getb("widescreen", true)));
			if (running) { cfg.save(); resetGame(); resume(); return ""; }
			applyWidescreenEnv(); optionsChanged = true;
			break;
		case VR_FXAA: cfg.set("fxaa", onOff(cfg.getb("fxaa", false))); break;
		case VR_TEXFILTER: cfg.set("smooth_2d", onOff(cfg.getb("smooth_2d", false))); optionsChanged = true; break;
		case VR_FPS: cfg.set("show_fps", onOff(cfg.getb("show_fps", false))); break;
		case VR_SORT:
			cfg.set("per_pixel", onOff(cfg.getb("per_pixel", true)));
			optionsChanged = true;	// at once (the renderer reads it every frame)
			break;
		case VR_API:
			{	// OpenGL -> Vulkan (-> DirectX 11 on Windows) -> OpenGL
				const std::string g = cfg.gets("gfx", "opengl");
#ifdef _WIN32
				cfg.set("gfx", std::string(g == "vulkan" ? "d3d11" : g == "d3d11" ? "opengl" : "vulkan"));
#else
				cfg.set("gfx", std::string(g == "vulkan" ? "opengl" : "vulkan"));
#endif
			}
			msg = T("Se aplica la próxima vez que abras el programa", "Applies the next time the program starts");
			break;
		case VR_VSYNC:
			cfg.set("vsync", onOff(cfg.getb("vsync", true)));
			if (useVk) vkp::setVsync(cfg.getb("vsync", true));
#ifdef _WIN32
			else if (useD3D) d3dp::setVsync(cfg.getb("vsync", true));
#endif
			else SDL_GL_SetSwapInterval(cfg.getb("vsync", true) ? 1 : 0);
			break;
		case VR_FULL: setFullscreen(onOff((SDL_GetWindowFlags(window) & SDL_WINDOW_FULLSCREEN) != 0)); return "";
		case VR_VOL: cfg.set("volume", std::clamp(cfg.geti("volume", 100) + fwd * 10, 0, 100)); break;
		case VR_LATENCY: cfg.set("latency", std::clamp(cfg.geti("latency", 2) + fwd, 0, 4)); break;
		case VR_DSP: cfg.set("dsp", onOff(cfg.getb("dsp", true))); optionsChanged = true; break;
		case VR_CHEAT: { std::string k = "cheat" + std::to_string(arg); cfg.set(k.c_str(), onOff(cfg.getb(k.c_str(), false))); break; }
		case VR_GUN2: cfg.set("gun2_pad1", onOff(gun2FirstPad())); break;
		case VR_GAMEOPT: {	// the game's own settings (its profile), read by its code every frame
			const vnba::game::Option& o = GAME.options[arg];
			const int n = o.choicesEs ? o.count : 2;
			const int v = ((vnba::game::option(arg) + (d == 0 ? 1 : d)) % n + n) % n;
			vnba::game::setOption(arg, v);
			cfg.set((std::string("game_") + o.key).c_str(), v);
			break;
		}
		case VR_REGION:
			cfg.set("region", (cfg.geti("region", 1) + fwd + 4) % 4);
			msg = T("Se aplica la próxima vez que abras el programa", "Applies the next time the program starts");
			break;
		case VR_LANG: {
			std::string l = cfg.gets("lang", "");
			int i = l.empty() ? 0 : l == "es" ? 1 : 2;
			i = (i + fwd + 3) % 3;
			cfg.set("lang", std::string(i == 0 ? "" : i == 1 ? "es" : "en"));
			break; }
		case VR_SHOWL: cfg.set("show_launcher", onOff(cfg.getb("show_launcher", true))); break;
		case VR_UPDATE_AUTO: cfg.set("update_check", onOff(cfg.getb("update_check", true))); break;
		case VR_UPDATE:	// one row: check -> download -> install and restart
			if (d != 0) return "";
			switch (updater::state()) {
			case updater::State::Available: updater::download(); break;
			case updater::State::Ready: {
				std::string err;
				if (!updater::install(path(""), err)) return T("No se pudo instalar: ", "Could not install: ") + err;
				quit();
				return "";
			}
			case updater::State::Checking: case updater::State::Downloading: break;
			default: startUpdateCheck(); break;
			}
			return "";
		default: return "";
		}
		cfg.save();
		return msg;
	}
	std::string action(VnbaRow row) override
	{
#ifdef VNBA_NETPLAY
		if (netplay::active() && (row == VR_RESET || row == VR_SAVE || row == VR_LOAD))
			return T("No disponible en una partida online", "Not available in an online game");
		if (row == VR_NET_HOST || row == VR_NET_JOIN) {
			if (!gameLoaded || !core.retro_vnba_block_count || core.retro_vnba_block_count() == 0)
				return T("Falta el código del juego: ejecuta build_game una vez.", "The game code is missing: run build_game once.");
			netplay::Match m;
			m.gameKey = (uint32_t)core.retro_vnba_block_count() * 2654435761u ^ (uint32_t)fileSize(romPath);
			m.region = (uint8_t)cfg.geti("region", 1);
			m.widescreen = cfg.getb("widescreen", true) ? 1 : 0;
			const int port = cfg.geti("net_port", netplay::kDefaultPort);
			std::string err;
			if (row == VR_NET_HOST) {
				if (!netplay::host(port, std::clamp(cfg.geti("net_delay", 2), 1, 8), m, err))
					return T("No se pudo abrir el puerto ", "Could not open port ") + std::to_string(port);
			}
			else {
				const std::string addr = cfg.gets("net_addr", "");
				if (addr.empty()) return T("Escribe antes la dirección del anfitrión", "Type the host's address first");
				if (!netplay::join(addr, port, m, err)) return T("Dirección no válida: ", "Invalid address: ") + addr;
			}
			return "";
		}
		if (row == VR_NET_LEAVE) { netplay::stop(); return T("Has salido de la partida online", "You left the online game"); }
#endif
		if (row == VR_REBUILD) {
			if (!startBuilder()) return T("Cierra el programa y ejecuta build_game", "Close the program and run build_game");
			quit();
			return "";
		}
		switch (row) {
		case VR_CONTINUE: resume(); break;
		case VR_RESET: resetGame(); resume(); break;
		case VR_BINDRESET:
			for (int i = 0; i < kNumBinds; i++) { bindKey[i] = kBinds[i].key; bindPad[i] = kBinds[i].pad; }
			saveBinds();
			capturing = -1;
			return T("Controles restablecidos", "Controls restored");
		case VR_SAVE:
			if (!saveState(cfg.geti("slot", 0))) return T("No se ha podido guardar", "Could not save");
			resume();
			break;
		case VR_LOAD:
			if (!loadState(cfg.geti("slot", 0))) return T("La ranura está vacía", "The slot is empty");
			resume();
			break;
		case VR_QUIT: quit(); break;
		default: break;
		}
		return "";
	}
	VnbaMenuStatus status() override
	{
		VnbaMenuStatus s;
		if (exists(romPath)) s.rom = GAME.discFolder ? romPath.substr(romPath.find_last_of("/\\") + 1) : std::string(GAME.romZip);
		s.blocks = core.retro_vnba_block_count ? core.retro_vnba_block_count() : 0;
		s.graphics = useVk ? "Vulkan · " + vkp::deviceName().substr(0, vkp::deviceName().find(" (")) : std::string("OpenGL 4.3") + T(" · por píxel", " · per pixel");
#ifdef _WIN32
		if (useD3D) s.graphics = "DirectX 11 · " + d3dp::deviceName();
#endif
		if (pad) s.gamepad = SDL_GameControllerName(pad) ? SDL_GameControllerName(pad) : "Gamepad";
		return s;
	}
	bool padConnected() override { return pad != nullptr; }
	void startGame() override
	{
		if (!gameLoaded || !core.retro_vnba_block_count || core.retro_vnba_block_count() == 0) {
			messageBox(T("Falta el código del juego: ejecuta build_game una vez.", "The game code is missing: run build_game once.").c_str());
			return;
		}
		running = true; menuOpen = false;
	}
	void quit() override { cfg.save(); quitRequested = true; }
	// games with several titles: the launcher's left / right picks another one; the program starts
	// again with it (each title has its own ROM, game code and boot snapshot)
	void switchTitle(int d) override
	{
		const int n = GAME.titleCount;
		if (n <= 1) return;
		const int next = (vnba::game::titleIndex() + d + n) % n;
		cfg.set("title", std::string(GAME.titles[next]->id));
		cfg.save();
		restartRequested = true;
		quitRequested = true;
	}
	void resume() override { menuOpen = false; }
	double time() override { return SDL_GetTicks() / 1000.0; }
} host;

// ============================================================ main
static std::string findExeDir(const char *argv0)
{
	char *b = SDL_GetBasePath();
	std::string d = b ? b : ".";
	if (b) SDL_free(b);
	while (!d.empty() && (d.back() == '/' || d.back() == '\\')) d.pop_back();
	(void)argv0;
	return d;
}
// Dreamcast games: the disc image (.chd / .gdi) in the profile's folder, in 'roms' or next to the program
static std::string findDisc()
{
	for (const std::string& dir : { std::string(GAME.discFolder), std::string("roms"), std::string() }) {
		std::error_code ec;
		std::string found;
		const std::string folder = dir.empty() ? path("") : path(dir + "/");
		for (const auto& e : std::filesystem::directory_iterator(std::filesystem::u8path(folder), ec)) {
			std::string name = e.path().filename().u8string();
			std::string low = name;
			for (char& c : low) c = (char)tolower((unsigned char)c);
			if (low.size() > 4 && (low.substr(low.size() - 4) == ".chd" || low.substr(low.size() - 4) == ".gdi")
					&& (found.empty() || low < found)) {
				found = low;
				romPath = folder + name;
			}
		}
		if (!found.empty()) return romPath;
	}
	return path(std::string(GAME.discFolder) + "/disc.chd");	// (missing: what the messages show)
}
static void message(const std::string& es, const std::string& en)
{
	std::string m = es + "\n\n" + en;
	fprintf(stderr, "%s\n", m.c_str());
	if (!getenv("VNBA_SHOT")) SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, VNBA_TITLE, m.c_str(), window);
}

// the light guns' crosshairs as rectangles (OpenGL NDC) for a drawable of dw x dh pixels:
// a dark outline, then the player's color (red, blue), with a gap in the middle
static int crosshairQuads(int dw, int dh, const float gr[4], float rects[][4], float cols[][4], int max)
{
	int n = 0;
	static const float colors[2][3] = { { 1.f, 0.15f, 0.1f }, { 0.2f, 0.55f, 1.f } };
	const float px = 2.f / dw, py = 2.f / dh;	// one pixel in NDC
	const float arm = std::max(6.f, dh / 45.f), gap = std::max(2.f, dh / 220.f), th = std::max(2.f, dh / 360.f);
	for (int p = 0; p < 2 && p < vnba::game::profile().lightGuns; p++) {
		const Gun& g = guns[p];
		if (!g.in) continue;
		const float cx = gr[0] + (gr[2] - gr[0]) * g.x, cy = gr[3] - (gr[3] - gr[1]) * g.y;
		for (int pass = 0; pass < 2; pass++) {
			const float o = pass == 0 ? 1.f : 0.f;	// the outline is one pixel larger
			const float bars[4][4] = {
				{ -(arm + o), -(th / 2 + o), -(gap - o), th / 2 + o }, { gap - o, -(th / 2 + o), arm + o, th / 2 + o },
				{ -(th / 2 + o), -(arm + o), th / 2 + o, -(gap - o) }, { -(th / 2 + o), gap - o, th / 2 + o, arm + o } };
			for (const auto& b : bars) {
				if (n >= max) return n;
				rects[n][0] = cx + b[0] * px; rects[n][1] = cy + b[1] * py; rects[n][2] = cx + b[2] * px; rects[n][3] = cy + b[3] * py;
				if (pass == 0) { cols[n][0] = cols[n][1] = cols[n][2] = 0.f; cols[n][3] = 0.6f; }
				else { cols[n][0] = colors[p][0]; cols[n][1] = colors[p][1]; cols[n][2] = colors[p][2]; cols[n][3] = 1.f; }
				n++;
			}
		}
	}
	return n;
}

static bool gun2FirstPad() { return cfg.getb("gun2_pad1", false); }

static float gamePictureAspect()
{
	return GAME.widescreen && cfg.getb("widescreen", true) && (!GAME.wideNow || GAME.wideNow()) ? 16.f / 9.f : 4.f / 3.f;
}
static void gamePictureRect(float& x0, float& y0, float& w, float& h)
{
	int ww = 0, wh = 0;
	SDL_GetWindowSize(window, &ww, &wh);
	const float aspect = gamePictureAspect();
	w = (float)ww; h = (float)wh;
	if (wh > 0 && (float)ww / wh > aspect) w = wh * aspect; else if (wh > 0) h = ww / aspect;
	x0 = (ww - w) / 2; y0 = (wh - h) / 2;
}

int main(int argc, char **argv)
{
	SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
	if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_GAMECONTROLLER) != 0) { fprintf(stderr, "SDL: %s\n", SDL_GetError()); return 1; }
	exeDir = findExeDir(argv[0]);
	cfg.load(path("vnba.ini"));
	programArgv = argv;
	// games with several titles: VNBA_TITLE (builder) or the last one played
	if (GAME.titleCount > 1) {
		const char *t = getenv("VNBA_TITLE");
		const std::string want = t ? std::string(t) : cfg.gets("title", GAME.titles[0]->id);
		for (int i = 0; i < GAME.titleCount; i++)
			if (want == GAME.titles[i]->id)
				vnba::game::setTitleIndex(i);
	}
	loadBinds();
	for (int i = 0; i < GAME.optionCount; i++)	// the game's own settings
		vnba::game::setOption(i, cfg.geti((std::string("game_") + GAME.options[i].key).c_str(), GAME.options[i].defaultValue));
	dataDir = path("data");
	saveDir = path("data/saves");
	mkdir_p(dataDir.c_str()); mkdir_p(saveDir.c_str());
	romPath = GAME.discFolder ? findDisc() : path(std::string("roms/") + GAME.romZip);
	if (!GAME.discFolder)
		for (const char *z : { GAME.romZip, GAME.romZipAlt })
			for (const char *dir : { "roms/", "" })
				if (z && !exists(romPath) && exists(path(std::string(dir) + z))) romPath = path(std::string(dir) + z);
	vnba::game::setMenusInSpanish(!host.english());
	const bool generating = getenv("VNBA_GENERATE") != nullptr;
#ifdef _WIN32
	_putenv_s("VNBA_DATA_DIR", dataDir.c_str());
#else
	setenv("VNBA_DATA_DIR", dataDir.c_str(), 1);
#endif
	applyWidescreenEnv();
	// graphics: Vulkan 1.3 (option "Graphics API"), else OpenGL 4.3 core (3.3: menus only, no picture)
	const int ww = cfg.geti("window_w", 1280), wh = cfg.geti("window_h", 720);
	std::string vkError;
	if (cfg.gets("gfx", "opengl") != "opengl" && !generating && exists(gfxMarker())) {
		graphicsLog(std::string(gfxName(cfg.gets("gfx", "opengl"))) + ": the last start stopped before showing the game (using OpenGL)");
		cfg.set("gfx", std::string("opengl"));
		cfg.save();
	}
	std::remove(gfxMarker().c_str());
	if (cfg.gets("gfx", "opengl") != "opengl" && !generating)
		if (FILE *f = fopen(gfxMarker().c_str(), "w")) fclose(f);
#ifdef _WIN32
	if (cfg.gets("gfx", "opengl") == "d3d11" && !generating) {
		std::string d3dError;
		window = SDL_CreateWindow(VNBA_TITLE, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED, ww, wh,
				SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI);
		if (!window) d3dError = SDL_GetError();
		else if (d3dp::init(window, cfg.getb("vsync", true), d3dError)) useD3D = true;
		else { d3dp::shutdown(); SDL_DestroyWindow(window); window = nullptr; }
		if (!useD3D) graphicsLog("DirectX 11: " + d3dError + " (using OpenGL)");
	}
#endif
	if (cfg.gets("gfx", "opengl") == "vulkan" && !generating) {
		window = SDL_CreateWindow(VNBA_TITLE, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED, ww, wh,
				SDL_WINDOW_VULKAN | SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI);
		if (!window) vkError = SDL_GetError();
		else if (vkp::init(window, cfg.getb("vsync", true), vkError)) useVk = true;
		else { vkp::shutdown(); SDL_DestroyWindow(window); window = nullptr; }
		if (!useVk) graphicsLog("Vulkan: " + vkError + " (using OpenGL)");
	}
	if (useGL()) {
		SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_CORE);
		SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);
		SDL_GL_SetAttribute(SDL_GL_DEPTH_SIZE, 24);
		SDL_GL_SetAttribute(SDL_GL_STENCIL_SIZE, 8);
		const Uint32 wflags = SDL_WINDOW_OPENGL | SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI | (generating ? SDL_WINDOW_HIDDEN : 0);
		for (int v : { 43, 33 }) {
			SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, v / 10);
			SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, v % 10);
			window = SDL_CreateWindow(VNBA_TITLE, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED, ww, wh, wflags);
			if (window && (glctx = SDL_GL_CreateContext(window)) != nullptr) break;
			if (window) { SDL_DestroyWindow(window); window = nullptr; }
			if (v == 43)	// no OpenGL 4.3: the core's renderer cannot start (nothing is drawn)
				fprintf(stderr, "OpenGL 4.3 not available: the game picture needs it\n");
		}
		if (!window || !glctx || !loadGL()) { message("No se ha podido iniciar OpenGL 3.3.", "Could not start OpenGL 3.3."); return 1; }
		SDL_GL_SetSwapInterval(cfg.getb("vsync", true) ? 1 : 0);
		glGenVertexArrays(1, &vao);
		progCopy = compile(kFSCopy); progFxaa = compile(kFSFxaa);
		progColor = compile(R"(#version 330 core
uniform vec4 col; in vec2 uv; out vec4 color; void main() { color = col; })");
		glGenTextures(1, &menuTex);
		glBindTexture(GL_TEXTURE_2D, menuTex);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
		ensureFbo(640, 480);
	}
	if (cfg.getb("fullscreen", false)) setFullscreen(true);
	vnba_menu_set_host(&host);
	// tests: a virtual gamepad that plays by itself (sweeps the stick, fires, reloads, START now and then)
	static int testPad = -1;
	if (getenv("VNBA_TEST_VPAD"))
		testPad = SDL_JoystickAttachVirtual(SDL_JOYSTICK_TYPE_GAMECONTROLLER, 6, 15, 0);
	openPad();

	// board emulation library
#ifdef _WIN32
	const std::string corePath = path("vnba_core.dll");
#else
	const std::string corePath = getenv("VNBA_CORE") ? getenv("VNBA_CORE") : path("vnba_core.so");
#endif
	if (!core.load(corePath)) {
		message("Falta " + corePath + " o está dañado.", corePath + " is missing or damaged.");
		return 1;
	}
	core.retro_set_environment(envCb);
	core.retro_set_video_refresh(videoCb);
	core.retro_set_audio_sample(audioSample);
	core.retro_set_audio_sample_batch(audioBatch);
	core.retro_set_input_poll(inputPoll);
	core.retro_set_input_state(inputState);
	core.retro_init();

	if (!exists(romPath) && GAME.discFolder)
		message(std::string("No se encuentra el disco. Copia tu imagen .chd o .gdi en la carpeta '") + GAME.discFolder + "'.",
				std::string("Disc not found. Copy your .chd or .gdi image to the '") + GAME.discFolder + "' folder.");
	else if (!exists(romPath))
		message(std::string("No se encuentra roms/") + GAME.romZip + ". Copia tu romset en la carpeta 'roms'.",
				std::string("roms/") + GAME.romZip + " not found. Copy your romset to the 'roms' folder.");
	else {
		retro_game_info gi { romPath.c_str(), nullptr, 0, nullptr };
		gameLoaded = core.retro_load_game(&gi);
		if (gameLoaded && hw.context_reset) hw.context_reset();
		if (!gameLoaded && GAME.machine)
			message(GAME.machine->load_error(true), GAME.machine->load_error(false));
		else if (!gameLoaded)
			message(std::string("No se ha podido cargar el juego (¿falta data/") + GAME.biosZip + " la primera vez?).",
					std::string("The game could not be loaded (is data/") + GAME.biosZip + " missing the first time?).");
	}
	retro_system_av_info av {};
	if (gameLoaded) { core.retro_get_system_av_info(&av); if (useGL()) ensureFbo(av.geometry.max_width, av.geometry.max_height); }
	// updates: a quiet check at start (the launcher says so if there is a new version)
	if (cfg.getb("update_check", true) && !generating) startUpdateCheck();
#ifdef VNBA_STATIC_RUNTIME
	// game code built by an older generator: suggest building it again
	if (gameLoaded && !GAME.machine) {
		const unsigned gv = vnba_module_gen_version();
		if (gv > 0 && gv < VNBA_GEN_VERSION)
			pendingNotice = host.T("Hay mejoras para el código del juego: Ajustes > Sistema > Reconstruir el código del juego.",
					"The game code can be improved: Settings > System > Build the game code again.");
	}
#endif
#ifdef VNBA_NETPLAY
	// online play: the host's fresh start, and the state both sides load
	netplay::Callbacks nc;
	nc.takeState = [](std::vector<uint8_t>& st) {
		retro_vnba_set_threaded(false);
		resetGame();
		netZero = true;
		core.retro_run();	// the first frame of the fresh start, without input
		netZero = false;
		audioBuf.clear();
		const size_t n = core.retro_serialize_size();
		st.resize(n);
		return n != 0 && core.retro_serialize(st.data(), n);
	};
	nc.loadState = [](const std::vector<uint8_t>& st) {
		retro_vnba_set_threaded(false);
		audioBuf.clear();
		return core.retro_unserialize(st.data(), st.size());	// it runs when the session starts
	};
	netplay::setCallbacks(nc);
#endif
	const double fps = av.timing.fps > 0 ? av.timing.fps : 59.94;
	const int rate = av.timing.sample_rate > 0 ? (int)av.timing.sample_rate : 44100;

	SDL_AudioSpec want {}, got {};
	want.freq = rate; want.format = AUDIO_S16SYS; want.channels = 2; want.samples = 512;
	audioDev = SDL_OpenAudioDevice(nullptr, 0, &want, &got, 0);
	if (audioDev) SDL_PauseAudioDevice(audioDev, 0);

	if (generating && gameLoaded) {	// builder: the core generates the code and ends the process
		for (;;) core.retro_run();
	}
	running = gameLoaded && (!cfg.getb("show_launcher", true) || getenv("VNBA_NOLAUNCHER"));
	menuOpen = false;

	// test automation: VNBA_MENU_KEYS (digits as in the current program), VNBA_SHOT=<frame>:<file.ppm>
	const char *testKeys = getenv("VNBA_MENU_KEYS");
	size_t testPos = 0; int testWait = 40;
	// VNBA_SHOT=<frame>:<file.ppm>, or <f1>,<f2>,...:<prefix> (files <prefix><frame>.ppm, then quit)
	std::vector<int> shotFrames; std::string shotFile; bool shotPrefix = false;
	if (const char *s = getenv("VNBA_SHOT")) {
		for (const char *p = s; *p && *p != ':'; p++)
			if (p == s || p[-1] == ',') shotFrames.push_back(atoi(p));
		const char *c = strchr(s, ':');
		if (c) shotFile = c + 1;
		shotPrefix = shotFrames.size() > 1;
	}
	auto shotAt = [&](int f) -> std::string {
		for (size_t i = 0; i < shotFrames.size(); i++)
			if (shotFrames[i] == f) {
				if (shotPrefix && i + 1 == shotFrames.size()) quitRequested = true;
				return shotPrefix ? shotFile + std::to_string(f) + ".ppm" : shotFile;
			}
		return "";
	};
	const int menuAt = getenv("VNBA_MENU_AT") ? atoi(getenv("VNBA_MENU_AT")) : -1;

	Uint32 dpadRepeat = 0; int lastDir = -1;
	Uint64 next = SDL_GetPerformanceCounter();
	const double freq = (double)SDL_GetPerformanceFrequency();
	int frame = 0, gameFrames = 0;
	while (!quitRequested) {
		const VnbaMenuScreen screen = running ? VnbaMenuScreen::Pause : VnbaMenuScreen::Launcher;
		const bool inMenu = !running || menuOpen;
		SDL_Event e;
		while (SDL_PollEvent(&e)) {
			if (editing >= 0 && (e.type == SDL_TEXTINPUT || e.type == SDL_KEYDOWN || e.type == SDL_KEYUP)) {
				// online page: typing an address or a port
				if (e.type == SDL_TEXTINPUT) {
					for (const char *c = e.text.text; *c; c++)
						if (editBuf.size() < 64 && (isalnum((unsigned char)*c) || *c == '.' || *c == '-' || *c == ':')
								&& (editing != VR_NET_PORT || isdigit((unsigned char)*c)))
							editBuf += *c;
				}
				else if (e.type == SDL_KEYDOWN) {
					const SDL_Scancode sc = e.key.keysym.scancode;
					if (sc == SDL_SCANCODE_BACKSPACE && !editBuf.empty()) editBuf.pop_back();
					else if (sc == SDL_SCANCODE_RETURN || sc == SDL_SCANCODE_KP_ENTER || sc == SDL_SCANCODE_ESCAPE) {
						if (sc != SDL_SCANCODE_ESCAPE) {
							if (editing == VR_NET_ADDR) cfg.set("net_addr", editBuf);
							else if (!editBuf.empty()) cfg.set("net_port", std::clamp(atoi(editBuf.c_str()), 1, 65535));
							cfg.save();
						}
						editing = -1;
						SDL_StopTextInput();
					}
				}
				continue;
			}
			switch (e.type) {
			case SDL_QUIT: quitRequested = true; break;
			case SDL_CONTROLLERDEVICEADDED: openPad(); break;
			case SDL_CONTROLLERDEVICEREMOVED:
				if (pad2 && !SDL_GameControllerGetAttached(pad2)) { SDL_GameControllerClose(pad2); pad2 = nullptr; }
				if (pad && !SDL_GameControllerGetAttached(pad)) { SDL_GameControllerClose(pad); pad = pad2; pad2 = nullptr; }
				openPad();
				break;
			case SDL_KEYDOWN: case SDL_KEYUP: {
				const SDL_Scancode sc = e.key.keysym.scancode;
				const bool down = e.type == SDL_KEYDOWN;
				if (capturing >= 0 && inMenu) {	// Settings > Controls: this key for the input (Esc cancels)
					if (down && !e.key.repeat) {
						if (sc == SDL_SCANCODE_ESCAPE) capturing = -1;
						else if (sc != SDL_SCANCODE_TAB && sc != SDL_SCANCODE_F11 && sc != SDL_SCANCODE_F2 && sc != SDL_SCANCODE_F3)
							assign(bindKey, capturing, sc);
					}
					break;
				}
				if (down && (sc == SDL_SCANCODE_F11 || (sc == SDL_SCANCODE_RETURN && (e.key.keysym.mod & KMOD_ALT)))) {
					setFullscreen((SDL_GetWindowFlags(window) & SDL_WINDOW_FULLSCREEN) == 0); break;
				}
				if (inMenu && down) {
					VnbaKey k = VNK_NONE;
					switch (sc) {
					case SDL_SCANCODE_UP: k = VNK_UP; break; case SDL_SCANCODE_DOWN: k = VNK_DOWN; break;
					case SDL_SCANCODE_LEFT: k = VNK_LEFT; break; case SDL_SCANCODE_RIGHT: k = VNK_RIGHT; break;
					case SDL_SCANCODE_RETURN: case SDL_SCANCODE_KP_ENTER: case SDL_SCANCODE_SPACE: case SDL_SCANCODE_Z: k = VNK_OK; break;
					case SDL_SCANCODE_ESCAPE: case SDL_SCANCODE_BACKSPACE: case SDL_SCANCODE_X: k = VNK_BACK; break;
					case SDL_SCANCODE_Q: case SDL_SCANCODE_PAGEUP: k = VNK_PREV; break;
					case SDL_SCANCODE_E: case SDL_SCANCODE_PAGEDOWN: k = VNK_NEXT; break;
					case SDL_SCANCODE_TAB: if (running && !e.key.repeat) { menuOpen = false; } break;
					default: break;
					}
					if (k != VNK_NONE) vnba_menu_key(screen, k);
					break;
				}
				if (!inMenu && down && !e.key.repeat && (sc == SDL_SCANCODE_ESCAPE || sc == SDL_SCANCODE_TAB)) {
					menuOpen = true; vnba_menu_reset(); keyBits = 0; break;
				}
				const int j = keyToJoy(sc);
				if (j >= 0) { if (down) keyBits |= 1 << j; else keyBits &= ~(1 << j); }
				break; }
			case SDL_CONTROLLERAXISMOTION:	// a trigger for the input being assigned
				if (capturing >= 0 && inMenu && e.caxis.value > 20000
						&& (e.caxis.axis == SDL_CONTROLLER_AXIS_TRIGGERLEFT || e.caxis.axis == SDL_CONTROLLER_AXIS_TRIGGERRIGHT))
					assign(bindPad, capturing, kTrigger + e.caxis.axis);
				break;
			case SDL_CONTROLLERBUTTONDOWN: {
				const int b = e.cbutton.button;
				if (capturing >= 0 && inMenu) {	// this button for the input (Guide cancels)
					if (b == SDL_CONTROLLER_BUTTON_GUIDE) capturing = -1;
					else assign(bindPad, capturing, b);
					break;
				}
				const bool chord = b == SDL_CONTROLLER_BUTTON_START && pad && SDL_GameControllerGetButton(pad, SDL_CONTROLLER_BUTTON_BACK);
				if (!inMenu && (b == SDL_CONTROLLER_BUTTON_GUIDE || chord)) { menuOpen = true; vnba_menu_reset(); break; }
				if (inMenu) {
					VnbaKey k = VNK_NONE;
					switch (b) {
					case SDL_CONTROLLER_BUTTON_A: k = VNK_OK; break;
					case SDL_CONTROLLER_BUTTON_B: k = VNK_BACK; break;
					case SDL_CONTROLLER_BUTTON_X: case SDL_CONTROLLER_BUTTON_LEFTSHOULDER: k = VNK_PREV; break;
					case SDL_CONTROLLER_BUTTON_Y: case SDL_CONTROLLER_BUTTON_RIGHTSHOULDER: k = VNK_NEXT; break;
					case SDL_CONTROLLER_BUTTON_GUIDE: case SDL_CONTROLLER_BUTTON_START: if (running) menuOpen = false; break;
					default: break;
					}
					if (k != VNK_NONE) vnba_menu_key(screen, k);
				}
				break; }
			case SDL_WINDOWEVENT:
				if (e.window.event == SDL_WINDOWEVENT_SIZE_CHANGED && !(SDL_GetWindowFlags(window) & SDL_WINDOW_FULLSCREEN)) {
					cfg.set("window_w", e.window.data1); cfg.set("window_h", e.window.data2);
				}
				break;
			}
		}
		// menu: d-pad / stick with auto-repeat
		const uint16_t pb = readPad();
		if (inMenu) {
			int dir = (pb >> RETRO_DEVICE_ID_JOYPAD_UP & 1) ? 0 : (pb >> RETRO_DEVICE_ID_JOYPAD_DOWN & 1) ? 1
					: (pb >> RETRO_DEVICE_ID_JOYPAD_LEFT & 1) ? 2 : (pb >> RETRO_DEVICE_ID_JOYPAD_RIGHT & 1) ? 3 : -1;
			if (capturing >= 0 || capturedAt + 250 > SDL_GetTicks()) dir = lastDir = -1;	// assigning: no navigation
			const Uint32 now = SDL_GetTicks();
			if (dir != lastDir) { lastDir = dir; dpadRepeat = now + 350; if (dir >= 0) vnba_menu_key(screen, (VnbaKey)(VNK_UP + dir)); }
			else if (dir >= 0 && now >= dpadRepeat) { dpadRepeat = now + 90; vnba_menu_key(screen, (VnbaKey)(VNK_UP + dir)); }
			static bool lt, rt;
			const bool l2 = pb >> RETRO_DEVICE_ID_JOYPAD_L2 & 1, r2 = pb >> RETRO_DEVICE_ID_JOYPAD_R2 & 1;
			if (l2 && !lt) vnba_menu_key(screen, VNK_PREV);
			if (r2 && !rt) vnba_menu_key(screen, VNK_NEXT);
			lt = l2; rt = r2;
			if (testKeys && testPos < strlen(testKeys) && --testWait <= 0) {
				testWait = 20;
				const char c = testKeys[testPos++];
				if (c == '.') {}	// tests: a pause
				else if (c >= 'a' && c <= 'z') {	// tests: that letter key, pressed and released
					SDL_Event ev {};
					ev.type = SDL_KEYDOWN; ev.key.state = SDL_PRESSED;
					ev.key.keysym.scancode = (SDL_Scancode)(SDL_SCANCODE_A + (c - 'a'));
					SDL_PushEvent(&ev);
					ev.type = SDL_KEYUP; ev.key.state = SDL_RELEASED;
					SDL_PushEvent(&ev);
				}
				else vnba_menu_key(screen, (VnbaKey)(c - '0'));
			}
		}
		padBits = inMenu ? 0 : (keyBits | readPadGame());
		// tests: VNBA_TEST_PRESS="frame:hexmask:frames,..." presses controls at those game frames
		if (static const char *press = getenv("VNBA_TEST_PRESS"); press && !inMenu)
			for (const char *q = press; q; q = strchr(q, ','), q = q ? q + 1 : nullptr) {
				int at = 0, len = 0; unsigned mask = 0;
				if (sscanf(q, "%d:%x:%d", &at, &mask, &len) == 3 && gameFrames >= at && gameFrames < at + len) padBits |= mask;
			}
		if (testPad >= 0) {	// tests: drive the virtual gamepad
			static SDL_Joystick *vj = SDL_JoystickOpen(testPad);
			static int t = 0; t++;
			SDL_JoystickSetVirtualAxis(vj, SDL_CONTROLLER_AXIS_LEFTX, (Sint16)(std::sin(t * 0.05) * 30000));
			SDL_JoystickSetVirtualAxis(vj, SDL_CONTROLLER_AXIS_LEFTY, (Sint16)(std::cos(t * 0.031) * 30000));
			SDL_JoystickSetVirtualButton(vj, SDL_CONTROLLER_BUTTON_A, t % 30 < 8);
			SDL_JoystickSetVirtualButton(vj, SDL_CONTROLLER_BUTTON_B, t % 240 < 10);
			SDL_JoystickSetVirtualButton(vj, SDL_CONTROLLER_BUTTON_START, t % 200 < 15);
		}
		updateGuns(!inMenu && running);
		if (guns[0].start) padBits |= 1 << RETRO_DEVICE_ID_JOYPAD_START;	// middle mouse button
		if (!inMenu) capturing = -1;

		// notices for the menu: a new version found by the check at start, older game code
		{
			static updater::State lastUpd = updater::State::Idle;
			const updater::State u = updater::state();
			if (u != lastUpd && u == updater::State::Available && !noticeShown)
				pendingNotice = host.T("Hay una versión nueva (", "There is a new version (") + updater::latest()
						+ host.T("): Ajustes > Sistema > Actualizaciones.", "): Settings > System > Updates.");
			lastUpd = u;
			if (!pendingNotice.empty() && menuOpen) {
				vnba_menu_toast(pendingNotice.c_str(), 9);
				pendingNotice.clear();
				noticeShown = true;
			}
		}
		// run one frame of the game
		bool runFrame = running && !menuOpen && gameLoaded;
		bool netWaiting = false;
#ifdef VNBA_NETPLAY
		netplay::update();
		if (netplay::running()) {
			// online: the frame runs when both players' inputs are known (the menu does not pause it)
			if (!netSession) { netSession = true; running = true; menuOpen = false; }
			uint16_t local = padBits;
			if (getenv("VNBA_NET_TEST_INPUT")) {	// tests: coins, start, then random play, different on each side
				const uint32_t f = netplay::frame(), k = f % 600;
				uint32_t r = (f * 2654435761u) ^ (netplay::isHost() ? 0x1234567u : 0x7654321u);
				r ^= r >> 13; r *= 0x5bd1e995u; r ^= r >> 15;
				local = k >= 20 && k < 26 ? 1 << RETRO_DEVICE_ID_JOYPAD_SELECT : k >= 60 && k < 66 ? 1 << RETRO_DEVICE_ID_JOYPAD_START
						: (uint16_t)(r & ((1 << RETRO_DEVICE_ID_JOYPAD_B) | (1 << RETRO_DEVICE_ID_JOYPAD_A) | (1 << RETRO_DEVICE_ID_JOYPAD_Y)
						| (0xF << RETRO_DEVICE_ID_JOYPAD_UP)));
			}
			netplay::setLocalInput(local);
			runFrame = netplay::frameReady();
			netWaiting = !runFrame;
			if (runFrame) {
				netIn[0] = netplay::input(0);
				netIn[1] = netplay::input(1);
				core.retro_run();
				gameFrames++;
				netplay::frameDone(netplay::wantsHash() ? ramHash() : 0);
			}
		}
		else {
			if (netSession) {	// the session ended: the game goes on here, as before
				netSession = false;
				retro_vnba_set_threaded(true);
				menuOpen = true;
				vnba_menu_reset();
				vnba_menu_toast(netplay::status(host.english()).c_str(), 8);
			}
		if (netplay::active()) runFrame = false;	// preparing a session: the game waits
#endif
		if (runFrame) {
			applyCheats();
			core.retro_run();
			gameFrames++;
			if (menuAt > 0 && gameFrames == menuAt) { menuOpen = true; vnba_menu_reset(); }
		}
#ifdef VNBA_NETPLAY
		}
		static Uint32 waitSince;
		if (!netWaiting) waitSince = 0;
		else {
			// the other side's input has not arrived: no frame, try again soon; a picture (with a
			// notice) only when the wait gets long
			if (!waitSince) waitSince = SDL_GetTicks();
			if (SDL_GetTicks() - waitSince < 250) { SDL_Delay(1); continue; }
		}
#endif

		// FPS counter: game frames per second, measured over half a second
		static int fpsFrames = 0;
		static Uint64 fpsStart = SDL_GetPerformanceCounter();
		static char fpsText[32] = "";
		if (runFrame) fpsFrames++;
		{
			const Uint64 now = SDL_GetPerformanceCounter();
			if (now - fpsStart >= freq / 2) {
				snprintf(fpsText, sizeof(fpsText), "%.0f FPS", fpsFrames * freq / (double)(now - fpsStart));
				fpsFrames = 0;
				fpsStart = now;
			}
		}
		// automatic quality: the first times the game runs, measure its speed; if this PC cannot keep
		// up, the fast transparencies (step 1) and then the native resolution (step 2), once each
		{
			static int stage = -1;
			static Uint64 measureStart;
			static int measured;
			if (stage < 0) stage = getenv("VNBA_SHOT") ? 2 : std::clamp(cfg.geti("auto_quality", 0), 0, 2);
			const bool measuring = stage < 2 && running && !inMenu && runFrame && gameFrames >= 600
#ifdef VNBA_NETPLAY
					&& !netplay::running()
#endif
					;
			if (!measuring) measured = 0;
			else if (measured++ == 0) measureStart = SDL_GetPerformanceCounter();
			else if (measured == 481) {
				const double rate = 480.0 * freq / (double)(SDL_GetPerformanceCounter() - measureStart);
				if (rate < 45.0 && stage == 0 && (cfg.getb("per_pixel", true) || cfg.geti("res", 2) > 1)) {
					cfg.set("per_pixel", 0);
					cfg.set("res", std::min(cfg.geti("res", 2), 1));
					optionsChanged = true;
					osdNotice = host.T("Equipo lento: transparencias rápidas y resolución 1,5x (Ajustes > Vídeo)",
							"Slow PC: fast transparency and 1.5x resolution (Settings > Video)");
					osdNoticeUntil = SDL_GetTicks() + 7000;
					stage = 1;
				}
				else if (rate < 45.0 && stage <= 1 && cfg.geti("res", 2) > 0) {
					cfg.set("res", 0);
					optionsChanged = true;
					osdNotice = host.T("Equipo lento: resolución nativa 1x (Ajustes > Vídeo)", "Slow PC: native 1x resolution (Settings > Video)");
					osdNoticeUntil = SDL_GetTicks() + 7000;
					stage = 2;
				}
				else
					stage = 2;	// fast enough, or nothing left to lower
				cfg.set("auto_quality", stage);
				cfg.save();
				measured = 0;
			}
		}
		std::string osdText = cfg.getb("show_fps", false) ? fpsText : "";
		if (SDL_GetTicks() < osdNoticeUntil) osdText = osdNotice;
#ifdef VNBA_NETPLAY
		if (netplay::running()) {	// online: the round trip, or that we wait for the other player
			std::string n = netWaiting ? host.T("Esperando al otro jugador…", "Waiting for the other player…")
					: netplay::pingMs() >= 0 ? host.T("En línea · ", "Online · ") + std::to_string(netplay::pingMs()) + " ms" : host.T("En línea", "Online");
			osdText = osdText.empty() ? n : n + "  ·  " + osdText;
		}
#endif
		const bool showFps = running && !osdText.empty();
		// the label's rectangle (OpenGL NDC), top-left corner of the window
		auto osdRect = [&](int dw, int dh, int ow, int oh, float r[4]) {
			const float m = std::max(8.f, dh / 60.f);
			r[0] = -1 + 2 * m / dw; r[3] = 1 - 2 * m / dh;
			r[2] = r[0] + 2.f * ow / dw; r[1] = r[3] - 2.f * oh / dh;
		};

		// present
		const float aspect = gamePictureAspect();
		auto gameRect = [&](int dw, int dh, float r[4]) {
			float w = 2.f, h = 2.f;
			if ((float)dw / dh > aspect) w = 2.f * aspect * dh / dw; else h = 2.f * dw / aspect / dh;
			r[0] = -w / 2; r[1] = -h / 2; r[2] = w / 2; r[3] = h / 2;
		};
		const float pulse = 0.5f + 0.5f * std::sin(SDL_GetTicks() / 1000.f * 4);
		// the selected item's pulse: the game's accent color (its profile), else orange
		const uint32_t acc = GAME.menuColors[1];
		const float pulseCol[3] = { acc ? (acc >> 16 & 255) / 255.f : 1.f, acc ? (acc >> 8 & 255) / 255.f : 0.63f, acc ? (acc & 255) / 255.f : 0.24f };
		if (useVk || useD3D) {
			int dw = 0, dh = 0;
			if (useVk) SDL_Vulkan_GetDrawableSize(window, &dw, &dh);
#ifdef _WIN32
			else d3dp::drawableSize(&dw, &dh);
#endif
			vkp::Frame f;
			f.game = running;
			if (dw > 0 && dh > 0) gameRect(dw, dh, f.gameRect);
			f.fxaa = cfg.getb("fxaa", false);
			f.menu = inMenu;
			f.darken = running;
			if (inMenu && dw > 0 && dh > 0) {
				if (vnba_menu_render(screen, dw, dh)) f.menuPixels = vnba_menu_pixels(&f.menuW, &f.menuH);
				int cw, ch; vnba_menu_pixels(&cw, &ch);
				float box[4]; vnba_menu_selection(box);
				f.pulseRect[0] = box[0] / cw * 2 - 1; f.pulseRect[1] = 1 - (box[1] + box[3]) / ch * 2;
				f.pulseRect[2] = (box[0] + box[2]) / cw * 2 - 1; f.pulseRect[3] = 1 - box[1] / ch * 2;
				f.pulseAlpha = 0.11f * pulse;
				memcpy(f.pulseCol, pulseCol, sizeof(pulseCol));
			}
			if (showFps && dw > 0 && dh > 0) {
				const uint32_t *px;
				if (vnba_menu_osd(osdText.c_str(), dh, &px, &f.osdW, &f.osdH)) f.osdPixels = px;
				osdRect(dw, dh, f.osdW, f.osdH, f.osdRect);
				f.osd = true;
			}
			if (running && !inMenu && dw > 0 && dh > 0) f.quads = crosshairQuads(dw, dh, f.gameRect, f.quadRect, f.quadCol, 24);
			f.screenshot = shotAt(++frame);
			static bool startOk;
			if (!startOk && gameFrames >= 300) { startOk = true; std::remove(gfxMarker().c_str()); }	// the game ran on screen: the start went well
#ifdef _WIN32
			if (useD3D) d3dp::present(f); else
#endif
			vkp::present(f);
		}
		else {
			int dw, dh;
			SDL_GL_GetDrawableSize(window, &dw, &dh);
			glBindFramebuffer(GL_FRAMEBUFFER, 0);
			glDisable(GL_DEPTH_TEST); glDisable(GL_STENCIL_TEST); glDisable(GL_SCISSOR_TEST); glDisable(GL_CULL_FACE);
			glColorMask(1, 1, 1, 1);
			glViewport(0, 0, dw, dh);
			glClearColor(0, 0, 0, 1);
			glClear(GL_COLOR_BUFFER_BIT);
			if (running) {
				float gr[4]; gameRect(dw, dh, gr);
				glActiveTexture(GL_TEXTURE0);
				glBindTexture(GL_TEXTURE_2D, fboTex);
				GLuint p = cfg.getb("fxaa", false) ? progFxaa : progCopy;
				glUseProgram(p);
				glUniform1i(glGetUniformLocation(p, "tex"), 0);
				if (p == progFxaa) glUniform2f(glGetUniformLocation(p, "texel"), 1.f / fboW, 1.f / fboH);
				glUniform2f(glGetUniformLocation(p, "uvMax"), (frameW - 0.5f) / fboW, (frameH - 0.5f) / fboH);
				// the core draws with the origin at the bottom left (OpenGL convention)
				const bool flip = !hw.bottom_left_origin;
				const float u1 = (float)frameW / fboW, v1 = (float)frameH / fboH;
				quad(p, gr[0], gr[1], gr[2], gr[3], 0, flip ? v1 : 0, u1, flip ? 0 : v1);
			}
			if (inMenu) {
				glEnable(GL_BLEND);
				glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
				if (running) {	// darken the game behind the pause menu
					glUseProgram(progColor);
					glUniform4f(glGetUniformLocation(progColor, "col"), 0.01f, 0.02f, 0.05f, 0.7f);
					quad(progColor, -1, -1, 1, 1, 0, 0, 1, 1);
				}
				if (vnba_menu_render(screen, dw, dh)) {
					int cw, ch;
					const uint32_t *px = vnba_menu_pixels(&cw, &ch);
					glBindTexture(GL_TEXTURE_2D, menuTex);
					glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
					glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, cw, ch, 0, GL_RGBA, GL_UNSIGNED_BYTE, px);
				}
				glActiveTexture(GL_TEXTURE0);
				glBindTexture(GL_TEXTURE_2D, menuTex);
				glUseProgram(progCopy);
				glUniform1i(glGetUniformLocation(progCopy, "tex"), 0);
				glUniform2f(glGetUniformLocation(progCopy, "uvMax"), 1.f, 1.f);
				quad(progCopy, -1, -1, 1, 1, 0, 1, 1, 0);	// canvas rows go top to bottom
				// pulse of the selected item
				int cw, ch; vnba_menu_pixels(&cw, &ch);
				float box[4]; vnba_menu_selection(box);
				glUseProgram(progColor);
				glUniform4f(glGetUniformLocation(progColor, "col"), pulseCol[0], pulseCol[1], pulseCol[2], 0.11f * pulse);
				quad(progColor, box[0] / cw * 2 - 1, 1 - (box[1] + box[3]) / ch * 2, (box[0] + box[2]) / cw * 2 - 1, 1 - box[1] / ch * 2, 0, 0, 1, 1);
				glDisable(GL_BLEND);
			}
			if (showFps) {
				static GLuint osdTex;
				const uint32_t *px; int ow, oh;
				if (!osdTex) {
					glGenTextures(1, &osdTex);
					glBindTexture(GL_TEXTURE_2D, osdTex);
					glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, 0x2600 /* GL_NEAREST */);
					glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, 0x2600 /* GL_NEAREST */);
					glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
					glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
				}
				const bool changed = vnba_menu_osd(osdText.c_str(), dh, &px, &ow, &oh);
				glActiveTexture(GL_TEXTURE0);
				glBindTexture(GL_TEXTURE_2D, osdTex);
				static bool uploaded;
				if (changed || !uploaded) {
					glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
					glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, ow, oh, 0, GL_RGBA, GL_UNSIGNED_BYTE, px);
					uploaded = true;
				}
				float r[4]; osdRect(dw, dh, ow, oh, r);
				glEnable(GL_BLEND);
				glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
				glUseProgram(progCopy);
				glUniform1i(glGetUniformLocation(progCopy, "tex"), 0);
				glUniform2f(glGetUniformLocation(progCopy, "uvMax"), 1.f, 1.f);
				quad(progCopy, r[0], r[1], r[2], r[3], 0, 1, 1, 0);	// rows top to bottom
				glDisable(GL_BLEND);
			}
			if (running && !inMenu) {	// light gun crosshairs
				float gr[4]; gameRect(dw, dh, gr);
				float qr[24][4], qc[24][4];
				const int nq = crosshairQuads(dw, dh, gr, qr, qc, 24);
				if (nq > 0) {
					glEnable(GL_BLEND);
					glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
					glUseProgram(progColor);
					for (int i = 0; i < nq; i++) {
						glUniform4f(glGetUniformLocation(progColor, "col"), qc[i][0], qc[i][1], qc[i][2], qc[i][3]);
						quad(progColor, qr[i][0], qr[i][1], qr[i][2], qr[i][3], 0, 0, 1, 1);
					}
					glDisable(GL_BLEND);
				}
			}
			const std::string shot = shotAt(++frame);
			if (!shot.empty()) {	// test: screenshot of the window
				std::vector<uint8_t> px((size_t)dw * dh * 3);
				glPixelStorei(GL_PACK_ALIGNMENT, 1);
				glReadPixels(0, 0, dw, dh, 0x1907 /*GL_RGB*/, GL_UNSIGNED_BYTE, px.data());
				FILE *f = fopen(shot.c_str(), "wb");
				if (f) { fprintf(f, "P6\n%d %d\n255\n", dw, dh); for (int y = dh - 1; y >= 0; y--) fwrite(&px[(size_t)y * dw * 3], 1, dw * 3, f); fclose(f); }
			}
			SDL_GL_SwapWindow(window);
		}

		// audio + pacing: the game runs at the board's rate, the queued audio keeps it steady
		if (runFrame && audioDev) {
			const int vol = cfg.geti("volume", 100);
			if (vol != 100) for (int16_t& s : audioBuf) s = (int16_t)(s * vol / 100);
			const Uint32 target = (Uint32)(rate * 4 * kLatency[std::clamp(cfg.geti("latency", 2), 0, 4)] / 1000);
			if (SDL_GetQueuedAudioSize(audioDev) > target * 3) SDL_ClearQueuedAudio(audioDev);	// fell behind (window dragged...)
			SDL_QueueAudio(audioDev, audioBuf.data(), (Uint32)(audioBuf.size() * 2));
			while (SDL_GetQueuedAudioSize(audioDev) > target) SDL_Delay(1);
		}
		audioBuf.clear();
		if (!runFrame || !audioDev) {	// no audio to pace with: use the clock
			next += (Uint64)(freq / fps);
			Uint64 now = SDL_GetPerformanceCounter();
			if (now < next) SDL_Delay((Uint32)((next - now) * 1000 / freq));
			else next = now;
		}
		else next = SDL_GetPerformanceCounter();
	}
	cfg.save();
#ifdef VNBA_NETPLAY
	netplay::stop();
#endif
	if (gameLoaded) core.retro_unload_game();
	core.retro_deinit();
	std::remove(gfxMarker().c_str());
	if (useVk) vkp::shutdown();
#ifdef _WIN32
	if (useD3D) d3dp::shutdown();
#endif
	SDL_Quit();
	if (restartRequested) {	// another title: the same program again, from the start
#ifdef _WIN32
		wchar_t exe[MAX_PATH];
		if (GetModuleFileNameW(nullptr, exe, MAX_PATH) > 0) {
			std::wstring cmd = L"\"" + std::wstring(exe) + L"\"";
			STARTUPINFOW si {}; si.cb = sizeof(si);
			PROCESS_INFORMATION pi {};
			if (CreateProcessW(exe, &cmd[0], nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) {
				CloseHandle(pi.hThread);
				CloseHandle(pi.hProcess);
			}
		}
#else
		execv("/proc/self/exe", programArgv);
#endif
	}
	return 0;
}
