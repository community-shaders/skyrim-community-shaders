Texture2D<float4> Before : register(t0);
RWTexture2D<unorm float4> UI : register(u0);

[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
	uint width, height;
	UI.GetDimensions(width, height);
	if (id.x >= width || id.y >= height)
		return;

	// The translucent plane can leave a black silhouette behind the glow.
	// Use the smallest coverage that can represent its premultiplied RGB.
	float4 pixel = UI[id.xy];
	float coverage = max(pixel.r, max(pixel.g, pixel.b));
	if (pixel.a != coverage && !any(Before.Load(int3(id.xy, 0))))
		UI[id.xy] = float4(pixel.rgb, coverage);
}
