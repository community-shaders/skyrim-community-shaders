Texture2D<float4> UI : register(t0);
RWTexture2D<unorm float4> Preview : register(u0);

[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
	uint width, height;
	Preview.GetDimensions(width, height);
	if (id.x >= width || id.y >= height)
		return;

	// Replace the pre-Render snapshot with just the pixels added over empty UI.
	Preview[id.xy] = any(Preview[id.xy] != 0.0) ? 0.0 : UI.Load(int3(id.xy, 0));
}
