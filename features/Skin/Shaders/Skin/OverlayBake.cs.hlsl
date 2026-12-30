// Scratch data belongs to the bake only. Two 10:10:10 words hold linear
// premultiplied RGB and coverage / roughness / metallic at each texel.
cbuffer Bake : register(b0)
{
	uint2 Size;
	uint2 SourceSize;
	uint Base;
	uint Previous;
	uint BlockOffset;
	uint PlaneBlocks;
	float4 TintOpacity;
	float2 Properties;
	uint Opaque;
	uint FirstLayer;
	uint FirstBlockRow;
	uint EditTint;
	uint2 Padding;
	float4 Original;
};

Texture2D<float4> Source : register(t0);
RWStructuredBuffer<uint2> Canvas : register(u0);
RWStructuredBuffer<uint4> Blocks : register(u1);

uint Pack(float3 value)
{
	uint3 q = (uint3)(saturate(value) * 1023.0 + 0.5);
	return q.x | (q.y << 10) | (q.z << 20);
}

float3 Unpack(uint value)
{
	return float3(value & 1023, (value >> 10) & 1023, value >> 20) / 1023.0;
}

// An sRGB SRV decodes the DDS. Premultiply before any interpolation.
float4 ReadSource(int2 pixel, bool mask)
{
	float4 s = Source.Load(int3(clamp(pixel, 0, int2(SourceSize) - 1), 0));
	if (Opaque)
		s.a = 1.0;
	return mask ? s.rrrr : float4(s.rgb * s.a, s.a);
}

float4 SampleLayer(uint2 id, bool mask)
{
	float4 result;
	if (all(Size == SourceSize)) {
		result = ReadSource(id, mask);
	} else {
		float2 pos = (float2(id) + 0.5) * SourceSize / Size - 0.5;
		int2 p = (int2)floor(pos);
		float2 f = frac(pos);
		result = lerp(lerp(ReadSource(p, mask), ReadSource(p + int2(1, 0), mask), f.x),
			lerp(ReadSource(p + int2(0, 1), mask), ReadSource(p + int2(1, 1), mask), f.x), f.y);
	}
	return result;
}

float4 Layer(uint2 id)
{
	float4 s = SampleLayer(id, false);
	float3 tint = TintOpacity.rgb;
	tint = (tint <= 0.04045) ? tint / 12.92 : pow(saturate((tint + 0.055) / 1.055), 2.4);
	return float4(s.rgb * tint, s.a) * TintOpacity.a;
}

// During a drag, let the output merger do the same source-over operation.
// Both targets use the layer's coverage as their source alpha.
float4 LiveVS(uint id : SV_VertexID) : SV_Position
{
	return float4(id == 1 ? 3 : -1, id == 2 ? -3 : 1, 0, 1);
}

void LivePS(float4 position : SV_Position, out float4 color : SV_Target0, out float4 surface : SV_Target1)
{
	color = Layer(uint2(position.xy));
	surface = float4(Properties * color.a, 0, color.a);
}

// An unedited tint attenuates the material underneath without adding its own.
float4 TintSurface(float alpha)
{
	return float4(EditTint ? float3(Properties, 1) * alpha : 0, alpha);
}

float4 TintSurfacePS(float4 position : SV_Position) : SV_Target2
{
	return TintSurface(SampleLayer(uint2(position.xy), true).r * TintOpacity.a);
}

// Match ISAlphaBlend's red mask and neutral background.
void TintPS(float4 position : SV_Position, out float4 edited : SV_Target0, out float4 original : SV_Target1, out float4 surface : SV_Target2)
{
	float mask = SampleLayer(uint2(position.xy), true).r;
	edited = float4(TintOpacity.rgb, 1) * (mask * TintOpacity.a);
	original = float4(Original.rgb, 1) * (mask * Original.a);
	surface = TintSurface(edited.a);
}

