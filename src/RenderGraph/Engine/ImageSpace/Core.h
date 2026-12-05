#pragma once

#include "Features/DrawcallLimitFix/Core/Gpu/GpuTextures.h"
#include "RenderGraph/AnchorPasses.h"
#include "RenderGraph/ComputeProgram.h"
#include "RenderGraph/Engine/Constants/EngineConstants.h"
#include "RenderGraph/Engine/Pipeline/Descriptions.h"
#include "RenderGraph/Frame/Declare.h"
#include "RenderGraph/Frame/ProgramSet.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/FrameStaging.h"
#include "RenderGraph/RasterProgram.h"
#include "RenderGraph/RunGate.h"
#include "Utils/Logging.h"

#include <Render/LatchBlock.h>
#include <RenderPasses/Base/TypedRenderGraphPass.h>

#include <array>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

namespace RenderGraph::Engine::ImageSpace
{
	using FrameAnchors::Anchor;
	namespace Constants = RenderGraph::Engine::Constants;
	namespace Pipeline = RenderGraph::Engine::Pipeline;
	using Effects = RE::ImageSpaceManager;

	// One gate entry per pass.
	inline constexpr std::uint32_t kGateEntries = 256;
	// ISAlphaBlend reads all sixteen PS slots.
	inline constexpr std::uint32_t kMaxSlots = 16;
	// GpuTextures' log tag for ImageSpace's imports.
	inline constexpr std::uint32_t kImageSpaceTag = ::DCLF::GpuTextures::Tag(::DCLF::GpuTextures::Source::FrameSlot, 0);

	/** @brief Bits on a ShapeKey input that name a depth SRV or a cubemap instead of a render target. */
	inline constexpr std::int32_t kDepthInput = 0x10000;
	inline constexpr std::int32_t kCubeInput = 0x20000;
	/** @brief Names outside the engine's target tables: the water flow map, and a source read by the latched heap index. */
	inline constexpr std::int32_t kFlowMapOutput = 0x40000;
	inline constexpr std::int32_t kLatchSourceInput = 0x80000;
	/** @brief One of the engine's default textures, by DefaultTextureOf's index. ISTemporalAA's t5 gets one when Upscaling turns vanilla TAA off. */
	inline constexpr std::int32_t kDefaultTextureInput = 0x1000000;  // above the mip bits (kMipShift)
	/** @brief HDR Display's float scene texture, the post chain's final target while HDR is on. */
	inline constexpr std::int32_t kHdrSceneOutput = 0x2000000;
	inline constexpr std::int32_t kKindBits = kDepthInput | kCubeInput | kFlowMapOutput | kLatchSourceInput | kDefaultTextureInput | kHdrSceneOutput;
	inline constexpr std::int32_t kInputIndexMask = 0xFFFF;
	/** @brief A render target that views one mip of another target's texture is named by that target plus mip + 1 in these bits. */
	inline constexpr std::int32_t kMipShift = 20;
	inline constexpr std::int32_t kMipBits = 0xF << kMipShift;
	inline constexpr std::uint32_t kMaxMip = 14;

	constexpr std::int32_t WithMip(std::int32_t a_target, std::uint32_t a_mip)
	{
		return a_target | static_cast<std::int32_t>((a_mip + 1) << kMipShift);
	}

	constexpr std::uint32_t IndexOfName(std::int32_t a_name) { return static_cast<std::uint32_t>(a_name & kInputIndexMask); }

	constexpr std::int32_t ImportOfName(std::int32_t a_name) { return a_name < 0 ? a_name : (a_name & ~kMipBits); }

	/** @brief The mip a name views, or AnchorPasses::kAllMips for the target's own view. */
	constexpr std::uint32_t MipOfName(std::int32_t a_name)
	{
		const auto bits = a_name < 0 ? 0u : static_cast<std::uint32_t>((a_name & kMipBits) >> kMipShift);
		return bits ? bits - 1 : AnchorPasses::kAllMips;
	}

	struct EffectInfo
	{
		Effects::ImageSpaceEffectEnum id;  // index in ImageSpaceManager::effects
		std::string_view effectName;
		const char* source;                // under Data/Shaders
		std::uint32_t slots;               // SRV count in the source's ORG resource list
		std::uint32_t reads;               // bit per texture slot the shader reads with these defines
		std::uint32_t samplers;            // read slots below this count have a sampler
		std::uint32_t cubes = 0;           // bit per slot CS binds the reflection cubemap to itself
		bool compute = false;              // UAVs from u0, constants at CS b0
		std::uint32_t targets = 1;         // render targets, or a dispatch's UAVs
		// SAO composite only. Adds s9 and the six feature resources CS headers read.
		bool features = false;
		// The effect keeps the viewport the previous effect left, so each shape implies the full-target one.
		bool keepsViewport = false;
		// Draws its own geometry, not the quad. Its vertex stage pulls it by device address from the latch.
		bool geometry = false;
		bool vertexStage = false;
		// The vertex shader writes POSITION, not SV_Position, so the engine's draw rasterizes nothing.
		// We apply the engine state and draw nothing.
		bool rastersNothing = false;
		// Bit per slot that holds a loaded texture, not an engine target. Read by the heap index in the draw's latch.
		std::uint32_t latched = 0;
	};

