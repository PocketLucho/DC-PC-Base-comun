// VIRTUA NBA - RECOMP: graphics feature survey (phase 2, milestone 3).
// VNBA_PVR_SURVEY=<file>: after every decoded display list, counts which PowerVR features the
// polygons use (lists, texture formats, blending, fog, depth modes, modifier volumes...), so the
// project's own renderer implements exactly those. Written every 300 frames.
#include "hw/pvr/ta_ctx.h"
#include "hw/pvr/pvr_regs.h"
#include <cstdio>
#include <cstdlib>
#include <map>
#include <string>

namespace {

struct Survey {
	const char *path = getenv("VNBA_PVR_SURVEY");
	std::map<std::string, std::pair<u64, u64>> polys;	// feature key -> (polygons, vertices)
	std::map<std::string, u64> misc;
	u64 frames = 0;

	void add(const char *list, const PolyParam& pp)
	{
		char key[256];
		const bool tex = pp.pcw.Texture;
		snprintf(key, sizeof(key),
			"%s tex=%d fmt=%d vq=%d scan=%d mip=%d stride=%d pal=%d filt=%d size=%dx%d clamp=%d%d flip=%d%d "
			"shad=%d usea=%d igna=%d fog=%d src=%d dst=%d ssel=%d dsel=%d depth=%d cull=%d zwd=%d off=%d gour=%d vol=%d",
			list, tex, tex ? (int)pp.tcw.PixelFmt : -1, tex ? (int)pp.tcw.VQ_Comp : -1, tex ? (int)pp.tcw.ScanOrder : -1,
			tex ? (int)pp.tcw.MipMapped : -1, tex ? (int)pp.tcw.StrideSel : -1, tex ? (int)(pp.tcw.PixelFmt >= 5) : -1,
			(int)pp.tsp.FilterMode, 8 << pp.tsp.TexU, 8 << pp.tsp.TexV, (int)pp.tsp.ClampU, (int)pp.tsp.ClampV,
			(int)pp.tsp.FlipU, (int)pp.tsp.FlipV, (int)pp.tsp.ShadInstr, (int)pp.tsp.UseAlpha, (int)pp.tsp.IgnoreTexA,
			(int)pp.tsp.FogCtrl, (int)pp.tsp.SrcInstr, (int)pp.tsp.DstInstr, (int)pp.tsp.SrcSelect, (int)pp.tsp.DstSelect,
			(int)pp.isp.DepthMode, (int)pp.isp.CullMode, (int)pp.isp.ZWriteDis, (int)pp.pcw.Offset, (int)pp.pcw.Gouraud,
			(int)pp.pcw.Volume);
		auto& e = polys[key];
		e.first++;
		e.second += pp.count;
	}
	void frame(const rend_context& r)
	{
		frames++;
		for (const PolyParam& pp : r.global_param_op) add("OP", pp);
		for (const PolyParam& pp : r.global_param_pt) add("PT", pp);
		for (const PolyParam& pp : r.global_param_tr) add("TR", pp);
		misc["modvol_op"] += r.global_param_mvo.size();
		misc["modvol_tr"] += r.global_param_mvo_tr.size();
		misc["modvol_triangles"] += r.modtrig.size();
		misc["render_to_texture_frames"] += r.isRTT;
		misc["render_passes"] += r.render_passes.size();
		for (const RenderPass& p : r.render_passes) misc[std::string("autosort=") + (p.autosort ? "1" : "0")]++;
		misc["vertices"] += r.verts.size();
		char k[96];
		snprintf(k, sizeof(k), "fb %ux%u fmt=%d scaler_h=%d scaler_v=%d", r.framebufferWidth, r.framebufferHeight,
				(int)r.fb_W_CTRL.fb_packmode, (int)r.scaler_ctl.hscale, (int)r.scaler_ctl.vscalefactor);
		misc[k]++;
		snprintf(k, sizeof(k), "fog_density=%08x fog_col_ram=%08x fog_col_vert=%08x", FOG_DENSITY.full, FOG_COL_RAM.full, FOG_COL_VERT.full);
		misc[k]++;
		if (frames % 300 == 0) write();
	}
	void write()
	{
		std::string tmp = std::string(path) + ".tmp";
		FILE *f = fopen(tmp.c_str(), "w");
		if (!f) return;
		fprintf(f, "frames %llu\n", (unsigned long long)frames);
		for (auto& [k, v] : misc) fprintf(f, "misc %s = %llu\n", k.c_str(), (unsigned long long)v);
		for (auto& [k, v] : polys) fprintf(f, "%10llu polys %10llu verts | %s\n", (unsigned long long)v.first, (unsigned long long)v.second, k.c_str());
		fclose(f);
		rename(tmp.c_str(), path);
	}
};

} // namespace

bool vnba_renderer_per_pixel;	// set by the own renderer (vnba_gl.cpp) while it is active

void vnba_pvr_survey(const rend_context& r)
{
	static Survey s;
	if (s.path) s.frame(r);
}
