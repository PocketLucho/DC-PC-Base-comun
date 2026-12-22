// VIRTUA NBA - RECOMP: the program's own menus (launcher and pause menu with pages).
// Same look and engine as the Planet Harriers - Recomp menus: drawn on the CPU into an RGBA
// canvas (stb_truetype, embedded OFL fonts). This part knows nothing about the emulator: a
// VnbaMenuHost supplies the values and carries out the actions. Hosts:
//   - vnba_menu_flycast.cpp: the current program (Flycast front end, shown through ImGui)
//   - vnba/native: the project's own program (phase 2)
#pragma once
#include <cstddef>
#include <cstdint>
#include <string>

enum class VnbaMenuScreen { Launcher, Pause };

// Menu rows. The host gives their values and acts on them.
enum VnbaRow {
	VR_CONTINUE, VR_RESET, VR_SAVE, VR_LOAD, VR_SLOT, VR_QUIT,
	VR_RES, VR_WIDE, VR_FXAA, VR_TEXFILTER, VR_SORT, VR_API, VR_VSYNC, VR_FULL, VR_FPS,
	VR_VOL, VR_LATENCY, VR_DSP, VR_CHEAT, VR_NOCHEATS,
	VR_REGION, VR_LANG, VR_SHOWL, VR_ADVANCED,
	VR_UPDATE, VR_UPDATE_AUTO, VR_REBUILD,	// system page: updates from GitHub, building the game code again
	VR_BIND, VR_BINDRESET,	// controls page: one row per game input (arg), restore defaults
	VR_NET_INFO, VR_NET_HOST, VR_NET_ADDR, VR_NET_JOIN, VR_NET_DELAY, VR_NET_PORT, VR_NET_LEAVE,	// online page
	VR_GAMEOPT,
	VR_GUN2,	// controls page, light gun games: player 2 aims with the first gamepad (toggle)	// options page: the game's own settings (arg = index in its profile); the host stores them
};

// Navigation keys
enum VnbaKey { VNK_UP, VNK_DOWN, VNK_LEFT, VNK_RIGHT, VNK_OK, VNK_BACK, VNK_PREV, VNK_NEXT, VNK_NONE };

struct VnbaMenuStatus	// the launcher's status card
{
	std::string rom;	// file name, empty if missing
	size_t blocks = 0;	// recompiled blocks loaded (0 = game code not built)
	std::string graphics;
	std::string gamepad;	// empty if none
};

class VnbaMenuHost
{
public:
	virtual ~VnbaMenuHost() = default;
	virtual bool english() = 0;
	virtual bool hasRow(VnbaRow row) { return true; }	// e.g. no API choice when only one exists
	virtual int cheatCount() = 0;
	virtual std::string cheatName(int i) = 0;
	virtual int bindCount() { return 0; }	// controls page: game inputs the player can reassign
	virtual std::string bindName(int i) { return ""; }
	virtual std::string bindValue(int i) { return ""; }	// "key · button", or a prompt while waiting for one
	// online page: shown when netAvailable(); netStatus() is its first line; VR_NET_ADDR / VR_NET_PORT
	// show value() (text being typed while editing); VR_NET_LEAVE only while netActive()
	virtual bool netAvailable() { return false; }
	virtual bool netActive() { return false; }
	virtual std::string netStatus() { return ""; }
	virtual std::string value(VnbaRow row) = 0;	// choice rows
	virtual bool toggled(VnbaRow row, int arg) = 0;	// toggle rows (arg = cheat index)
	virtual int slider(VnbaRow row) = 0;	// 0..100
	// d = -1 / +1, 0 = accept (toggles flip, choices go forward). Returns a message to show, if any.
	virtual std::string change(VnbaRow row, int arg, int d) = 0;
	virtual std::string action(VnbaRow row) = 0;	// action rows; returns a message to show, if any
	virtual VnbaMenuStatus status() = 0;
	virtual bool padConnected() = 0;
	virtual void startGame() = 0;	// launcher: "Start game"
	virtual void quit() = 0;	// launcher: "Quit"
	virtual void switchTitle(int d) {}	// launcher, games with several titles: left / right
	virtual void resume() = 0;	// pause menu: back
	virtual double time() = 0;	// seconds, for messages
};

void vnba_menu_set_host(VnbaMenuHost *host);
// Forget the current page / selection (the next frame starts on the first page)
void vnba_menu_reset();
void vnba_menu_toast(const char *msg, double seconds);	// a notice at the bottom of the menu
void vnba_menu_key(VnbaMenuScreen screen, VnbaKey key);
// Draws the menu into the canvas when something shown changed (returns true then).
// width/height: window size; the canvas has the window's aspect and at most 1080 lines.
bool vnba_menu_render(VnbaMenuScreen screen, int width, int height);
const uint32_t *vnba_menu_pixels(int *w, int *h);	// RGBA8, straight alpha
void vnba_menu_selection(float box[4]);	// selected item (canvas pixels), for the pulse drawn by the host
// A small label for a corner of the screen (FPS counter): drawn when the text or the window height
// changed (returns true then), RGBA8 straight alpha in *px (w x h).
bool vnba_menu_osd(const char *text, int windowHeight, const uint32_t **px, int *w, int *h);

// Flycast host (current program)
void vnba_menu_frame(VnbaMenuScreen screen);	// called from gui_display_ui() inside an ImGui frame
bool vnba_menu_launcher_enabled();
void vnba_menu_test_tick();