	// Read masks follow each source's code for the effect's defines.
	inline constexpr auto kEffects = std::to_array<EffectInfo>({
		{ Effects::ISHDRDownSample16, "ISHDRDownSample16", "ISHDR.hlsl", 3, 0b001, 3 },
		// Also drawn outside the HDR effect into kLDR_DOWNSAMPLE0.
		{ Effects::ISHDRDownSample4, "ISHDRDownSample4", "ISHDR.hlsl", 3, 0b001, 3, 0, false },
		{ Effects::ISHDRDownSample16Lum, "ISHDRDownSample16Lum", "ISHDR.hlsl", 3, 0b001, 3 },
		{ Effects::ISHDRDownSample4RGB2Lum, "ISHDRDownSample4RGB2Lum", "ISHDR.hlsl", 3, 0b001, 3 },
		{ Effects::ISHDRDownSample4LumClamp, "ISHDRDownSample4LumClamp", "ISHDR.hlsl", 3, 0b001, 3 },
		{ Effects::ISHDRDownSample16LumClamp, "ISHDRDownSample16LumClamp", "ISHDR.hlsl", 3, 0b001, 3 },
		{ Effects::ISHDRDownSample4LightAdapt, "ISHDRDownSample4LightAdapt", "ISHDR.hlsl", 3, 0b011, 3 },
		{ Effects::ISHDRDownSample16LightAdapt, "ISHDRDownSample16LightAdapt", "ISHDR.hlsl", 3, 0b011, 3 },
		{ Effects::ISBrightPassBlur3, "ISBrightPassBlur3", "ISBlur.hlsl", 2, 0b11, 2 },
		{ Effects::ISBrightPassBlur5, "ISBrightPassBlur5", "ISBlur.hlsl", 2, 0b11, 2 },
		{ Effects::ISBrightPassBlur7, "ISBrightPassBlur7", "ISBlur.hlsl", 2, 0b11, 2 },
		{ Effects::ISBrightPassBlur9, "ISBrightPassBlur9", "ISBlur.hlsl", 2, 0b11, 2 },
		{ Effects::ISBrightPassBlur11, "ISBrightPassBlur11", "ISBlur.hlsl", 2, 0b11, 2 },
		{ Effects::ISBrightPassBlur13, "ISBrightPassBlur13", "ISBlur.hlsl", 2, 0b11, 2 },
		{ Effects::ISBrightPassBlur15, "ISBrightPassBlur15", "ISBlur.hlsl", 2, 0b11, 2 },
		// Blur composites: t0 only, without BRIGHTPASS.
		{ Effects::ISBlur3, "ISBlur3", "ISBlur.hlsl", 2, 0b01, 2, 0, false },
		{ Effects::ISBlur5, "ISBlur5", "ISBlur.hlsl", 2, 0b01, 2, 0, false },
		{ Effects::ISBlur7, "ISBlur7", "ISBlur.hlsl", 2, 0b01, 2, 0, false },
		{ Effects::ISBlur9, "ISBlur9", "ISBlur.hlsl", 2, 0b01, 2, 0, false },
		{ Effects::ISBlur11, "ISBlur11", "ISBlur.hlsl", 2, 0b01, 2, 0, false },
		{ Effects::ISBlur13, "ISBlur13", "ISBlur.hlsl", 2, 0b01, 2, 0, false },
		{ Effects::ISBlur15, "ISBlur15", "ISBlur.hlsl", 2, 0b01, 2, 0, false },
		{ Effects::ISNonHDRBlur3, "ISNonHDRBlur3", "ISBlur.hlsl", 2, 0b01, 2, 0, false },
		{ Effects::ISNonHDRBlur5, "ISNonHDRBlur5", "ISBlur.hlsl", 2, 0b01, 2, 0, false },
		{ Effects::ISNonHDRBlur7, "ISNonHDRBlur7", "ISBlur.hlsl", 2, 0b01, 2, 0, false },
		{ Effects::ISNonHDRBlur9, "ISNonHDRBlur9", "ISBlur.hlsl", 2, 0b01, 2, 0, false },
		{ Effects::ISNonHDRBlur11, "ISNonHDRBlur11", "ISBlur.hlsl", 2, 0b01, 2, 0, false },
		{ Effects::ISNonHDRBlur13, "ISNonHDRBlur13", "ISBlur.hlsl", 2, 0b01, 2, 0, false },
		{ Effects::ISNonHDRBlur15, "ISNonHDRBlur15", "ISBlur.hlsl", 2, 0b01, 2, 0, false },
		// HDR tonemap: t0 bloom, t1 scene, t2 luminance. A passthrough with Post Processing on.
		{ Effects::ISHDRTonemapBlendCinematic, "ISHDRTonemapBlendCinematic", "ISHDR.hlsl", 3, 0b111, 3 },
		{ Effects::ISHDRTonemapBlendCinematicFade, "ISHDRTonemapBlendCinematicFade", "ISHDR.hlsl", 3, 0b111, 3 },
		{ Effects::ISCopy, "ISCopy", "ISCopy.hlsl", 1, 0b1, 1, 0, false },
		{ Effects::ISCopyDynamicFetchDisabled, "ISCopyDynamicFetchDisabled", "ISCopy.hlsl", 1, 0b1, 1, 0, false },
		{ Effects::ISCopyCustomViewport, "ISCopyCustomViewport", "ISCopy.hlsl", 1, 0b1, 1, 0, false },
		{ Effects::ISCopyGrayScale, "ISCopyGrayScale", "ISCopy.hlsl", 1, 0b1, 1, 0, false },
		// These copies change coordinates in the vertex shader. ISCopy.hlsl's ORG vertex stage does the same.
		{ Effects::ISCopyScaleBias, "ISCopyScaleBias", "ISCopy.hlsl", 1, 0b1, 1, 0, false, 1, false, false, false, true },
		{ Effects::ISCopyTextureMask, "ISCopyTextureMask", "ISCopy.hlsl", 1, 0b1, 1, 0, false, 1, false, false, false, true },
		// t0 image, t1 its blurred copy.
		{ Effects::ISDoubleVision, "ISDoubleVision", "ISDoubleVision.hlsl", 2, 0b11, 2, 0, false },
		// Water displacement simulation. The ripple makers draw one quad per ripple.
		{ Effects::ISWaterDisplacementClearSimulation, "ISWaterDisplacementClearSimulation", "ISWaterDisplacement.hlsl", 0, 0, 0 },
		{ Effects::ISWaterDisplacementTexOffset, "ISWaterDisplacementTexOffset", "ISWaterDisplacement.hlsl", 1, 0b1, 1 },
		{ Effects::ISWaterWadingHeightmap, "ISWaterWadingHeightmap", "ISWaterDisplacement.hlsl", 1, 0b1, 1 },
		{ Effects::ISWaterRainHeightmap, "ISWaterRainHeightmap", "ISWaterDisplacement.hlsl", 1, 0b1, 1 },
		{ Effects::ISWaterBlendHeightmaps, "ISWaterBlendHeightmaps", "ISWaterDisplacement.hlsl", 2, 0b11, 2 },
		{ Effects::ISWaterSmoothHeightmap, "ISWaterSmoothHeightmap", "ISWaterDisplacement.hlsl", 1, 0b1, 1 },
		{ Effects::ISWaterDisplacementNormals, "ISWaterDisplacementNormals", "ISWaterDisplacement.hlsl", 1, 0b1, 1 },
		{ Effects::ISWaterDisplacementWadingRipple, "ISWaterDisplacementWadingRipple", "ISWaterDisplacement.hlsl", 0, 0, 0, 0, false, 1, false,
			false, true },
		{ Effects::ISWaterDisplacementRainRipple, "ISWaterDisplacementRainRipple", "ISWaterDisplacement.hlsl", 0, 0, 0, 0, false, 1, false,
			false, true },
		{ Effects::ISCompositeVolumetricLighting, "ISCompositeVolumetricLighting", "ISCompositeLensFlareVolumetricLighting.hlsl", 2, 0b01, 2 },
		{ Effects::ISCompositeLensFlare, "ISCompositeLensFlare", "ISCompositeLensFlareVolumetricLighting.hlsl", 2, 0b10, 2 },
		{ Effects::ISCompositeLensFlareVolumetricLighting, "ISCompositeLensFlareVolumetricLighting", "ISCompositeLensFlareVolumetricLighting.hlsl", 2, 0b11, 2 },
		// Image-based lens flares: downsample with jitter compensation, blur, then the flares.
		{ Effects::ISDownsample, "ISDownsample", "ISDownsample.hlsl", 3, 0b111, 3, 0, false },
		{ Effects::ISBlur, "ISBlur", "ISBlur.hlsl", 2, 0b01, 2, 0, false },
		{ Effects::ISIBLensFlares, "ISIBLensFlares", "ISIBLensFlare.hlsl", 1, 0b1, 1, 0, false },
		// The compute downsamples. ISDownsampleCS is the image-based flares' first downsample, with jitter compensation (t1 last
		// frame's result, t2 motion vectors). ISDownsampleIgnoreBrightestCS is the SSR mask's at reflection divider 4, without it.
		{ Effects::ISDownsampleCS, "ISDownsampleCS", "ISDownsampleCS.hlsl", 3, 0b111, 3, 0, true },
		{ Effects::ISDownsampleIgnoreBrightestCS, "ISDownsampleIgnoreBrightestCS", "ISDownsampleCS.hlsl", 3, 0b001, 3, 0, true },
		// Lens flares (SE 100274, in RenderWorldPostProcess). The visibility pass reads depth and writes a texel per light into
		// kLENSFLAREVIS. Each sprite draws the engine's sprite quad: t0 is its loaded texture, read by heap index, t1 the visibility.
		{ Effects::ISLensFlareVisibility, "ISLensFlareVisibility", "LensFlare.hlsl", 1, 0b1, 1, 0, false },
		{ Effects::ISLensFlare, "ISLensFlare", "ISLensFlare.hlsl", 2, 0b11, 1, 0, false, 1, false, false, true, true, false, 0b01 },
		// t0 source, t1 indirect lighting.
		{ Effects::ISSILComposite, "ISSILComposite", "ISSILComposite.hlsl", 2, 0b11, 2 },
		// t0 depth, t1 normals, t2 motion vectors, t3 emissive, t4 accumulated indirect lighting.
		{ Effects::ISSILRawInd, "ISSILRawInd", "ISSILRawInd.hlsl", 5, 0b11111, 5 },
		{ Effects::ISSAOCameraZ, "ISSAOCameraZ", "ISSAOCameraZ.hlsl", 1, 0b1, 1 },
		{ Effects::ISMinify, "ISMinify", "ISSAOMinify.hlsl", 1, 0b1, 1 },
		{ Effects::ISMinifyContrast, "ISMinifyContrast", "ISSAOMinify.hlsl", 1, 0b1, 1 },
		{ Effects::ISSAORawAO, "ISSAORawAO", "ISSAORawAO.hlsl", 4, 0b1111, 4 },
		{ Effects::ISSAORawAONoTemporal, "ISSAORawAONoTemporal", "ISSAORawAO.hlsl", 4, 0b0011, 4 },
		{ Effects::ISSAOBlurH, "ISSAOBlurH", "ISSAOBlur.hlsl", 1, 0b1, 1 },
		{ Effects::ISSAOBlurV, "ISSAOBlurV", "ISSAOBlur.hlsl", 1, 0b1, 1 },
		// t0 source, t1 kSAO, t2 depth, t3 SSR mask, t4 snow specular alpha, t5 shadow mask, t6 reflections.
		// CS's IBL and fog headers also read their features' outputs.
		{ Effects::ISSAOCompositeSAO, "ISSAOCompositeSAO", "ISSAOComposite.hlsl", 7, 0b1111111, 7, 0, false, 1, true },
		{ Effects::ISSAOCompositeFog, "ISSAOCompositeFog", "ISSAOComposite.hlsl", 7, 0b1111111, 7, 0, false, 1, true },
		{ Effects::ISSAOCompositeSAOFog, "ISSAOCompositeSAOFog", "ISSAOComposite.hlsl", 7, 0b1111111, 7, 0, false, 1, true },
		// The compute SAO (Main::Draw, SE 100526 / AE 107252). Depth to the first three camera Z mips (u0 to u2), the raw AO from
		// t0 camera Z, t1 the other history and t2 motion vectors, then the two blur passes.
		{ Effects::ISSAOCameraZAndMipsCS, "ISSAOCameraZAndMipsCS", "ISSAOCameraZAndMipsCS.hlsl", 1, 0b1, 0, 0, true, 3 },
		{ Effects::ISSAORawAOCS, "ISSAORawAOCS", "ISSAORawAOCS.hlsl", 3, 0b111, 3, 0, true },
		{ Effects::ISSAOBlurHCS, "ISSAOBlurHCS", "ISSAOBlurCS.hlsl", 1, 0b1, 0, 0, true },
		{ Effects::ISSAOBlurVCS, "ISSAOBlurVCS", "ISSAOBlurCS.hlsl", 1, 0b1, 0, 0, true },
		// SSR: mask downsample, ray march (t4 is the cubemap CS binds), then the compute blur.
		{ Effects::ISDownsampleIgnoreBrightest, "ISDownsampleIgnoreBrightest", "ISDownsample.hlsl", 3, 0b001, 3 },
		{ Effects::ISReflectionsRayTracing, "ISReflectionsRayTracing", "ISReflectionsRayTracing.hlsl", 5, 0b11111, 4, 0b10000 },
		{ Effects::ISReflectionBlurHCS, "ISReflectionBlurHCS", "ISBlurCS.hlsl", 2, 0b01, 2, 0, true },
		{ Effects::ISReflectionBlurVCS, "ISReflectionBlurVCS", "ISBlurCS.hlsl", 2, 0b01, 2, 0, true },
		// End-of-frame chain. DoF: t0 image, t1 blurred, t2 depth, t3 average depth or t4 mask with MASKED.
		{ Effects::ISDepthOfField, "ISDepthOfField", "ISDepthOfField.hlsl", 5, 0b01111, 5, 0, false },
		{ Effects::ISDepthOfFieldFogged, "ISDepthOfFieldFogged", "ISDepthOfField.hlsl", 5, 0b01111, 5, 0, false },
		{ Effects::ISDepthOfFieldMaskedFogged, "ISDepthOfFieldMaskedFogged", "ISDepthOfField.hlsl", 5, 0b10111, 5, 0, false },
		{ Effects::ISDistantBlur, "ISDistantBlur", "ISDepthOfField.hlsl", 5, 0b01111, 5, 0, false, 1, false, true },
		{ Effects::ISDistantBlurFogged, "ISDistantBlurFogged", "ISDepthOfField.hlsl", 5, 0b01111, 5, 0, false, 1, false, true },
		{ Effects::ISDistantBlurMaskedFogged, "ISDistantBlurMaskedFogged", "ISDepthOfField.hlsl", 5, 0b10111, 5, 0, false, 1, false, true },
		{ Effects::ISRefraction, "ISRefraction", "ISRefraction.hlsl", 2, 0b11, 2, 0, false, 1, false, true },
		{ Effects::ISRadialBlur, "ISRadialBlur", "ISRadialBlur.hlsl", 1, 0b1, 1, 0, false },
		{ Effects::ISRadialBlurMedium, "ISRadialBlurMedium", "ISRadialBlur.hlsl", 1, 0b1, 1, 0, false },
		{ Effects::ISRadialBlurHigh, "ISRadialBlurHigh", "ISRadialBlur.hlsl", 1, 0b1, 1, 0, false },
		{ Effects::ISFXAA, "ISFXAA", "ISFXAA.hlsl", 1, 0b1, 1, 0, false },
		// World map depth blur. NoSkyBlur leaves the sky sharp.
		{ Effects::ISWorldMap, "ISWorldMap", "ISWorldMap.hlsl", 2, 0b11, 2, 0, false },
		{ Effects::ISWorldMapNoSkyBlur, "ISWorldMapNoSkyBlur", "ISWorldMap.hlsl", 2, 0b11, 2, 0, false },
		// Reads depth at t1 (DEPTH_THRESHOLD).
		{ Effects::ISDepthOfFieldBlurHCS, "ISDepthOfFieldBlurHCS", "ISBlurCS.hlsl", 2, 0b11, 2, 0, true },
		{ Effects::ISDepthOfFieldBlurVCS, "ISDepthOfFieldBlurVCS", "ISBlurCS.hlsl", 2, 0b11, 2, 0, true },
		{ Effects::ISParallaxMaskBlurHCS, "ISParallaxMaskBlurHCS", "ISBlurCS.hlsl", 2, 0b01, 2, 0, true },
		{ Effects::ISParallaxMaskBlurVCS, "ISParallaxMaskBlurVCS", "ISBlurCS.hlsl", 2, 0b01, 2, 0, true },
		// t0 to u0, no sampler. Main::RenderWaterEffects' flow copies read their source by heap index.
		{ Effects::ISCopySubRegionCS, "ISCopySubRegionCS", "ISCopySubRegionCS.hlsl", 1, 0b1, 0, 0, true },
		// t0 image, t1 water history, t2 motion vectors, t3 depth, t4 water mask. Writes kMAIN and the next history.
		{ Effects::ISWaterBlend, "ISWaterBlend", "ISWaterBlend.hlsl", 5, 0b11111, 5, 0, false, 2 },
		// Water.hlsl's UNDERWATERMASK form over the engine's own geometry.
		{ Effects::ISUnderwaterMask, "ISUnderwaterMask", "Water.hlsl", 0, 0, 0, 0, false, 1, false, false, true },
		// t0 image, t1 history, t2 motion vectors, t3 depth, t4 TAA mask, t5 alpha. Writes the image and the next history.
		{ Effects::ISTemporalAA, "ISTemporalAA", "ISTemporalAA.hlsl", 6, 0b111111, 6, 0, false, 2 },
		// Vanilla's UI form (ISTemporalAAForms.hlsli), in a menu's 3D scene: t0 the scene, t1 the UI history, t2 motion vectors,
		// t3 depth, t4 the mask ISSimpleColor wrote. Writes the image and the next UI history.
		{ Effects::ISTemporalAA_UI, "ISTemporalAA_UI", "ISTemporalAA.hlsl", 5, 0b11111, 5, 0, false, 2 },
		// Vanilla's water form, in the world TAA's place with bTAAWater: the world form's slots, then t5 the normals (water in z)
		// and t6 the water history. Writes the image, the next history and the next water history.
		{ Effects::ISTemporalAA_Water, "ISTemporalAA_Water", "ISTemporalAA.hlsl", 7, 0x7F, 7, 0, false, 3 },
		{ Effects::ISLocalMap, "ISLocalMap", "ISLocalMap.hlsl", 1, 0b1, 1, 0, false },
		// t0 depth, t1 snow diffuse, t2 snow alpha and specular.
		// t1 the snow's diffuse, t2 its alpha and specular.
		{ Effects::ISSnowSSS, "ISSnowSSS", "ISSnowSSS.hlsl", 3, 0b111, 3, 0, false },
		{ Effects::ISSimpleColor, "ISSimpleColor", "ISSimpleColor.hlsl", 0, 0, 0, 0, false },
		// Sixteen loaded tint masks, read by heap index from the latch.
		{ Effects::ISAlphaBlend, "ISAlphaBlend", "ISAlphaBlend.hlsl", 16, 0xFFFF, 16, 0, false, 1, false, false, false, false, false, 0xFFFF },
		// t0 blurred reflections, t1 water mask, t2 image.
		{ Effects::ISApplyReflections, "ISApplyReflections", "ISApplyReflections.hlsl", 3, 0b111, 3, 0, false },
		// The directional form reads all eight slots. The plain form has no light, the menu form no SAO or shadow mask.
		{ Effects::ISLightingComposite, "ISLightingComposite", "ISLightingComposite.hlsl", 8, 0xFF, 8, 0, false },
		{ Effects::ISLightingCompositeNoDirectionalLight, "ISLightingCompositeNoDirectionalLight", "ISLightingComposite.hlsl", 8, 0b10011111, 8, 0,
			false},
		{ Effects::ISLightingCompositeMenu, "ISLightingCompositeMenu", "ISLightingComposite.hlsl", 8, 0b01110111, 8, 0, false },
		{ Effects::ISUpsampleDynamicResolution, "ISUpsampleDynamicResolution", "ISUpsampleDynamicResolution.hlsl", 1, 0b1, 1, 0, false },
		{ Effects::ISMap, "ISMap", "ISMap.hlsl", 0, 0, 0, 0, false, 1, false, false, false, false, true },
		{ Effects::ISNoiseScrollAndBlend, "ISNoiseScrollAndBlend", "ISNoise.hlsl", 0, 0, 0, 0, false, 1, false, false, false, false, true },
		{ Effects::ISNoiseNormalmap, "ISNoiseNormalmap", "ISNoise.hlsl", 0, 0, 0, 0, false, 1, false, false, false, false, true },
	});

