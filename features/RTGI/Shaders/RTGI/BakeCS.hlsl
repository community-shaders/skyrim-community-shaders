#include "Common/ColorManagement.hlsli"
#include "Common/PBRMath.hlsli"
#include "RTGI/Bvh.hlsli"

// Bakes a material to four samples per triangle, so that hits need no texture reads. See RTGI::Samples for the layout

// Constants of a mesh and its material. Mirrors BakeConstants in SceneTracker.cpp
cbuffer BakeCB : register(b0)
{
	uint FirstVertex;
	uint FirstTriangle;
	uint TriangleCount;
	uint FirstSample;
	uint FirstGlow;     // First element of the glow map's colours, 0 without one
	uint TextureCount;  // Layers of a landscape
	uint UseVertexColor;
	uint UseVertexAlpha;
	float UVDensity;  // Mean length of a triangle in texture coordinates
	uint AlphaTested;
	float AlphaThreshold;
	uint ModelSpaceNormals;  // The normal map is relative to the mesh instead of the surface
	uint Effect;             // Emissive effect. UseTextureAlpha and the Palette and Point constants are only for these
	uint UseTextureAlpha;
	uint UsePaletteColor;
	uint UsePaletteAlpha;
	float PaletteRow;       // Material's factor for the palette row of the colour
	float PaletteAlphaRow;  // And of the alpha
	uint LinearTextures;    // One bit per layer: it stores linear colours, as the textures of True PBR do
	uint PointCount;        // For billboards and particles: sample points on the original mesh, whose mean light each plane gets. 0 for others
	uint Physical;          // A True PBR material
	uint3 pad;
	float4 PointPlaces[16];  // Texture coordinates of the points. z: side of the square a point represents
	float4 PointTints[16];
};

struct BakeVertex
{
	uint uv;
	uint color;
	uint2 landWeights;
	uint normal;  // Unsigned bytes, 0 without one
};

StructuredBuffer<BakeVertex> Vertices : register(t0);
#if defined(LANDSCAPE)
Texture2D<float4> Diffuse[6] : register(t5);
Texture2D<float4> NormalMap[6] : register(t11);
#else
Texture2D<float4> Diffuse : register(t5);
Texture2D<float4> GlowMap : register(t6);  // The palette for effects
Texture2D<float4> NormalMap : register(t11);
#endif
RWStructuredBuffer<uint4> SamplesRW : register(u0);
SamplerState LinearWrapSampler : register(s0);

static const uint CENTRE = 3;  // Samples 0 to 2 are the corners

static float2 CornerUV[3];
static float4 VertexColor[4];

float4 UnpackUnorm4(uint v)
{
	return RTGI::Bytes(v) / 255.0;
}

float2 VertexUV(BakeVertex vertex)
{
	float2 uv = f16tof32(uint2(vertex.uv & 0xFFFF, vertex.uv >> 16));
	return abs(uv) < 65504.0 ? uv : 0.0;
}

// Barycentrics of one of side * side taps spread evenly over the triangle
float3 InTriangle(uint i, uint side)
{
	float2 at = (float2(i % side, i / side) + 0.5) / side;
	if (at.x + at.y > 1.0)
		at = 1.0 - at;
	return float3(1.0 - at.x - at.y, at);
}

float2 MixUV(float3 corners)
{
	return corners.x * CornerUV[0] + corners.y * CornerUV[1] + corners.z * CornerUV[2];
}

float4 MixColor(float3 corners)
{
	return corners.x * VertexColor[0] + corners.y * VertexColor[1] + corners.z * VertexColor[2];
}

// Taps of a sample. Corners average a square around them, so that the triangles around a vertex agree. The centre averages
// the triangle with the weights it is blended with
static const uint CORNER_SIDE = 4, CENTRE_SIDE = 8;

uint TapCount(uint place)
{
	return place == CENTRE ? CENTRE_SIDE * CENTRE_SIDE : CORNER_SIDE * CORNER_SIDE;
}

// Texture coordinates and weight
float3 Tap(uint place, uint i)
{
	float3 tap;
	if (place == CENTRE) {
		float3 corners = InTriangle(i, CENTRE_SIDE);
		tap = float3(MixUV(corners), RTGI::SampleWeights(corners.yz).w);
	} else {
		float2 offset = (float2(i % CORNER_SIDE, i / CORNER_SIDE) + 0.5) / CORNER_SIDE - 0.5;
		tap = float3(CornerUV[place] + offset * 0.5 * UVDensity, 1.0);
	}
	return tap;
}

