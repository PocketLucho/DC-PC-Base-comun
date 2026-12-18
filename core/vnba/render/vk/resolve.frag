// resolve: sort each pixel's translucent fragments far to near and blend them over the opaque colour
layout(location = 0) out vec4 outColor;
const int MAXL = 64;
const uint SHADOW_ACC = 0x80000000u;
vec4 factor(uint f, vec4 s, vec4 d, vec4 other)
{
	switch (f) {
	case 0u: return vec4(0.0);
	case 1u: return vec4(1.0);
	case 2u: return other;
	case 3u: return 1.0 - other;
	case 4u: return vec4(s.a);
	case 5u: return vec4(1.0 - s.a);
	case 6u: return vec4(d.a);
	default: return vec4(1.0 - d.a);
	}
}
void main()
{
	ivec2 p = ivec2(gl_FragCoord.xy);
	vec4 color = texelFetch(opaqueTex, p, 0);
	uint idx[MAXL];
	float dep[MAXL];
	uint seq[MAXL];
	int n = 0;
	for (uint i = imageLoad(heads, p).r; i != 0xffffffffu && i < maxNodes && n < MAXL; i = nodes[i].next) {
		idx[n] = i;
		dep[n] = nodes[i].depth;
		seq[n] = nodes[i].seq;
		n++;
	}
	for (int i = 1; i < n; i++) {
		uint ki = idx[i], ks = seq[i]; float kd = dep[i]; int j = i - 1;
		while (j >= 0 && (dep[j] > kd || (dep[j] == kd && seq[j] > ks))) {
			idx[j + 1] = idx[j]; dep[j + 1] = dep[j]; seq[j + 1] = seq[j]; j--;
		}
		idx[j + 1] = ki; dep[j + 1] = kd; seq[j + 1] = ks;
	}
	for (int i = 0; i < n; i++) {
		vec4 s = unpackUnorm4x8(nodes[idx[i]].color);
		uint b = nodes[idx[i]].blend;
		if ((b & SHADOW_ACC) != 0u)
			s.rgb *= shadeScale;
		color = clamp(s * factor(b & 7u, s, color, color) + color * factor((b >> 3) & 7u, s, color, s), 0.0, 1.0);
	}
	outColor = vec4(color.rgb, 1.0);
}