	/** @brief An engine blend state packed by value from its four blend-table fields. kNoBlend for a dispatch. */
	inline constexpr std::uint32_t kNoBlend = UINT32_MAX;

	constexpr std::uint32_t PackBlend(std::uint32_t a_mode, std::uint32_t a_alphaToCoverage, std::uint32_t a_writeMode, std::uint32_t a_extra)
	{
		return (a_mode & 0xFF) | (a_alphaToCoverage & 0xFF) << 8 | (a_writeMode & 0xFF) << 16 | (a_extra & 0xFF) << 24;
	}

	constexpr std::array<std::int32_t, kMaxSlots> NoInputs()
	{
		std::array<std::int32_t, kMaxSlots> inputs{};
		inputs.fill(-1);
		return inputs;
	}

	/** @brief What one pass is made for, by value. A compute shape's outputs are the targets behind its UAVs. */
	struct ShapeKey
	{
		std::uint32_t effect = 0;
		std::int32_t output = -1;
		std::int32_t output1 = -1;
		std::int32_t output2 = -1;  // a dispatch's third UAV
		std::array<std::int32_t, kMaxSlots> inputs = NoInputs();
		std::array<std::uint32_t, kMaxSlots> address{};
		std::array<std::uint32_t, kMaxSlots> filter{};
		std::uint32_t blend = kNoBlend;
		bool compute = false;
		// Viewport as float bits. Values within 1/64 of a pixel snap to it so dynamic resolution gives one shape.
		std::array<std::uint32_t, 6> viewport{};
		std::int32_t depth = -1;
		std::uint32_t depthMode = 0, stencilMode = 0, stencilRef = 0;
		bool scissored = false;
		std::array<std::int32_t, 4> scissor{};

