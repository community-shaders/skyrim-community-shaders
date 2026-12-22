#ifndef __PERMUTATION_DEPENDENCY_HLSL__
#define __PERMUTATION_DEPENDENCY_HLSL__

#include "Common/NamespacedCBuffer.hlsli"

namespace Permutation
{

	namespace SkyTechnique
	{
		static const uint SunOcclude = 0;
		static const uint SunGlare = 1;
		static const uint MoonAndStarsMask = 2;
		static const uint Stars = 3;
		static const uint Clouds = 4;
		static const uint CloudsLerp = 5;
		static const uint CloudsFade = 6;
		static const uint Texture = 7;
		static const uint Sky = 8;
	}

	namespace LightingTechnique
	{
		static const uint Glowmap = 2;
		static const uint TreeAnim = 12;
		static const uint MTLandLODBlend = 19;
	}

	namespace LightingFlags
	{
		static const uint VertexColor = (1 << 0);
		static const uint Skinned = (1 << 1);
		static const uint ModelSpaceNormals = (1 << 2);
		// Flags 3 to 8 are unused by vanilla; Community Shaders uses 3 to 5 (TruePbr, Deferred, LandscapeSeams)
		static const uint LandscapeSeams = (1 << 5);  // Pixel lookup strips it, so it reaches the shader at runtime
		static const uint Specular = (1 << 9);
		static const uint SoftLighting = (1 << 10);
		static const uint RimLighting = (1 << 11);
		static const uint BackLighting = (1 << 12);
		static const uint ShadowDir = (1 << 13);
		static const uint DefShadow = (1 << 14);
		static const uint ProjectedUV = (1 << 15);
		static const uint DepthWriteDecals = (1 << 15);  // (HAIR technique only)
		static const uint AnisoLighting = (1 << 16);
		static const uint AmbientSpecular = (1 << 17);
		static const uint WorldMap = (1 << 18);
		static const uint BaseObjectIsSnow = (1 << 19);
		static const uint DoAlphaTest = (1 << 20);
		static const uint Snow = (1 << 21);
		static const uint CharacterLight = (1 << 22);
		static const uint AdditionalAlphaMask = (1 << 23);
	}

	namespace WaterFlags
	{
		static const uint NormalTexCoord = (1 << 1);
		static const uint Reflections = (1 << 2);
		static const uint Refractions = (1 << 3);
		static const uint Depth = (1 << 4);
		static const uint Interior = (1 << 5);
		static const uint Wading = (1 << 6);
		static const uint VertexAlphaDepth = (1 << 7);
		static const uint Cubemap = (1 << 8);
		static const uint Flowmap = (1 << 9);
		static const uint BlendNormals = (1 << 10);
	}

	namespace EffectFlags
	{
		static const uint GrayscaleToColor = (1 << 19);
		static const uint GrayscaleToAlpha = (1 << 20);
		static const uint IgnoreTexAlpha = (1 << 21);
		static const uint SkyObject = (1 << 24);
	}

	namespace ExtraFlags
	{
		static const uint InWorld = (1 << 0);
		static const uint InReflection = (1 << 1);
		static const uint IsBeastRace = (1 << 2);
		static const uint GrassSphereNormal = (1 << 3);
		static const uint IsSun = (1 << 4);
		static const uint SuppressExternalEmittance = (1 << 5);
		static const uint AdditiveLighting = (1 << 6);
		static const uint IsEye = (1 << 7);
		static const uint SourceAlphaBlend = (1 << 8);
		static const uint NoSkyScattering = (1 << 9);
		static const uint IsAurora = (1 << 10);
		static const uint IsMoon = (1 << 11);
		static const uint IsSecunda = (1 << 14);
		static const uint ProjectedTextureIsSRGB = (1 << 12);
		static const uint GrassPBR = (1 << 13);
		static const uint WaterFlowmapAtlas = (1 << 15);
		static const uint HairNormalFlow = (1 << 16);
	}

