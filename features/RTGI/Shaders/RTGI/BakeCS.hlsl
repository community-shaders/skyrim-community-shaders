#include "Common/ColorManagement.hlsli"
#include "Common/PBRMath.hlsli"
#include "RTGI/Bvh.hlsli"

// Bakes a material to the corners of the triangles, so that hits need no texture reads. See RTGI::Samples for the layout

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
	float PaletteRow;        // Material's factor for the palette row of the colour
	float PaletteAlphaRow;   // And of the alpha
	uint LinearTextures;     // One bit per layer: it stores linear colours, as the textures of True PBR do
	uint PointCount;         // For billboards and particles: sample points on the original mesh, whose mean light each plane gets. 0 for others
	uint Physical;           // A True PBR material
	uint Tint;               // Colour, and in the top 8 bits one of the TINT_ kinds
	float ColorScale;        // Base colour multiplier of Advanced Skin
	uint CurvedAlpha;        // Linear Lighting raises the opacity of the effect to a power, see Effect.hlsl
	float4 UVTransform;      // The material's scale in xy and offset in zw. UVDensity and PointPlaces contain it
	float4 PointPlaces[16];  // Texture coordinates of the points. z: side of the square a point represents
	float4 PointTints[16];
};

static const uint TINT_HAIR = 1, TINT_SKIN = 2, TINT_FACE = 3;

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
Texture2D<float4> GlowMap : register(t6);  // The palette for effects, the tint for faces
Texture2D<float4> FaceDetail : register(t7);
Texture2D<float4> NormalMap : register(t11);
#endif
RWStructuredBuffer<uint3> SamplesRW : register(u0);
SamplerState LinearWrapSampler : register(s0);

static float2 CornerUV[3];
static float4 VertexColor[3];

float4 UnpackUnorm4(uint v)
{
	return RTGI::Bytes(v) / 255.0;
}