		auto Tie() const
		{
			return std::tie(effect, output, output1, output2, inputs, address, filter, blend, compute, viewport, depth, depthMode, stencilMode, stencilRef, scissored, scissor);
		}
		bool operator<(const ShapeKey& a_other) const { return Tie() < a_other.Tie(); }
		bool operator==(const ShapeKey& a_other) const { return Tie() == a_other.Tie(); }
	};

	struct Spec
	{
		ShapeKey key;
		std::uint32_t entry = 0;  // also the latch region (entry * kLatchStride) and order key
		std::string name;
		FrameAnchors::Texture output;
		FrameAnchors::Texture output1;
		FrameAnchors::Texture output2;
		std::array<FrameAnchors::Texture, kMaxSlots> inputs;
		rhi::Format format = rhi::Format::Unknown;
		rhi::Format format1 = rhi::Format::Unknown;
		rhi::Format format2 = rhi::Format::Unknown;
		FrameAnchors::Texture depth;
		rhi::Format depthFormat = rhi::Format::Unknown;
		// The output's extent in this registration. A kept output's twin may hold the last version's until the revision adopts.
		std::uint32_t width = 0, height = 0;
		// The feature defines its program is built with, from its registration's key (kSsrPermutation), not the live settings.
		std::uint32_t permutation = 0;
		// A render-size step: the pass's render area is the whole output, and its vertex stage reads the viewport from the
		// latch (ConstantsAt::viewport), which the step's hook writes at each draw from the engine's ratios.
		bool latchViewport = false;
		// With latchViewport: the whole output while dynamic resolution is locked (StepArea::Dynamic).
		bool followsLock = false;
		// Its program, from the revision its build was made for (WantSpecProgram). Null when it has none.
		std::shared_ptr<const RasterProgram> raster;
		std::shared_ptr<const ComputeProgram> compute;
	};

