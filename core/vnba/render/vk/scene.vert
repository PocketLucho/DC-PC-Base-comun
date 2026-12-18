layout(location = 0) in vec3 inPos;
layout(location = 1) in vec4 inBase;
layout(location = 2) in vec4 inOffs;
layout(location = 3) in vec2 inUv;
layout(location = 0) out vec4 vBaseZ;	// attributes pre-multiplied by z (= 1/w), divided per pixel
layout(location = 1) out vec4 vOffsZ;
layout(location = 2) out vec3 vUvZ;	// uv * z, z
layout(location = 3) flat out vec4 vBaseF;	// flat shading: the last vertex's colours
layout(location = 4) flat out vec4 vOffsF;
layout(location = 5) flat out uint vSeq;	// vertices are numbered in submission order
layout(location = 6) noperspective out float vZ;	// z = 1/w, linear in screen space (fog)
void main()
{
	vec4 p = ndcMat * vec4(inPos, 1.0);
	float z = p.z;
	vZ = z;
	vBaseF = inBase;
	vOffsF = inOffs;
	vSeq = uint(gl_VertexIndex);
	if ((pc.flags & (1u << 15)) != 0u) {
		// native depth interpolation: clip w = 1/z, the GPU corrects the perspective itself;
		// clip z = invMaxZ keeps the depth z/maxZ, linear in screen space
		vBaseZ = inBase;
		vOffsZ = inOffs;
		vUvZ = vec3(inUv, 1.0);
		gl_Position = vec4(p.xy / z, invMaxZ, 1.0 / z);
	}
	else {
		vBaseZ = inBase * z;
		vOffsZ = inOffs * z;
		vUvZ = vec3(inUv * z, z);
		gl_Position = vec4(p.xy, z * invMaxZ, 1.0);
	}
}
