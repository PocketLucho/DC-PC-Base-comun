layout(location = 0) in vec4 vBaseZ;
layout(location = 1) in vec4 vOffsZ;
layout(location = 2) in vec3 vUvZ;
layout(location = 3) flat in vec4 vBaseF;
layout(location = 4) flat in vec4 vOffsF;
layout(location = 5) flat in uint vSeq;
layout(location = 6) noperspective in float vZ;
vec4 vBase, vOffs;
vec2 vUv;
float fragZ;
bool flag(uint bit) { return (pc.flags & (1u << bit)) != 0u; }
float fogT(int i) { return fogTable[i >> 2][i & 3]; }

vec4 palFetch(ivec2 c, ivec2 sz)
{
	c.x = flag(3) ? clamp(c.x, 0, sz.x - 1) : (c.x & (sz.x - 1));
	c.y = flag(4) ? clamp(c.y, 0, sz.y - 1) : (c.y & (sz.y - 1));
	int idx = int(texelFetch(tex, c, 0).r * 255.0 + 0.5);
	return texelFetch(palTex, ivec2(pc.palOffset + idx, 0), 0);
}

vec4 palSample(vec2 uv)
{
	ivec2 sz = textureSize(tex, 0);
	if (!flag(2))
		return palFetch(ivec2(floor(uv * vec2(sz))), sz);
	vec2 p = uv * vec2(sz) - 0.5;
	vec2 o = floor(p);
	vec2 f = p - o;
	ivec2 i = ivec2(o);
	vec4 a = mix(palFetch(i, sz), palFetch(i + ivec2(1, 0), sz), f.x);
	vec4 b = mix(palFetch(i + ivec2(0, 1), sz), palFetch(i + ivec2(1, 1), sz), f.x);
	return mix(a, b, f.y);
}

float fogLookup(float z)
{
	float d = clamp(fogDensity * z, 1.0, 255.9999);
	float e = floor(log2(d));
	float m = d * 16.0 / exp2(e) - 16.0;	// mantissa, 0..16
	int i = int(floor(m) + e * 16.0);
	float f = m - floor(m);
	return mix(fogT(i * 2), fogT(i * 2 + 1), f);
}

vec4 shade()
{
	if (flag(14) && gl_FragCoord.x >= pc.clipRect.x && gl_FragCoord.x <= pc.clipRect.z
			&& gl_FragCoord.y >= pc.clipRect.y && gl_FragCoord.y <= pc.clipRect.w)
		discard;
	const uint texMode = pc.flags & 3u, shadInstr = (pc.flags >> 5) & 3u, fogCtrl = (pc.flags >> 11) & 3u;
	fragZ = (pc.flags & (1u << 15)) != 0u ? gl_FragCoord.w : vZ;
	vUv = vUvZ.xy / vUvZ.z;
	vBase = flag(13) ? vBaseZ / vUvZ.z : vBaseF;
	vOffs = flag(13) ? vOffsZ / vUvZ.z : vOffsF;
	vec4 color = vBase;
	if (!flag(7))
		color.a = 1.0;
	if (fogCtrl == 3u)
		return vec4(fogColRam.rgb, fogLookup(fragZ));
	if (texMode != 0u) {
		vec4 t;
		if (texMode == 1u)
			t = texture(tex, vUv);
		else
			t = palSample(vUv);
		if (flag(8))
			t.a = 1.0;
		if (shadInstr == 0u) color = t;
		else if (shadInstr == 1u) { color.rgb *= t.rgb; color.a = t.a; }
		else if (shadInstr == 2u) color.rgb = mix(color.rgb, t.rgb, t.a);
		else color *= t;
		if (flag(9))
			color.rgb += vOffs.rgb;
	}
	if (flag(10))
		color = clamp(color, fogClampMin, fogClampMax);
	if (fogCtrl == 0u)
		color.rgb = mix(color.rgb, fogColRam.rgb, fogLookup(fragZ));
	else if (fogCtrl == 1u && flag(9))
		color.rgb = mix(color.rgb, fogColVert.rgb, vOffs.a);
	return clamp(color, 0.0, 1.0);
}