	/** @brief Mirrors OrgEngineConstantsAt in Common/OrgEngineConstants.hlsli. */
	struct ConstantsAt
	{
		std::uint32_t srv = 0;  // PS b2, or a dispatch's CS b0
		std::uint32_t offset = 0;
		std::uint32_t frameSrv = 0;  // PS b12. Unused by a dispatch.
		std::uint32_t frameOffset = 0;
		std::uint32_t size = 0;  // rows past this read 0, as on D3D11
		std::uint32_t frameSize = 0;
		std::uint32_t source = UINT32_MAX;
		std::uint32_t padding = 0;
		// The draw's viewport in its render area, as fractions: scale x and y, then offset x and y. A pass made with the latch
		// viewport (Spec::latchViewport) draws its quad there, so a new ratio is a new value, not a new registration.
		std::array<float, 4> viewport{ 1.0f, 1.0f, 0.0f, 0.0f };
	};

	/** @brief Mirrors OrgEngineSourcesAt in Common/OrgEngineConstants.hlsli. */
	using SourcesAt = std::array<std::uint32_t, kMaxSlots>;

	inline constexpr std::uint32_t kLatchStride = static_cast<std::uint32_t>(sizeof(ConstantsAt) + sizeof(SourcesAt));

	/** @brief One entry's whole latch region, as words. */
	using LatchWords = std::array<std::uint32_t, kLatchStride / 4>;

