// The pixel stage store cases of run_tests.py, as in EqualityGuards.hlsl. No GCN card confirmed them: they follow the shape of the hang
// that shader-rules.md describes.

struct Input
{
	float4 position: SV_Position;
	nointerpolation uint ref: REF;
};

#if defined(STORE_EARLY) || defined(ATOMIC_EARLY) || defined(UNIFORM_STORE) || defined(TEXTURE_EARLY) || defined(READ_ONLY) || defined(ALLOWED_STORE)
[earlydepthstencil]
#endif
	float4 main(Input input) : SV_Target
{
	const uint slot = input.ref;
	const uint2 pixel = uint2(input.position.xy);
#if defined(STORE_EARLY)  // error
	RWByteAddressBuffer buffer = ResourceDescriptorHeap[NonUniformResourceIndex(slot)];
	buffer.Store(pixel.x * 4, pixel.y);
#elif defined(ATOMIC_EARLY)     // error
	RWByteAddressBuffer buffer = ResourceDescriptorHeap[NonUniformResourceIndex(slot)];
	buffer.InterlockedAdd(pixel.x * 4, 1);
#elif defined(TEXTURE_EARLY)    // error
	RWTexture2D<float4> image = ResourceDescriptorHeap[NonUniformResourceIndex(slot)];
	image[pixel] = 1.0;
#elif defined(STORE_LATE)       // warning
	RWByteAddressBuffer buffer = ResourceDescriptorHeap[NonUniformResourceIndex(slot)];
	buffer.Store(pixel.x * 4, pixel.y);
#elif defined(UNIFORM_STORE)    // none
	RWByteAddressBuffer buffer = ResourceDescriptorHeap[WaveReadLaneFirst(slot)];
	buffer.Store(pixel.x * 4, pixel.y);
#elif defined(PER_LANE_OFFSET)  // none
	RWByteAddressBuffer buffer = ResourceDescriptorHeap[7];
	buffer.Store(NonUniformResourceIndex(slot) * 4, pixel.y);
#elif defined(READ_ONLY)        // none
	ByteAddressBuffer source = ResourceDescriptorHeap[NonUniformResourceIndex(slot)];
	RWByteAddressBuffer buffer = ResourceDescriptorHeap[7];
	buffer.Store(pixel.x * 4, source.Load(pixel.y * 4));
#elif defined(ALLOWED_STORE)    // allowed
	RWByteAddressBuffer buffer = ResourceDescriptorHeap[NonUniformResourceIndex(slot)];
	buffer.Store(pixel.x * 4, pixel.y);  // shader-check: allow nonuniform-store: a test of the annotation
#endif
	return 1.0;
}
