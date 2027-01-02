#pragma once

#include "EnginePorts/Constants/EngineConstants.h"
#include "EnginePorts/Pipeline/Descriptions.h"
#include "EnginePorts/Textures/GpuTextures.h"
#include "RenderGraph/AnchorPasses.h"
#include "RenderGraph/ComputeProgram.h"
#include "RenderGraph/Frame/Declare.h"
#include "RenderGraph/Frame/OneShot.h"
#include "RenderGraph/Frame/ProgramSet.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/FrameStaging.h"
#include "RenderGraph/RasterProgram.h"
#include "RenderGraph/RunGate.h"
#include "Utils/Logging.h"

#include <Render/LatchBlock.h>
#include <RenderPasses/Base/TypedRenderGraphPass.h>

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace RenderGraph::Engine::ImageSpace
{
	using FrameAnchors::Anchor;
	namespace Constants = RenderGraph::Engine::Constants;
	namespace Pipeline = RenderGraph::Engine::Pipeline;
	using Effects = RE::ImageSpaceManager;

	inline constexpr std::uint32_t kGateEntries = 256;
	// ISAlphaBlend reads all sixteen PS slots.
	inline constexpr std::uint32_t kMaxSlots = 16;
	// GpuTextures' log tag
	inline constexpr std::uint32_t kImageSpaceTag = ::DCLF::GpuTextures::Tag(::DCLF::GpuTextures::Source::FrameSlot, 0);

	/**
	* @brief A target's name is one std::int32_t: an engine table's index in bits 0-15, a kind in bits 16-19 or 24-27 (a render target without one),
	* and a mip in bits 20-23.
	*/
	inline constexpr std::int32_t kInputIndexMask = 0xFFFF;
	inline constexpr std::int32_t kDepthInput = 1 << 16;
	inline constexpr std::int32_t kCubeInput = 1 << 17;
	/** @brief A source read by the latched heap index. */
	inline constexpr std::int32_t kLatchSourceInput = 1 << 19;
	/** @brief A view of one mip of a target has that mip + 1 in these bits. */
	inline constexpr std::int32_t kMipShift = 20;
	inline constexpr std::int32_t kMipBits = 0xF << kMipShift;
	inline constexpr std::uint32_t kMaxMip = 14;
	/** @brief One of the engine's default textures, by DefaultTextureOf's index. */
	inline constexpr std::int32_t kDefaultTextureInput = 1 << 24;
	/** @brief HDR Display's scene texture, the post chain's final target while HDR is on. */
	inline constexpr std::int32_t kHdrSceneOutput = 1 << 25;
	/**
	* @brief The scene after the upscale (Targets::DisplayColour, DisplayDepth). It has the index of the target it copies, so a lookup by index finds
	* that.
	*/
	inline constexpr std::int32_t kDisplayTarget = 1 << 26;
	/** @brief HDR Display's UI texture, the interface's target while HDR is on. Its alpha says how much of the scene a step hides. */
	inline constexpr std::int32_t kHdrUiOutput = 1 << 27;
	inline constexpr std::int32_t kKindBits = kDepthInput | kCubeInput | kLatchSourceInput | kDefaultTextureInput | kHdrSceneOutput | kHdrUiOutput |
	                                          kDisplayTarget;
	static_assert(std::popcount(static_cast<std::uint32_t>(kKindBits)) == 7, "two kinds of target name share a bit");
	static_assert((kKindBits & (kMipBits | kInputIndexMask)) == 0, "a kind of target name overlaps the index or the mip");
	inline constexpr std::int32_t kDisplayMain = kDisplayTarget | static_cast<std::int32_t>(RE::RENDER_TARGET::kMAIN);
	inline constexpr std::int32_t kDisplayMainDepth = kDisplayTarget | kDepthInput | static_cast<std::int32_t>(RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN);

	constexpr std::int32_t WithMip(std::int32_t a_target, std::uint32_t a_mip)
	{
		return a_target | static_cast<std::int32_t>((a_mip + 1) << kMipShift);
	}

	constexpr std::uint32_t IndexOfName(std::int32_t a_name) { return static_cast<std::uint32_t>(a_name & kInputIndexMask); }

	constexpr std::int32_t ImportOfName(std::int32_t a_name) { return a_name < 0 ? a_name : (a_name & ~kMipBits); }

	/** @brief AnchorPasses::kAllMips for the target's own view. */
	constexpr std::uint32_t MipOfName(std::int32_t a_name)
	{
		const auto bits = a_name < 0 ? 0u : static_cast<std::uint32_t>((a_name & kMipBits) >> kMipShift);
		return bits ? bits - 1 : AnchorPasses::kAllMips;
	}

	/** @brief CS's own dispatch. The engine has no effect for it. */
	inline constexpr auto kFocusDepthEffect = static_cast<Effects::ImageSpaceEffectEnum>(0x7FFF0000);

	/**
	* @brief The camera depth level whose first texel the engine takes as the depth of field's focus distance. A screen under 1024 wide has none. CS
	* computes that texel into WorldSteps::focus.
	*/
	inline constexpr std::uint32_t kFocusLevel = 10;

	struct EffectInfo
	{
		Effects::ImageSpaceEffectEnum id;  // index in ImageSpaceManager::effects
		std::string_view effectName;
		const char* source = "";    // under Data/Shaders. Empty with rastersNothing.
		std::uint32_t slots;        // SRV count in the source's ORG resource list
		std::uint32_t reads;        // bit per texture slot the shader reads with these defines
		std::uint32_t samplers;     // read slots below this count have a sampler
		std::uint32_t cubes = 0;    // bit per slot CS binds the reflection cubemap to itself
		bool compute = false;       // UAVs from u0, constants at CS b0
		std::uint32_t targets = 1;  // render targets, or a dispatch's UAVs
		// SAO composite only: adds IBL's outputs.
		bool features = false;
		// Draws its own geometry, which the vertex stage pulls by device address from the latch.
		bool geometry = false;
		bool vertexStage = false;
		// The vertex shader writes POSITION, not SV_Position, so the engine's draw rasterizes nothing and CS draws nothing.
		bool rastersNothing = false;
		// Bit per slot that holds a loaded texture, read by the heap index in the draw's latch.
		std::uint32_t latched = 0;
		// CS's own effect: no engine object, so no feature defines.
		bool own = false;
	};

	// Read masks follow each source's code for the effect's defines.
	inline constexpr auto kEffects = std::to_array<EffectInfo>({
		{ .id = Effects::ISHDRDownSample16, .effectName = "ISHDRDownSample16", .source = "ISHDR.hlsl", .slots = 3, .reads = 0b001, .samplers = 3 },
		// Also drawn outside the HDR effect into kLDR_DOWNSAMPLE0.
		{ .id = Effects::ISHDRDownSample4, .effectName = "ISHDRDownSample4", .source = "ISHDR.hlsl", .slots = 3, .reads = 0b001, .samplers = 3 },
		{ .id = Effects::ISHDRDownSample16Lum, .effectName = "ISHDRDownSample16Lum", .source = "ISHDR.hlsl", .slots = 3, .reads = 0b001, .samplers = 3 },
		{ .id = Effects::ISHDRDownSample4RGB2Lum, .effectName = "ISHDRDownSample4RGB2Lum", .source = "ISHDR.hlsl", .slots = 3, .reads = 0b001, .samplers = 3 },
		{ .id = Effects::ISHDRDownSample4LightAdapt, .effectName = "ISHDRDownSample4LightAdapt", .source = "ISHDR.hlsl", .slots = 3, .reads = 0b011, .samplers = 3 },
		{ .id = Effects::ISHDRDownSample16LightAdapt, .effectName = "ISHDRDownSample16LightAdapt", .source = "ISHDR.hlsl", .slots = 3, .reads = 0b011, .samplers = 3 },
		{ .id = Effects::ISBrightPassBlur3, .effectName = "ISBrightPassBlur3", .source = "ISBlur.hlsl", .slots = 2, .reads = 0b11, .samplers = 2 },
		{ .id = Effects::ISBrightPassBlur5, .effectName = "ISBrightPassBlur5", .source = "ISBlur.hlsl", .slots = 2, .reads = 0b11, .samplers = 2 },
		{ .id = Effects::ISBrightPassBlur7, .effectName = "ISBrightPassBlur7", .source = "ISBlur.hlsl", .slots = 2, .reads = 0b11, .samplers = 2 },
		{ .id = Effects::ISBrightPassBlur9, .effectName = "ISBrightPassBlur9", .source = "ISBlur.hlsl", .slots = 2, .reads = 0b11, .samplers = 2 },
		{ .id = Effects::ISBrightPassBlur11, .effectName = "ISBrightPassBlur11", .source = "ISBlur.hlsl", .slots = 2, .reads = 0b11, .samplers = 2 },
		{ .id = Effects::ISBrightPassBlur13, .effectName = "ISBrightPassBlur13", .source = "ISBlur.hlsl", .slots = 2, .reads = 0b11, .samplers = 2 },
		{ .id = Effects::ISBrightPassBlur15, .effectName = "ISBrightPassBlur15", .source = "ISBlur.hlsl", .slots = 2, .reads = 0b11, .samplers = 2 },
		// Blur composites: t0 only, without BRIGHTPASS.
		{ .id = Effects::ISBlur3, .effectName = "ISBlur3", .source = "ISBlur.hlsl", .slots = 2, .reads = 0b01, .samplers = 2 },
		{ .id = Effects::ISBlur5, .effectName = "ISBlur5", .source = "ISBlur.hlsl", .slots = 2, .reads = 0b01, .samplers = 2 },
		{ .id = Effects::ISBlur7, .effectName = "ISBlur7", .source = "ISBlur.hlsl", .slots = 2, .reads = 0b01, .samplers = 2 },
		{ .id = Effects::ISBlur9, .effectName = "ISBlur9", .source = "ISBlur.hlsl", .slots = 2, .reads = 0b01, .samplers = 2 },
		{ .id = Effects::ISBlur11, .effectName = "ISBlur11", .source = "ISBlur.hlsl", .slots = 2, .reads = 0b01, .samplers = 2 },
		{ .id = Effects::ISBlur13, .effectName = "ISBlur13", .source = "ISBlur.hlsl", .slots = 2, .reads = 0b01, .samplers = 2 },
		{ .id = Effects::ISBlur15, .effectName = "ISBlur15", .source = "ISBlur.hlsl", .slots = 2, .reads = 0b01, .samplers = 2 },
		{ .id = Effects::ISNonHDRBlur3, .effectName = "ISNonHDRBlur3", .source = "ISBlur.hlsl", .slots = 2, .reads = 0b01, .samplers = 2 },
		{ .id = Effects::ISNonHDRBlur5, .effectName = "ISNonHDRBlur5", .source = "ISBlur.hlsl", .slots = 2, .reads = 0b01, .samplers = 2 },
		{ .id = Effects::ISNonHDRBlur7, .effectName = "ISNonHDRBlur7", .source = "ISBlur.hlsl", .slots = 2, .reads = 0b01, .samplers = 2 },
		{ .id = Effects::ISNonHDRBlur9, .effectName = "ISNonHDRBlur9", .source = "ISBlur.hlsl", .slots = 2, .reads = 0b01, .samplers = 2 },
		{ .id = Effects::ISNonHDRBlur11, .effectName = "ISNonHDRBlur11", .source = "ISBlur.hlsl", .slots = 2, .reads = 0b01, .samplers = 2 },
		{ .id = Effects::ISNonHDRBlur13, .effectName = "ISNonHDRBlur13", .source = "ISBlur.hlsl", .slots = 2, .reads = 0b01, .samplers = 2 },
		{ .id = Effects::ISNonHDRBlur15, .effectName = "ISNonHDRBlur15", .source = "ISBlur.hlsl", .slots = 2, .reads = 0b01, .samplers = 2 },
		// HDR tonemap: t0 bloom, t1 scene, t2 luminance. A passthrough with Post Processing on.
		{ .id = Effects::ISHDRTonemapBlendCinematic, .effectName = "ISHDRTonemapBlendCinematic", .source = "ISHDR.hlsl", .slots = 3, .reads = 0b111, .samplers = 3 },
		{ .id = Effects::ISHDRTonemapBlendCinematicFade, .effectName = "ISHDRTonemapBlendCinematicFade", .source = "ISHDR.hlsl", .slots = 3, .reads = 0b111, .samplers = 3 },
		{ .id = Effects::ISCopy, .effectName = "ISCopy", .source = "ISCopy.hlsl", .slots = 1, .reads = 0b1, .samplers = 1 },
		// t0 image, t1 its blurred copy.
		{ .id = Effects::ISDoubleVision, .effectName = "ISDoubleVision", .source = "ISDoubleVision.hlsl", .slots = 2, .reads = 0b11, .samplers = 2 },
		// Water displacement simulation. The ripple makers draw one quad per ripple.
		{ .id = Effects::ISWaterDisplacementClearSimulation, .effectName = "ISWaterDisplacementClearSimulation", .source = "ISWaterDisplacement.hlsl", .slots = 0, .reads = 0, .samplers = 0 },
		{ .id = Effects::ISWaterDisplacementTexOffset, .effectName = "ISWaterDisplacementTexOffset", .source = "ISWaterDisplacement.hlsl", .slots = 1, .reads = 0b1, .samplers = 1 },
		{ .id = Effects::ISWaterWadingHeightmap, .effectName = "ISWaterWadingHeightmap", .source = "ISWaterDisplacement.hlsl", .slots = 1, .reads = 0b1, .samplers = 1 },
		{ .id = Effects::ISWaterDisplacementWadingRipple, .effectName = "ISWaterDisplacementWadingRipple", .source = "ISWaterDisplacement.hlsl", .slots = 0, .reads = 0, .samplers = 0, .geometry = true },
		{ .id = Effects::ISCompositeVolumetricLighting, .effectName = "ISCompositeVolumetricLighting", .source = "ISCompositeLensFlareVolumetricLighting.hlsl", .slots = 1, .reads = 0b1, .samplers = 1 },
		// Lens flares (SE 100274, in RenderWorldPostProcess). The visibility pass reads depth and writes a texel per light into
		// kLENSFLAREVIS. Each sprite draws the engine's sprite quad: t0 is its loaded texture, read by heap index, t1 the visibility.
		{ .id = Effects::ISLensFlareVisibility, .effectName = "ISLensFlareVisibility", .source = "LensFlare.hlsl", .slots = 1, .reads = 0b1, .samplers = 1 },
		{ .id = Effects::ISLensFlare, .effectName = "ISLensFlare", .source = "ISLensFlare.hlsl", .slots = 2, .reads = 0b11, .samplers = 1, .geometry = true, .vertexStage = true, .latched = 0b01 },
		{ .id = Effects::ISSAOCameraZ, .effectName = "ISSAOCameraZ", .source = "ISSAOCameraZ.hlsl", .slots = 1, .reads = 0b1, .samplers = 1 },
		{ .id = Effects::ISMinify, .effectName = "ISMinify", .source = "ISSAOMinify.hlsl", .slots = 1, .reads = 0b1, .samplers = 1 },
		{ .id = Effects::ISMinifyContrast, .effectName = "ISMinifyContrast", .source = "ISSAOMinify.hlsl", .slots = 1, .reads = 0b1, .samplers = 1 },
		{ .id = kFocusDepthEffect, .effectName = "FocusDepthCS", .source = "RenderGraph/FocusDepthCS.hlsl", .slots = 1, .reads = 0b1, .samplers = 0, .compute = true, .own = true },
		{ .id = Effects::ISSAORawAO, .effectName = "ISSAORawAO", .source = "ISSAORawAO.hlsl", .slots = 4, .reads = 0b1111, .samplers = 4 },
		{ .id = Effects::ISSAORawAONoTemporal, .effectName = "ISSAORawAONoTemporal", .source = "ISSAORawAO.hlsl", .slots = 4, .reads = 0b0011, .samplers = 4 },
		{ .id = Effects::ISSAOBlurH, .effectName = "ISSAOBlurH", .source = "ISSAOBlur.hlsl", .slots = 1, .reads = 0b1, .samplers = 1 },
		{ .id = Effects::ISSAOBlurV, .effectName = "ISSAOBlurV", .source = "ISSAOBlur.hlsl", .slots = 1, .reads = 0b1, .samplers = 1 },
		// t0 source, t1 kSAO, t2 depth, t3 SSR mask, t4 reflections. CS's IBL header also reads IBL's outputs.
		{ .id = Effects::ISSAOCompositeSAO, .effectName = "ISSAOCompositeSAO", .source = "ISSAOComposite.hlsl", .slots = 5, .reads = 0b11111, .samplers = 5, .features = true },
		{ .id = Effects::ISSAOCompositeFog, .effectName = "ISSAOCompositeFog", .source = "ISSAOComposite.hlsl", .slots = 5, .reads = 0b11101, .samplers = 5, .features = true },
		{ .id = Effects::ISSAOCompositeSAOFog, .effectName = "ISSAOCompositeSAOFog", .source = "ISSAOComposite.hlsl", .slots = 5, .reads = 0b11111, .samplers = 5, .features = true },
		// SSR: mask downsample, ray march (t4 is the cubemap CS binds), then the compute blur.
		{ .id = Effects::ISDownsampleIgnoreBrightest, .effectName = "ISDownsampleIgnoreBrightest", .source = "ISDownsample.hlsl", .slots = 1, .reads = 0b1, .samplers = 1 },
		{ .id = Effects::ISReflectionsRayTracing, .effectName = "ISReflectionsRayTracing", .source = "ISReflectionsRayTracing.hlsl", .slots = 5, .reads = 0b11111, .samplers = 4, .cubes = 0b10000 },
		{ .id = Effects::ISReflectionBlurHCS, .effectName = "ISReflectionBlurHCS", .source = "ISBlurCS.hlsl", .slots = 2, .reads = 0b01, .samplers = 2, .compute = true },
		{ .id = Effects::ISReflectionBlurVCS, .effectName = "ISReflectionBlurVCS", .source = "ISBlurCS.hlsl", .slots = 2, .reads = 0b01, .samplers = 2, .compute = true },
		// End-of-frame chain. DoF: t0 image, t1 blurred, t2 depth, t3 average depth or t4 mask with MASKED.
		{ .id = Effects::ISDepthOfField, .effectName = "ISDepthOfField", .source = "ISDepthOfField.hlsl", .slots = 5, .reads = 0b01111, .samplers = 5 },
		{ .id = Effects::ISDepthOfFieldFogged, .effectName = "ISDepthOfFieldFogged", .source = "ISDepthOfField.hlsl", .slots = 5, .reads = 0b01111, .samplers = 5 },
		{ .id = Effects::ISDepthOfFieldMaskedFogged, .effectName = "ISDepthOfFieldMaskedFogged", .source = "ISDepthOfField.hlsl", .slots = 5, .reads = 0b10111, .samplers = 5 },
		{ .id = Effects::ISDistantBlur, .effectName = "ISDistantBlur", .source = "ISDepthOfField.hlsl", .slots = 5, .reads = 0b01111, .samplers = 5 },
		{ .id = Effects::ISDistantBlurFogged, .effectName = "ISDistantBlurFogged", .source = "ISDepthOfField.hlsl", .slots = 5, .reads = 0b01111, .samplers = 5 },
		{ .id = Effects::ISDistantBlurMaskedFogged, .effectName = "ISDistantBlurMaskedFogged", .source = "ISDepthOfField.hlsl", .slots = 5, .reads = 0b10111, .samplers = 5 },
		{ .id = Effects::ISRefraction, .effectName = "ISRefraction", .source = "ISRefraction.hlsl", .slots = 2, .reads = 0b11, .samplers = 2 },
		{ .id = Effects::ISRadialBlur, .effectName = "ISRadialBlur", .source = "ISRadialBlur.hlsl", .slots = 1, .reads = 0b1, .samplers = 1 },
		{ .id = Effects::ISRadialBlurMedium, .effectName = "ISRadialBlurMedium", .source = "ISRadialBlur.hlsl", .slots = 1, .reads = 0b1, .samplers = 1 },
		{ .id = Effects::ISRadialBlurHigh, .effectName = "ISRadialBlurHigh", .source = "ISRadialBlur.hlsl", .slots = 1, .reads = 0b1, .samplers = 1 },
		{ .id = Effects::ISFXAA, .effectName = "ISFXAA", .source = "ISFXAA.hlsl", .slots = 1, .reads = 0b1, .samplers = 1 },
		// World map depth blur. NoSkyBlur leaves the sky sharp.
		{ .id = Effects::ISWorldMap, .effectName = "ISWorldMap", .source = "ISWorldMap.hlsl", .slots = 2, .reads = 0b11, .samplers = 2 },
		{ .id = Effects::ISWorldMapNoSkyBlur, .effectName = "ISWorldMapNoSkyBlur", .source = "ISWorldMap.hlsl", .slots = 2, .reads = 0b11, .samplers = 2 },
		// Reads depth at t1 (DEPTH_THRESHOLD).
		{ .id = Effects::ISDepthOfFieldBlurHCS, .effectName = "ISDepthOfFieldBlurHCS", .source = "ISBlurCS.hlsl", .slots = 2, .reads = 0b11, .samplers = 2, .compute = true },
		{ .id = Effects::ISDepthOfFieldBlurVCS, .effectName = "ISDepthOfFieldBlurVCS", .source = "ISBlurCS.hlsl", .slots = 2, .reads = 0b11, .samplers = 2, .compute = true },
		// t0 to u0, no sampler.
		{ .id = Effects::ISCopySubRegionCS, .effectName = "ISCopySubRegionCS", .source = "ISCopySubRegionCS.hlsl", .slots = 1, .reads = 0b1, .samplers = 0, .compute = true },
		// t0 image, t1 water history, t2 motion vectors, t3 depth, t4 water mask. Writes kMAIN and the next history.
		{ .id = Effects::ISWaterBlend, .effectName = "ISWaterBlend", .source = "ISWaterBlend.hlsl", .slots = 5, .reads = 0b11111, .samplers = 5, .targets = 2 },
		// Water.hlsl's UNDERWATERMASK form over the engine's own geometry.
		{ .id = Effects::ISUnderwaterMask, .effectName = "ISUnderwaterMask", .source = "Water.hlsl", .slots = 0, .reads = 0, .samplers = 0, .geometry = true },
		// t0 image, t1 history, t2 motion vectors, t3 depth, t4 TAA mask, t5 alpha. Writes the image and the next history.
		{ .id = Effects::ISTemporalAA, .effectName = "ISTemporalAA", .source = "ISTemporalAA.hlsl", .slots = 6, .reads = 0b111111, .samplers = 6, .targets = 2 },
		// Vanilla's water form, in the world TAA's place with bTAAWater: the world form's slots, then t5 the normals (water in z)
		// and t6 the water history. Writes the image, the next history and the next water history.
		{ .id = Effects::ISTemporalAA_Water, .effectName = "ISTemporalAA_Water", .source = "ISTemporalAA.hlsl", .slots = 7, .reads = 0x7F, .samplers = 7, .targets = 3 },
		{ .id = Effects::ISLocalMap, .effectName = "ISLocalMap", .source = "ISLocalMap.hlsl", .slots = 1, .reads = 0b1, .samplers = 1 },
		// Sixteen loaded tint masks, read by heap index from the latch.
		{ .id = Effects::ISAlphaBlend, .effectName = "ISAlphaBlend", .source = "ISAlphaBlend.hlsl", .slots = 16, .reads = 0xFFFF, .samplers = 16, .latched = 0xFFFF },
		{ .id = Effects::ISMap, .effectName = "ISMap", .slots = 0, .reads = 0, .samplers = 0, .rastersNothing = true },
		{ .id = Effects::ISNoiseScrollAndBlend, .effectName = "ISNoiseScrollAndBlend", .slots = 0, .reads = 0, .samplers = 0, .rastersNothing = true },
		{ .id = Effects::ISNoiseNormalmap, .effectName = "ISNoiseNormalmap", .slots = 0, .reads = 0, .samplers = 0, .rastersNothing = true },
	});

	/** @brief For a dispatch. */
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

	/** @brief What a pass is made for. The outputs of a compute pass are the targets behind its UAVs. */
	struct ShapeKey
	{
		std::uint32_t effect = 0;
		std::int32_t output = -1;
		std::int32_t output1 = -1;
		std::int32_t output2 = -1;
		std::array<std::int32_t, kMaxSlots> inputs = NoInputs();
		std::array<std::uint32_t, kMaxSlots> address{};
		std::array<std::uint32_t, kMaxSlots> filter{};
		std::uint32_t blend = kNoBlend;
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
		// The extent this registration is for. The output's import can still have the last version's.
		std::uint32_t width = 0, height = 0;
		// kSsrPermutation and the like, from its registration's key and not the live settings.
		std::uint32_t permutation = 0;
		// A StepArea::Render step: the viewport comes from ConstantsAt::viewport.
		bool latchViewport = false;
		// From the build's revision (WantSpecProgram). Null when it has none.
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
		// The draw's viewport as fractions of the target: scale xy, offset xy (Spec::latchViewport).
		std::array<float, 4> viewport{ 1.0f, 1.0f, 0.0f, 0.0f };
		// srv's and frameSrv's bytes as constant buffer views, which the D3D12 shaders read.
		std::uint32_t rowsView = 0;
		std::uint32_t frameView = 0;
		// What a display-size step takes off the UV of a render-size texture (Upscaling::RenderJitterUv).
		std::array<float, 2> jitterUv{};
	};
	static_assert(offsetof(ConstantsAt, viewport) == 32);

	/** @brief Mirrors OrgEngineSourcesAt in Common/OrgEngineConstants.hlsli. */
	using SourcesAt = std::array<std::uint32_t, kMaxSlots>;

	inline constexpr std::uint32_t kLatchStride = static_cast<std::uint32_t>(sizeof(ConstantsAt) + sizeof(SourcesAt));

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
		// Replaces at and sources in the latch (the lens flare sprites).
		std::optional<LatchWords> record;
		// False for an entry that only holds latch words for another entry's pass.
		bool open = true;
		// Taken as the gate entry opens, so a dropped run leaves the request due.
		Frame::OneShot* shot = nullptr;
		std::function<void()> submitted;  // StepInput::submitted
	};

	/** @brief One client of a CS stage. Its passes' specs are in each build's step table. */
	struct PostClient
	{
		const char* id = nullptr;
		std::shared_ptr<RunGate> gate;
		std::shared_ptr<org::LatchBlock> latch;
		std::vector<Pending> batch;
	};

	struct ImageSpaceState
	{
		bool on = false;  // set by Setup, whose failures are fatal
		bool flushing = false;
		// Sources that latched draws read by heap index, held until the run's lease index runs again.
		RunSlots<std::vector<std::shared_ptr<const void>>> heldSources;
		// Kept for a build that finds the engine's table entry empty.
		std::map<std::uint32_t, D3D11_BLEND_DESC> blendDescs;
		std::uint32_t frame = UINT32_MAX;
		std::uint32_t scopeDepth = 0;
		// The engine has made its manager, effects and blend states. Until then each Begin raises the shape.
		bool shapeMade = false;
		std::array<PostClient, 11> post{};
		std::uint64_t taken = 0, batches = 0;
	};

	ImageSpaceState& IS();

	std::string NameForLog(std::int32_t a_name);

	/** @brief Any thread. Null before the manager made it. */
	const RE::BSImagespaceShader* ManagerShader(RE::ImageSpaceManager::ImageSpaceEffectEnum a_effect);

	/** @brief Render owner. As ManagerShader, but keeps what it found: an effect object lives for the session. */
	const RE::BSImagespaceShader* ShaderOf(std::size_t a_effect);

	bool EffectReady(std::size_t a_effect);

	/** @brief The name of the engine target or default texture an SRV reads, or -1. */
	std::int32_t InputOfView(ID3D11ShaderResourceView* a_view);

	/** @brief As InputOfView, for the log. */
	std::int32_t TargetOfUav(const ID3D11UnorderedAccessView* a_view);

	/** @brief The import of a target name. Any mip gives the whole texture. */
	FrameAnchors::Texture ImportOf(std::int32_t a_name);

	rhi::Format RtvFormatOf(std::int32_t a_name, const FrameAnchors::Texture& a_import);

	/** @brief ISReflectionsRayTracing with ENABLESSR (Dynamic Cubemaps' EnabledSSR). */
	inline constexpr std::uint32_t kSsrPermutation = 1;
	/** @brief A copy whose t0 is a loaded texture (ORG_LOADED_SOURCE), such as a book's page. */
	inline constexpr std::uint32_t kLoadedSourcePermutation = 2;

	/** @brief A whole-screen image drawn into HDR's UI texture (ORG_HDR_UI): in SDR, with alpha 1. */
	inline constexpr std::uint32_t kHdrUiPermutation = 4;

	constexpr std::uint32_t LatchedSlots(std::size_t a_effect, std::uint32_t a_permutation)
	{
		return kEffects[a_effect].latched | ((a_permutation & kLoadedSourcePermutation) ? 1u : 0u);
	}

	bool BlendDescOf(std::uint32_t a_blend, D3D11_BLEND_DESC& a_out);

	/** @brief The most targets an effect writes: ISTemporalAA_Water's three. */
	inline constexpr std::uint32_t kMaxTargets = 3;

	/** @brief Whether the pass reads the slot through a sampler of its own. A cube slot doesn't count. */
	bool SlotRead(const Spec& a_spec, std::uint32_t a_slot);

	/** @brief One texel load per pixel, by target format, for the post chain's capture. */
	Frame::ProgramSet<rhi::Format, RasterProgram>& CapturePrograms();

	/** @brief Makes a build that missed a program again once the program is built. */
	Frame::Dependencies ProgramDependencies();

	/** @brief Render thread. The revision StepGroup::For builds for, null outside a build. */
	const Frame::Inputs*& ProgramInputs();

	/** @brief Render thread. Set when a program of the running step group build is not in its revision. */
	bool& SpecProgramsMissing();

	/**
	* @brief Render thread. a_key's program in the build's revision. A missing one is wanted for the next revision, and the build is dropped
	* (SpecProgramsMissing). Outside a build (WantMenuPrograms) it is only wanted.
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
	* @brief Sets a new spec's program (SpecProgram). A spec whose effect or states the engine has not made yet wants nothing, and MakePass leaves
	* its pass out.
	*/
	void WantSpecProgram(Spec& a_spec);

	/** @brief Render thread, at a graph build. Null leaves the pass out of the build. Its gate entry then stays closed. */
	std::shared_ptr<org::RenderPass> MakePass(const std::shared_ptr<const Spec>& a_spec, const std::shared_ptr<const org::LatchBlock>& a_latch,
		const std::shared_ptr<const RunGate>& a_gate, const char* a_clientId);

	void CommitBatch(const std::vector<Pending>& a_batch, org::LatchBlock& a_latch, RunGate& a_gate);

	bool Usable();

	void Flush();

	/** @brief Runs once a frame, at the render owner's first ImageSpace call. */
	void BeginFrame();

	/** @brief The CS stages' ImageSpace clients. */
	enum class PostPart : std::uint8_t
	{
		Composites,
		Hdr,
		Final,
		WorldScopes,  // reflections, SAO, the kMAIN copy before its composite
		WorldWater,   // water blend, after the water draws
		Start,        // displacement simulation and underwater mask
		Menu,         // menu scene composites
		Frozen,
		FaceTint,   // pre-depth stage in a world frame, UI stage at a loading screen
		BookPages,  // the book menu's page copies, before the pages' displays
		LocalMap,   // the local map's effect, after its draws and before the displays
		Count
	};
	inline constexpr std::array<const char*, static_cast<std::size_t>(PostPart::Count)> kPostIds{ "cs.engine.imagespace.post.composites", "cs.engine.imagespace.post.hdr",
		"cs.engine.imagespace.post.final", "cs.engine.imagespace.world.scopes", "cs.engine.imagespace.world.water", "cs.engine.imagespace.start",
		"cs.engine.imagespace.menu", "cs.engine.imagespace.frozen", "cs.engine.imagespace.facetint", "cs.engine.imagespace.book",
		"cs.engine.imagespace.localmap" };
}