// Mip whose texels match the distance between taps that share an area of the texture. False without a texture
bool PickMip(Texture2D<float4> image, float area, uint taps, out float mip)
{
	float2 size;
	float mips;
	image.GetDimensions(0, size.x, size.y, mips);
	mip = clamp(0.5 * log2(max(area * size.x * size.y / taps, 1.0)), 0.0, max(mips - 1.0, 0.0));
	return mips > 0.0;
}

float AreaInTexture()
{
	float2 side1 = CornerUV[1] - CornerUV[0], side2 = CornerUV[2] - CornerUV[0];
	return abs(side1.x * side2.y - side1.y * side2.x) * 0.5;
}

float SampleArea(uint place)
{
	return place == CENTRE ? AreaInTexture() : 0.25 * UVDensity * UVDensity;
}

// The game's mips are averaged in sRGB, not in linear light. That darkens textures with strong contrasts and shifts their colour, the more
// the coarser the mip is. Colours therefore get more taps on large triangles, and mips much finer than the gaps between the taps
uint ColorTaps(Texture2D<float4> image, uint place, float most = 256.0)
{
#if defined(LANDSCAPE)
	return TapCount(place);  // Six layers of soft contrast, on many triangles
#else
	static const float TEXELS = 64.0;
	float2 size;
	image.GetDimensions(size.x, size.y);
	return uint(clamp(SampleArea(place) * size.x * size.y / TEXELS, float(TapCount(place)), most));
#endif
}

// False without a texture
bool PickColorMip(Texture2D<float4> image, uint place, uint taps, out float mip)
{
	bool found = PickMip(image, SampleArea(place), taps, mip);
#if !defined(LANDSCAPE)
	static const float HARMLESS = 1.0, FINER = 4.0;
	mip = max(min(mip, HARMLESS), mip - FINER);
#endif
	return found;
}

// As Tap, but for any number of taps. They have no pattern that could match one of the texture
float3 ColorTap(uint place, uint i)
{
#if defined(LANDSCAPE)
	return Tap(place, i);
#else
	static const float2 STEP = float2(0.7548776662, 0.5698402910);
	float2 at = frac(0.5 + float(i + 1) * STEP);
	float3 tap;
	if (place == CENTRE) {
		if (at.x + at.y > 1.0)
			at = 1.0 - at;
		tap = float3(MixUV(float3(1.0 - at.x - at.y, at)), RTGI::SampleWeights(at).w);
	} else {
		tap = float3(CornerUV[place] + (at - 0.5) * 0.5 * UVDensity, 1.0);
	}
	return tap;
#endif
}

// Mirrors the vertex colours of Lighting.hlsl: GetPBRVertexColor for True PBR
float3 VertexTint(float3 color)
{
	float3 physical = Color::LinearSRGBToWorking(PBR::ApplyVertexAOStrength(ColorManagement::PBRVertexColorToLinear(color), SharedData::truePBRSettings.VertexAOStrength));
	return Physical ? Color::LinearToPBRMaterial(physical) : ColorManagement::SRGBToWorking(color);
}

// Scene colour of a texel. True PBR encodes its colours differently and scales the lit surface
float3 TexelColor(float3 color, bool linearInput, bool glow)
{
	color = glow ? ColorManagement::TextureToWorking(color, linearInput) : ColorManagement::DiffuseToWorking(color, linearInput);
	return linearInput ? Color::LinearToPBRMaterial(color) * Color::PBRLightingScale : color;
}

// Mean colour of a sample, averaged in linear space. Transparent texels of alpha tested textures are ignored
float3 MeanColor(Texture2D<float4> image, uint place, bool linearInput)
{
	uint taps = ColorTaps(image, place);
	float mip;
	if (!PickColorMip(image, place, taps, mip))
		return 0.5;
	float3 sum = 0.0;
	float weightSum = 0.0;
	[loop] for (uint i = 0; i < taps; i++)
	{
		float3 tap = ColorTap(place, i);
		float4 color = image.SampleLevel(LinearWrapSampler, tap.xy, mip);
		float weight = tap.z * (AlphaTested ? max(color.a, 1e-3) : 1.0);
		sum += weight * ColorManagement::SceneToLinear(TexelColor(color.rgb, linearInput, false));
		weightSum += weight;
	}
	return ColorManagement::LinearToScene(sum / weightSum);
}

