// VIRTUA NBA - RECOMP: Vulkan shaders of the own renderer (vnba_vk.cpp), same algorithms as vnba_gl.cpp.
// Built into SPIR-V by vnba/tools/vk_shaders.py (core/vnba/render/vnba_vk_spirv.h).
layout(set = 0, binding = 0, std140) uniform Frame {
	mat4 ndcMat;
	vec4 fogColRam, fogColVert, fogClampMin, fogClampMax;
	float invMaxZ, fogDensity, shadeScale;
	uint maxNodes;
	vec4 fogTable[64];	// 128 entries: (value, next value) pairs
};
struct Node { uint color; float depth; uint next; uint blend; uint seq; };
layout(set = 0, binding = 1, std430) coherent buffer NodeBuffer { Node nodes[]; };
layout(set = 0, binding = 2, std430) coherent buffer Counter { uint nodeCount; };
layout(set = 0, binding = 3, r32ui) uniform coherent uimage2D heads;
layout(set = 0, binding = 4) uniform sampler2D palTex;
layout(set = 0, binding = 5) uniform sampler2D opaqueTex;
layout(set = 1, binding = 0) uniform sampler2D tex;
// per polygon
layout(push_constant) uniform Poly {
	uint flags;	// texMode 0-1, palBilinear 2, clampU 3, clampV 4, shadInstr 5-6, useAlpha 7, ignoreTexA 8,
			// offsetOn 9, colorClamp 10, fogCtrl 11-12, gouraud 13, clipInside 14, nativeDepth 15
	int palOffset;
	uint blendMode;	// src | dst << 3 | shadow enable << 6  (translucent); mode (modifier volumes)
	int pad;
	vec4 clipRect;	// x0 y0 x1 y1, pixels
} pc;
