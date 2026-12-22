// VIRTUA NBA - RECOMP: own tile accelerator parser (phase 2, milestone 3, second part).
//
// Turns the display lists the game sent to the TA (the object data of each render pass, in the
// TA's 32/64-byte parameter format) into the renderer's input: vertices, polygon parameters,
// modifier volume triangles, render passes and the vertex index (primitive restart strips).
//
// Written as a state machine over 32-byte units, so a 64-byte parameter split across two
// passes needs no special case. It produces exactly what Flycast's ta_parse produced for the
// same data (checked render by render with VNBA_TA_VERIFY=1), including the project's own
// widescreen tweaks to sprites (2D HUD squeezed back to 4:3, full-screen pictures' edges
// filled). Naomi 2 display lists are not handled: this game is Naomi 1.

#include "vnba_ta.h"
#include "hw/pvr/ta.h"
#include "hw/pvr/ta_ctx.h"
#include "hw/pvr/pvr_mem.h"
#include "hw/pvr/pvr_regs.h"
#include "cfg/option.h"

#include <algorithm>
#include <cmath>
#include <cstring>

// widescreen settings for 2D sprites, set by the frontend (aot_boot.cpp)
#ifdef VNBA_OWN_RENDERER
float vnba_sprite_squeeze = 1.f;
float vnba_sprite_keep_z = 0.f;
bool vnba_sprite_fill_edges = true;
// full-screen sprite layers (fades, blurs) keep covering the whole wide frame (the game's patches)
bool vnba_sprite_keep_fullscreen = false;
// the game's patches may adjust every finished polygon strip (2D drawn as polygons, letterbox bars)
void (*vnba_poly_hook)(Vertex *v, u32 count, u32 listType, PolyParam *pp);
// the game's patches may keep a sprite as the game drew it (true), before the widescreen squeeze:
// a 2D picture that must simply be stretched (Virtua Tennis' title)
bool (*vnba_sprite_hook)(const Vertex *quad, u32 listType);
// the game's patches: a frame's display lists begin (false) / end (true)
void (*vnba_ta_frame_hook)(bool end);
// widescreen that shows more at the sides (config::Widescreen, the game unchanged): 2D layers drawn over
// the whole 640 pixels (black bands, colour veils, backdrops) are widened by this factor around the centre
// so they cover the wide frame too (1 = off)
float vnba_fullwidth_widen = 1.f;
// 1: a flat layer over exactly the 640 pixels
static bool fullWidthLayer(const Vertex *v, u32 count)
{
	float minx = v[0].x, maxx = v[0].x;
	for (u32 i = 1; i < count; i++) {
		minx = std::min(minx, v[i].x);
		maxx = std::max(maxx, v[i].x);
		if (std::fabs(v[i].z - v[0].z) > std::fabs(v[0].z) * 1e-4f)
			return false;
	}
	return minx >= -2.f && minx <= 2.f && maxx >= 638.f && maxx <= 642.f;
}
static void widenFullWidth(Vertex *v, u32 count)
{
	float minx = v[0].x, maxx = v[0].x;
	for (u32 i = 1; i < count; i++) {
		minx = std::min(minx, v[i].x);
		maxx = std::max(maxx, v[i].x);
		if (std::fabs(v[i].z - v[0].z) > std::fabs(v[0].z) * 1e-4f)
			return;	// not flat: 3D geometry, already drawn wider by the wide view
	}
	if (minx < -2.f || minx > 2.f || maxx < 638.f || maxx > 642.f)
		return;	// only layers that span exactly the 640 pixels
	for (u32 i = 0; i < count; i++)
		v[i].x = 320.f + (v[i].x - 320.f) * vnba_fullwidth_widen;
}
#else
extern float vnba_sprite_squeeze;	// ta_vtx.cpp
extern float vnba_sprite_keep_z;
extern bool vnba_sprite_fill_edges;
#endif
void vnba_pvr_survey(const rend_context& r);

namespace vnba {
namespace {

constexpr u32 kNoList = ~0u;

// float -> 0..255, saturated, through the top 16 bits of the float (as the hardware's colour
// conversion behaves; NaN gives 255)
struct SatTable {
	u8 t[65536];
	SatTable() {
		for (u32 i = 0; i < 65536; i++) {
			u32 bits = i << 16;
			float f;
			memcpy(&f, &bits, 4);
			t[i] = (u8)(f == f ? std::min(1.f, std::max(0.f, f)) * 255.f : 255.f);
		}
	}
};
const SatTable satTable;
inline u8 sat8(float f) { u32 b; memcpy(&b, &f, 4); return satTable.t[b >> 16]; }
inline float f16(u16 v) { u32 b = (u32)v << 16; float f; memcpy(&f, &b, 4); return f; }

// colour components are stored R, G, B, A (OpenGL order)
inline void packed(u8 *to, u32 c) { to[2] = (u8)c; to[1] = (u8)(c >> 8); to[0] = (u8)(c >> 16); to[3] = (u8)(c >> 24); }
inline void floats(u8 *to, float a, float r, float g, float b) { to[0] = sat8(r); to[1] = sat8(g); to[2] = sat8(b); to[3] = sat8(a); }
inline void intensity(u8 *to, const u8 *face, float i) {
	u32 s = sat8(i);
	to[0] = face[0] * s / 256; to[1] = face[1] * s / 256; to[2] = face[2] * s / 256; to[3] = face[3];
}

// vertex data kind for a polygon type (pcw.obj_ctrl): 0..14, or -1 if invalid
int vertexType(PCW pcw)
{
	if (pcw.Texture) {
		if (pcw.Volume == 0)
			return pcw.Col_Type == 0 ? (pcw.UV_16bit ? 4 : 3) : pcw.Col_Type == 1 ? (pcw.UV_16bit ? 6 : 5) : (pcw.UV_16bit ? 8 : 7);
		if (pcw.Col_Type == 0) return pcw.UV_16bit ? 12 : 11;
		if (pcw.Col_Type == 1) return -1;
		return pcw.UV_16bit ? 14 : 13;
	}
	if (pcw.Volume == 0)
		return pcw.Col_Type == 0 ? 0 : pcw.Col_Type == 1 ? 1 : 2;
	return pcw.Col_Type == 0 ? 9 : pcw.Col_Type == 1 ? -1 : 10;
}
// global parameter type: 0..4, | 0x80 if 64 bytes, or -1 if invalid
int paramType(PCW pcw)
{
	if (pcw.Volume == 0) {
		if (pcw.Col_Type == 2)
			return pcw.Texture && pcw.Offset ? 2 | 0x80 : 1;
		return 0;
	}
	if (pcw.Col_Type == 0 || pcw.Col_Type == 3) return 3;
	if (pcw.Col_Type == 2) return 4 | 0x80;
	return -1;
}
inline bool vertexIs64(int type) { return type == 5 || type == 6 || type >= 11; }

class Parser
{
public:
	Parser(TA_context *ta, const TextureGetter& getTexture) : r(ta->rend), ta(ta), getTexture(getTexture) {}