#if !defined(LANDSCAPE)
// Mean glow of a sample. Except for True PBR, a texel's glow is multiplied by its colour, but a hit only knows the mean colour. The
// glow of bright texels therefore counts more, which makes that product right where only parts glow, like the panes of a window
float3 MeanGlow(uint place, bool linearInput)
{
	static const float MOST = 1024.0;  // Small parts can glow brightly
	uint taps = max(ColorTaps(GlowMap, place, MOST), ColorTaps(Diffuse, place, MOST));
	float glowMip, colorMip;
	if (!PickColorMip(GlowMap, place, taps, glowMip))
		return 0.0;
	bool colored = PickColorMip(Diffuse, place, taps, colorMip);
	float3 sum = 0.0, weightSum = 0.0;
	[loop] for (uint i = 0; i < taps; i++)
	{
		float3 tap = ColorTap(place, i), weight = tap.z;
		float4 color = colored ? Diffuse.SampleLevel(LinearWrapSampler, tap.xy, colorMip) : 1.0;
		if (AlphaTested)
			weight *= max(color.a, 1e-3);
		if (!Physical)
			weight *= max(ColorManagement::SceneToLinear(TexelColor(color.rgb, linearInput, false)), 1e-4);
		sum += weight * ColorManagement::SceneToLinear(TexelColor(GlowMap.SampleLevel(LinearWrapSampler, tap.xy, glowMip).rgb, linearInput, true));
		weightSum += weight;
	}
	return ColorManagement::LinearToScene(sum / weightSum);
}
#endif

// Mean normal of a sample, as the map stores it. Without a map straight up, or 0 in model space, where up is not known
float3 MeanNormal(Texture2D<float4> image, uint place)
{
	float mip;
	if (!PickMip(image, SampleArea(place), TapCount(place), mip))
		return ModelSpaceNormals ? 0.0 : float3(0.0, 0.0, 1.0);
	float3 sum = 0.0;
	[loop] for (uint i = 0; i < TapCount(place); i++)
	{
		float3 tap = Tap(place, i);
		float3 normal = image.SampleLevel(LinearWrapSampler, tap.xy, mip).xyz * 2.0 - 1.0;
		// Some maps only store two channels
		if (!ModelSpaceNormals)
			normal.z = sqrt(saturate(1.0 - dot(normal.xy, normal.xy)));
		sum += tap.z * normal;
	}
	return sum;
}

float3 NormalizeOr(float3 v, float3 other)
{
	float length2 = dot(v, v);
	return length2 > 1e-12 ? v / sqrt(length2) : other;
}

// Normals of the four samples in the frame of the triangle, so that they turn with it when it is posed
uint4 BakeTilts(RTGI::BvhTriangle triangle_, float3 vertexNormals[4], float3 mapped[4])
{
	static const float MOST_TILT = 0.9;  // Sine. Keeps every normal well in front of its triangle
	float3 face = normalize(cross(triangle_.e1, triangle_.e2)), along = normalize(triangle_.e1), across = cross(face, along);
	// Directions in which the texture coordinates grow
	float2 side1 = CornerUV[1] - CornerUV[0], side2 = CornerUV[2] - CornerUV[0];
	float turned = side1.x * side2.y - side1.y * side2.x < 0.0 ? -1.0 : 1.0;
	float3 right = (triangle_.e1 * side2.y - triangle_.e2 * side1.y) * turned, down = (triangle_.e2 * side1.x - triangle_.e1 * side2.x) * turned;
	float3 normals[4];
	uint place;
	[unroll] for (place = 0; place < 4; place++)
	{
		float3 up = NormalizeOr(vertexNormals[place], face);
		if (ModelSpaceNormals) {
			normals[place] = NormalizeOr(mapped[place].xzy, up);
		} else {
			float3 u = NormalizeOr(right - up * dot(up, right), 0.0), v = NormalizeOr(down - up * dot(up, down), 0.0);
			normals[place] = NormalizeOr(u * mapped[place].x + v * mapped[place].y + up * mapped[place].z, up);
		}
	}
	// Without vertex normals the winding may be reversed, so that the baked normal points to the back of the triangle.
	// Its tilt is then negated, as hits on back faces negate the whole normal
	float outside = dot(normals[CENTRE], face) < 0.0 ? -1.0 : 1.0;
	uint4 packed = 0;
	[unroll] for (place = 0; place < 4; place++)
	{
		float2 tilt = float2(dot(normals[place], along), dot(normals[place], across)) * outside;
		tilt *= min(1.0, MOST_TILT / max(length(tilt), 1e-6));
		uint2 q = uint2(int2(round(tilt * 127.0))) & 0xFF;
		packed[place] = q.x | q.y << 8;
	}
	return packed;
}