	struct Pending
	{
		std::uint32_t entry = 0;
		ConstantsAt at;
		bool compute = false;
		std::array<std::uint32_t, 3> groups{};
		std::shared_ptr<const void> source;  // held until the run's GPU work retires
		std::uint32_t vertices = 3;
		std::optional<SourcesAt> sources;
		// Written into the entry's latch region in place of at and sources. The lens flare sprites use it (ChainSteps.cpp).
		std::optional<LatchWords> record;
		// False for an entry that only holds latch words another entry's pass reads. Its gate entry stays closed.
		bool open = true;
	};

	struct EffectScope
	{
		const RE::BSImagespaceShader* shader = nullptr;
		std::size_t effect = 0;
		bool covered = false;   // its draws are the graph's or refused, never vouched for
		bool eligible = false;
		bool drew = false;
		bool compute = false;
	};

	/** @brief One CS-stage ImageSpace client, with its own gate and latch. Its passes' specs are in each build's step table. */
	struct PostClient
	{
		const char* id = nullptr;
		std::shared_ptr<RunGate> gate;
		std::shared_ptr<org::LatchBlock> latch;
		std::vector<Pending> batch;
	};

	/** @brief Engine functions whose ImageSpace draws are batched. The batch runs at the scope's end at the latest. */
	enum class ScopeKind : std::uint32_t
	{
		Composites,   // 99024 / 105675
		HDR,          // 100465 / 107183
		SSAO,         // 100520 / 107245
		Reflections,  // 100428 / 107146
		Effect,
		FlowMap,
		Water,        // 31385 / 32176
		// The compute SAO (100526 / 107252), from Main::Draw after the world render.
		SaoCs,
		// A lens flare draw (SE 100274). Its batch stays open: the sprites share one pass, which opens once a run.
		LensFlare,
		Count
	};