	namespace ExtraFeatureFlags
	{
		static const int THLand0HasDisplacement = (1 << 0);
		static const int THLand1HasDisplacement = (1 << 1);
		static const int THLand2HasDisplacement = (1 << 2);
		static const int THLand3HasDisplacement = (1 << 3);
		static const int THLand4HasDisplacement = (1 << 4);
		static const int THLand5HasDisplacement = (1 << 5);
		static const int THLandHasDisplacement = (1 << 9);
		static const int TVMeshVariation = (1 << 10);
		static const int TerrainNoBlend = (1 << 11);  // the mesh opts out of Terrain Blending
	}

#if defined(ORG_LATCHED_PERMUTATION)
	// An engine draw family's ORG build (Lighting.hlsl): the block is the draw's, latched with it. ORG_LATCHED_PERMUTATION names the
	// latch, which the shader declares before it includes this.
	static uint VertexShaderDescriptor = ORG_LATCHED_PERMUTATION.Descriptors.x;
	static uint PixelShaderDescriptor = ORG_LATCHED_PERMUTATION.Descriptors.y;
	static uint ExtraShaderDescriptor = ORG_LATCHED_PERMUTATION.Descriptors.z;
	static uint ExtraFeatureDescriptor = ORG_LATCHED_PERMUTATION.Descriptors.w;
	static float EffectRadius = ORG_LATCHED_PERMUTATION.EffectRadius;
	static uint BaseTextureIsWorking = ORG_LATCHED_PERMUTATION.BaseTextureIsWorking;
	static uint RenderToUI = ORG_LATCHED_PERMUTATION.RenderToUI;
	static float GrassCanopyHeight = 0;
	// The latch carries no height pyramid slices or window glow: slice 0 is the full-range pyramid, and the glow scale is 1.
	static uint4 HeightPyramidSlices = 0;
	static float MaterialEmissiveMultiplier = 1;
#elif defined(DCLF_PULLED_ROWS)
	// Drawcall Limit Fix's pulled Lighting stages (DCLF_PULLED_ROWS): the block is the draw's pipeline row's, which a plain draw
	// cannot bind per draw, so the stage's main assigns these from the row (Lighting.hlsl, DCLFPermutationStatics) before
	// anything reads them.
	static uint VertexShaderDescriptor;
	static uint PixelShaderDescriptor;
	static uint ExtraShaderDescriptor;
	static uint ExtraFeatureDescriptor;
	static float EffectRadius;
	// Zero for every pulled draw: a world material (not a render-target texture, LinearLighting's SetupGeometry), not the UI.
	static uint BaseTextureIsWorking;
	static uint RenderToUI;
	// The pipeline row carries no height pyramid slices or window glow: slice 0 is the full-range pyramid, and the glow scale is 1.
	static uint4 HeightPyramidSlices = 0;
	static float MaterialEmissiveMultiplier = 1;
#else
	ORG_SHARED_CBUFFER(PerShader, Permutation, 4)
	{
		uint NSCB(Permutation, VertexShaderDescriptor);
		uint NSCB(Permutation, PixelShaderDescriptor);
		uint NSCB(Permutation, ExtraShaderDescriptor);
		uint NSCB(Permutation, ExtraFeatureDescriptor);

		float NSCB(Permutation, EffectRadius);
		uint NSCB(Permutation, BaseTextureIsWorking);
		uint NSCB(Permutation, RenderToUI);
		float NSCB(Permutation, GrassCanopyHeight);  // Model-space height of the grass mesh being drawn

		// Extended Materials height pyramid slices of the draw's height sources, two 16-bit
		// slices per component (ExtendedMaterials::HeightPyramidSlice).
		uint4 NSCB(Permutation, HeightPyramidSlices);

		float NSCB(Permutation, MaterialEmissiveMultiplier);  // Interior Sun window glow scale for this lighting draw, 1 otherwise
		float3 NSCB(Permutation, PerShaderPadding);
	};
	ORG_SHARED_VIEW(Permutation)
	ORG_SHARED_ALIAS(Permutation, Permutation, uint, VertexShaderDescriptor)
	ORG_SHARED_ALIAS(Permutation, Permutation, uint, PixelShaderDescriptor)
	ORG_SHARED_ALIAS(Permutation, Permutation, uint, ExtraShaderDescriptor)
	ORG_SHARED_ALIAS(Permutation, Permutation, uint, ExtraFeatureDescriptor)
	ORG_SHARED_ALIAS(Permutation, Permutation, float, EffectRadius)
	ORG_SHARED_ALIAS(Permutation, Permutation, uint, BaseTextureIsWorking)
	ORG_SHARED_ALIAS(Permutation, Permutation, uint, RenderToUI)
	ORG_SHARED_ALIAS(Permutation, Permutation, float, GrassCanopyHeight)
	ORG_SHARED_ALIAS(Permutation, Permutation, uint4, HeightPyramidSlices)
	ORG_SHARED_ALIAS(Permutation, Permutation, float, MaterialEmissiveMultiplier)
#endif  // DCLF_PULLED_ROWS

}

// Scene encoding depends on the draw permutation, so it lives here.
#include "Common/PreExposure.hlsli"

namespace PreExposure
{
	// Reflection captures and menu models are lighting/UI data, not scene color.
	float3 EncodeScene(float3 value)
	{
		return !Permutation::RenderToUI && !(Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::InReflection) ? Encode(value) : value;
	}
}
#endif  // __PERMUTATION_DEPENDENCY_HLSL__