[numthreads(8, 8, 1)] void Composite(uint2 id : SV_DispatchThreadID) {
	if (any(id >= Size))
		return;
	float4 layer = Layer(id);
	float a = layer.a;
	float3 color = layer.rgb;
	float3 surface = float3(1.0, Properties) * a;
	uint index = id.y * Size.x + id.x;
	if (!FirstLayer) {
		uint2 under = Canvas[index];
		color += (1.0 - a) * Unpack(under.x);
		surface += (1.0 - a) * Unpack(under.y);
	}
	Canvas[index] = uint2(Pack(color), Pack(surface));
}

	// Alternate non-overlapping ranges in the same UAV. A box footprint includes
	// fractional edge texels for odd mip dimensions.
	[numthreads(8, 8, 1)] void Downsample(uint2 id : SV_DispatchThreadID)
{
	if (any(id >= Size))
		return;
	float2 scale = float2(SourceSize) / Size;
	float2 begin = id * scale;
	float2 end = min((id + 1) * scale, float2(SourceSize));
	float3 color = 0, surface = 0;
	for (uint y = (uint)begin.y; y < (uint)ceil(end.y); ++y) {
		for (uint x = (uint)begin.x; x < (uint)ceil(end.x); ++x) {
			float2 p = float2(x, y);
			float2 footprint = min(p + 1, end) - max(p, begin);
			float weight = footprint.x * footprint.y;
			uint2 v = Canvas[Previous + y * SourceSize.x + x];
			color += Unpack(v.x) * weight;
			surface += Unpack(v.y) * weight;
		}
	}
	float invArea = rcp(scale.x * scale.y);
	Canvas[Base + id.y * Size.x + id.x] = uint2(Pack(color * invArea), Pack(surface * invArea));
}

// BC5 consists of two independent BC4 blocks. A descending endpoint pair
// selects the eight-level palette. Interior codes run from 2 to 7.
uint2 EncodeBC4(uint values[16], uint shift)
{
	uint lo = 255, hi = 0;
	[unroll] for (uint i = 0; i < 16; ++i)
	{
		uint v = (values[i] >> shift) & 255;
		lo = min(lo, v);
		hi = max(hi, v);
	}
	uint2 bits = uint2(hi | (lo << 8), 0);
	float scale = 7.0 / max(1u, hi - lo);
	[unroll] for (uint j = 0; j < 16; ++j)
	{
		uint v = (values[j] >> shift) & 255;
		uint level = (uint)((hi - v) * scale + 0.5);
		uint code = level == 0 ? 0 : (level == 7 ? 1 : level + 1);
		uint offset = 16 + 3 * j;
		if (offset < 32)
			bits.x |= code << offset;
		if (offset >= 32)
			bits.y |= code << (offset - 32);
		if (offset == 31)
			bits.y |= code >> 1;
	}
	return bits;
}

// BC7 mode 7 partitions 0 and 13 split the block vertically or horizontally.
// Use the split only if both colors and coverage fit the two-bit interpolants.
bool SplitEdge(uint4 pixels[16], uint partition, out uint4 result)
{
	result = 0;
	uint4 ends[4] = { pixels[0], pixels[0], pixels[15], pixels[15] };
	[unroll] for (uint i = 0; i < 16; ++i)
	{
		uint k = partition == 0 ? (i & 2) : (i >> 3) * 2;
		if (pixels[i].a < ends[k].a)
			ends[k] = pixels[i];
		if (pixels[i].a > ends[k + 1].a)
			ends[k + 1] = pixels[i];
	}
	// The anchors at texels 0 and 15 omit their high index bit.
	[unroll] for (uint s = 0; s < 2; ++s)
	{
		uint k = 2 * s;
		if (2 * pixels[15 * s].a > ends[k].a + ends[k + 1].a) {
			uint4 tmp = ends[k];
			ends[k] = ends[k + 1];
			ends[k + 1] = tmp;
		}
	}
	uint indices = 0;
	bool valid = true;
	[unroll] for (uint j = 0; j < 16; ++j)
	{
		uint k = partition == 0 ? (j & 2) : (j >> 3) * 2;
		int4 delta = int4(ends[k + 1]) - int4(ends[k]);
		int4 sampleDelta = int4(pixels[j]) - int4(ends[k]);
		uint span = max(1u, (uint)abs(delta.a));
		int index = (int)((3u * (uint)abs(sampleDelta.a) + (span - 1u) / 2u) / span);
		valid = valid && all(abs(3 * sampleDelta - index * delta) <= 24);
		indices |= (uint)index << (j == 0 ? 0 : 2 * j - 1);
	}
	uint4 c = (ends[0] >> 3) | ((ends[1] >> 3) << 5) | ((ends[2] >> 3) << 10) | ((ends[3] >> 3) << 15);
	uint p = ((ends[0].a >> 2) & 1) | ((ends[1].a >> 1) & 2) | (ends[2].a & 4) | ((ends[3].a << 1) & 8);
	result = uint4(0x80 | (partition << 8) | (c.r << 14), (c.r >> 18) | (c.g << 2) | (c.b << 22),
		(c.b >> 10) | (c.a << 10) | (p << 30), (p >> 2) | (indices << 2));
	return valid;
}

