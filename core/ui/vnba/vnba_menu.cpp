// VIRTUA NBA - RECOMP: launcher and pause menu (see vnba_menu.h). Emulator-independent part.
// Drawing engine ported from Planet Harriers - Recomp (emu/ui.c, same author): a premultiplied RGBA
// canvas drawn on the CPU with anti-aliased shapes and stb_truetype text.
// Look: deep navy arena panels, basketball-orange / gold accents, light-blue details, large type.
#include "vnba/game/vnba_game.h"
#include "vnba_menu.h"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>
#include <iterator>
typedef uint8_t u8;
typedef uint32_t u32;
#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define STB_TRUETYPE_IMPLEMENTATION
#define STBTT_STATIC
#include "stb_truetype.h"
#include "fonts_embed.h"

namespace {

VnbaMenuHost *host;
// ---------------------------------------------------------------- colours
struct Col { float r, g, b; };
Col kGold = { 255, 206, 84 }, kOrange = { 255, 122, 26 };	// the game's colors (its profile)
const Col kHolo = { 120, 196, 255 },
	kText = { 228, 234, 245 }, kDim = { 130, 146, 174 }, kPanelTop = { 14, 22, 42 }, kPanelBot = { 3, 6, 15 },
	kFrame = { 16, 30, 56 }, kBlack = { 0, 0, 0 }, kWood = { 168, 104, 52 }, kWoodDark = { 92, 52, 24 };
Col mix(Col a, Col b, float t) { return Col{ a.r + (b.r - a.r) * t, a.g + (b.g - a.g) * t, a.b + (b.b - a.b) * t }; }

// ---------------------------------------------------------------- canvas
std::vector<u32> canvas;
u32 *C; int CW, CH;
float S;	// layout units: the layout is made for 720 lines

inline void blend(int x, int y, Col c, float a)	// a = coverage * opacity, 0..1
{
	if (x < 0 || y < 0 || x >= CW || y >= CH || a <= 0.002f) return;
	if (a > 1) a = 1;
	u32 d = C[y * CW + x];
	float k = 1 - a;
	int r = (int)(c.r * a + (d & 255) * k + 0.5f), g = (int)(c.g * a + ((d >> 8) & 255) * k + 0.5f),
		b = (int)(c.b * a + ((d >> 16) & 255) * k + 0.5f), al = (int)(255 * a + (d >> 24) * k + 0.5f);
	r = std::min(r, 255); g = std::min(g, 255); b = std::min(b, 255); al = std::min(al, 255);
	C[y * CW + x] = (u32)r | (u32)g << 8 | (u32)b << 16 | (u32)al << 24;
}
float rr_cov(float px, float py, float x, float y, float w, float h, float rad)	// rounded-rect coverage
{
	float cx = px < x + rad ? x + rad : px > x + w - rad ? x + w - rad : px;
	float cy = py < y + rad ? y + rad : py > y + h - rad ? y + h - rad : py;
	float dx = px - cx, dy = py - cy;
	if (dx == 0 && dy == 0) {
		float e = std::min(std::min(px - x, x + w - px), std::min(py - y, y + h - py));
		return e >= 0.5f ? 1 : e + 0.5f > 0 ? e + 0.5f : 0;
	}
	float dist = rad - std::sqrt(dx * dx + dy * dy);
	return dist >= 0.5f ? 1 : dist + 0.5f > 0 ? dist + 0.5f : 0;
}
void rrect_v(float x, float y, float w, float h, float rad, Col c0, float a0, Col c1, float a1)
{
	int ix0 = (int)std::floor(x), iy0 = (int)std::floor(y), ix1 = (int)std::ceil(x + w), iy1 = (int)std::ceil(y + h);
	for (int py = std::max(iy0, 0); py < std::min(iy1, CH); py++) {
		float t = h > 1 ? (py + 0.5f - y) / h : 0; t = std::clamp(t, 0.f, 1.f);
		Col c = mix(c0, c1, t); float a = a0 + (a1 - a0) * t;
		for (int px = std::max(ix0, 0); px < std::min(ix1, CW); px++) {
			float cov;
			if (rad > 0) cov = rr_cov(px + 0.5f, py + 0.5f, x, y, w, h, rad);
			else { float e = std::min(std::min(px + 1 - x, x + w - px), std::min(py + 1 - y, y + h - py)); cov = e < 1 ? (e > 0 ? e : 0) : 1; }
			blend(px, py, c, cov * a);
		}
	}
}
void rrect_h(float x, float y, float w, float h, float rad, Col c0, float a0, Col c1, float a1)
{
	int ix0 = (int)std::floor(x), iy0 = (int)std::floor(y), ix1 = (int)std::ceil(x + w), iy1 = (int)std::ceil(y + h);
	for (int px = std::max(ix0, 0); px < std::min(ix1, CW); px++) {
		float t = w > 1 ? (px + 0.5f - x) / w : 0; t = std::clamp(t, 0.f, 1.f);
		Col c = mix(c0, c1, t); float a = a0 + (a1 - a0) * t;
		for (int py = std::max(iy0, 0); py < std::min(iy1, CH); py++) blend(px, py, c, rr_cov(px + 0.5f, py + 0.5f, x, y, w, h, rad) * a);
	}
}
void rrect(float x, float y, float w, float h, float rad, Col c, float a) { rrect_v(x, y, w, h, rad, c, a, c, a); }
void rrect_line(float x, float y, float w, float h, float rad, float th, Col c, float a)
{
	int ix0 = (int)std::floor(x), iy0 = (int)std::floor(y), ix1 = (int)std::ceil(x + w), iy1 = (int)std::ceil(y + h);
	for (int py = std::max(iy0, 0); py < std::min(iy1, CH); py++) for (int px = std::max(ix0, 0); px < std::min(ix1, CW); px++) {
		float o = rr_cov(px + 0.5f, py + 0.5f, x, y, w, h, rad);
		float i = rr_cov(px + 0.5f, py + 0.5f, x + th, y + th, w - 2 * th, h - 2 * th, rad > th ? rad - th : 0);
		blend(px, py, c, (o - i) * a);
	}
}
void disc(float cx, float cy, float r, Col c, float a) { rrect(cx - r, cy - r, 2 * r, 2 * r, r, c, a); }
void ring(float cx, float cy, float r, float th, Col c, float a)	// circle outline
{
	for (int y = (int)(cy - r) - 1; y <= (int)(cy + r) + 1; y++) for (int x = (int)(cx - r) - 1; x <= (int)(cx + r) + 1; x++) {
		float d = std::sqrt((x + 0.5f - cx) * (x + 0.5f - cx) + (y + 0.5f - cy) * (y + 0.5f - cy));
		float cov = std::clamp(th / 2 + 0.5f - std::fabs(d - r), 0.f, 1.f);
		if (cov > 0) blend(x, y, c, cov * a);
	}
}
// triangle pointing left (-1) / right (+1); vertical: up (-1) / down (+1)
void tri(float cx, float cy, float r, int dir, Col c, float a, bool vertical = false)
{
	for (int y = (int)(cy - r) - 1; y <= (int)(cy + r) + 1; y++) for (int x = (int)(cx - r) - 1; x <= (int)(cx + r) + 1; x++) {
		float py = y + 0.5f - cy, px = (x + 0.5f - cx) * dir;
		if (vertical) { px = (y + 0.5f - cy) * dir; py = x + 0.5f - cx; }
		float w = (r - px) * 0.5f;
		if (px < -r * 0.8f - 0.5f || px > r + 0.5f) continue;
		float cov = std::min(std::min(w - std::fabs(py) + 0.5f, px + r * 0.8f + 0.5f), 1.f);
		if (cov > 0) blend(x, y, c, cov * a);
	}
}
void hline(float x0, float x1, float y, Col c, float a) { for (int x = (int)x0; x < (int)x1; x++) blend(x, (int)y, c, a); }
void line(float x0, float y0, float x1, float y1, float th, Col c, float a)	// anti-aliased thick line
{
	float minx = std::min(x0, x1) - th, maxx = std::max(x0, x1) + th, miny = std::min(y0, y1) - th, maxy = std::max(y0, y1) + th;
	float dx = x1 - x0, dy = y1 - y0, len2 = dx * dx + dy * dy;
	if (len2 <= 0) return;
	for (int y = std::max((int)miny, 0); y <= std::min((int)maxy, CH - 1); y++) for (int x = std::max((int)minx, 0); x <= std::min((int)maxx, CW - 1); x++) {
		float px = x + 0.5f - x0, py = y + 0.5f - y0;
		float t = std::clamp((px * dx + py * dy) / len2, 0.f, 1.f);
		float ex = px - t * dx, ey = py - t * dy;
		float cov = std::clamp(th / 2 + 0.5f - std::sqrt(ex * ex + ey * ey), 0.f, 1.f);
		if (cov > 0) blend(x, y, c, cov * a);
	}
}

// ---------------------------------------------------------------- text
enum { F_TITLE, F_BODY, F_BOLD, F_N };
stbtt_fontinfo font[F_N]; bool fonts_ok;
struct Glyph { u8 *bm; int w, h, xo, yo; float adv; bool done; };
struct GSet { int f, px; float scale; int asc; Glyph g[256 + 16]; };
std::vector<GSet *> gsets;
const int extra_cp[16] = { 0x2013, 0x2014, 0x2018, 0x2019, 0x201c, 0x201d, 0x2022, 0x2026, 0x2190, 0x2191, 0x2192, 0x2193, 0x25b2, 0x25b6, 0x25bc, 0x25c0 };
int gidx(int cp) { if (cp < 256) return cp; for (int i = 0; i < 16; i++) if (extra_cp[i] == cp) return 256 + i; return '?'; }
void fonts_init()
{
	if (fonts_ok) return;
	const unsigned char *d[F_N] = { font_title, font_body, font_bold };
	for (int i = 0; i < F_N; i++) stbtt_InitFont(&font[i], d[i], stbtt_GetFontOffsetForIndex(d[i], 0));
	fonts_ok = true;
}
GSet *gset(int f, int px)
{
	for (GSet *s : gsets) if (s->f == f && s->px == px) return s;
	if (gsets.size() >= 48) {	// window resized many times: drop the oldest
		GSet *o = gsets.front();
		for (Glyph& g : o->g) if (g.bm) stbtt_FreeBitmap(g.bm, nullptr);
		delete o; gsets.erase(gsets.begin());
	}
	GSet *s = new GSet{}; s->f = f; s->px = px;
	s->scale = stbtt_ScaleForPixelHeight(&font[f], (float)px);
	int asc, desc, gap; stbtt_GetFontVMetrics(&font[f], &asc, &desc, &gap); s->asc = (int)(asc * s->scale + 0.5f);
	gsets.push_back(s); return s;
}
Glyph *glyph(GSet *s, int cp)
{
	int i = gidx(cp); Glyph *g = &s->g[i];
	if (!g->done) {
		int code = i < 256 ? i : extra_cp[i - 256], adv, lsb;
		stbtt_GetCodepointHMetrics(&font[s->f], code, &adv, &lsb); g->adv = adv * s->scale;
		g->bm = stbtt_GetCodepointBitmap(&font[s->f], s->scale, s->scale, code, &g->w, &g->h, &g->xo, &g->yo);
		g->done = true;
	}
	return g;
}
int utf8(const char **p)
{
	const unsigned char *s = (const unsigned char *)*p; int c = *s;
	if (c < 0x80) { *p += 1; return c; }
	if ((c & 0xe0) == 0xc0 && s[1]) { *p += 2; return ((c & 31) << 6) | (s[1] & 63); }
	if ((c & 0xf0) == 0xe0 && s[1] && s[2]) { *p += 3; return ((c & 15) << 12) | ((s[1] & 63) << 6) | (s[2] & 63); }
	*p += 1; return '?';
}
float text_w(int f, int px, const char *s, float track)
{
	GSet *g = gset(f, px); float w = 0; int n = 0;
	while (*s) { w += glyph(g, utf8(&s))->adv + track; n++; }
	return n ? w - track : 0;
}
// y = top of the line box; align 0 left, 1 centre, 2 right; returns the width
float text(int f, int px, float x, float y, const char *s, Col c, float a, int align, float track)
{
	GSet *g = gset(f, px); float w = text_w(f, px, s, track);
	if (align == 1) x -= w / 2; else if (align == 2) x -= w;
	float pen = x; int base = (int)(y + g->asc);
	while (*s) {
		Glyph *gl = glyph(g, utf8(&s));
		int ox = (int)std::floor(pen + 0.5f) + gl->xo, oy = base + gl->yo;
		for (int j = 0; j < gl->h; j++) for (int i = 0; i < gl->w; i++) {
			u8 v = gl->bm[j * gl->w + i]; if (v) blend(ox + i, oy + j, c, a * v / 255.0f);
		}
		pen += gl->adv + track;
	}
	return w;
}
void text_glow(int f, int px, float x, float y, const char *s, Col c, Col glow, float ga, int align, float track, int rad)
{
	for (int dy = -rad; dy <= rad; dy += 2) for (int dx = -rad; dx <= rad; dx += 2) {
		float d = std::sqrt((float)(dx * dx + dy * dy)); if (d > rad || (!dx && !dy)) continue;
		text(f, px, x + dx, y + dy, s, glow, ga * (1 - d / (rad + 1)), align, track);
	}
	text(f, px, x, y, s, c, 1, align, track);
	if (f == F_TITLE) text(f, px, x + px / 36.0f, y, s, c, 1, align, track);
}
// shorten a value with ".." until it fits
std::string fit(int f, int px, std::string s, float maxw)
{
	while (s.size() > 4 && text_w(f, px, s.c_str(), 0) > maxw) { s.resize(s.size() - 3); s += ".."; }
	return s;
}

// ---------------------------------------------------------------- language
bool english() { return host->english(); }
#define T(es, en) (english() ? (en) : (es))

// ---------------------------------------------------------------- state
VnbaMenuScreen screen = VnbaMenuScreen::Pause;
int page = -1, sel, launchSel;
bool subSettings;	// launcher -> settings pages
std::string toastMsg; double toastUntil;
float selBox[4];	// selected item in canvas coordinates: pulsed by the host every frame
std::string lastSig;

enum { P_GAME, P_NET, P_OPTIONS, P_VIDEO, P_AUDIO, P_CONTROLS, P_CHEATS, P_SYSTEM, P_N };
enum { K_ACTION, K_CHOICE, K_TOGGLE, K_SLIDER, K_INFO, K_BIND, K_TEXT };
struct Row { int id, kind, arg; };

int firstPage() { return screen == VnbaMenuScreen::Pause ? P_GAME : P_NET; }
bool pageShown(int p) { return p >= firstPage() && (p != P_OPTIONS || vnba::game::profile().optionCount > 0) && (p != P_CHEATS || screen == VnbaMenuScreen::Pause) && (p != P_CONTROLS || host->bindCount() > 0)
		&& (p != P_NET || (host->netAvailable() && (screen == VnbaMenuScreen::Launcher || host->netActive()))); }	// no game loaded in the launcher
int stepPage(int p, int d) { do p = (p + d + P_N) % P_N; while (!pageShown(p)); return p; }

int rows(int p, Row *r)
{
	int n = 0;
	auto add = [&](int id, int kind, int arg = 0) { if (host->hasRow((VnbaRow)id)) r[n++] = { id, kind, arg }; };
	switch (p) {
	case P_GAME:
		add(VR_CONTINUE, K_ACTION); add(VR_RESET, K_ACTION); add(VR_SAVE, K_ACTION); add(VR_LOAD, K_ACTION);
		add(VR_SLOT, K_CHOICE); add(VR_QUIT, K_ACTION); break;
	case P_VIDEO:
		add(VR_RES, K_CHOICE); if (vnba::game::profile().widescreen) add(VR_WIDE, K_TOGGLE); add(VR_FXAA, K_TOGGLE); add(VR_TEXFILTER, K_TOGGLE); add(VR_SORT, K_TOGGLE); add(VR_API, K_CHOICE);
		add(VR_VSYNC, K_TOGGLE); add(VR_FULL, K_TOGGLE); add(VR_FPS, K_TOGGLE); break;
	case P_OPTIONS:
		for (int i = 0; i < vnba::game::profile().optionCount && n < 9; i++)
			add(VR_GAMEOPT, vnba::game::profile().options[i].choicesEs ? K_CHOICE : K_TOGGLE, i);
		break;
	case P_AUDIO:
		add(VR_VOL, K_SLIDER); add(VR_LATENCY, K_CHOICE); add(VR_DSP, K_TOGGLE); break;
	case P_NET:
		add(VR_NET_INFO, K_INFO);
		if (host->netActive()) add(VR_NET_LEAVE, K_ACTION);
		else {
			add(VR_NET_HOST, K_ACTION);
			add(VR_NET_ADDR, K_TEXT);
			add(VR_NET_JOIN, K_ACTION);
			add(VR_NET_DELAY, K_CHOICE);
			add(VR_NET_PORT, K_TEXT);
		}
		break;
	case P_CONTROLS:
		if (vnba::game::profile().lightGuns >= 2) add(VR_GUN2, K_TOGGLE);
		for (int i = 0; i < host->bindCount() && n < 15; i++) add(VR_BIND, K_BIND, i);
		add(VR_BINDRESET, K_ACTION);
		break;
	case P_CHEATS:
		for (int i = 0; i < host->cheatCount() && n < 9; i++) add(VR_CHEAT, K_TOGGLE, i);
		if (n == 0) r[n++] = { VR_NOCHEATS, K_INFO, 0 };
		break;
	case P_SYSTEM:
		add(VR_REGION, K_CHOICE); add(VR_LANG, K_CHOICE); add(VR_SHOWL, K_TOGGLE);
		add(VR_UPDATE, K_TEXT); add(VR_UPDATE_AUTO, K_TOGGLE); add(VR_REBUILD, K_ACTION); add(VR_ADVANCED, K_ACTION); break;
	}
	if (n == 0) r[n++] = { VR_NOCHEATS, K_INFO, 0 };
	return n;
}

const char *pageName(int p)
{
	switch (p) {
	case P_GAME: return T("PARTIDA", "GAME");
	case P_VIDEO: return T("VÍDEO", "VIDEO");
	case P_AUDIO: return "AUDIO";
	case P_OPTIONS: return T("OPCIONES", "OPTIONS");
	case P_NET: return T("EN RED", "ONLINE");
	case P_CONTROLS: return T("CONTROLES", "CONTROLS");
	case P_CHEATS: return T("TRUCOS", "CHEATS");
	default: return T("SISTEMA", "SYSTEM");
	}
}
// a choice row's value: the game's options are shown here, the rest by the host
std::string rowValue(const Row& r)
{
	if (r.id == VR_GAMEOPT) {
		const vnba::game::Option& o = vnba::game::profile().options[r.arg];
		const int v = std::clamp(vnba::game::option(r.arg), 0, o.count - 1);
		return T(o.choicesEs[v], o.choicesEn[v]);
	}
	return host->value((VnbaRow)r.id);
}
std::string rowLabel(const Row& r)
{
	switch (r.id) {
	case VR_CONTINUE: return T("Continuar", "Resume");
	case VR_RESET: return T("Reiniciar la partida", "Reset the game");
	case VR_SAVE: return T("Guardar estado", "Save state");
	case VR_LOAD: return T("Cargar estado", "Load state");
	case VR_SLOT: return T("Ranura de estado", "State slot");
	case VR_QUIT: return T("Salir al escritorio", "Quit to desktop");
	case VR_RES: return T("Resolución interna", "Internal resolution");
	case VR_WIDE: return T("Panorámico 16:9", "Widescreen 16:9");
	case VR_FXAA: return T("Antialiasing (FXAA)", "Antialiasing (FXAA)");
	case VR_SORT: return T("Transparencias precisas", "Accurate transparency");
	case VR_API: return T("Gráficos", "Graphics API");
	case VR_VSYNC: return T("Sincronización vertical", "Vertical sync");
	case VR_FULL: return T("Pantalla completa", "Fullscreen");
	case VR_TEXFILTER: return T("Suavizar imágenes 2D", "Smooth 2D images");
	case VR_FPS: return T("Mostrar FPS", "Show FPS");
	case VR_VOL: return T("Volumen", "Volume");
	case VR_LATENCY: return T("Latencia del audio", "Audio latency");
	case VR_DSP: return T("Efectos de sonido (DSP)", "Sound effects (DSP)");
	case VR_CHEAT: return host->cheatName(r.arg);
	case VR_GAMEOPT: return T(vnba::game::profile().options[r.arg].es, vnba::game::profile().options[r.arg].en);
	case VR_BIND: return host->bindName(r.arg);
	case VR_NET_INFO: return host->netStatus();
	case VR_UPDATE: return T("Actualizaciones", "Updates");
	case VR_UPDATE_AUTO: return T("Buscar al iniciar", "Check at start");
	case VR_REBUILD: return T("Reconstruir el código del juego", "Build the game code again");
	case VR_NET_HOST: return T("Crear partida (anfitrión)", "Host a game");
	case VR_NET_ADDR: return T("Dirección del anfitrión", "Host's address");
	case VR_NET_JOIN: return T("Unirse a la partida", "Join the game");
	case VR_NET_DELAY: return T("Retardo de entrada", "Input delay");
	case VR_NET_PORT: return T("Puerto (UDP)", "Port (UDP)");
	case VR_NET_LEAVE: return T("Salir de la partida online", "Leave the online game");
	case VR_BINDRESET: return T("Restablecer los controles", "Restore default controls");
	case VR_GUN2: return T("Pistola 2 con el primer mando", "Gun 2 on the first gamepad");
	case VR_NOCHEATS: return T("No hay trucos para este juego", "No cheats for this game");
	case VR_REGION: return T("País / región", "Country / region");
	case VR_LANG: return "Idioma / Language";
	case VR_SHOWL: return T("Mostrar el lanzador al iniciar", "Show the launcher at start");
	case VR_ADVANCED: return T("Ajustes avanzados (mandos, online...)", "Advanced settings (controls, online...)");
	}
	return "";
}
const char *rowHelp(const Row& r)
{
	bool pause = screen == VnbaMenuScreen::Pause;
	switch (r.id) {
	case VR_CONTINUE: return T("Vuelve a la partida.", "Back to the game.");
	case VR_RESET: return T("Vuelve a empezar desde el arranque, como el botón de reset de la máquina.", "Starts again from boot, like the cabinet's reset button.");
	case VR_SAVE: return T("Guarda la partida tal como está en la ranura elegida.", "Saves the game exactly as it is in the selected slot.");
	case VR_LOAD: return T("Recupera la partida guardada en la ranura elegida.", "Restores the game saved in the selected slot.");
	case VR_SLOT: return T("Hay 10 ranuras para estados guardados.", "There are 10 slots for saved states.");
	case VR_QUIT: return T("Guarda los ajustes y cierra el programa.", "Saves the settings and closes the program.");
	case VR_RES: return T("Multiplica los 640x480 de la placa. Más alto = más nítido y más trabajo para la GPU.", "Multiplies the board's 640x480. Higher = sharper and more GPU work.");
	case VR_WIDE: return pause ? T("La cámara del juego ve en 16:9; el marcador queda en 4:3. Cambiarlo reinicia la partida.", "The game camera sees 16:9; the scoreboard stays 4:3. Changing it resets the game.")
	                          : T("La cámara del juego ve en 16:9; el marcador queda en 4:3.", "The game camera sees 16:9; the scoreboard stays 4:3.");
	case VR_FXAA: return T("Suaviza los bordes al mostrar la imagen. Con DirectX 11 y OpenGL.", "Smooths edges when the picture is shown. With DirectX 11 and OpenGL.");
	case VR_SORT: return T("Ordena las transparencias píxel a píxel como la placa real. Desactívalo en gráficas lentas (Intel): mucho más rápido, algún reflejo menos preciso.",
			"Sorts transparency per pixel like the real board. Turn it off on slow GPUs (Intel): much faster, some reflections less accurate.");
#ifdef _WIN32
	case VR_API: return T("Cambia el motor gráfico: OpenGL, Vulkan o DirectX 11. Si uno va lento o da problemas en tu PC, prueba otro.",
			"Changes the graphics backend: OpenGL, Vulkan or DirectX 11. If one is slow or misbehaves on your PC, try another.");
#else
	case VR_API: return T("Cambia el motor gráfico. Si uno da problemas en tu PC, prueba otro.", "Changes the graphics backend. If one misbehaves on your PC, try another.");
#endif
	case VR_VSYNC: return T("Evita el desgarro de la imagen.", "Avoids screen tearing.");
	case VR_FULL: return T("También con F11 o Alt+Intro.", "Also with F11 or Alt+Enter.");
	case VR_TEXFILTER: return T("Filtra los logos, rótulos y demás imágenes planas que el juego dibuja sin suavizar.", "Filters the logos, captions and other flat images the game draws unfiltered.");
	case VR_FPS: return T("Muestra los fotogramas por segundo en una esquina.", "Shows the frames per second in a corner.");
	case VR_VOL: return T("Volumen general del juego.", "Overall game volume.");
	case VR_DSP: return T("Los efectos del chip de sonido (como la reverberación), como en la recreativa.", "The sound chip's effects (such as reverb), as on the arcade machine.");
	case VR_LATENCY: return T("Más bajo = sonido más inmediato; súbelo si se oyen cortes.", "Lower = more immediate sound; raise it if the sound crackles.");
	case VR_CHEAT: return T("Se aplica al momento. Los trucos se desactivan al jugar online.", "Applies immediately. Cheats are disabled when playing online.");
	case VR_NOCHEATS: return "";
	case VR_GAMEOPT: { const vnba::game::Option& o = vnba::game::profile().options[r.arg]; return o.helpEs ? T(o.helpEs, o.helpEn) : ""; }
	case VR_BIND: return T("Intro o A y pulsa la tecla o el botón nuevo (Esc cancela). La cruceta y el stick siguen moviendo.", "Enter or A, then press the new key or button (Esc cancels). The d-pad and stick still move.");
	case VR_NET_INFO: return "";
	case VR_UPDATE: return T("Busca una versión nueva en GitHub; si la hay, la descarga y la instala al reiniciar (tu configuración y el juego se conservan).", "Looks for a new version on GitHub; if there is one, downloads it and installs it on restart (your settings and the game stay).");
	case VR_UPDATE_AUTO: return T("Al abrir el programa mira si hay versión nueva y lo avisa.", "When the program opens, checks for a new version and tells you.");
	case VR_REBUILD: return T("Cierra el programa y vuelve a generar el código del juego (tras una actualización que lo mejore).", "Closes the program and generates the game code again (after an update that improves it)."); 
	case VR_NET_HOST: return T("Espera a que otro jugador se una. Él necesita tu IP pública (abre el puerto en el router) o la de una VPN.", "Waits for another player. They need your public IP (forward the port on the router) or a VPN one.");
	case VR_NET_ADDR: return T("Intro para escribir la IP o el nombre del anfitrión; Intro otra vez para guardarla.", "Enter to type the host's IP or name; Enter again to keep it.");
	case VR_NET_JOIN: return T("Se conecta al anfitrión; su partida (y su configuración del juego) pasa a tu equipo.", "Connects to the host; their game (and its settings) comes to your computer.");
	case VR_NET_DELAY: return T("Fotogramas de margen para la red (lo decide el anfitrión): 1-2 en LAN, 3-4 por internet.", "Frames of margin for the network (the host's counts): 1-2 on a LAN, 3-4 over the internet.");
	case VR_NET_PORT: return T("El mismo en los dos equipos. El anfitrión lo abre en el router (UDP).", "The same on both computers. The host forwards it on the router (UDP).");
	case VR_NET_LEAVE: return T("Termina la partida online; el juego sigue aquí sin el otro jugador.", "Ends the online game; the game goes on here without the other player.");
	case VR_GUN2: return T("Jugador 1: ratón. Jugador 2: el mando (stick, A/R2 dispara, B/L2 recarga). Con dos mandos, el segundo es siempre el jugador 2.",
			"Player 1: the mouse. Player 2: the gamepad (stick, A/R2 fire, B/L2 reload). With two gamepads the second one is always player 2.");
	case VR_BINDRESET: return T("Vuelve a Z X C V, Intro, 5 y las flechas; en el mando A B X Y, Start y Back.", "Back to Z X C V, Enter, 5 and the arrows; on the gamepad A B X Y, Start and Back.");
	case VR_REGION: return pause ? T("Textos y avisos del país. Cambiarlo reinicia la partida.", "The country's texts and notices. Changing it resets the game.")
	                            : T("Textos y avisos del país que muestra el juego.", "The country's texts and notices shown by the game.");
	case VR_LANG: return T("Idioma de los menús de este programa.", "Language of this program's menus.");
	case VR_SHOWL: return T("Si no, el juego arranca directamente (Tab o el botón de menú abren este menú).", "Otherwise the game starts directly (Tab or the menu button open this menu).");
	case VR_ADVANCED: return T("Asignar botones, juego online (GGPO) y el resto de opciones de Flycast.", "Button mapping, online play (GGPO) and Flycast's other options.");
	}
	return "";
}

void toast(const std::string& msg) { if (!msg.empty()) { toastMsg = msg; toastUntil = host->time() + 2.5; } }
void change(const Row& r, int d) { toast(host->change((VnbaRow)r.id, r.arg, d)); }
void activate(const Row& r)
{
	if (r.kind == K_ACTION) toast(host->action((VnbaRow)r.id));
	else change(r, 0);
}

void key(int k)
{
	if (k == VNK_NONE) return;
	if (screen == VnbaMenuScreen::Launcher && !subSettings) {	// Start / Settings / Quit
		const int items = host->netAvailable() ? 4 : 3;	// Start / [Online] / Settings / Quit
		const int item = items == 4 ? launchSel : launchSel == 0 ? 0 : launchSel + 1;
		if (k == VNK_UP) launchSel = (launchSel + items - 1) % items;
		else if (k == VNK_DOWN) launchSel = (launchSel + 1) % items;
		else if (k == VNK_OK) {
			if (item == 0) { subSettings = false; page = -1; host->startGame(); }
			else if (item == 1) { subSettings = true; page = P_NET; sel = 1; }
			else if (item == 2) { subSettings = true; page = P_VIDEO; sel = 0; }
			else host->quit();
		}
		else if (k == VNK_BACK) launchSel = items - 1;
		else if ((k == VNK_LEFT || k == VNK_RIGHT || k == VNK_PREV || k == VNK_NEXT) && vnba::game::profile().titleCount > 1)
			host->switchTitle(k == VNK_LEFT || k == VNK_PREV ? -1 : 1);	// another game of this program
		return;
	}
	Row r[16]; int n = rows(page, r);
	sel = std::clamp(sel, 0, n - 1);
	switch (k) {
	case VNK_UP: sel = (sel + n - 1) % n; break;
	case VNK_DOWN: sel = (sel + 1) % n; break;
	case VNK_PREV: case VNK_NEXT:
		page = stepPage(page, k == VNK_NEXT ? 1 : -1); sel = 0;
		break;
	case VNK_LEFT: case VNK_RIGHT:
		if (r[sel].kind == K_ACTION || r[sel].kind == K_INFO || r[sel].kind == K_BIND || r[sel].kind == K_TEXT) key(k == VNK_LEFT ? VNK_PREV : VNK_NEXT);
		else change(r[sel], k == VNK_LEFT ? -1 : 1);
		break;
	case VNK_OK:
		if (r[sel].kind != K_INFO) activate(r[sel]);
		break;
	case VNK_BACK:
		if (screen == VnbaMenuScreen::Launcher) { subSettings = false; launchSel = host->netAvailable() && page == P_NET ? 1 : host->netAvailable() ? 2 : 1; }
		else host->resume();
		break;
	}
}

// ---------------------------------------------------------------- drawing
void ball(float cx, float cy, float r, float a)	// a basketball: orange disc with seams
{
	for (int y = (int)(cy - r) - 1; y <= (int)(cy + r) + 1; y++) for (int x = (int)(cx - r) - 1; x <= (int)(cx + r) + 1; x++) {
		float dx = x + 0.5f - cx, dy = y + 0.5f - cy, d = std::sqrt(dx * dx + dy * dy);
		float cov = std::clamp(r + 0.5f - d, 0.f, 1.f); if (cov <= 0) continue;
		float shade = 1.0f - 0.45f * std::clamp((dx + dy) / (2 * r) + 0.2f, 0.f, 1.f);	// light from the top left
		blend(x, y, Col{ 236 * shade, 112 * shade, 30 * shade }, cov * a);
	}
	Col seam = { 40, 16, 6 }; float th = std::max(1.5f, r * 0.045f);
	line(cx - r, cy, cx + r, cy, th, seam, a * 0.9f);
	line(cx, cy - r, cx, cy + r, th, seam, a * 0.9f);
	// curved seams: arcs of circles centred outside the ball
	for (int side = -1; side <= 1; side += 2) {
		float ccx = cx + side * r * 1.35f, R = r * 1.0f;
		for (int y = (int)(cy - r); y <= (int)(cy + r); y++) for (int x = (int)(cx - r); x <= (int)(cx + r); x++) {
			float dx = x + 0.5f - cx, dy = y + 0.5f - cy; if (dx * dx + dy * dy > r * r) continue;
			float d = std::sqrt((x + 0.5f - ccx) * (x + 0.5f - ccx) + dy * dy);
			float cov = std::clamp(th / 2 + 0.5f - std::fabs(d - R), 0.f, 1.f);
			if (cov > 0) blend(x, y, seam, cov * a * 0.9f);
		}
	}
	ring(cx, cy, r, th, seam, a * 0.6f);
}
void backdropMist(double t)	// launcher (games with menuBackdrop 1): night sky, moon, drifting mist, red glow below
{
	for (int y = 0; y < CH; y++) {
		float k = (float)y / CH; Col c = mix(Col{ 10, 12, 24 }, Col{ 2, 2, 6 }, k);
		u32 px = (u32)c.r | (u32)c.g << 8 | (u32)c.b << 16 | 0xff000000u;
		for (int x = 0; x < CW; x++) C[y * CW + x] = px;
	}
	// moon glow, top right
	const float mx = CW * 0.80f, my = CH * 0.16f, mr = CH * 0.09f;
	for (int y = (int)std::max(0.f, my - mr * 5); y < (int)std::min((float)CH, my + mr * 5); y++)
		for (int x = (int)std::max(0.f, mx - mr * 5); x < (int)std::min((float)CW, mx + mr * 5); x++) {
			const float d = std::hypot(x - mx, y - my) / mr;
			blend(x, y, Col{ 150, 160, 200 }, std::min(0.10f, 0.10f / (d * d)));
			if (d < 1) blend(x, y, Col{ 232, 228, 212 }, 0.6f * std::min(1.f, (1 - d) * 8));
		}
	// mist: soft bands drifting sideways
	for (int b = 0; b < 5; b++) {
		const float cy = CH * (0.45f + 0.11f * b), amp = CH * 0.05f;
		for (int x = 0; x < CW; x += 2) {
			const float off = std::sin(x * 0.004f + (float)t * (0.15f + 0.05f * b) + b * 1.7f) * amp;
			for (int y = (int)(cy + off - amp); y < (int)(cy + off + amp); y++) {
				const float e = 1 - std::fabs(y - (cy + off)) / amp;
				blend(x, y, Col{ 120, 128, 150 }, 0.05f * e);
				blend(x + 1, y, Col{ 120, 128, 150 }, 0.05f * e);
			}
		}
	}
	// red glow rising from the bottom
	for (int y = (int)(CH * 0.7f); y < CH; y++) {
		const float u = (y - CH * 0.7f) / (CH * 0.3f);
		for (int x = 0; x < CW; x++) blend(x, y, kOrange, 0.22f * u * u);
	}
}

void backdrop(double t)	// launcher: dark arena, spotlights, hardwood floor in perspective
{
	if (vnba::game::profile().menuBackdrop == 1) { backdropMist(t); return; }
	for (int y = 0; y < CH; y++) {
		float k = (float)y / CH; Col c = mix(Col{ 8, 14, 32 }, Col{ 2, 4, 10 }, k);
		u32 px = (u32)c.r | (u32)c.g << 8 | (u32)c.b << 16 | 0xff000000u;
		for (int x = 0; x < CW; x++) C[y * CW + x] = px;
	}
	float hz = CH * 0.62f;	// horizon: the far baseline
	// floor: warm hardwood gradient with planks converging to the vanishing point
	for (int y = (int)hz; y < CH; y++) {
		float u = (y - hz) / (CH - hz);
		Col c = mix(kWoodDark, kWood, u);
		for (int x = 0; x < CW; x++) blend(x, y, c, 0.30f + 0.25f * u);
	}
	for (int i = -18; i <= 18; i++) {
		float xb = CW * 0.5f + i * CW * 0.07f;
		for (int y = (int)hz; y < CH; y++) { float u = (y - hz) / (CH - hz); float x = CW * 0.5f + (xb - CW * 0.5f) * u; blend((int)x, y, kBlack, 0.10f * u); }
	}
	// court lines: baseline, three-point arc and key seen in perspective, drifting slowly
	float sway = std::sin((float)t * 0.25f) * CW * 0.02f;
	auto P = [&](float cx, float cz, float& sx, float& sy) {	// court coords (x -1..1, z 0 far..1 near) -> screen
		float persp = 0.35f + 0.65f * cz;
		sx = CW * 0.5f + sway + cx * CW * 0.75f * persp; sy = hz + (CH - hz) * cz * cz;
	};
	float ax, ay, bx, by;
	P(-1.4f, 0.02f, ax, ay); P(1.4f, 0.02f, bx, by); line(ax, ay, bx, by, 2.f * S, kText, 0.35f);
	P(-0.22f, 0.02f, ax, ay); P(-0.22f, 0.45f, bx, by); line(ax, ay, bx, by, 2.f * S, kText, 0.3f);
	P(0.22f, 0.02f, ax, ay); P(0.22f, 0.45f, bx, by); line(ax, ay, bx, by, 2.f * S, kText, 0.3f);
	P(-0.22f, 0.45f, ax, ay); P(0.22f, 0.45f, bx, by); line(ax, ay, bx, by, 2.f * S, kText, 0.3f);
	for (int i = 0; i < 48; i++) {	// three-point arc
		float a0 = (float)M_PI * i / 48, a1 = (float)M_PI * (i + 1) / 48;
		P(std::cos(a0) * 0.85f, 0.02f + std::sin(a0) * 0.75f, ax, ay); P(std::cos(a1) * 0.85f, 0.02f + std::sin(a1) * 0.75f, bx, by);
		line(ax, ay, bx, by, 2.f * S, kOrange, 0.35f);
	}
	// spotlights from the roof
	for (int s = 0; s < 3; s++) {
		float sx = CW * (0.2f + 0.3f * s) + std::sin((float)t * 0.4f + s * 2) * CW * 0.05f;
		for (int y = 0; y < (int)hz; y += 1) {
			float u = (float)y / hz, half = CW * (0.02f + 0.10f * u);
			for (int x = (int)(sx - half); x < (int)(sx + half); x++) {
				float e = 1 - std::fabs(x - sx) / half;
				blend(x, y, Col{ 190, 210, 255 }, 0.05f * e * e * (1 - u * 0.4f));
			}
		}
	}
	for (int x = 0; x < CW; x++) for (int k = 0; k < 3; k++) blend(x, (int)hz - k, kOrange, 0.22f - k * 0.07f);
}
void panel(float x, float y, float w, float h)
{
	rrect(x + 6 * S, y + 10 * S, w, h, 18 * S, kBlack, 0.35f);
	rrect_v(x, y, w, h, 16 * S, kPanelTop, 238 / 255.0f, kPanelBot, 246 / 255.0f);
	rrect_line(x, y, w, h, 16 * S, 1.5f * S, kHolo, 0.28f);
	rrect_h(x + 24 * S, y, w - 48 * S, 2 * S, 1 * S, kOrange, 0.0f, kGold, 0.9f);
}
void chip(float x, float y, const char *keyName, const char *label, float *adv)
{
	int px = (int)(24 * S); bool arrows = !strcmp(keyName, "<>");
	float kw = arrows ? 56 * S : text_w(F_BOLD, px, keyName, 0) + 18 * S;
	rrect(x, y, kw, 32 * S, 8 * S, kFrame, 1); rrect_line(x, y, kw, 32 * S, 8 * S, 1.2f * S, kHolo, 0.7f);
	if (arrows) { tri(x + 18 * S, y + 16 * S, 7 * S, -1, kHolo, 1); tri(x + kw - 18 * S, y + 16 * S, 7 * S, 1, kHolo, 1); }
	else text(F_BOLD, px, x + kw / 2, y + 3 * S, keyName, kHolo, 1, 1, 0);
	float lw = text(F_BODY, px, x + kw + 10 * S, y + 3 * S, label, kText, 0.9f, 0, 0);
	*adv = kw + 10 * S + lw + 30 * S;
}
void footer(bool launcher)
{
	float y = CH - 54 * S;
	rrect_v(0, y - 8 * S, (float)CW, 62 * S, 0, kBlack, 0.0f, kBlack, 0.55f);
	bool pad = host->padConnected(); float x = 40 * S, a;
	chip(x, y, pad ? "A" : T("Intro", "Enter"), T("Aceptar", "Accept"), &a); x += a;
	chip(x, y, pad ? "B" : "Esc", T("Volver", "Back"), &a); x += a;
	if (!launcher) { chip(x, y, pad ? "X / Y" : "Q / E", T("Pestaña", "Tab"), &a); x += a;
	                 chip(x, y, "<>", T("Cambiar", "Change"), &a); x += a; }
	text(F_BODY, (int)(22 * S), CW - 40 * S, y + 4 * S, T("Apóyame: buymeacoffee.com/pocket_lucho", "Support me: buymeacoffee.com/pocket_lucho"), kDim, 0.9f, 2, 0);
}
void drawSwitch(float x, float y, bool on)	// x = right edge
{
	float w = 74 * S, h = 34 * S; x -= w;
	if (on) rrect_h(x, y, w, h, h / 2, kOrange, 1, kGold, 1);
	else { rrect(x, y, w, h, h / 2, kFrame, 1); rrect_line(x, y, w, h, h / 2, 1.5f * S, kDim, 0.6f); }
	disc(on ? x + w - h / 2 : x + h / 2, y + h / 2, h / 2 - 4 * S, on ? Col{ 255, 250, 235 } : kDim, 1);
}
void drawSlider(float x, float y, int v, int vmax, bool selected, const char *suffix)
{
	float w = 300 * S, h = 12 * S; x -= w + 74 * S;
	rrect(x, y + 11 * S, w, h, h / 2, kFrame, 1);
	float f = (float)v / vmax;
	rrect_h(x, y + 11 * S, w * f, h, h / 2, kOrange, 1, kGold, 1);
	disc(x + w * f, y + 17 * S, 13 * S, selected ? kGold : kText, 1);
	char b[16]; snprintf(b, sizeof b, "%d%s", v, suffix);
	text(F_BOLD, (int)(30 * S), x + w + 74 * S, y - 2 * S, b, selected ? kGold : kText, 1, 2, 0);
}
std::string thousands(size_t n)
{
	std::string s = std::to_string(n);
	for (int i = (int)s.size() - 3; i > 0; i -= 3) s.insert(i, english() ? "," : ".");
	return s;
}
std::string version()
{
#ifdef VNBA_RELEASE_TAG
	if (VNBA_RELEASE_TAG[0])	// the GitHub release this program belongs to
		return VNBA_RELEASE_TAG;
#endif
	static const char *m[12] = { "Jan","Feb","Mar","Apr","May","Jun","Jul","Aug","Sep","Oct","Nov","Dec" };
	const char *d = __DATE__;	// "Nov 28 2026"
	int mo = 1; for (int i = 0; i < 12; i++) if (!strncmp(d, m[i], 3)) mo = i + 1;
	char b[16]; snprintf(b, sizeof b, "%.4s.%02d.%02d", d + 7, mo, atoi(d + 4));
	return b;
}
void drawLauncher(double t)
{
	backdrop(t);
	float x = 80 * S;
	const vnba::game::Profile& g = vnba::game::profile();
	const std::string header = std::string(g.boardName ? g.boardName : "SEGA NAOMI") + T("  ·  RECOMPILACIÓN ESTÁTICA", "  ·  STATIC RECOMPILATION");
	text(F_BOLD, (int)(24 * S), x, 64 * S, header.c_str(), kHolo, 0.95f, 0, 3 * S);
	text_glow(F_TITLE, (int)(76 * S), x - 4 * S, 96 * S, g.menuTitle[0], kGold, kOrange, 0.12f, 0, 4 * S, (int)(8 * S));
	float nw = text_w(F_TITLE, (int)(76 * S), g.menuTitle[1], 4 * S);
	text_glow(F_TITLE, (int)(76 * S), x - 4 * S, 176 * S, g.menuTitle[1], kGold, kOrange, 0.12f, 0, 4 * S, (int)(8 * S));
	if (g.menuEmblem == 1)
		ball(x + nw + 58 * S, 176 * S + 42 * S, 36 * S, 1);
	rrect_h(x, 272 * S, 520 * S, 4 * S, 2 * S, kOrange, 1, kGold, 0.0f);
	if (g.titleCount > 1) {	// several games: which one, and how to change it
		char which[160];
		snprintf(which, sizeof(which), "%s%s%d / %d  ·  %s", g.titleSubtitle ? g.titleSubtitle : "", g.titleSubtitle ? "   ·   " : "",
				vnba::game::titleIndex() + 1, g.titleCount, T("< > cambia de juego", "< > changes the game"));
		text(F_BODY, (int)(22 * S), x, 282 * S, which, kHolo, 0.9f, 0, 0);
	}
	const char *items4[4] = { T("Iniciar partida", "Start game"), T("Juego en red", "Online play"), T("Ajustes", "Settings"), T("Salir", "Quit") };
	const char *items3[3] = { items4[0], items4[2], items4[3] };
	const int nItems = host->netAvailable() ? 4 : 3;
	const char **items = nItems == 4 ? items4 : items3;
	for (int i = 0; i < nItems; i++) {
		float y = (318 + i * 74) * S;
		bool s = i == launchSel;
		if (s) {
			float pulse = 0.75f + 0.25f * std::sin((float)t * 4);
			rrect_h(x - 24 * S, y - 6 * S, 470 * S, 62 * S, 12 * S, kOrange, 0.32f * pulse, kOrange, 0.0f);
			selBox[0] = x - 18 * S; selBox[1] = y - 6 * S; selBox[2] = 440 * S; selBox[3] = 62 * S;
			rrect(x - 24 * S, y - 6 * S, 6 * S, 62 * S, 3 * S, kGold, 1);
			tri(x + 400 * S, y + 26 * S, 12 * S, 1, kGold, pulse);
		}
		text(F_BOLD, (int)(44 * S), x, y, items[i], s ? kGold : kText, s ? 1 : 0.85f, 0, 0);
	}
	// status card
	float pw = 440 * S, ph = 300 * S, px = CW - pw - 60 * S, py = 300 * S;
	if (CW < 1000 * S) { pw = 340 * S; px = CW - pw - 40 * S; }
	panel(px, py, pw, ph);
	text(F_TITLE, (int)(22 * S), px + 26 * S, py + 22 * S, T("ESTADO", "STATUS"), kHolo, 1, 0, 3 * S);
	int fs = (int)(26 * S); float ly = py + 66 * S;
	const VnbaMenuStatus st = host->status();
	const bool havePad = !st.gamepad.empty();
	struct { const char *k; std::string v; bool ok; } L[5] = {
		{ "ROM", st.rom.empty() ? T("no encontrada", "not found") : st.rom, !st.rom.empty() },
		{ T("Código", "Code"), st.blocks ? thousands(st.blocks) + T(" bloques", " blocks") : T("sin compilar", "not built"), st.blocks > 0 },
		{ T("Gráficos", "Graphics"), st.graphics, true },
		{ T("Mando", "Gamepad"), havePad ? st.gamepad : T("no conectado", "not connected"), havePad },
		{ T("Versión", "Version"), version(), true },
	};
	for (int i = 0; i < 5; i++, ly += 44 * S) {
		disc(px + 34 * S, ly + 16 * S, 5 * S, L[i].ok ? kGold : kOrange, L[i].ok ? 1 : 0.6f);
		text(F_BODY, fs, px + 50 * S, ly, L[i].k, kDim, 1, 0, 0);
		text(F_BOLD, fs, px + pw - 24 * S, ly, fit(F_BOLD, fs, L[i].v, pw - 190 * S).c_str(), kText, 1, 2, 0);
	}
	text(F_BODY, (int)(22 * S), px + pw / 2, py + ph + 18 * S, T("Hecho por Pocket_lucho con Claude", "Made by Pocket_lucho with Claude"), kDim, 1, 1, 0);
	footer(true);
}
void drawPages(double t)
{
	bool pause = screen == VnbaMenuScreen::Pause;
	if (!pause) backdrop(t);
	float pw = CW - 120 * S; if (pw > 1080 * S) pw = 1080 * S;
	float ph = 600 * S, px = (CW - pw) / 2, py = 40 * S;
	panel(px, py, pw, ph);
	text_glow(F_TITLE, (int)(40 * S), px + 36 * S, py + 26 * S, pause ? T("PAUSA", "PAUSED") : T("AJUSTES", "SETTINGS"), kGold, kOrange, 0.10f, 0, 3 * S, (int)(5 * S));
	text(F_BOLD, (int)(22 * S), px + pw - 36 * S, py + 38 * S, (std::string(vnba::game::profile().menuTitle[0]) + " " + vnba::game::profile().menuTitle[1]).c_str(), kHolo, 0.8f, 2, 3 * S);
	// tabs
	float tx = px + 36 * S, ty = py + 92 * S;
	for (int p = firstPage(); p < P_N; p++) {
		if (!pageShown(p)) continue;
		const char *nm = pageName(p); float w = text_w(F_BOLD, (int)(26 * S), nm, 2 * S) + 36 * S;
		if (p == page) { rrect_v(tx, ty, w, 44 * S, 10 * S, Col{ 40, 66, 110 }, 0.55f, kFrame, 0.55f); rrect_h(tx + 10 * S, ty + 41 * S, w - 20 * S, 3 * S, 1.5f * S, kOrange, 1, kGold, 1); }
		text(F_BOLD, (int)(26 * S), tx + 18 * S, ty + 8 * S, nm, p == page ? kGold : kDim, 1, 0, 2 * S);
		tx += w + 10 * S;
	}
	hline(px + 36 * S, px + pw - 36 * S, ty + 46 * S, kHolo, 0.25f);
	// rows
	Row r[16]; int n = rows(page, r); sel = std::clamp(sel, 0, n - 1);
	float rh = n > 7 ? 46 * S : 54 * S;
	float ry = ty + 62 * S, rx0 = px + 36 * S, rx1 = px + pw - 36 * S;
	int fsz = (int)((n > 7 ? 28 : 31) * S);
	// more rows than fit: a window that follows the selection, with arrows at the ends
	const int fits = std::max(1, (int)((py + ph - 70 * S - ry) / rh));
	const int first = n > fits ? std::clamp(sel - fits / 2, 0, n - fits) : 0, last = std::min(n, first + fits);
	if (first > 0) tri(px + pw / 2, ry - 8 * S, 8 * S, -1, kDim, 0.8f, true);
	if (last < n) tri(px + pw / 2, ry + fits * rh - 2 * S, 8 * S, 1, kDim, 0.8f, true);
	for (int i = first; i < last; i++, ry += rh) {
		bool s = i == sel && r[i].kind != K_INFO;
		if (s) { rrect_h(rx0, ry, rx1 - rx0, rh - 6 * S, 10 * S, kHolo, 0.16f, kHolo, 0.04f); rrect(rx0, ry + 8 * S, 5 * S, rh - 22 * S, 2.5f * S, kGold, 1);
		         selBox[0] = rx0 + 6 * S; selBox[1] = ry; selBox[2] = rx1 - rx0 - 6 * S; selBox[3] = rh - 6 * S; }
		Col lc = r[i].kind == K_INFO ? kDim : s ? kGold : kText;
		float vy = ry + (rh - 6 * S) / 2;	// vertical centre of the row
		std::string label = rowLabel(r[i]);
		if (r[i].id == VR_NET_INFO)	// the connection's state: the whole row, highlighted
			text(F_BOLD, fsz, rx0 + 22 * S, vy - fsz * 0.56f, fit(F_BOLD, fsz, label, rx1 - rx0 - 44 * S).c_str(), kHolo, 1, 0, 0);
		else
		text(F_BOLD, fsz, rx0 + 22 * S, vy - fsz * 0.56f, fit(F_BOLD, fsz, label, (rx1 - rx0) * 0.55f).c_str(), lc, 1, 0, 0);
		if (r[i].kind == K_CHOICE) {
			std::string v = rowValue(r[i]);
			float w = text(F_BOLD, (int)(fsz * 0.95f), rx1 - 52 * S, vy - fsz * 0.54f, v.c_str(), s ? kGold : kText, 1, 2, 0);
			tri(rx1 - 24 * S, vy, 10 * S, 1, s ? kOrange : kDim, 1);
			tri(rx1 - 76 * S - w, vy, 10 * S, -1, s ? kOrange : kDim, 1);
		}
		else if (r[i].kind == K_TOGGLE) drawSwitch(rx1 - 16 * S, vy - 17 * S, host->toggled((VnbaRow)r[i].id, r[i].arg));
		else if (r[i].kind == K_SLIDER) drawSlider(rx1 - 16 * S, vy - 17 * S, host->slider((VnbaRow)r[i].id), 100, s, "%");
		else if (r[i].kind == K_TEXT)
			text(F_BOLD, (int)(fsz * 0.95f), rx1 - 24 * S, vy - fsz * 0.54f, fit(F_BOLD, (int)(fsz * 0.95f), host->value((VnbaRow)r[i].id), (rx1 - rx0) * 0.4f).c_str(), s ? kGold : kText, 1, 2, 0);
		else if (r[i].kind == K_BIND)
			text(F_BOLD, (int)(fsz * 0.95f), rx1 - 24 * S, vy - fsz * 0.54f, host->bindValue(r[i].arg).c_str(), s ? kGold : kText, 1, 2, 0);
		else if (r[i].kind == K_ACTION && s) tri(rx1 - 30 * S, vy, 10 * S, 1, kGold, 0.75f + 0.25f * std::sin((float)t * 4));
	}
	// help for the selected row
	hline(rx0, rx1, py + ph - 62 * S, kHolo, 0.18f);
	text(F_BODY, (int)(25 * S), rx0 + 4 * S, py + ph - 50 * S, fit(F_BODY, (int)(25 * S), rowHelp(r[sel]), rx1 - rx0).c_str(), kDim, 1, 0, 0);
	footer(false);
}

std::string signature(int w, int h)
{
	std::string sig = std::to_string(w) + "x" + std::to_string(h) + "|" + std::to_string((int)screen) + "|" + std::to_string(page)
			+ "|" + std::to_string(sel) + "|" + std::to_string(launchSel) + "|" + std::to_string(subSettings) + "|" + (english() ? "en" : "es")
			+ "|" + std::to_string(host->padConnected()) + "|" + (host->time() < toastUntil ? toastMsg : "");
	if (screen == VnbaMenuScreen::Launcher && !subSettings) {
		VnbaMenuStatus st = host->status();
		sig += st.rom + std::to_string(st.blocks) + st.graphics + st.gamepad;
	}
	else {
		Row r[16]; int n = rows(page, r);
		for (int i = 0; i < n; i++) {
			sig += "|" + std::to_string(r[i].id);
			if (r[i].kind == K_BIND) sig += host->bindValue(r[i].arg);
			if (r[i].kind == K_TEXT) sig += host->value((VnbaRow)r[i].id);
			if (r[i].id == VR_NET_INFO) sig += host->netStatus();
			if (r[i].kind == K_CHOICE) sig += rowValue(r[i]);
			if (r[i].kind == K_TOGGLE) sig += host->toggled((VnbaRow)r[i].id, r[i].arg) ? "1" : "0";
			if (r[i].kind == K_SLIDER) sig += std::to_string(host->slider((VnbaRow)r[i].id));
		}
	}
	return sig;
}

void enter(VnbaMenuScreen scr)
{
	if (scr != screen || page < 0) {
		screen = scr;
		page = firstPage(); sel = 0; launchSel = 0;
		if (!pageShown(page)) page = stepPage(page, 1);
		if (scr == VnbaMenuScreen::Launcher) subSettings = false;
		lastSig.clear();
	}
	if (page < firstPage()) page = firstPage();
	if (!pageShown(page)) page = stepPage(page, 1);
}

} // namespace