#if !defined(LANDSCAPE)
// Share of the triangle that passes the alpha test, per sample
float4 BakeCoverage()
{
	float mip;
	bool textured = PickMip(Diffuse, AreaInTexture(), CENTRE_SIDE * CENTRE_SIDE, mip);
	float4 passed = 0.0, weightSum = 0.0;
	[loop] for (uint i = 0; i < CENTRE_SIDE * CENTRE_SIDE; i++)
	{
		float3 corners = InTriangle(i, CENTRE_SIDE);
		float4 weights = RTGI::SampleWeights(corners.yz);
		float alpha = textured ? Diffuse.SampleLevel(LinearWrapSampler, MixUV(corners), mip).a : 1.0;
		if (UseVertexAlpha)
			alpha *= MixColor(corners).a;
		passed += alpha > AlphaThreshold ? weights : 0.0;
		weightSum += weights;
	}
	return passed / weightSum;
}

float4 SamplePalette(float2 place)
{
	float2 size;
	GlowMap.GetDimensions(size.x, size.y);
	return GlowMap.SampleLevel(LinearWrapSampler, clamp(place, 0.5 / size, 1.0 - 0.5 / size), 0);
}

// Linear light of an effect at one tap. Palettes are applied per tap: their gradients are so steep that looking up the mean
// would be far too dark
float3 EffectAt(float2 uv, float4 vertexColor, bool textured, float mip)
{
	float4 tint = float4(UseVertexColor ? vertexColor.rgb : 1.0, UseVertexAlpha ? vertexColor.a : 1.0);
	if (!textured)
		return ColorManagement::SceneToLinear(tint.rgb * tint.a);
	float4 color = Diffuse.SampleLevel(LinearWrapSampler, uv, mip);
	float alpha = UsePaletteAlpha ? SamplePalette(float2(color.a, PaletteAlphaRow * tint.a)).a : tint.a * (UseTextureAlpha ? color.a : 1.0);
	if (UsePaletteColor)
		color.rgb = SamplePalette(float2(color.g, PaletteRow * tint.r)).rgb;
	return ColorManagement::SceneToLinear(ColorManagement::TextureToWorking(color.rgb) * (UsePaletteColor ? 1.0 : ColorManagement::SRGBToWorking(tint.rgb)) * alpha);
}

// Light on one of the crossed planes that replace a billboard or particles, relative to its middle: dark at the
// corners. The mean over the plane is 1 / kPlanePeak of SceneTracker.cpp
float PlaneShape(uint place)
{
	if (place == CENTRE)
		return 1.5 / 2.25;
	return all(CornerUV[place] == 0.5) ? 1.0 : 0.0;
}

void BakeEffect(out float3 colors[4])
{
	static const uint SIDE = 16;
	uint POINT_SIDE = PointCount > 1 ? 8 : SIDE;
	float finer = UsePaletteColor || UsePaletteAlpha ? 2.0 : 0.0, mip;
	float4x3 sum = 0.0;
	float4 weightSum = 0.0;
	uint i;
	[branch] if (PointCount)
	{
		[loop] for (i = 0; i < PointCount * POINT_SIDE * POINT_SIDE; i++)
		{
			uint at = i / (POINT_SIDE * POINT_SIDE), tap = i % (POINT_SIDE * POINT_SIDE);
			float side = PointPlaces[at].z;
			bool textured = PickMip(Diffuse, side * side, POINT_SIDE * POINT_SIDE, mip);
			float2 offset = (float2(tap % POINT_SIDE, tap / POINT_SIDE) + 0.5) / POINT_SIDE - 0.5;
			sum[0] += EffectAt(PointPlaces[at].xy + offset * side, PointTints[at], textured, max(mip - finer, 0.0));
		}
		sum[1] = sum[2] = sum[3] = sum[0];
		weightSum = PointCount * POINT_SIDE * POINT_SIDE;
		[unroll] for (uint k = 0; k < 4; k++)
			sum[k] *= PlaneShape(k);
	}
	else
	{
		bool textured = PickMip(Diffuse, AreaInTexture(), SIDE * SIDE, mip);
		[loop] for (i = 0; i < SIDE * SIDE; i++)
		{
			float3 corners = InTriangle(i, SIDE);
			float4 weights = RTGI::SampleWeights(corners.yz);
			float3 light = EffectAt(MixUV(corners), MixColor(corners), textured, max(mip - finer, 0.0));
			[unroll] for (uint k = 0; k < 4; k++)
				sum[k] += weights[k] * light;
			weightSum += weights;
		}
	}
	[unroll] for (uint place = 0; place < 4; place++)
		colors[place] = ColorManagement::LinearToScene(sum[place] / weightSum[place]);
}
#endif

