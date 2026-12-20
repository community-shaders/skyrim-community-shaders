// The depth of field's focus distance: the first texel of mip 10 of the linear camera depth's chain, without the mips before it, into
// a one-texel target (ImageSpace WorldSteps::focus). Built only for ORG (EnginePorts/ImageSpace), in every frame whose depth of field
// follows the depth: the camera depth itself has fewer mips in native mode. LevelInfos.xy is the depth's size.
//
// It takes the samples ISSAOCameraZ and ISSAOMinify take for that texel. Levels 1 to 4 each pick one texel of the level before,
// so a level 4 texel is one depth sample. From level 5 on, bilinear samples average level by level here, in group shared memory.

#define ORG_SHARED_CONSTANTS
#include "Common/OrgEngineConstants.hlsli"
#include "Common/OrgResources.hlsli"
#define FOCUSDEPTHCS_ORG_RESOURCES(X) X(SHARED, ConstantBuffer, Shared, 0) X(SRV, Texture2D<float4>, DepthTex, 0) X(UAV, RWTexture2D<float4>, OutputTexture, 0) X(LATCH, OrgEngineConstantsAt, PerGeometryAt, 0)
ORG_PUSH_BLOCK(FOCUSDEPTHCS_ORG_RESOURCES(ORG_HANDLE))
FOCUSDEPTHCS_ORG_RESOURCES(ORG_RESOURCE)

#include "Common/FrameBuffer.hlsli"

static const float4 ClipInfos = OrgEngineRow(PerGeometryAt, 0);      // as ISSAOCameraZ's
static const uint4 LevelInfos = asuint(OrgEngineRow(PerGeometryAt, 1));  // xy: the size of mip 0, z: the level drawn with the contrast weights, 0 for none
static const float ContrastScale = OrgEngineRow(PerGeometryAt, 2).x;

static const uint LastPointLevel = 4;
static const uint FocusLevel = 10;

// The part of levels 5 to 9 the focus texel reads, from each level's first texel. It is under 64 texels a side at level 5 for any
// screen at least 1024 wide, and halves with each level.
static const uint GridOffset[] = { 0, 4096, 5120, 5376, 5440 };
groupshared float Grid[5456];

uint GridSide(uint level)
{
	return 64u >> (level - 5);
}

uint GridIndex(uint level, uint2 texel)
{
	return GridOffset[level - 5] + texel.y * GridSide(level) + texel.x;
}

uint2 LevelSize(uint level)
{
	return max(LevelInfos.xy >> level, 1);
}

// The depth sample behind one texel of level 4.
float PointSample(uint2 texel)
{
	for (uint level = LastPointLevel; level > 0; --level) {
		const float2 uv = (texel + 0.5) / LevelSize(level);
		const float2 resolution = float2(LevelInfos.xy >> (level - 1));
		// The pick is by the parity of the pixel centre's position in the source, which is a whole number wherever the source's size is
		// even. The rasterizer's interpolated coordinate, which the pixel shaders read, comes out just below that number.
		const float2 position = resolution.yx * (level == 1 ? FrameBuffer::DynamicResolutionParams1.yx * uv.yx : uv.yx) - 1e-4;
		const float2 direction = float2(((int2)position & 1) ^ 1) * 2 - 1;
		float2 source = uv;
		if (level == 1)
			source *= FrameBuffer::DynamicResolutionParams1.xy;
		source += direction * 0.5 / resolution;
		if (level == 1)
			source = clamp(source, 0, FrameBuffer::DynamicResolutionParams1.xy - float2(FrameBuffer::CameraPreviousPosAdjust.w, 0));
		const uint2 size = LevelSize(level - 1);
		texel = min((uint2)max(source * size, 0), size - 1);
	}
	const float depth = DepthTex.Load(int3(texel, 0)).x;
	return clamp(ClipInfos.x / (ClipInfos.y * depth + ClipInfos.z), 0, ClipInfos.w);
}

float SourceTexel(uint level, uint2 texel)
{
	if (level == LastPointLevel)
		return PointSample(texel);
	return Grid[GridIndex(level, min(texel, GridSide(level) - 1))];
}

// A bilinear sample of a level, with the sampler's clamp and its 8 bits of weight.
float LinearSample(uint level, float2 uv)
{
	const int2 last = LevelSize(level) - 1;
	const float2 position = floor((saturate(uv) * LevelSize(level) - 0.5) * 256 + 0.5) / 256;
	const int2 first = (int2)floor(position);
	const float2 weight = position - first;
	const uint2 a = clamp(first, 0, last), b = clamp(first + 1, 0, last);
	return lerp(lerp(SourceTexel(level, a), SourceTexel(level, uint2(b.x, a.y)), weight.x),
		lerp(SourceTexel(level, uint2(a.x, b.y)), SourceTexel(level, b), weight.x), weight.y);
}

static const float ContrastValues[] = { 0.3, 0.4, 0.5, 0.4, 0.3, 0.4, 2.0, 2.5, 2.0, 0.4, 0.5, 2.5, 3.5, 2.5, 0.5, 0.4, 2.0, 2.5, 2.0, 0.4, 0.3, 0.4, 0.5, 0.4, 0.3 };

// ISSAOMinify's output for a texel of a level above 4.
float Minify(uint level, uint2 texel)
{
	const float2 uv = (texel + 0.5) / LevelSize(level);
	const uint2 resolution = LevelInfos.xy >> (level - 1);
	float value = 0;
	if (max(resolution.x, resolution.y) == 3) {
		const float2 offset = ((resolution & 1) * (1. / 6.) + 0.5) / resolution;
		value = 0.25 * (LinearSample(level - 1, uv + offset) + LinearSample(level - 1, uv + float2(-offset.x, offset.y)) +
						   LinearSample(level - 1, uv - offset) + LinearSample(level - 1, uv + float2(offset.x, -offset.y)));
	} else {
		value = LinearSample(level - 1, uv);
	}
	if (level == LevelInfos.z)
		value *= ContrastValues[(int)(5 * uv.x) + (int)(5 * uv.y) * 5] * ContrastScale;
	return value;
}

void FillLevel(uint level, uint index)
{
	const uint side = GridSide(level);
	for (uint at = index; at < side * side; at += 1024) {
		const uint2 texel = uint2(at % side, at / side);
		// Past what the focus texel covers, nothing reads the level.
		if (all(texel < min(LevelSize(level), LevelSize(level) / LevelSize(FocusLevel) + 4)))
			Grid[GridIndex(level, texel)] = Minify(level, texel);
	}
}

[numthreads(32, 32, 1)] void main(uint index : SV_GroupIndex) {
	FillLevel(5, index);
	GroupMemoryBarrierWithGroupSync();
	FillLevel(6, index);
	GroupMemoryBarrierWithGroupSync();
	FillLevel(7, index);
	GroupMemoryBarrierWithGroupSync();
	FillLevel(8, index);
	GroupMemoryBarrierWithGroupSync();
	FillLevel(9, index);
	GroupMemoryBarrierWithGroupSync();
	if (index == 0)
		OutputTexture[uint2(0, 0)] = Minify(FocusLevel, 0);
}