// Mode 6 uses a single RGBA line with four-bit indices. Prioritize coverage
// on edges so a change of hue cannot turn opaque paint translucent.
uint4 EncodeBC7(uint4 pixels[16])
{
	uint axis = 3;
	int span = 0;
	uint4 lo = pixels[0], hi = pixels[0];
	[unroll] for (int c = 3; c >= 0; --c)
	{
		uint4 a = pixels[0], b = pixels[0];
		[unroll] for (uint i = 1; i < 16; ++i)
		{
			a = pixels[i][c] < a[c] ? pixels[i] : a;
			b = pixels[i][c] >= b[c] ? pixels[i] : b;
		}
		if (int(b[c] - a[c]) > span && !(axis == 3 && span > 0 && (lo.a == 0 || span > 8))) {
			span = int(b[c] - a[c]);
			lo = a;
			hi = b;
			axis = c;
		}
	}

	uint2 indices = 0;
	bool mixed = false;
	float4 total = 0;
	float scale = rcp((float)max(span, 1));
	[unroll] for (uint j = 0; j < 16; ++j)
	{
		float t = (pixels[j][axis] - lo[axis]) * scale;
		indices[j / 8] |= (uint)(15.0 * t + 0.5) << (4 * (j % 8));
		mixed = mixed || any(abs(float3(pixels[j].rgb) - lerp(float3(lo.rgb), float3(hi.rgb), t)) > 16.0);
		total += pixels[j];
	}
	uint4 split = 0;
	bool valid = false;
	[branch] if (axis == 3 && mixed)
	{
		valid = SplitEdge(pixels, 0, split);
		if (!valid)
			valid = SplitEdge(pixels, 13, split);
		float3 tint = total.rgb / max(1.0, total.a);
		lo.rgb = (uint3)(lo.a * tint + 0.5);
		hi.rgb = (uint3)(hi.a * tint + 0.5);
	}

	// Invert the line when the anchor would require its missing fourth bit.
	if (indices.x & 8) {
		uint4 tmp = lo;
		lo = hi;
		hi = tmp;
		indices = ~indices;
	}
	uint4 packed = (lo >> 1) | ((hi >> 1) << 7);
	return valid ? split : uint4(0x40 | (packed.r << 7) | (packed.g << 21), (packed.g >> 11) | (packed.b << 3) | (packed.a << 17) | ((lo.a & 1) << 31), (indices.x & ~15u) | ((indices.x & 7) << 1) | (hi.a & 1), indices.y);
}

// Each thread writes one 4x4 block to each of the two DDS mip chains.
[numthreads(8, 8, 1)] void Encode(uint2 id : SV_DispatchThreadID) {
	id.y += FirstBlockRow;
	uint2 extent = (Size + 3) / 4;
	if (any(id >= extent))
		return;
	uint4 pixels[16];
	uint rm[16];
	[unroll] for (uint i = 0; i < 16; ++i)
	{
		uint2 p = min(id * 4 + uint2(i % 4, i / 4), Size - 1);
		uint2 v = Canvas[Base + p.y * Size.x + p.x];
		uint3 color = (uint3)(Unpack(v.x) * 255.0 + 0.5);
		uint3 surface = (uint3)(Unpack(v.y) * 255.0 + 0.5);
		pixels[i] = uint4(min(color, surface.xxx), surface.x);
		rm[i] = surface.y | (surface.z << 8);
	}
	uint block = BlockOffset + id.y * extent.x + id.x;
	Blocks[block] = EncodeBC7(pixels);
	Blocks[PlaneBlocks + block] = uint4(EncodeBC4(rm, 0), EncodeBC4(rm, 8));
}
