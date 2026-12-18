#include "shade.glsl"
layout(location = 0) out vec4 outColor;
void main() { outColor = vec4(shade().rgb, 1.0); }
