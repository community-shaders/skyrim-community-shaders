// Build a premultiplied roughness/metallic/coverage map.
// Fade only the low end of the texture. Player opacity stays linear.
cbuffer Layer : register(b0)
{
	float2 rm;
	float opacity;
	uint first;
	uint2 size;
	uint alphaOnly;
	uint padding;
}
Texture2D<float4> source : register(t0);
Texture2D<float4> previous : register(t1);
RWTexture2D<float4> dest : register(u0);
float readMask(int2 p, int2 dim)
{
	float4 v = source.Load(int3(clamp(p, int2(0, 0), dim - 1), 0));
	return alphaOnly == 1 ? v.a : v.r;
}
[numthreads(8, 8, 1)] void main(uint3 tid : SV_DispatchThreadID) {
	if (any(tid.xy >= size))
		return;
	uint w, h;
	source.GetDimensions(w, h);
	int2 dim = int2(w, h);
	float a;
	if (all(uint2(w, h) == size))
		a = readMask(int2(tid.xy), dim);
	else {
		float2 p = (tid.xy + .5) * float2(w, h) / float2(size) - .5;
		int2 b = int2(floor(p));
		float2 f = frac(p);
		a = lerp(lerp(readMask(b, dim), readMask(b + int2(1, 0), dim), f.x),
			lerp(readMask(b + int2(0, 1), dim), readMask(b + int2(1, 1), dim), f.x), f.y);
	}
	a = saturate(a);
	a *= smoothstep(0.0, 0.25, a) * saturate(opacity);
	float3 old = 0;
	if (!first)
		old = previous.Load(int3(tid.xy, 0)).rgb;
	dest[tid.xy] = float4(float3(rm, 1) * a + old * (1 - a), 1);
}
