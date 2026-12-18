// translucent: store the shaded fragment in the pixel's list (depth tested against the opaque scene)
layout(early_fragment_tests) in;
#include "shade.glsl"
layout(location = 0) out vec4 outColor;
void main()
{
	vec4 c = shade();
	uint n = atomicAdd(nodeCount, 1u);
	if (n >= maxNodes)
		return;
	nodes[n].color = packUnorm4x8(c);
	nodes[n].depth = gl_FragCoord.z;
	nodes[n].blend = pc.blendMode;
	nodes[n].seq = vSeq;
	nodes[n].next = imageAtomicExchange(heads, ivec2(gl_FragCoord.xy), n);
}
