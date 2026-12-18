layout(location = 0) in vec3 inPos;
void main()
{
	vec4 p = ndcMat * vec4(inPos, 1.0);
	gl_Position = vec4(p.xy, p.z * invMaxZ, 1.0);
}
