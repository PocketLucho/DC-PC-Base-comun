// translucent modifier volumes: mark the fragments of shadow-enabled polygons that lie inside a volume
layout(location = 0) out vec4 outColor;
const uint SHADOW_EN = 0x40u, STENCIL = 0x40000000u, ACC = 0x80000000u;
void main()
{
	const int mode = int(pc.blendMode);	// 0 xor (closed volume), 1 or (open volume), 2 inclusion, 3 exclusion
	int n = 0;
	for (uint i = imageLoad(heads, ivec2(gl_FragCoord.xy)).r; i != 0xffffffffu && i < maxNodes && n < 64; n++) {
		uint b = nodes[i].blend;
		if ((b & SHADOW_EN) != 0u) {
			if (mode == 0) {
				if (gl_FragCoord.z >= nodes[i].depth) atomicXor(nodes[i].blend, STENCIL);
			}
			else if (mode == 1) {
				if (gl_FragCoord.z >= nodes[i].depth) atomicOr(nodes[i].blend, STENCIL);
			}
			else if (mode == 2) {
				uint prev = atomicAnd(nodes[i].blend, ~STENCIL);
				if ((prev & (STENCIL | ACC)) == STENCIL) atomicOr(nodes[i].blend, ACC);
			}
			else {
				uint prev = atomicAnd(nodes[i].blend, ~(STENCIL | ACC));
				if ((prev & (STENCIL | ACC)) == ACC) atomicOr(nodes[i].blend, ACC);
			}
		}
		i = nodes[i].next;
	}
	discard;
}