	void parse()
	{
		if (vnba_ta_frame_hook != nullptr)
			vnba_ta_frame_hook(false);
		parseLists();
		if (vnba_ta_frame_hook != nullptr)
			vnba_ta_frame_hook(true);
	}
	void parseLists()
	{
		reset();
		PolyParam& bg = r.global_param_op.front();
		if (bg.pcw.Texture)
			bg.texture = getTexture(bg.tsp, bg.tcw, 0);

		RenderPass previous{};
		int pass = 0;
		for (TA_context *child = ta; child != nullptr; child = child->nextContext, pass++)
		{
			const u8 *p = child->getTADataBegin();
			const u8 *end = child->getTADataEnd();
			inStrip = false;	// a strip's unchecked vertices only continue within one block of data
			splitVertex = pending == P_POLY_B;	// a vertex's second half in the next block
			while (p < end && parseUnit((const Ta_Dma *)p))
				p += 32;

			if (pass == 0)	// no blending for the first pass's opaque polygons
				for (PolyParam& pp : r.global_param_op) {
					pp.tsp.DstInstr = 0;
					pp.tsp.SrcInstr = 1;
				}
			const bool empty = pass != 0
					&& r.global_param_op.size() == r.render_passes.back().op_count
					&& r.global_param_pt.size() == r.render_passes.back().pt_count
					&& r.global_param_tr.size() == r.render_passes.back().tr_count;
			if (pass == 0 || !empty)
			{
				r.render_passes.emplace_back();
				RenderPass& rp = r.render_passes.back();
				regionSettings(pass, rp);
				rp.op_count = r.global_param_op.size();
				rp.pt_count = r.global_param_pt.size();
				rp.tr_count = r.global_param_tr.size();
				rp.sorted_tr_count = 0;
				rp.mvo_count = r.global_param_mvo.size();
				rp.mvo_tr_count = r.global_param_mvo_tr.size();
				finishPass(rp, previous);
				previous = rp;
			}
		}
		vnba_pvr_survey(r);	// VNBA_PVR_SURVEY=<file> (off by default)
	}

private:
	rend_context& r;
	TA_context *ta;
	const TextureGetter& getTexture;

	// TA state
	u32 list = kNoList;
	std::vector<PolyParam> *ppList = nullptr;
	int cur = -1;			// current polygon parameter in ppList, -1 none
	u32 tileclip = 0;
	u8 faceBase[4], faceOffs[4], faceBase1[4], faceOffs1[4];
	u32 spriteBase = 0, spriteOffs = 0;
	enum VertexKind { VK_NONE, VK_POLY, VK_SPRITE, VK_MODVOL } vkind = VK_NONE;
	int vtype = 0;			// polygon vertex type
	bool inStrip = false;		// polygon vertices follow unchecked until the end of strip
	// second half of a 64-byte parameter still to come
	enum Pending { P_NONE, P_PARAM2B, P_PARAM4B, P_PARAM_B_INVALID, P_POLY_B, P_SPRITE_B, P_MODVOL_B } pending = P_NONE;
	bool pendingStripEnd = false;
	bool splitVertex = false;

	PolyParam *pp() { return cur >= 0 ? &(*ppList)[cur] : nullptr; }

	void reset()
	{
		memset(faceBase, 0xff, 4); memset(faceOffs, 0xff, 4);
		memset(faceBase1, 0xff, 4); memset(faceOffs1, 0xff, 4);
		spriteBase = spriteOffs = 0;
		list = kNoList; ppList = nullptr; cur = -1;
		vkind = VK_NONE; pending = P_NONE; inStrip = false;
		setClipRect(0, 0, 39, 14);
		setClipMode(0);
	}
	void setClipRect(u32 xmin, u32 ymin, u32 xmax, u32 ymax) {
		tileclip = (tileclip & 0xF0000000) | xmin | (xmax << 6) | (ymin << 12) | (ymax << 17);
	}
	void setClipMode(u32 mode) { tileclip = (tileclip & ~0xF0000000) | (mode << 28); }

	static bool isModVolList(u32 l) { return l == ListType_Opaque_Modifier_Volume || l == ListType_Translucent_Modifier_Volume; }

	bool startList(u32 l)
	{
		if (list != kNoList)
			return true;
		switch (l) {
		case ListType_Opaque: ppList = &r.global_param_op; break;
		case ListType_Punch_Through: ppList = &r.global_param_pt; break;
		case ListType_Translucent: ppList = &r.global_param_tr; break;
		case ListType_Opaque_Modifier_Volume:
		case ListType_Translucent_Modifier_Volume: break;
		default: return false;
		}
		list = l;
		cur = -1;
		return true;
	}
	void endList()
	{
		if (list == kNoList)
			return;
		if (cur >= 0 && pp()->count == 0 && cur == (int)ppList->size() - 1)
			ppList->pop_back();
		cur = -1;
		ppList = nullptr;
		if (isModVolList(list))
			endModVol();
		list = kNoList;
		vkind = VK_NONE;
	}
	std::vector<ModifierVolumeParam> *mvList()
	{
		return list == ListType_Opaque_Modifier_Volume ? &r.global_param_mvo
				: list == ListType_Translucent_Modifier_Volume ? &r.global_param_mvo_tr : nullptr;
	}
	void endModVol()
	{
		std::vector<ModifierVolumeParam> *l = mvList();
		if (l == nullptr || l->empty())
			return;
		l->back().count = r.modtrig.size() - l->back().first;
		if (l->back().count == 0)
			l->pop_back();
	}

