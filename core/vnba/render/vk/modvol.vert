layout(location = 0) in vec3 inPos;
void main()
{
	vec4 p = ndcMat * vec4(inPos, 1.0);
	float z = p.z;
	// same arithmetic as the scene shader, so volume and scene depths compare exactly
	if ((pc.flags & (1u << 15)) != 0u && z > 1e-6)
		gl_Position = vec4(p.xy / z, invMaxZ, 1.0 / z);
	else
		gl_Position = vec4(p.xy, z * invMaxZ, 1.0);
}