	struct ImageSpaceState
	{
		bool installed = false;
		bool on = false;  // set by Setup, whose failures are fatal
		bool flushing = false;
		const void* drawShape = nullptr;
		std::uint32_t drawStart = 0, drawTriangles = 0;
		std::unordered_map<const void*, std::int32_t> effectOf;
		// Sources that latched draws read by heap index, held until the run's lease index runs again.
		// A stage's commit moves its staging run's list onto the run that submits it.
		RunSlots<std::vector<std::shared_ptr<const void>>> heldSources;
		std::map<std::pair<std::uint32_t, std::uint32_t>, org::OwnedDescriptorBinding> samplers;  // (address, filter)
		org::OwnedDescriptorBinding defaultSampler;  // D3D11's default sampler, for the SAO composite's s9
		// A 1x1x1 volume of (0, 0, 0, 1). The SAO composite reads it before the fog publishes its volumes, as D3D11 binds none then.
		winrt::com_ptr<ID3D11ShaderResourceView> noFogView;
		std::uint32_t noFogIndex = UINT32_MAX;
		std::shared_ptr<const void> noFogOwner;
		bool noFogTried = false;
		// Kept so a build still has the description when the engine's table entry is empty.
		std::map<std::uint32_t, D3D11_BLEND_DESC> blendDescs;
		std::map<std::uint32_t, D3D11_DEPTH_STENCIL_DESC> depthDescs;
		const ID3D11Texture2D* publishedFlowMap = nullptr;
		std::uint32_t scope = 0;
		std::uint32_t drawIndex = 0;
		std::uint32_t frame = UINT32_MAX;
		std::uint32_t scopeDepth = 0;
		std::optional<EffectScope> current;
		bool executed = false;
		// Innermost last.
		std::vector<const RE::BSImagespaceShader*> callShaders;
		std::string lastRefusal;
		// The engine has made its ImageSpace manager, effects and blend states. Until then each Begin raises the shape (RaiseShape).
		bool shapeMade = false;
		std::array<PostClient, 10> post{};
		// Between RenderSSAO's two calls, an own-scope copy-subregion call is the snow copy.
		bool snowWindow = false;
		std::vector<std::shared_ptr<const void>> postKeep;
		std::uint64_t taken = 0, refused = 0, batches = 0, lost = 0;
		// Refusals log at info, once per reason and effect.
		std::array<std::unique_ptr<Util::ReasonLog>, kEffects.size()> fallbacks;
	};

	ImageSpaceState& IS();

	/** @brief A covered effect's call CS does not take. Its quad draw is then a NoPass tap error and draws nothing (DrawTriShape). */
	void Refuse(std::string_view a_reason, std::size_t a_effect, std::string_view a_detail = {});

	std::string NameForLog(std::int32_t a_name);

	/**
	* @brief The engine's shader object of a covered effect, or null before the manager made it. The manager keeps an effect object
	* for the session once it made it, so the first one found is kept.
	*/
	const RE::BSImagespaceShader* ShaderOf(std::size_t a_effect);

	std::int32_t EffectOf(const RE::BSImagespaceShader* a_shader);

	std::int32_t EffectNamed(std::string_view a_name);

	/**
	* @brief The engine target an SRV reads, as an input name, or -1. A mip view target (a field view of one mip of another target)
	* is named by its source with the mip. The default textures are not targets and are matched by pointer.
	*/
	std::int32_t InputOfView(ID3D11ShaderResourceView* a_view);

	/** @brief The colour target a UAV writes, as an input name, or -1. For the log. */
	std::int32_t TargetOfUav(const ID3D11UnorderedAccessView* a_view);

	RE::BSGraphics::Texture* FlowMap();

	/** @brief The flow map the flow copies write, or null. Unified Water installs one without a UAV and removes the copies. */
	ID3D11Texture2D* FlowCopyTexture();

	/**
	* @brief Makes the water flow map at Setup, the way the engine does at the first cell with flowing water (SE 31234).
	* The engine only makes it while the slot is empty, so it then uses ours and the pass can name it at registration. Main thread.
	*/
	void MakeFlowMap();

	ID3D11Texture2D* FlowMapTexture();

	/** @brief Publishes the flow map's import with the view the water draws find at t8, so they read it by id. Main thread. */
	void PublishFlowMap();

	/** @brief The graph's import of a ShapeKey name. Any mip resolves to its texture. */
	FrameAnchors::Texture ImportOf(std::int32_t a_name);

	rhi::Format RtvFormatOf(std::int32_t a_name, const FrameAnchors::Texture& a_import);