	// returns false to stop parsing this pass's data (unsupported parameter)
	bool parseUnit(const Ta_Dma *d)
	{
		switch (pending) {
		case P_NONE: break;
		case P_PARAM2B: {
			auto *b = (const TA_PolyParam2B *)d;
			floats(faceBase, b->FaceColorA, b->FaceColorR, b->FaceColorG, b->FaceColorB);
			floats(faceOffs, b->FaceOffsetA, b->FaceOffsetR, b->FaceOffsetG, b->FaceOffsetB);
			pending = P_NONE;
			return true;
		}
		case P_PARAM4B: {
			auto *b = (const TA_PolyParam4B *)d;
			floats(faceBase, b->FaceColor0A, b->FaceColor0R, b->FaceColor0G, b->FaceColor0B);
			floats(faceBase1, b->FaceColor1A, b->FaceColor1R, b->FaceColor1G, b->FaceColor1B);
			pending = P_NONE;
			return true;
		}
		case P_PARAM_B_INVALID:
			pending = P_NONE;
			return true;
		case P_POLY_B:
			polyVertexB(d);
			pending = P_NONE;
			return true;
		case P_SPRITE_B:
			spriteB((const TA_Sprite1B *)d);
			pending = P_NONE;
			return true;
		case P_MODVOL_B:
			modVolB((const TA_ModVolB *)d);
			pending = P_NONE;
			return true;
		}

		if (inStrip) {	// the strip's next vertex, whatever its parameter type says
			polyVertex(d);
			return true;
		}

		switch (d->pcw.ParaType) {
		case ParamType_End_Of_List:
			endList();
			break;
		case ParamType_User_Tile_Clip:
			setClipRect(d->data_32[3] & 63, d->data_32[4] & 31, d->data_32[5] & 63, d->data_32[6] & 31);
			break;
		case ParamType_Object_List_Set:
			break;
		case ParamType_Polygon_or_Modifier_Volume:
			setClipMode(d->pcw.User_Clip);
			if (list == kNoList && !startList(d->pcw.ListType))
				break;
			if (isModVolList(list)) {
				startModVol((const TA_ModVolParam *)d);
				vkind = VK_MODVOL;
			}
			else {
				const int vt = vertexType(d->pcw);
				const int pt = paramType(d->pcw);
				if (vt < 0 || pt < 0)
					break;
				vkind = VK_POLY;
				vtype = vt;
				polyParamA(d, pt & 0x7f);
				if (pt & 0x80)
					pending = (pt & 0x7f) == 2 ? P_PARAM2B : (pt & 0x7f) == 4 ? P_PARAM4B : P_PARAM_B_INVALID;
			}
			break;
		case ParamType_Sprite:
			setClipMode(d->pcw.User_Clip);
			if (list != kNoList || startList(d->pcw.ListType)) {
				vkind = VK_SPRITE;
				spriteParam((const TA_SpriteParam *)d);
			}
			break;
		case ParamType_Vertex_Parameter:
			switch (vkind) {
			case VK_POLY: polyVertex(d); break;
			case VK_SPRITE: spriteA(&((const TA_VertexParam *)d)->spr1A); pending = P_SPRITE_B; break;
			case VK_MODVOL: modVolA(&((const TA_VertexParam *)d)->mvolA); pending = P_MODVOL_B; break;
			default: break;	// no list: ignored
			}
			break;
		default:	// 3, 6: not handled
			return false;
		}
		return true;
	}

	// --- polygons ---
	void newParam(PCW pcw, ISP_TSP isp, TSP tsp, TCW tcw)
	{
		if (cur < 0 || pp()->count != 0) {
			ppList->emplace_back();
			cur = ppList->size() - 1;
		}
		PolyParam& p = *pp();
		p.init();
		p.first = r.verts.size();
		p.isp = isp; p.tsp = tsp; p.tcw = tcw; p.pcw = pcw;
		p.tileclip = tileclip;
		if (p.pcw.Texture)
			p.texture = getTexture(p.tsp, p.tcw, 0);
	}
	void polyParamA(const Ta_Dma *d, int type)
	{
		auto *p0 = (const TA_PolyParam0 *)d;
		newParam(p0->pcw, p0->isp, p0->tsp, p0->tcw);
		switch (type) {
		case 1: {
			auto *p1 = (const TA_PolyParam1 *)d;
			floats(faceBase, p1->FaceColorA, p1->FaceColorR, p1->FaceColorG, p1->FaceColorB);
			break;
		}
		case 3: case 4: {
			auto *p3 = (const TA_PolyParam3 *)d;	// same layout for the second volume's words in 4A
			PolyParam& p = *pp();
			p.tsp1.full = p3->tsp1.full;
			p.tcw1.full = p3->tcw1.full;
			if (p3->pcw.Texture)
				p.texture1 = getTexture(p3->tsp1, p3->tcw1, 1);
			break;
		}
		default: break;
		}
	}

	void updateZ(float z)
	{
		s32 zi, mi;
		memcpy(&zi, &z, 4);
		memcpy(&mi, &r.fZ_max, 4);
		if (mi < zi && zi < 0x49800000)
			r.fZ_max = z;
	}
	Vertex& newVertex(const float *xyz)
	{
		r.verts.emplace_back();
		Vertex& v = r.verts.back();
		v.x = xyz[0]; v.y = xyz[1]; v.z = xyz[2];
		updateZ(xyz[2]);
		return v;
	}
	void endStrip()
	{
		PolyParam& p = *pp();
		p.count = r.verts.size() - p.first;
		if (vnba_poly_hook != nullptr && p.count > 0)
			vnba_poly_hook(&r.verts[p.first], p.count, list, &p);
		// wide view: plain full-width layers are widened; full-width pictures keep their proportions
		// and get black bars over the sides
		bool sides = false;
		if (vnba_fullwidth_widen != 1.f && p.count > 0 && fullWidthLayer(&r.verts[p.first], p.count)) {
			if (!p.pcw.Texture)
				widenFullWidth(&r.verts[p.first], p.count);
			else
				sides = vnba_sprite_fill_edges;
		}
		if (p.count > 0) {
			PolyParam copy = p;
			ppList->push_back(copy);
			cur = ppList->size() - 1;
			pp()->first = r.verts.size();
			pp()->count = 0;
			if (sides) {
				const u32 first = copy.first, count = copy.count;
				sideStrip(first, count, false);
				sideStrip(first, count, true);
			}
		}
	}