float2 VertexUV(BakeVertex vertex)
{
	float2 uv = f16tof32(uint2(vertex.uv & 0xFFFF, vertex.uv >> 16));
	return (abs(uv) < 65504.0 ? uv : 0.0) * UVTransform.xy + UVTransform.zw;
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

// Colours and normals of a corner average a square around it, so that the triangles around a vertex agree. A mesh has about two
// triangles per vertex, and the square is as large as two of its mean ones: together, those of all vertices cover the texture once
static const uint SIDE = 6, TAPS = SIDE * SIDE;

float2 Tap(uint place, uint i)
{
	float2 offset = (float2(i % SIDE, i / SIDE) + 0.5) / SIDE - 0.5;
	return CornerUV[place] + offset * UVDensity;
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

// The game's mips are averaged in sRGB, not in linear light. That darkens textures with strong contrasts and shifts their colour, the more
// the coarser the mip is. Colours therefore get more taps on large triangles, and mips much finer than the gaps between the taps
uint ColorTaps(Texture2D<float4> image, float area, float most = 256.0)
{
#if defined(LANDSCAPE)
	return TAPS;  // Six layers of soft contrast, on many triangles
#else
	static const float TEXELS = 64.0;
	float2 size;
	image.GetDimensions(size.x, size.y);
	return uint(clamp(area * size.x * size.y / TEXELS, float(TAPS), most));
#endif
}

// False without a texture
bool PickColorMip(Texture2D<float4> image, float area, uint taps, out float mip)
{
	bool found = PickMip(image, area, taps, mip);
#if !defined(LANDSCAPE)
	static const float HARMLESS = 1.0, FINER = 4.0;
	mip = max(min(mip, HARMLESS), mip - FINER);
#endif
	return found;
}

// Places in a square for any number of taps. They have no pattern that could match one of the texture
float2 Scatter(uint i)
{
	static const float2 STEP = float2(0.7548776662, 0.5698402910);
	return frac(0.5 + float(i + 1) * STEP);
}

float2 ColorTap(uint place, uint i)
{
#if defined(LANDSCAPE)
	return Tap(place, i);
#else
	return CornerUV[place] + (Scatter(i) - 0.5) * UVDensity;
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

#if !defined(LANDSCAPE)
// Mirrors GetFacegenBaseColor and GetFacegenRGBTintBaseColor in Lighting.hlsl
float3 TintSkin(float3 color, float2 uv, float area, uint taps)
{
	uint kind = Tint >> 24;
	float3 tint = UnpackUnorm4(Tint).rgb, detail = float3(1.01171875, 0.99609375, 1.01171875);
	[branch] if (kind == TINT_FACE)
	{
		float mip;
		tint = PickMip(GlowMap, area, taps, mip) ? GlowMap.SampleLevel(LinearWrapSampler, uv, mip).rgb : 0.5;
		if (PickMip(FaceDetail, area, taps, mip))
			detail = 3.984375 * (float3(0.00392156886, 0.0, 0.00392156886) + FaceDetail.SampleLevel(LinearWrapSampler, uv, mip).rgb);
	}
	tint *= color * 2.0;
	return kind == TINT_SKIN || kind == TINT_FACE ? saturate((color * color + tint - tint * color) * detail) : color;
}

// Mirrors the hair colour of Lighting.hlsl, with and without Hair Specular
float3 TintHair(float3 color, float3 vertexColor)
{
	float3 tint = UnpackUnorm4(Tint).rgb;
#	if defined(CS_HAIR)
	static const float USUAL_MULT = 1.5;  // Default of BaseColorMult, which makes up for the darker lobes of Hair Specular
	// Black marks accessories, which take neither colour
	float tinted = step(4.5 / 255.0, max(vertexColor.r, max(vertexColor.g, vertexColor.b)));
	color *= ColorManagement::SRGBToWorking(lerp(1.0, tint, tinted)) * ColorManagement::SRGBToWorking(lerp(1.0, vertexColor, tinted));
	if (SharedData::hairSpecularSettings.Enabled)
		color = Color::Saturation(color, SharedData::hairSpecularSettings.HairSaturation) * SharedData::hairSpecularSettings.BaseColorMult / USUAL_MULT;
	return color;
#	else
	return color * ColorManagement::SRGBToWorking(lerp(1.0, tint, vertexColor.g));
#	endif
}
#endif

// Mean colour of a corner, averaged in linear space. Transparent texels of alpha tested textures are ignored
float3 MeanColor(Texture2D<float4> image, uint place, bool linearInput)
{
	float area = UVDensity * UVDensity, mip;
	uint taps = ColorTaps(image, area);
	if (!PickColorMip(image, area, taps, mip))
		return 0.5;
	float3 sum = 0.0;
	float weightSum = 0.0;
	[loop] for (uint i = 0; i < taps; i++)
	{
		float2 uv = ColorTap(place, i);
		float4 color = image.SampleLevel(LinearWrapSampler, uv, mip);
#if !defined(LANDSCAPE)
		color.rgb = TintSkin(color.rgb, uv, area, taps);
#endif
		float weight = AlphaTested ? max(color.a, 1e-3) : 1.0;
		sum += weight * ColorManagement::SceneToLinear(TexelColor(color.rgb, linearInput, false));
		weightSum += weight;
	}
	return ColorManagement::LinearToScene(sum / weightSum);
}

#if !defined(LANDSCAPE)
// Glow of the corners: means over the triangle with the weights they are blended with, so that it gives off the right amount of light.
// Except for True PBR, a texel's glow is multiplied by its colour, but a hit only knows the mean colour. The glow of bright texels
// therefore counts more, which makes that product right where only parts glow, like the panes of a window
void BakeGlow(bool linearInput, out float3 glow[3])
{
	static const float MOST = 1024.0;  // Small parts can glow brightly
	float area = AreaInTexture(), glowMip, colorMip;
	uint taps = max(ColorTaps(GlowMap, area, MOST), ColorTaps(Diffuse, area, MOST)), place;
	bool glows = PickColorMip(GlowMap, area, taps, glowMip), colored = PickColorMip(Diffuse, area, taps, colorMip);
	float3 sum[3], weightSum[3];
	[unroll] for (place = 0; place < 3; place++)
		sum[place] = weightSum[place] = 0.0;
	[loop] for (uint i = 0; glows && i < taps; i++)
	{
		float2 at = Scatter(i);
		if (at.x + at.y > 1.0)
			at = 1.0 - at;
		float3 corners = RTGI::CornerWeights(at), counts = 1.0;
		float2 uv = MixUV(corners);
		float4 color = colored ? Diffuse.SampleLevel(LinearWrapSampler, uv, colorMip) : 1.0;
		if (AlphaTested)
			counts *= max(color.a, 1e-3);
		if (!Physical)
			counts *= max(ColorManagement::SceneToLinear(TexelColor(color.rgb, linearInput, false)), 1e-4);
		float3 light = ColorManagement::SceneToLinear(TexelColor(GlowMap.SampleLevel(LinearWrapSampler, uv, glowMip).rgb, linearInput, true));
		[unroll] for (place = 0; place < 3; place++)
		{
			sum[place] += corners[place] * counts * light;
			weightSum[place] += corners[place] * counts;
		}
	}
	[unroll] for (place = 0; place < 3; place++)
		glow[place] = ColorManagement::LinearToScene(sum[place] / max(weightSum[place], 1e-9));
}
#endif

// Mean normal of a corner, as the map stores it. Without a map straight up, or 0 in model space, where up is not known
float3 MeanNormal(Texture2D<float4> image, uint place)
{
	float mip;
	if (!PickMip(image, UVDensity * UVDensity, TAPS, mip))
		return ModelSpaceNormals ? 0.0 : float3(0.0, 0.0, 1.0);
	float3 sum = 0.0;
	[loop] for (uint i = 0; i < TAPS; i++)
	{
		float3 normal = image.SampleLevel(LinearWrapSampler, Tap(place, i), mip).xyz * 2.0 - 1.0;
		// Some maps only store two channels
		if (!ModelSpaceNormals)
			normal.z = sqrt(saturate(1.0 - dot(normal.xy, normal.xy)));
		sum += normal;
	}
	return sum;
}

float3 NormalizeOr(float3 v, float3 other)
{
	float length2 = dot(v, v);
	return length2 > 1e-12 ? v / sqrt(length2) : other;
}

// Normals of the corners in the frame of the triangle, so that they turn with it when it is posed
uint3 BakeTilts(RTGI::BvhTriangle triangle_, float3 vertexNormals[3], float3 mapped[3])
{
	static const float MOST_TILT = 0.9;  // Sine. Keeps every normal well in front of its triangle
	float3 face = normalize(cross(triangle_.e1, triangle_.e2)), along = normalize(triangle_.e1), across = cross(face, along);
	// Directions in which the texture coordinates grow
	float2 side1 = CornerUV[1] - CornerUV[0], side2 = CornerUV[2] - CornerUV[0];
	float turned = side1.x * side2.y - side1.y * side2.x < 0.0 ? -1.0 : 1.0;
	float3 right = (triangle_.e1 * side2.y - triangle_.e2 * side1.y) * turned, down = (triangle_.e2 * side1.x - triangle_.e1 * side2.x) * turned;
	float3 normals[3];
	uint place;
	[unroll] for (place = 0; place < 3; place++)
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
	float outside = dot(normals[0] + normals[1] + normals[2], face) < 0.0 ? -1.0 : 1.0;
	uint3 packed = 0;
	[unroll] for (place = 0; place < 3; place++)
	{
		float2 tilt = float2(dot(normals[place], along), dot(normals[place], across)) * outside;
		tilt *= min(1.0, MOST_TILT / max(length(tilt), 1e-6));
		uint2 q = uint2(int2(round(tilt * 127.0))) & 0xFF;
		packed[place] = q.x | q.y << 8;
	}
	return packed;
}

#if !defined(LANDSCAPE)
// Share of the triangle that passes the alpha test, for each corner
float3 BakeCoverage()
{
	static const uint ACROSS = 8;
	float mip;
	bool textured = PickMip(Diffuse, AreaInTexture(), ACROSS * ACROSS, mip);
	float3 passed = 0.0, weightSum = 0.0;
	[loop] for (uint i = 0; i < ACROSS * ACROSS; i++)
	{
		float3 corners = InTriangle(i, ACROSS);
		float alpha = textured ? Diffuse.SampleLevel(LinearWrapSampler, MixUV(corners), mip).a : 1.0;
		if (UseVertexAlpha)
			alpha *= MixColor(corners).a;
		passed += alpha > AlphaThreshold ? corners : 0.0;
		weightSum += corners;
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
	float power = CurvedAlpha ? TransferFunctions::GAME_GAMMA : 1.0;
	if (!textured)
		return ColorManagement::SceneToLinear(ColorManagement::SRGBToWorking(tint.rgb) * pow(saturate(tint.a), power));
	float4 color = Diffuse.SampleLevel(LinearWrapSampler, uv, mip);
	float alpha = UsePaletteAlpha ? SamplePalette(float2(color.a, PaletteAlphaRow * tint.a)).a : tint.a * (UseTextureAlpha ? color.a : 1.0);
	if (UsePaletteColor)
		color.rgb = SamplePalette(float2(color.g, PaletteRow * tint.r)).rgb;
	return ColorManagement::SceneToLinear(ColorManagement::TextureToWorking(color.rgb) * (UsePaletteColor ? 1.0 : ColorManagement::SRGBToWorking(tint.rgb)) * pow(saturate(alpha), power));
}

// Light on one of the crossed planes that replace a billboard or particles, relative to its middle: dark at the
// corners. PlanePeak() in SceneTracker.cpp makes up for that
float PlaneShape(uint place)
{
	return all(CornerUV[place] == 0.5) ? 1.0 : 0.0;
}

void BakeEffect(out float3 colors[3])
{
	static const uint ACROSS = 16;
	uint pointSide = PointCount > 1 ? 8 : ACROSS;
	float finer = UsePaletteColor || UsePaletteAlpha ? 2.0 : 0.0, mip;
	float3x3 sum = 0.0;
	float3 weightSum = 0.0;
	uint i;
	[branch] if (PointCount)
	{
		[loop] for (i = 0; i < PointCount * pointSide * pointSide; i++)
		{
			uint at = i / (pointSide * pointSide), tap = i % (pointSide * pointSide);
			float side = PointPlaces[at].z;
			bool textured = PickMip(Diffuse, side * side, pointSide * pointSide, mip);
			float2 offset = (float2(tap % pointSide, tap / pointSide) + 0.5) / pointSide - 0.5;
			sum[0] += EffectAt(PointPlaces[at].xy + offset * side, PointTints[at], textured, max(mip - finer, 0.0));
		}
		sum[1] = sum[2] = sum[0];
		weightSum = PointCount * pointSide * pointSide;
		[unroll] for (uint k = 0; k < 3; k++)
			sum[k] *= PlaneShape(k);
	}
	else
	{
		bool textured = PickMip(Diffuse, AreaInTexture(), ACROSS * ACROSS, mip);
		[loop] for (i = 0; i < ACROSS * ACROSS; i++)
		{
			float3 corners = InTriangle(i, ACROSS);
			float3 light = EffectAt(MixUV(corners), MixColor(corners), textured, max(mip - finer, 0.0));
			[unroll] for (uint k = 0; k < 3; k++)
				sum[k] += corners[k] * light;
			weightSum += corners;
		}
	}
	[unroll] for (uint place = 0; place < 3; place++)
		colors[place] = ColorManagement::LinearToScene(sum[place] / weightSum[place]);
}
#endif

[numthreads(64, 1, 1)] void main(uint index : SV_DispatchThreadID) {
	if (index >= TriangleCount)
		return;
	RTGI::BvhTriangle triangle_ = RTGI::Triangles[FirstTriangle + index];
	uint3 corners = uint3(triangle_.vertices01 & 0xFFFF, triangle_.vertices01 >> 16, triangle_.vertex2);
	float3 vertexNormals[3], colors[3], mapped[3];
	uint place;
	[unroll] for (place = 0; place < 3; place++)
	{
		BakeVertex vertex = Vertices[FirstVertex + corners[place]];
		CornerUV[place] = VertexUV(vertex);
		VertexColor[place] = UnpackUnorm4(vertex.color);
		vertexNormals[place] = vertex.normal ? UnpackUnorm4(vertex.normal).xyz * 2.0 - 1.0 : 0.0;
	}
	float3 coverage = 1.0;

#if defined(LANDSCAPE)
	float layers[3][6];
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
	[unroll] for (place = 0; place < 3; place++)
	{
		colors[place] = mapped[place] = 0.0;
	}
	float weightSum[3] = { 0.0, 0.0, 0.0 };
	[unroll] for (i = 0; i < 6; i++)
	{
		[loop] for (place = 0; place < 3; place++)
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
	[unroll] for (place = 0; place < 3; place++)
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
		[unroll] for (place = 0; place < 3; place++)
			mapped[place] = float3(0.0, 0.0, 1.0);
	}
	else
	{
		[loop] for (place = 0; place < 3; place++)
		{
			colors[place] = MeanColor(Diffuse, place, LinearTextures & 1) * ColorScale;
			mapped[place] = MeanNormal(NormalMap, place);
			if (Tint >> 24 == TINT_HAIR)
				colors[place] = TintHair(colors[place], UseVertexColor ? VertexColor[place].rgb : 1.0);
			else if (UseVertexColor)
				colors[place] *= VertexTint(VertexColor[place].rgb);
		}
		[branch] if (FirstGlow)
		{
			float3 glow[3];
			BakeGlow(LinearTextures & 1, glow);
			uint3 packedGlow;
			[unroll] for (place = 0; place < 3; place++)
				packedGlow[place] = RTGI::PackColor(glow[place] * (Physical && UseVertexColor ? VertexTint(VertexColor[place].rgb) : 1.0));
			SamplesRW[FirstGlow + index] = packedGlow;
		}
		if (AlphaTested)
			coverage = BakeCoverage();
	}
#endif

	uint3 packed, surface = BakeTilts(triangle_, vertexNormals, mapped);
	[unroll] for (place = 0; place < 3; place++)
	{
		packed[place] = RTGI::PackColor(colors[place]) | uint(coverage[place] * 255.0 + 0.5) << 24;
		surface[place] |= uint((UseVertexColor ? VertexColor[place].a : 1.0) * 255.0 + 0.5) << 16;
	}
	SamplesRW[FirstSample + 2 * index] = packed;
	SamplesRW[FirstSample + 2 * index + 1] = surface;
}