void vnba_menu_toast(const char *msg, double seconds)
{
	if (msg && *msg && host) { toastMsg = msg; toastUntil = host->time() + seconds; }
}

void vnba_menu_set_host(VnbaMenuHost *h) { if (h != host) { host = h; lastSig.clear(); } }

void vnba_menu_reset()
{
	page = -1;
	subSettings = false;
	lastSig.clear();
}

void vnba_menu_key(VnbaMenuScreen scr, VnbaKey k)
{
	fonts_init();
	enter(scr);
	key(k);
}

bool vnba_menu_render(VnbaMenuScreen scr, int width, int height)
{
	fonts_init();
	{
		const uint32_t *c = vnba::game::profile().menuColors;
		if (c[0]) kGold = Col{ (float)(c[0] >> 16 & 255), (float)(c[0] >> 8 & 255), (float)(c[0] & 255) };
		if (c[1]) kOrange = Col{ (float)(c[1] >> 16 & 255), (float)(c[1] >> 8 & 255), (float)(c[1] & 255) };
	}
	enter(scr);
	if (width < 16 || height < 16) return false;
	CH = std::min(height, 1080); CW = (int)((double)width * CH / height);
	S = CH / 720.0f;
	const std::string sig = signature(CW, CH);
	if (sig == lastSig)
		return false;
	lastSig = sig;
	canvas.assign((size_t)CW * CH, 0);
	C = canvas.data();
	if (screen == VnbaMenuScreen::Launcher && !subSettings) drawLauncher(0);
	else drawPages(0);
	if (!toastMsg.empty() && host->time() < toastUntil) {
		int fs = (int)(28 * S); float w = text_w(F_BOLD, fs, toastMsg.c_str(), 0) + 48 * S;
		rrect((CW - w) / 2, CH - 130 * S, w, 50 * S, 12 * S, kFrame, 0.95f);
		rrect_line((CW - w) / 2, CH - 130 * S, w, 50 * S, 12 * S, 1.5f * S, kOrange, 0.9f);
		text(F_BOLD, fs, CW / 2.f, CH - 122 * S, toastMsg.c_str(), kGold, 1, 1, 0);
	}
	// premultiplied alpha -> straight alpha
	for (u32& p : canvas) {
		u32 a = p >> 24;
		if (a == 0 || a == 255) continue;
		u32 r = std::min(255u, (p & 255) * 255 / a), g = std::min(255u, ((p >> 8) & 255) * 255 / a), b = std::min(255u, ((p >> 16) & 255) * 255 / a);
		p = r | g << 8 | b << 16 | a << 24;
	}
	return true;
}

