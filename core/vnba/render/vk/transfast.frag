// fast translucency: the shaded fragment, blended by the GPU's fixed function (no per-pixel lists)
#include "shade.glsl"
layout(location = 0) out vec4 outColor;
void main() { outColor = shade(); }