	// a black strip over one 16:9 side of a full-width picture drawn as a polygon strip: its vertices on
	// that 4:3 border, top to bottom, each paired with a copy moved to the frame's edge
	void sideStrip(u32 first, u32 count, bool right)
	{
		float edge = r.verts[first].x;
		for (u32 i = 1; i < count; i++)
			edge = right ? std::max(edge, r.verts[first + i].x) : std::min(edge, r.verts[first + i].x);
		std::vector<Vertex> col;
		for (u32 i = 0; i < count; i++)
			if (std::fabs(r.verts[first + i].x - edge) < 0.6f)
				col.push_back(r.verts[first + i]);
		std::sort(col.begin(), col.end(), [](const Vertex& a, const Vertex& b) { return a.y < b.y; });
		col.erase(std::unique(col.begin(), col.end(), [](const Vertex& a, const Vertex& b) { return std::fabs(a.y - b.y) < 0.01f; }), col.end());
		if (col.size() < 2)
			return;
		const float outer = right ? 320.f + 320.f * vnba_fullwidth_widen + 1.f : 320.f - 320.f * vnba_fullwidth_widen - 1.f;
		const u32 start = r.verts.size();
		for (Vertex v : col) {	// black: pictures (story scenes) have detailed edges that would streak
			memset(v.col, 0, 3); v.col[3] = 255;
			memset(v.spc, 0, 4);
			Vertex o = v;
			o.x = outer;
			r.verts.push_back(o);
			r.verts.push_back(v);
		}
		// the current (empty) parameter becomes the strip; a copy of it goes on as the next one
		const PolyParam next = *pp();
		PolyParam& s = *pp();
		s.first = start;
		s.count = r.verts.size() - start;
		s.pcw.Texture = 0;
		s.pcw.Offset = 0;
		s.isp.Texture = 0;
		s.isp.Offset = 0;
		s.texture = nullptr;
		ppList->push_back(next);
		cur = ppList->size() - 1;
		pp()->first = r.verts.size();
		pp()->count = 0;
	}

	void polyVertex(const Ta_Dma *d)
	{
		const TA_VertexParam *vp = (const TA_VertexParam *)d;
		switch (vtype) {
		case 0: { auto *t = &vp->vtx0; Vertex& v = newVertex(t->xyz); packed(v.col, t->BaseCol); break; }
		case 1: { auto *t = &vp->vtx1; Vertex& v = newVertex(t->xyz); floats(v.col, t->BaseA, t->BaseR, t->BaseG, t->BaseB); break; }
		case 2: { auto *t = &vp->vtx2; Vertex& v = newVertex(t->xyz); intensity(v.col, faceBase, t->BaseInt); break; }
		case 3: { auto *t = &vp->vtx3; Vertex& v = newVertex(t->xyz); packed(v.col, t->BaseCol); packed(v.spc, t->OffsCol); v.u = t->u; v.v = t->v; break; }
		case 4: { auto *t = &vp->vtx4; Vertex& v = newVertex(t->xyz); packed(v.col, t->BaseCol); packed(v.spc, t->OffsCol); v.u = f16(t->u); v.v = f16(t->v); break; }
		case 5: { auto *t = &vp->vtx5A; Vertex& v = newVertex(t->xyz); v.u = t->u; v.v = t->v; break; }
		case 6: { auto *t = &vp->vtx6A; Vertex& v = newVertex(t->xyz); v.u = f16(t->u); v.v = f16(t->v); break; }
		case 7: { auto *t = &vp->vtx7; Vertex& v = newVertex(t->xyz); intensity(v.col, faceBase, t->BaseInt); intensity(v.spc, faceOffs, t->OffsInt); v.u = t->u; v.v = t->v; break; }
		case 8: { auto *t = &vp->vtx8; Vertex& v = newVertex(t->xyz); intensity(v.col, faceBase, t->BaseInt); intensity(v.spc, faceOffs, t->OffsInt); v.u = f16(t->u); v.v = f16(t->v); break; }
		case 9: { auto *t = &vp->vtx9; Vertex& v = newVertex(t->xyz); packed(v.col, t->BaseCol0); packed(v.col1, t->BaseCol1); break; }
		case 10: { auto *t = &vp->vtx10; Vertex& v = newVertex(t->xyz); intensity(v.col, faceBase, t->BaseInt0); intensity(v.col1, faceBase1, t->BaseInt1); break; }
		case 11: { auto *t = &vp->vtx11A; Vertex& v = newVertex(t->xyz); packed(v.col, t->BaseCol0); packed(v.spc, t->OffsCol0); v.u = t->u0; v.v = t->v0; break; }
		case 12: { auto *t = &vp->vtx12A; Vertex& v = newVertex(t->xyz); packed(v.col, t->BaseCol0); packed(v.spc, t->OffsCol0); v.u = f16(t->u0); v.v = f16(t->v0); break; }
		case 13: { auto *t = &vp->vtx13A; Vertex& v = newVertex(t->xyz); intensity(v.col, faceBase, t->BaseInt0); intensity(v.spc, faceOffs, t->OffsInt0); v.u = t->u0; v.v = t->v0; break; }
		case 14: { auto *t = &vp->vtx14A; Vertex& v = newVertex(t->xyz); intensity(v.col, faceBase, t->BaseInt0); intensity(v.spc, faceOffs, t->OffsInt0); v.u = f16(t->u0); v.v = f16(t->v0); break; }
		}
		const bool endOfStrip = d->pcw.EndOfStrip;
		if (vertexIs64(vtype)) {
			// second half next (in this unit's following 32 bytes); the strip ends after it
			pending = P_POLY_B;
			pendingStripEnd = endOfStrip;
			if (endOfStrip)
				endStrip();
			inStrip = false;
			return;
		}
		if (endOfStrip) {
			endStrip();
			inStrip = false;
		}
		else
			inStrip = true;
	}
	void polyVertexB(const Ta_Dma *d)
	{
		Vertex& v = r.verts.back();
		switch (vtype) {
		case 5: { auto *t = (const TA_Vertex5B *)d; floats(v.col, t->BaseA, t->BaseR, t->BaseG, t->BaseB); floats(v.spc, t->OffsA, t->OffsR, t->OffsG, t->OffsB); break; }
		case 6: { auto *t = (const TA_Vertex6B *)d; floats(v.col, t->BaseA, t->BaseR, t->BaseG, t->BaseB); floats(v.spc, t->OffsA, t->OffsR, t->OffsG, t->OffsB); break; }
		case 11: { auto *t = (const TA_Vertex11B *)d; packed(v.col1, t->BaseCol1); packed(v.spc1, t->OffsCol1); v.u1 = t->u1; v.v1 = t->v1; break; }
		case 12: { auto *t = (const TA_Vertex12B *)d; packed(v.col1, t->BaseCol1); packed(v.spc1, t->OffsCol1); v.u1 = f16(t->u1); v.v1 = f16(t->v1); break; }
		case 13: { auto *t = (const TA_Vertex13B *)d; intensity(v.col1, faceBase1, t->BaseInt1); intensity(v.spc1, faceOffs1, t->OffsInt1); v.u1 = t->u1; v.v1 = t->v1; break; }
		case 14: { auto *t = (const TA_Vertex14B *)d; intensity(v.col1, faceBase1, t->BaseInt1); intensity(v.spc1, faceOffs1, t->OffsInt1); v.u1 = f16(t->u1); v.v1 = f16(t->v1); break; }
		}
		// a 64-byte vertex without end of strip: the next one follows unchecked (not after a
		// vertex split across two blocks of data: then the parameter type is checked again)
		inStrip = !pendingStripEnd && !splitVertex;
		splitVertex = false;
	}

