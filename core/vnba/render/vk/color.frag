layout(push_constant) uniform Quad { vec4 dst; vec4 src; vec4 col; vec2 texel; } q;
layout(location = 0) out vec4 outColor;
void main() { outColor = q.col; }
