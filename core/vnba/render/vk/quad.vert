// a rectangle: dst = x0 y0 x1 y1 (NDC), src = u0 v0 u1 v1
layout(push_constant) uniform Quad { vec4 dst; vec4 src; vec4 col; vec2 texel; } q;
layout(location = 0) out vec2 uv;
void main()
{
	vec2 t = vec2(float(gl_VertexIndex & 1), float(gl_VertexIndex >> 1));
	gl_Position = vec4(mix(q.dst.xy, q.dst.zw, t), 0.0, 1.0);
	uv = mix(q.src.xy, q.src.zw, t);
}