	// --- sprites ---
	void spriteParam(const TA_SpriteParam *s)
	{
		if (cur < 0 || pp()->count != 0) {
			if (ppList == nullptr)	// sprite in a modifier volume list
				return;
			ppList->emplace_back();
			cur = ppList->size() - 1;
		}
		PolyParam& p = *pp();
		p.init();
		p.first = r.verts.size();
		p.isp = s->isp; p.tsp = s->tsp; p.tcw = s->tcw; p.pcw = s->pcw;
		p.tileclip = tileclip;
		if (p.pcw.Texture)
			p.texture = getTexture(p.tsp, p.tcw, 0);
		spriteBase = s->BaseCol;
		spriteOffs = s->OffsCol;
		p.isp.CullMode ^= 1;
	}
	void spriteA(const TA_Sprite1A *s)
	{
		if (cur < 0)
			return;
		pp()->count = 4;
		r.verts.resize(r.verts.size() + 4);
		Vertex *cv = &r.verts.back() - 3;
		for (int i = 0; i < 4; i++) {
			packed(cv[i].col, spriteBase);
			packed(cv[i].spc, spriteOffs);
		}
		cv[2].x = s->x0; cv[2].y = s->y0; cv[2].z = s->z0; updateZ(s->z0);
		cv[3].x = s->x1; cv[3].y = s->y1; cv[3].z = s->z1; updateZ(s->z1);
		cv[1].x = s->x2;
	}
	// the fourth corner of a sprite lies on the plane of the other three
	static void spritePlane(Vertex *b)
	{
		const Vertex& A = b[2]; const Vertex& B = b[3]; const Vertex& C = b[1];
		Vertex& P = b[0];
		float ACx = C.x - A.x, ACy = C.y - A.y, ACz = C.z - A.z;
		float ABx = B.x - A.x, ABy = B.y - A.y, ABz = B.z - A.z;
		float APx = P.x - A.x, APy = P.y - A.y;
		float ABv = B.v - A.v, ABu = B.u - A.u, ACv = C.v - A.v, ACu = C.u - A.u;
		float k3 = ACx * ABy - ACy * ABx;
		float k2 = (APx * ABy - APy * ABx) / k3;
		float k1 = ABx == 0 ? (P.y - A.y - k2 * ACy) / ABy : (P.x - A.x - k2 * ACx) / ABx;
		P.z = A.z + k1 * ABz + k2 * ACz;
		P.u = A.u + k1 * ABu + k2 * ACu;
		P.v = A.v + k1 * ABv + k2 * ACv;
	}
	void spriteB(const TA_Sprite1B *s)
	{
		if (cur < 0)
			return;
		Vertex *cv = &r.verts.back() - 3;
		cv[1].y = s->y2; cv[1].z = s->z2; updateZ(s->z2);
		cv[0].x = s->x3; cv[0].y = s->y3;
		cv[2].u = f16(s->u0); cv[2].v = f16(s->v0);
		cv[3].u = f16(s->u1); cv[3].v = f16(s->v1);
		cv[1].u = f16(s->u2); cv[1].v = f16(s->v2);
		spritePlane(cv);

		// VNBA anamorphic widescreen: the game renders a 16:9 view into 640x480 and the frontend
		// stretches it horizontally; sprites (the 2D HUD) are squeezed back so they keep their
		// 4:3 proportions after the stretch. Off-screen player indicators (sprites at depth
		// vnba_sprite_keep_z) already follow the widened view and keep their place.
		int edges = 0;
		Vertex quad[4];
		bool keep = vnba_sprite_keep_z != 0.f && std::fabs(cv[2].z - vnba_sprite_keep_z) < 0.01f;
		if (vnba_sprite_squeeze != 1.f && vnba_sprite_hook != nullptr && vnba_sprite_hook(cv, list))
			keep = true;
		if (vnba_sprite_squeeze != 1.f && vnba_sprite_keep_fullscreen) {
			// full-screen layers (fades, blurs) must keep covering the whole wide frame; a
			// full-screen layer positioned through the (16:9) camera covers only the middle 3/4:
			// widen it back to the whole frame
			float minx = cv[0].x, maxx = cv[0].x, miny = cv[0].y, maxy = cv[0].y;
			for (int i = 1; i < 4; i++) {
				minx = std::min(minx, cv[i].x); maxx = std::max(maxx, cv[i].x);
				miny = std::min(miny, cv[i].y); maxy = std::max(maxy, cv[i].y);
			}
			if (minx <= 1.f && maxx >= 639.f)
				keep = true;
			else if (miny <= 1.f && maxy >= 479.f && std::fabs((minx + maxx) * 0.5f - 320.f) < 2.f
					&& minx > 1.f && maxx - minx >= 640.f * vnba_sprite_squeeze - 8.f) {
				for (int i = 0; i < 4; i++)
					cv[i].x = 320.f + (cv[i].x - 320.f) / vnba_sprite_squeeze;
				keep = true;
			}
		}
		if (vnba_sprite_squeeze != 1.f && !keep) {
			float minx = cv[0].x, maxx = cv[0].x;
			for (int i = 1; i < 4; i++) {
				minx = std::min(minx, cv[i].x);
				maxx = std::max(maxx, cv[i].x);
			}
			for (int i = 0; i < 4; i++)
				cv[i].x = 320.f + (cv[i].x - 320.f) * vnba_sprite_squeeze;
			// full-screen 2D pictures (logos, menus) would leave empty bars at the sides: fill
			// them by stretching the picture's outermost texel column
			if (vnba_sprite_fill_edges && maxx - minx >= 1.f) {
				edges = (minx <= 1.f ? 1 : 0) | (maxx >= 639.f ? 2 : 0);
				if (edges != 0)
					memcpy(quad, cv, sizeof(quad));
			}
		}
		// wide view: plain full-width sprite layers (bands, veils) are widened too
		const float edgeOuter = 0.f;
		if (vnba_fullwidth_widen != 1.f && !pp()->pcw.Texture && fullWidthLayer(cv, 4))
			widenFullWidth(cv, 4);
		updateZ(cv[0].z);

		PolyParam copy = *pp();
		ppList->push_back(copy);
		cur = ppList->size() - 1;
		pp()->first = r.verts.size();
		pp()->count = 0;
		if (edges & 1)
			edgeStrip(quad, false, edgeOuter);
		if (edges & 2)
			edgeStrip(quad, true, edgeOuter);
	}
	// a sprite covering [0, left edge] (or [right edge, 640]) of the squeezed quad, textured
	// with the quad's edge texel column
	void edgeStrip(const Vertex *quad, bool right, float beyond = 0.f)
	{
		float edge = quad[0].x;
		for (int i = 1; i < 4; i++)
			edge = right ? std::max(edge, quad[i].x) : std::min(edge, quad[i].x);
		const float outer = right ? 640.f + beyond : -beyond;	// beyond: past the 640 pixels (wide view)
		if (right ? edge >= outer : edge <= outer)
			return;
		size_t first = r.verts.size();
		r.verts.resize(first + 4);
		Vertex *nv = &r.verts[first];
		for (int i = 0; i < 4; i++) {
			nv[i] = quad[i];
			if (std::fabs(quad[i].x - edge) > 0.01f) {
				for (int j = 0; j < 4; j++)
					if (std::fabs(quad[j].x - edge) <= 0.01f && std::fabs(quad[j].y - quad[i].y) <= 0.01f) {
						nv[i] = quad[j];
						break;
					}
				nv[i].x = outer;
			}
		}
		pp()->first = (u32)first;
		pp()->count = 4;
		PolyParam copy = *pp();
		ppList->push_back(copy);
		cur = ppList->size() - 1;
		pp()->first = r.verts.size();
		pp()->count = 0;
	}