bool vnba_menu_osd(const char *txt, int windowHeight, const uint32_t **px, int *w, int *h)
{
	static std::vector<u32> osd;
	static std::string lastText;
	static int lastH = -1, ow, oh;
	const bool changed = txt != lastText || windowHeight != lastH;
	if (changed) {
		fonts_init();
		// draw into the label's own canvas with the menu's primitives
		u32 *saveC = C; const int saveW = CW, saveH = CH; const float saveS = S;
		S = std::min(std::max(windowHeight, 16), 1080) / 720.0f;
		const int fs = std::max(10, (int)(24 * S));
		const float tw = text_w(F_BOLD, fs, txt, 0);
		CW = ow = (int)(tw + 24 * S) + 2;
		CH = oh = (int)(fs * 1.5f + 8 * S) + 2;
		osd.assign((size_t)ow * oh, 0);
		C = osd.data();
		rrect(1, 1, ow - 2, oh - 2, 8 * S, kFrame, 0.8f);
		text(F_BOLD, fs, ow / 2.f, (oh - fs * 1.2f) / 2, txt, kGold, 1, 1, 0);
		for (u32& p : osd) {
			u32 a = p >> 24;
			if (a == 0 || a == 255) continue;
			u32 r = std::min(255u, (p & 255) * 255 / a), g = std::min(255u, ((p >> 8) & 255) * 255 / a), b = std::min(255u, ((p >> 16) & 255) * 255 / a);
			p = r | g << 8 | b << 16 | a << 24;
		}
		C = saveC; CW = saveW; CH = saveH; S = saveS;
		lastText = txt; lastH = windowHeight;
	}
	*px = osd.data(); *w = ow; *h = oh;
	return changed;
}

const uint32_t *vnba_menu_pixels(int *w, int *h)
{
	*w = CW; *h = CH;
	return canvas.data();
}

void vnba_menu_selection(float box[4])
{
	memcpy(box, selBox, sizeof(selBox));
}