	bool FlowCopyBound();

	/** @brief ISReflectionsRayTracing with ENABLESSR (Dynamic Cubemaps' EnabledSSR). The only feature define an effect's key carries. */
	inline constexpr std::uint32_t kSsrPermutation = 1;
	/** @brief A copy whose t0 is a loaded texture read by the heap index the latch holds (ORG_LOADED_SOURCE), such as the book's page. */
	inline constexpr std::uint32_t kLoadedSourcePermutation = 2;

	/** @brief The slots an effect's program reads by latched heap index: its own, and t0 for a loaded-source copy. */
	constexpr std::uint32_t LatchedSlots(std::size_t a_effect, std::uint32_t a_permutation)
	{
		return kEffects[a_effect].latched | ((a_permutation & kLoadedSourcePermutation) ? 1u : 0u);
	}

	bool BlendDescOf(std::uint32_t a_blend, D3D11_BLEND_DESC& a_out);

	/** @brief The most targets an effect writes: ISTemporalAA_Water's three. */
	inline constexpr std::uint32_t kMaxTargets = 3;

	/** @brief A cube slot CS binds with its own sampler does not count. */
	bool SlotRead(const Spec& a_spec, std::uint32_t a_slot);

	/** @brief One texel load per pixel, by target format: the post chain's capture (ChainSteps.cpp, CaptureProgram). */
	Frame::ProgramSet<rhi::Format, RasterProgram>& CapturePrograms();

	/** @brief What a step group's clients depend on, so a build that missed a program is made again once it is built. */
	Frame::Dependencies ProgramDependencies();

	/** @brief The revision a step group build reads its programs for. Set by StepGroup::For while it builds. Render thread. */
	const Frame::Inputs*& ProgramInputs();

	/** @brief Render thread. Set while a step group is built and one of its programs is not in its revision (StepGroup::For). */
	bool& SpecProgramsMissing();

	/**
	* @brief a_key's program in the revision a step group build reads. One the revision has not built is wanted for the next
	* revision, and the build is dropped (SpecProgramsMissing). Outside a build (WantMenuPrograms) it is only wanted, so it
	* builds ahead. Render thread.
	*/
	template <class Key, class P>
	std::shared_ptr<const P> SpecProgram(Frame::ProgramSet<Key, P>& a_set, const std::type_identity_t<Key>& a_key)
	{
		const auto* in = ProgramInputs();
		std::shared_ptr<const P> program = in ? a_set.For(*in, a_key) : nullptr;
		if (!program) {
			a_set.Want(a_key);
			if (in)
				SpecProgramsMissing() = true;
		}
		return program;
	}

	/**
	* @brief Render thread, when a step's spec is made in a step group build. Sets its program from the build's revision. One the
	* revision has not built drops the build (SpecProgram): its clients keep their registrations, and the next revision makes it
	* again. A spec whose effect or states the engine has not made yet wants nothing: its pass is left out, as MakePass logs.
	*/
	void WantSpecProgram(Spec& a_spec);

	/**
	* @brief Makes a spec's pass at a graph build on the render thread. Returns null to leave it out of that build.
	* The gate entry then stays closed, so its draws are refused.
	*/
	std::shared_ptr<org::RenderPass> MakePass(const std::shared_ptr<const Spec>& a_spec, const std::shared_ptr<const org::LatchBlock>& a_latch,
		const std::shared_ptr<const RunGate>& a_gate, const char* a_clientId);

	/** @brief Writes each pending draw's constants location into the latch and opens its gate entry. */
	void CommitBatch(const std::vector<Pending>& a_batch, org::LatchBlock& a_latch, RunGate& a_gate);

	bool Usable();

	void Flush();

	/** @brief Once a frame, on the render owner's first ImageSpace call. */
	void BeginFrame();

	/** @brief Values within 1/64 of a pixel snap to it, as ReadViewport snaps the engine's. */
	float SnapToPixel(float a_value);

	/** @brief Snapped as ReadViewport snaps the engine's. */
	std::array<std::uint32_t, 6> OriginViewport(float a_width, float a_height);

	/**
	* @brief The latch viewport of a render-size step drawn now: the engine's dynamic-resolution ratios of the output's area,
	* snapped as OriginViewport snaps. The ratios apply whatever the lock, as the engine's RenderWorld effects take them.
	*/
	std::array<float, 4> RenderViewportOf(const Spec& a_spec);

	/** @brief The CS stages' ImageSpace clients. */
	enum class PostPart : std::uint8_t
	{
		Composites,
		Hdr,
		Final,
		WorldScopes,  // reflections, SAO, the snow pass or its copy
		WorldWater,   // water blend, after the water draws
		Start,        // displacement simulation and flow copies
		Menu,         // menu scene composites
		Frozen,
		FaceTint,     // start stage in a world frame, UI stage at a loading screen
		BookPages,    // the book menu's page copies, before the pages' displays
		Count
	};
	inline constexpr std::array<const char*, static_cast<std::size_t>(PostPart::Count)> kPostIds{ "cs.engine.imagespace.post.composites", "cs.engine.imagespace.post.hdr",
		"cs.engine.imagespace.post.final", "cs.engine.imagespace.world.scopes", "cs.engine.imagespace.world.water", "cs.engine.imagespace.start",
		"cs.engine.imagespace.menu", "cs.engine.imagespace.frozen", "cs.engine.imagespace.facetint", "cs.engine.imagespace.book" };
}