	// --- modifier volumes ---
	void startModVol(const TA_ModVolParam *m)
	{
		endModVol();
		std::vector<ModifierVolumeParam> *l = mvList();
		if (l == nullptr)
			return;
		l->emplace_back();
		ModifierVolumeParam& p = l->back();
		p.init();
		p.isp.full = m->isp.full;
		p.isp.VolumeLast = m->pcw.Volume != 0;
		p.first = r.modtrig.size();
		p.tileclip = tileclip;
	}
	void modVolA(const TA_ModVolA *m)
	{
		if (!isModVolList(list))
			return;
		r.modtrig.emplace_back();
		ModTriangle& t = r.modtrig.back();
		t.x0 = m->x0; t.y0 = m->y0; t.z0 = m->z0;
		t.x1 = m->x1; t.y1 = m->y1; t.z1 = m->z1;
		t.x2 = m->x2;
	}
	void modVolB(const TA_ModVolB *m)
	{
		if (!isModVolList(list))
			return;
		ModTriangle& t = r.modtrig.back();
		t.y2 = m->y2; t.z2 = m->z2;
	}

public:
	// --- background plane (ISP_BACKGND_T points to a vertex strip in VRAM) ---
	static void decodeVertex(u32 base, u32 ptr, Vertex *cv)
	{
		ISP_TSP isp;
		isp.full = pvr_read32p<u32>(base);
		cv->x = pvr_read32p<float>(ptr); ptr += 4;
		cv->y = pvr_read32p<float>(ptr); ptr += 4;
		cv->z = pvr_read32p<float>(ptr); ptr += 4;
		if (isp.Texture) {
			if (isp.UV_16b) {
				u32 uv = pvr_read32p<u32>(ptr); ptr += 4;
				cv->u = f16((u16)uv);
				cv->v = f16((u16)(uv >> 16));
			}
			else {
				cv->u = pvr_read32p<float>(ptr); ptr += 4;
				cv->v = pvr_read32p<float>(ptr); ptr += 4;
			}
		}
		packed(cv->col, pvr_read32p<u32>(ptr)); ptr += 4;
		if (isp.Offset)
			packed(cv->spc, pvr_read32p<u32>(ptr));
	}
	static void fillBackground(rend_context& r)
	{
		PolyParam *bg = &r.global_param_op[0];
		Vertex *cv = &r.verts[0];
		const u32 paramBase = PARAM_BASE & 0xF00000;
		const u32 stripBase = (paramBase + ISP_BACKGND_T.tag_address * 4) & VRAM_MASK;
		u32 vs = 3 + ISP_BACKGND_T.skip;
		if (FPU_SHAD_SCALE.intensity_shadow == 1 && ISP_BACKGND_T.shadow == 1)
			vs += ISP_BACKGND_T.skip;
		vs *= 4;
		u32 vptr = ISP_BACKGND_T.tag_offset * vs + stripBase + 3 * 4;

		bg->isp.full = pvr_read32p<u32>(stripBase);
		bg->tsp.full = pvr_read32p<u32>(stripBase + 4);
		bg->tcw.full = pvr_read32p<u32>(stripBase + 8);
		bg->count = 4;
		bg->first = 0;
		bg->tileclip = 0;
		bg->isp.DepthMode = 7;	// always drawn
		bg->isp.CullMode = 0;
		bg->pcw.UV_16bit = bg->isp.UV_16b;
		bg->pcw.Gouraud = bg->isp.Gouraud;
		bg->pcw.Offset = bg->isp.Offset;
		bg->pcw.Texture = bg->isp.Texture;
		bg->pcw.Shadow = ISP_BACKGND_T.shadow;
		for (int i = 0; i < 3; i++, vptr += vs)
			decodeVertex(stripBase, vptr, &cv[i]);

		// slightly in front of the far plane so that it is not clipped
		const float depth = std::max(ISP_BACKGND_D.f - 1e-6f, 1e-11f);
		cv[0].z = cv[1].z = cv[2].z = depth;
		// widen the plane to cover a widescreen view
		const float sx = SCALER_CTL.hscale == 1 ? 2.f : 1.f;
		if (bg->pcw.Texture == 0) {
			cv[0].x = -256.f * sx; cv[0].y = 0.f;
			cv[1].x = 896.f * sx; cv[1].y = 0.f;
			cv[2].x = cv[0].x; cv[2].y = 480.f;
			cv[3] = cv[2];
			cv[3].x = cv[1].x;
		}
		else {
			if (cv[2].x == cv[1].x) {
				cv[2].x = cv[0].x;
				cv[2].u = cv[0].u;
			}
			const float du = (cv[1].u - cv[0].u) * 0.4f;
			cv[0].x -= 256.f; cv[0].u -= du;
			cv[1].x += 256.f; cv[1].u += du;
			cv[2].x -= 256.f; cv[2].u -= du;
			cv[0].x *= sx; cv[1].x *= sx; cv[2].x *= sx;
			cv[3] = cv[2];
			cv[3].x = cv[1].x;
			cv[3].u = cv[1].u;
		}
	}

private:
	// --- render passes (region array in VRAM) ---
	static void regionArray(u32& addr, u32& size)
	{
		addr = REGION_BASE;
		const bool type1 = ((FPU_PARAM_CFG >> 21) & 1) == 0;
		size = (type1 ? 5 : 6) * 4;
		bool emptyFirst = true;
		for (int i = type1 ? 4 : 5; i > 0; i--)
			if ((pvr_read32p<u32>(addr + i * 4) & 0x80000000) == 0) {
				emptyFirst = false;
				break;
			}
		if (emptyFirst)
			addr += size;
		RegionArrayTile tile;
		tile.full = pvr_read32p<u32>(addr);
		if (tile.PreSort)
			size = 6 * 4;
	}
	static void regionSettings(int pass, RenderPass& rp)
	{
		u32 addr, size;
		regionArray(addr, size);
		addr += pass * size;
		RegionArrayTile tile;
		tile.full = pvr_read32p<u32>(addr);
		if (((FPU_PARAM_CFG >> 21) & 1) == 0)
			rp.autosort = (ISP_FEED_CFG & 1) == 0;
		else
			rp.autosort = !tile.PreSort;
		rp.z_clear = !tile.NoZClear;
		rp.mv_op_tr_shared = pvr_read32p<u32>(addr + 8) == pvr_read32p<u32>(addr + 16);
	}

