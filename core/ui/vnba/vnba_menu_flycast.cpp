// VIRTUA NBA - RECOMP: menu host for the current program (Flycast front end).
// Supplies the menu's values from Flycast's settings, carries out its actions, reads the keys
// from ImGui and shows the menu canvas as an ImGui texture.
#include "vnba_menu.h"
#include "ui/gui.h"
#include "ui/imgui_driver.h"
#include "imgui.h"
#include "types.h"
#include "emulator.h"
#include "cfg/cfg.h"
#include "cfg/option.h"
#include "cheats.h"
#include "input/gamepad_device.h"
#include "hw/flashrom/nvmem.h"
#include "hw/sh4/aot/aot_runtime.h"
#include "oslib/i18n.h"
#include <cmath>
#include <vector>

void gui_vnba_savestate();
void sdl_set_fullscreen(bool fullscreen);
bool sdl_is_fullscreen();
bool vnba_launcher_done;

namespace {

bool perPixel() { return config::RendererType == RenderType::OpenGL_OIT || config::RendererType == RenderType::Vulkan_OIT || config::RendererType == RenderType::DirectX11_OIT; }
int apiOf(RenderType t) { return isOpenGL(t) ? 0 : isVulkan(t) ? 1 : 2; }	// 0 GL, 1 Vulkan, 2 DirectX
std::vector<int> apis()
{
	std::vector<int> v;
#ifdef _WIN32
	v.push_back(2);
#endif
#ifdef USE_OPENGL
	v.push_back(0);
#endif
#ifdef USE_VULKAN
	v.push_back(1);
#endif
	return v;
}
const char *apiName(int a) { return a == 0 ? "OpenGL" : a == 1 ? "Vulkan" : "DirectX 11"; }
void setRenderer(int api, bool pp)
{
	config::RendererType = api == 0 ? (pp ? RenderType::OpenGL_OIT : RenderType::OpenGL)
			: api == 1 ? (pp ? RenderType::Vulkan_OIT : RenderType::Vulkan)
			: (pp ? RenderType::DirectX11_OIT : RenderType::DirectX11);
}
const float kScales[] = { 1.f, 1.5f, 2.f, 3.f, 4.f, 5.f, 6.f, 8.f };
int scaleIndex()
{
	int best = 0;
	for (int i = 0; i < (int)std::size(kScales); i++)
		if (std::fabs(kScales[i] * 480 - config::RenderResolution) < std::fabs(kScales[best] * 480 - config::RenderResolution)) best = i;
	return best;
}
bool wideSetting() { return config::loadBool("vnba", "Widescreen", config::loadBool("config", "rend.WideScreen", true)); }
std::vector<size_t> cheatList()
{
	std::vector<size_t> v;
	for (size_t i = 0; i < cheatManager.cheatCount(); i++)
		if (!cheatManager.cheatDescription(i).empty()) v.push_back(i);
	return v;
}
bool findPad(std::string *name)
{
	for (int i = 0; i < GamepadDevice::GetGamepadCount(); i++) {
		auto g = GamepadDevice::GetGamepad(i);
		if (!g) continue;
		if (g->unique_id().rfind("sdl_joystick_", 0) != 0)	// keyboards, mice, virtual gamepad
			continue;
		if (name) *name = g->name();
		return true;
	}
	return false;
}
void requestReset()
{
	nvmem::saveFiles();
	emu.dc_reset(false);	// boots again from the boot snapshot of the selected region / widescreen mode
}
void save() { SaveSettings(); }

class FlycastHost : public VnbaMenuHost
{
	bool pause() { return gui_state == GuiState::Commands; }
	std::string T(const char *es, const char *en) { return english() ? en : es; }

public:
	bool english() override
	{
		std::string l = config::UILanguage.get();
		if (l.empty()) l = i18n::getCurrentLocale();
		return l.rfind("es", 0) != 0;
	}
	bool hasRow(VnbaRow row) override { return row != VR_TEXFILTER && row != VR_UPDATE && row != VR_UPDATE_AUTO && row != VR_REBUILD && (row != VR_API || apis().size() > 1); }
	int cheatCount() override { return (int)cheatList().size(); }
	std::string cheatName(int i) override
	{
		std::vector<size_t> c = cheatList();
		return i < (int)c.size() ? cheatManager.cheatDescription(c[i]) : "";
	}
	std::string value(VnbaRow row) override
	{
		char v[96] = "";
		switch (row) {
		case VR_SLOT: {
			int s = config::SavestateSlot;
			time_t d = dc_getStateCreationDate(s);
			snprintf(v, sizeof(v), "%d  ·  %s", s + 1, d ? i18n::formatShortDateTime(d).c_str() : T("vacía", "empty").c_str());
			break; }
		case VR_RES: {
			float k = kScales[scaleIndex()];
			snprintf(v, sizeof(v), "%gx  ·  %dx%d", k, (int)((wideSetting() ? 854 : 640) * k), (int)(480 * k));
			break; }
		case VR_API: snprintf(v, sizeof(v), "%s", apiName(apiOf(config::RendererType))); break;
		case VR_LATENCY: snprintf(v, sizeof(v), "%d ms", (int)config::AudioBufferSize * 1000 / 44100); break;
		case VR_REGION: {
			static const char *es[4] = { "Japón", "EE. UU.", "Exportación", "Corea" }, *e[4] = { "Japan", "USA", "Export", "Korea" };
			snprintf(v, sizeof(v), "%s", (english() ? e : es)[std::clamp((int)config::Region, 0, 3)]);
			break; }
		case VR_LANG: {
			std::string l = config::UILanguage.get();
			snprintf(v, sizeof(v), "%s", l.empty() ? "Auto" : l == "es" ? "Español" : "English");
			break; }
		default: break;
		}
		return v;
	}
	bool toggled(VnbaRow row, int arg) override
	{
		switch (row) {
		case VR_WIDE: return wideSetting();
		case VR_DSP: return config::DSPEnabled;
		case VR_FXAA: return config::Fxaa;
		case VR_SORT: return perPixel();
		case VR_VSYNC: return config::VSync;
		case VR_FULL: return sdl_is_fullscreen();
		case VR_FPS: return config::ShowFPS;
		case VR_CHEAT: {
			std::vector<size_t> c = cheatList();
			return arg < (int)c.size() && cheatManager.cheatEnabled(c[arg]); }
		case VR_SHOWL: return vnba_menu_launcher_enabled();
		default: return false;
		}
	}
	int slider(VnbaRow) override { return config::AudioVolume; }
	std::string change(VnbaRow row, int arg, int d) override
	{
		int fwd = d ? d : 1;
		auto onOff = [&](bool cur) { return d ? d > 0 : !cur; };
		switch (row) {
		case VR_SLOT: config::SavestateSlot = (config::SavestateSlot + fwd + 10) % 10; break;
		case VR_RES: {
			int i = std::clamp(scaleIndex() + fwd, 0, (int)std::size(kScales) - 1);
			if (!d && i == scaleIndex()) i = 0;
			config::RenderResolution = (int)(kScales[i] * 480);
			break; }
		case VR_WIDE:
			config::saveBool("vnba", "Widescreen", onOff(wideSetting()));
			if (pause()) { save(); requestReset(); resume(); return ""; }
			break;
		case VR_FXAA: config::Fxaa = onOff(config::Fxaa); break;
		case VR_SORT: setRenderer(apiOf(config::RendererType), onOff(perPixel())); break;
		case VR_API: {
			std::vector<int> a = apis(); int cur = apiOf(config::RendererType), i = 0;
			for (size_t k = 0; k < a.size(); k++) if (a[k] == cur) i = (int)k;
			i = (i + fwd + (int)a.size()) % (int)a.size();
			setRenderer(a[i], perPixel());
			break; }
		case VR_VSYNC: config::VSync = onOff(config::VSync); break;
		case VR_FULL: sdl_set_fullscreen(onOff(sdl_is_fullscreen())); break;
		case VR_FPS: config::ShowFPS = onOff(config::ShowFPS); break;
		case VR_DSP: config::DSPEnabled = onOff(config::DSPEnabled); break;
		case VR_VOL:
			config::AudioVolume.set(std::clamp((int)config::AudioVolume + fwd * 10, 0, 100));
			config::AudioVolume.calcDbPower();
			break;
		case VR_LATENCY: {
			static const int sizes[] = { 1024, 2048, 2822, 4096, 5644 };
			int i = 0; for (int k = 0; k < 5; k++) if (sizes[k] <= config::AudioBufferSize) i = k;
			i = std::clamp(i + fwd, 0, 4);
			config::AudioBufferSize = sizes[i];
			break; }
		case VR_CHEAT: {
			if (settings.network.online) return T("No disponible online", "Not available online");
			std::vector<size_t> c = cheatList();
			if (arg < (int)c.size()) cheatManager.enableCheat(c[arg], onOff(cheatManager.cheatEnabled(c[arg])));
			break; }
		case VR_REGION:
			config::Region = (config::Region + fwd + 4) % 4;
			if (pause()) { save(); requestReset(); resume(); return ""; }
			break;
		case VR_LANG: {
			std::string l = config::UILanguage.get();
			int i = l.empty() ? 0 : l == "es" ? 1 : 2;
			i = (i + fwd + 3) % 3;
			config::UILanguage = i == 0 ? "" : i == 1 ? "es" : "en";
			i18n::reloadLanguage();
			break; }
		case VR_SHOWL: config::saveBool("vnba", "ShowLauncher", onOff(vnba_menu_launcher_enabled())); break;
		default: return "";
		}
		save();
		return "";
	}
	std::string action(VnbaRow row) override
	{
		switch (row) {
		case VR_CONTINUE: resume(); break;
		case VR_RESET:
			if (settings.network.online) return T("No disponible online", "Not available online");
			requestReset();
			resume();
			break;
		case VR_SAVE:
			if (!dc_savestateAllowed()) return T("Ahora no se puede guardar", "Cannot save now");
			gui_setState(GuiState::Closed);
			gui_vnba_savestate();
			break;
		case VR_LOAD:
			if (!dc_savestateAllowed() || dc_getStateCreationDate(config::SavestateSlot) == 0) return T("La ranura está vacía", "The slot is empty");
			gui_setState(GuiState::Closed);
			dc_loadstate(config::SavestateSlot);
			break;
		case VR_QUIT: save(); gui_stop_game(); break;
		case VR_ADVANCED: vnba_menu_reset(); gui_setState(GuiState::Settings); break;
		default: break;
		}
		return "";
	}
	VnbaMenuStatus status() override
	{
		VnbaMenuStatus s;
		s.rom = settings.content.path;
		size_t sl = s.rom.find_last_of("/\\");
		if (sl != std::string::npos) s.rom = s.rom.substr(sl + 1);
		s.blocks = aot_table_count();
		s.graphics = std::string(apiName(apiOf(config::RendererType))) + (perPixel() ? T(" · por píxel", " · per pixel") : "");
		findPad(&s.gamepad);
		return s;
	}
	bool padConnected() override { return findPad(nullptr); }
	void startGame() override
	{
		vnba_launcher_done = true;
		gui_start_game(settings.content.path);
	}
	void quit() override { save(); gui_stop_game(); }
	void resume() override
	{
		GamepadDevice::load_system_mappings();
		gui_setState(GuiState::Closed);
	}
	double time() override { return ImGui::GetTime(); }
};
FlycastHost flycastHost;

VnbaKey readKey()
{
	auto p = [](ImGuiKey k) { return ImGui::IsKeyPressed(k, true); };
	if (p(ImGuiKey_UpArrow) || p(ImGuiKey_GamepadDpadUp) || p(ImGuiKey_GamepadLStickUp)) return VNK_UP;
	if (p(ImGuiKey_DownArrow) || p(ImGuiKey_GamepadDpadDown) || p(ImGuiKey_GamepadLStickDown)) return VNK_DOWN;
	if (p(ImGuiKey_LeftArrow) || p(ImGuiKey_GamepadDpadLeft) || p(ImGuiKey_GamepadLStickLeft)) return VNK_LEFT;
	if (p(ImGuiKey_RightArrow) || p(ImGuiKey_GamepadDpadRight) || p(ImGuiKey_GamepadLStickRight)) return VNK_RIGHT;
	if (ImGui::IsKeyPressed(ImGuiKey_Enter, false) || ImGui::IsKeyPressed(ImGuiKey_KeypadEnter, false)
			|| ImGui::IsKeyPressed(ImGuiKey_Space, false) || ImGui::IsKeyPressed(ImGuiKey_GamepadFaceDown, false)) return VNK_OK;
	if (ImGui::IsKeyPressed(ImGuiKey_Escape, false) || ImGui::IsKeyPressed(ImGuiKey_Backspace, false)
			|| ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false)) return VNK_BACK;
	// (Tab is Flycast's menu key: it opens and closes this menu)
	// gamepad page switching read straight from the pad (ImGui only gets A/B/Y and the d-pad):
	// X or left trigger = previous page, Y or right trigger = next page
	static bool prevDown, nextDown;
	const bool pDown = (kcode[0] & DC_BTN_X) == 0 || lt[0] > 0x8000;
	const bool nDown = (kcode[0] & DC_BTN_Y) == 0 || rt[0] > 0x8000;
	const bool pEdge = pDown && !prevDown, nEdge = nDown && !nextDown;
	prevDown = pDown; nextDown = nDown;
	if (pEdge) return VNK_PREV;
	if (nEdge) return VNK_NEXT;
	if (ImGui::IsKeyPressed(ImGuiKey_PageUp, false) || ImGui::IsKeyPressed(ImGuiKey_Q, false)) return VNK_PREV;
	if (ImGui::IsKeyPressed(ImGuiKey_PageDown, false) || ImGui::IsKeyPressed(ImGuiKey_E, false)) return VNK_NEXT;
	return VNK_NONE;
}

} // namespace