[numthreads(64, 1, 1)] void main(uint index : SV_DispatchThreadID) {
	if (index >= TriangleCount)
		return;
	RTGI::BvhTriangle triangle_ = RTGI::Triangles[FirstTriangle + index];
	uint3 corners = uint3(triangle_.vertices01 & 0xFFFF, triangle_.vertices01 >> 16, triangle_.vertex2);
	float3 vertexNormals[4], colors[4], mapped[4];
	uint place;
	[unroll] for (place = 0; place < 3; place++)
	{
		BakeVertex vertex = Vertices[FirstVertex + corners[place]];
		CornerUV[place] = VertexUV(vertex);
		VertexColor[place] = UnpackUnorm4(vertex.color);
		vertexNormals[place] = vertex.normal ? UnpackUnorm4(vertex.normal).xyz * 2.0 - 1.0 : 0.0;
	}
	VertexColor[CENTRE] = MixColor(1.0 / 3.0);
	vertexNormals[CENTRE] = vertexNormals[0] + vertexNormals[1] + vertexNormals[2];
	float4 coverage = 1.0;

#if defined(LANDSCAPE)
	float layers[4][6];
	[unroll] for (place = 0; place < 3; place++)
	{
		uint2 land = Vertices[FirstVertex + corners[place]].landWeights;
		float4 weights0 = UnpackUnorm4(land.x), weights1 = UnpackUnorm4(land.y);
		layers[place][0] = weights0.x;
		layers[place][1] = weights0.y;
		layers[place][2] = weights0.z;
		layers[place][3] = weights0.w;
		layers[place][4] = weights1.x;
		layers[place][5] = weights1.y;
	}
	uint i;
	[unroll] for (i = 0; i < 6; i++)
		layers[CENTRE][i] = (layers[0][i] + layers[1][i] + layers[2][i]) / 3.0;
	[unroll] for (place = 0; place < 4; place++)
	{
		colors[place] = mapped[place] = 0.0;
	}
	float weightSum[4] = { 0.0, 0.0, 0.0, 0.0 };
	[unroll] for (i = 0; i < 6; i++)
	{
		[loop] for (place = 0; place < 4; place++)
		{
			// The first layer stands in where a vertex has no weights
			float weight = layers[place][i] + (i == 0 ? 1e-4 : 0.0);
			[branch] if (i < TextureCount && weight > 0.0)
			{
				colors[place] += weight * MeanColor(Diffuse[i], place, LinearTextures >> i & 1);
				mapped[place] += weight * MeanNormal(NormalMap[i], place);
				weightSum[place] += weight;
			}
		}
	}
	[unroll] for (place = 0; place < 4; place++)
	{
		colors[place] /= max(weightSum[place], 1e-6);
		// Vertex colours tint the terrain but do not darken it, except for True PBR
		float3 tint = VertexColor[place].rgb;
		if (!Physical)
			tint /= max(max(tint.r, max(tint.g, tint.b)), 1.0 / 255.0);
		if (UseVertexColor)
			colors[place] *= VertexTint(tint);
	}
#else
	[branch] if (Effect)
	{
		BakeEffect(colors);
		[unroll] for (place = 0; place < 4; place++)
			mapped[place] = float3(0.0, 0.0, 1.0);
	}
	else
	{
		uint glow[4] = { 0, 0, 0, 0 };
		[loop] for (place = 0; place < 4; place++)
		{
			colors[place] = MeanColor(Diffuse, place, LinearTextures & 1);
			mapped[place] = MeanNormal(NormalMap, place);
			if (UseVertexColor)
				colors[place] *= VertexTint(VertexColor[place].rgb);
			[branch] if (FirstGlow)
				glow[place] = RTGI::PackColor(MeanGlow(place, LinearTextures & 1) * (Physical && UseVertexColor ? VertexTint(VertexColor[place].rgb) : 1.0));
		}
		if (FirstGlow)
			SamplesRW[FirstGlow + index] = uint4(glow[0], glow[1], glow[2], glow[3]);
		if (AlphaTested)
			coverage = BakeCoverage();
	}
#endif

	uint4 packed, surface = BakeTilts(triangle_, vertexNormals, mapped);
	[unroll] for (place = 0; place < 4; place++)
	{
		packed[place] = RTGI::PackColor(colors[place]) | uint(coverage[place] * 255.0 + 0.5) << 24;
		surface[place] |= uint((UseVertexColor ? VertexColor[place].a : 1.0) * 255.0 + 0.5) << 16;
	}
	SamplesRW[FirstSample + 2 * index] = packed;
	SamplesRW[FirstSample + 2 * index + 1] = surface;
}