	void finishPass(RenderPass& rp, const RenderPass& prev)
	{
		if (config::RenderResolution > 480 && !config::EmulateFramebuffer && config::FixUpscaleBleedingEdge) {
			fixBleeding(r.global_param_op, prev.op_count, rp.op_count);
			fixBleeding(r.global_param_pt, prev.pt_count, rp.pt_count);
			fixBleeding(r.global_param_tr, prev.tr_count, rp.tr_count);
		}
		makeIndex(r.global_param_op, prev.op_count, rp.op_count, true);
		makeIndex(r.global_param_pt, prev.pt_count, rp.pt_count, true);
		rp.sorted_tr_count = prev.sorted_tr_count;
		makeIndex(r.global_param_tr, prev.tr_count, rp.tr_count, true);	// sorted per pixel: strips merge
	}

	// Upscaling: screen-facing quads with 0..1 UVs (2D pictures) get a half-texel inset so the
	// bilinear filter does not bleed in the texture's opposite edge.
	void fixBleeding(const std::vector<PolyParam>& polys, u32 first, u32 end)
	{
		for (u32 i = first; i < end; i++) {
			const PolyParam& p = polys[i];
			if (!p.pcw.Texture || p.count < 3)
				continue;
			const u32 last = p.first + p.count;
			bool fix = true;
			float z = 0.f;
			for (u32 k = p.first; k < last && fix; k++) {
				const Vertex& v = r.verts[k];
				if (v.u != 0.f && (v.u <= 0.995f || v.u > 1.f)) fix = false;
				else if (v.v != 0.f && (v.v <= 0.995f || v.v > 1.f)) fix = false;
				else if (k == p.first) z = v.z;
				else if (z != v.z) fix = false;
			}
			if (!fix)
				continue;
			const u32 tw = 8 << p.tsp.TexU, th = 8 << p.tsp.TexV;
			for (u32 k = p.first; k < last; k++) {
				Vertex& v = r.verts[k];
				if (v.u > 0.995f) v.u = 1.f;
				v.u = (0.5f + v.u * (tw - 1)) / tw;
				if (v.v > 0.995f) v.v = 1.f;
				v.v = (0.5f + v.v * (th - 1)) / th;
			}
		}
	}