bool vnba_menu_launcher_enabled()
{
	return config::loadBool("vnba", "ShowLauncher", true);
}

void vnba_menu_test_tick()	// VNBA_MENU_AT=<frames>: open the pause menu once (test automation)
{
	static int frames;
	if (gui_state != GuiState::Closed) return;	// count game frames only
	static const int at = getenv("VNBA_MENU_AT") ? atoi(getenv("VNBA_MENU_AT")) : -1;
	if (at > 0 && ++frames == at)
		gui_open_settings();
}

void vnba_menu_frame(VnbaMenuScreen screen)
{
	vnba_menu_set_host(&flycastHost);	// cheap; also re-renders after the host changed
	vnba_menu_key(screen, readKey());
	// test automation: VNBA_MENU_KEYS = digits (0 up 1 down 2 left 3 right 4 ok 5 back 6 prev 7 next), one every 20 frames
	if (const char *k = getenv("VNBA_MENU_KEYS")) {
		static size_t pos; static int wait = 40;
		if (pos < strlen(k) && --wait <= 0) { wait = 20; vnba_menu_key(screen, (VnbaKey)(k[pos++] - '0')); }
	}
	if (gui_state == GuiState::Closed || gui_state == GuiState::Loading || gui_state == GuiState::Settings)
		return;	// an action closed the menu this frame

	const ImVec2 ds = ImGui::GetIO().DisplaySize;
	if (ds.x < 16 || ds.y < 16) return;
	ImDrawList *dl = ImGui::GetBackgroundDrawList();
	if (screen == VnbaMenuScreen::Pause)	// the game stays visible, darkened, with a blue tint towards the bottom
		dl->AddRectFilledMultiColor(ImVec2(0, 0), ds, IM_COL32(0, 0, 0, 158), IM_COL32(0, 0, 0, 158), IM_COL32(3, 6, 15, 204), IM_COL32(3, 6, 15, 204));

	// The canvas is drawn on the CPU only when something shown changes; the pulse is drawn here.
	static ImTextureID tex {};
	static ImGuiDriver *texDriver;
	if (texDriver != imguiDriver.get()) { texDriver = imguiDriver.get(); tex = ImTextureID(); vnba_menu_reset(); }	// graphics API changed
	if (vnba_menu_render(screen, (int)ds.x, (int)ds.y) || tex == ImTextureID())
	{
		int w, h;
		const uint32_t *px = vnba_menu_pixels(&w, &h);
		imguiDriver->deleteTexture("vnba_menu");
		tex = imguiDriver->updateTexture("vnba_menu", (const u8 *)px, w, h, false);
	}
	if (tex == ImTextureID())
		return;
	dl->AddImage(tex, ImVec2(0, 0), ds);
	int w, h;
	vnba_menu_pixels(&w, &h);
	float box[4];
	vnba_menu_selection(box);
	const float k = ds.y / h, pulse = 0.5f + 0.5f * std::sin((float)ImGui::GetTime() * 4);
	dl->AddRectFilled(ImVec2(box[0] * k, box[1] * k), ImVec2((box[0] + box[2]) * k, (box[1] + box[3]) * k),
			IM_COL32(255, 160, 60, (int)(28 * pulse)), 10 * k * h / 720.f);
}
