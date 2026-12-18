// FXAA 3.11 (quality preset ~12), as the OpenGL presentation (vnba/native/main.cpp). Row 0 at the top.
layout(set = 0, binding = 0) uniform sampler2D tex;
layout(push_constant) uniform Quad { vec4 dst; vec4 src; vec4 col; vec2 texel; } q;
layout(location = 0) in vec2 uv;
layout(location = 0) out vec4 color;
float lum(vec3 c) { return dot(c, vec3(0.299, 0.587, 0.114)); }
void main() {
	vec2 texel = q.texel;
	vec3 rgbM = texture(tex, uv).rgb;
	float lM = lum(rgbM);
	float lN = lum(textureOffset(tex, uv, ivec2(0, -1)).rgb), lS = lum(textureOffset(tex, uv, ivec2(0, 1)).rgb);
	float lE = lum(textureOffset(tex, uv, ivec2(1, 0)).rgb), lW = lum(textureOffset(tex, uv, ivec2(-1, 0)).rgb);
	float lMin = min(lM, min(min(lN, lS), min(lE, lW))), lMax = max(lM, max(max(lN, lS), max(lE, lW)));
	float range = lMax - lMin;
	if (range < max(0.0312, lMax * 0.125)) { color = vec4(rgbM, 1.0); return; }
	float lNW = lum(textureOffset(tex, uv, ivec2(-1, -1)).rgb), lNE = lum(textureOffset(tex, uv, ivec2(1, -1)).rgb);
	float lSW = lum(textureOffset(tex, uv, ivec2(-1, 1)).rgb), lSE = lum(textureOffset(tex, uv, ivec2(1, 1)).rgb);
	vec2 dir = vec2(-((lNW + lNE) - (lSW + lSE)), ((lNW + lSW) - (lNE + lSE)));
	dir.y = -dir.y;	// texture rows go down
	float reduce = max((lNW + lNE + lSW + lSE) * 0.03125, 1.0 / 128.0);
	float rcp = 1.0 / (min(abs(dir.x), abs(dir.y)) + reduce);
	dir = clamp(dir * rcp, vec2(-8.0), vec2(8.0)) * texel;
	vec3 a = 0.5 * (texture(tex, uv + dir * (1.0 / 3.0 - 0.5)).rgb + texture(tex, uv + dir * (2.0 / 3.0 - 0.5)).rgb);
	vec3 b = a * 0.5 + 0.25 * (texture(tex, uv - dir * 0.5).rgb + texture(tex, uv + dir * 0.5).rgb);
	float lB = lum(b);
	color = vec4((lB < lMin || lB > lMax) ? a : b, 1.0);
}