	static bool invalidVertex(const Vertex& v)
	{
		return std::isnan(v.x) || std::fabs(v.x) > 1e25f || std::isnan(v.y) || std::fabs(v.y) > 1e25f
				|| std::isnan(v.z) || v.z > 3.4e37f;
	}
	static bool sameState(const PolyParam& a, const PolyParam& b)	// everything but the culling direction
	{
		return ((a.pcw.full ^ b.pcw.full) & 0x300CE) == 0 && ((a.isp.full ^ b.isp.full) & 0xF4000000) == 0
				&& a.tcw.full == b.tcw.full && a.tsp.full == b.tsp.full && a.tileclip == b.tileclip
				&& a.tcw1.full == b.tcw1.full && a.tsp1.full == b.tsp1.full;
	}
	// Index of the strips, with primitive restart (~0) between them: invalid vertices
	// dropped, consecutive strips with the same state merged into one draw.
	void makeIndex(std::vector<PolyParam>& polys, u32 first, u32 end, bool merge)
	{
		if (first >= polys.size())
			return;
		PolyParam *last = nullptr;
		for (u32 n = first; n < end; n++) {
			PolyParam *poly = &polys[n];
			int firstIndex;
			bool dupeNext = false;
			if (merge && last != nullptr && last->count != 0 && sameState(*poly, *last)) {
				r.idx.push_back(~0u);
				dupeNext = poly->isp.CullMode >= 2 && poly->isp.CullMode != last->isp.CullMode;
				firstIndex = last->first;
			}
			else {
				last = poly;
				firstIndex = r.idx.size();
			}
			int lastGood = -1;
			for (u32 i = 0; i < poly->count; i++) {
				if (invalidVertex(r.verts[poly->first + i])) {
					bool odd = i & 1;
					while (i < poly->count - 1) {
						odd = !odd;
						if (!invalidVertex(r.verts[poly->first + i + 1])) {
							if (poly->count - (i + 1) < 3)
								i = poly->count - 1;	// skip the remaining incomplete triangle
							else {
								if (lastGood >= 0)
									r.idx.push_back(~0u);	// restart the strip
								if (odd && poly->isp.CullMode >= 2)
									dupeNext = true;	// repeat the next vertex to keep the culling right
							}
							break;
						}
						i++;
					}
				}
				else {
					lastGood = poly->first + i;
					if (dupeNext) {
						r.idx.push_back(lastGood);
						dupeNext = false;
					}
					r.idx.push_back(lastGood);
				}
			}
			if (last == poly) {
				poly->first = firstIndex;
				poly->count = r.idx.size() - firstIndex;
			}
			else {
				last->count = r.idx.size() - last->first;
				poly->count = 0;
			}
		}
	}
};

} // namespace

void taFillBackground(TA_context *ctx)
{
	Parser::fillBackground(ctx->rend);
}

namespace {
bool sameBits(float a, float b) { return memcmp(&a, &b, 4) == 0; }
bool sameVertex(const Vertex& a, const Vertex& b)
{
	return sameBits(a.x, b.x) && sameBits(a.y, b.y) && sameBits(a.z, b.z) && sameBits(a.u, b.u) && sameBits(a.v, b.v)
			&& sameBits(a.u1, b.u1) && sameBits(a.v1, b.v1) && !memcmp(a.col, b.col, 4) && !memcmp(a.spc, b.spc, 4)
			&& !memcmp(a.col1, b.col1, 4) && !memcmp(a.spc1, b.spc1, 4);
}
bool sameParam(const PolyParam& a, const PolyParam& b)
{
	return a.first == b.first && a.count == b.count && a.texture == b.texture && a.texture1 == b.texture1
			&& a.tsp.full == b.tsp.full && a.tcw.full == b.tcw.full && a.pcw.full == b.pcw.full && a.isp.full == b.isp.full
			&& a.tileclip == b.tileclip && a.tsp1.full == b.tsp1.full && a.tcw1.full == b.tcw1.full && sameBits(a.zvZ, b.zvZ);
}
bool sameMv(const ModifierVolumeParam& a, const ModifierVolumeParam& b)
{
	return a.first == b.first && a.count == b.count && a.isp.full == b.isp.full && a.tileclip == b.tileclip;
}
template<typename T, typename Eq>
std::string compareList(const char *name, const std::vector<T>& a, const std::vector<T>& b, Eq eq)
{
	if (a.size() != b.size())
		return std::string(name) + " size " + std::to_string(a.size()) + " vs " + std::to_string(b.size());
	for (size_t i = 0; i < a.size(); i++)
		if (!eq(a[i], b[i]))
			return std::string(name) + " #" + std::to_string(i);
	return "";
}
} // namespace

std::string taCompare(const rend_context& a, const rend_context& b)
{
	if (!sameBits(a.fZ_max, b.fZ_max))
		return "fZ_max";
	std::string d;
	if (!(d = compareList("verts", a.verts, b.verts, sameVertex)).empty()) return d;
	if (!(d = compareList("idx", a.idx, b.idx, [](u32 x, u32 y) { return x == y; })).empty()) return d;
	if (!(d = compareList("modtrig", a.modtrig, b.modtrig, [](const ModTriangle& x, const ModTriangle& y) { return !memcmp(&x, &y, sizeof(x)); })).empty()) return d;
	if (!(d = compareList("op", a.global_param_op, b.global_param_op, sameParam)).empty()) return d;
	if (!(d = compareList("pt", a.global_param_pt, b.global_param_pt, sameParam)).empty()) return d;
	if (!(d = compareList("tr", a.global_param_tr, b.global_param_tr, sameParam)).empty()) return d;
	if (!(d = compareList("mvo", a.global_param_mvo, b.global_param_mvo, sameMv)).empty()) return d;
	if (!(d = compareList("mvo_tr", a.global_param_mvo_tr, b.global_param_mvo_tr, sameMv)).empty()) return d;
	return compareList("passes", a.render_passes, b.render_passes, [](const RenderPass& x, const RenderPass& y) {
		return x.autosort == y.autosort && x.z_clear == y.z_clear && x.mv_op_tr_shared == y.mv_op_tr_shared
				&& x.op_count == y.op_count && x.mvo_count == y.mvo_count && x.pt_count == y.pt_count
				&& x.tr_count == y.tr_count && x.mvo_tr_count == y.mvo_tr_count && x.sorted_tr_count == y.sorted_tr_count;
	});
}

void taParse(TA_context *ctx, const TextureGetter& getTexture)
{
	Parser(ctx, getTexture).parse();
}

} // namespace vnba

