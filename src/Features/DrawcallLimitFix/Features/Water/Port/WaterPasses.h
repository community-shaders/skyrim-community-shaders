#pragma once

// Which passes a water shape has and their descriptors: BSWaterShaderProperty::GetRenderPasses (SE 100238, AE 106945) as a pure
// function of numbers, and what of them changes by frame. No engine types, so tests/DrawcallLimitFixCPU checks it without the game.
//
// DCLF classifies a shape once, with kNeutralPassFrame, and keeps its key for every frame. So each field of PassFrame that changes a
// descriptor needs its own way to reach the draw, and FrameDescriptors lists them:
// - cameraUnderwater picks the key's alternate program (UnderwaterDescriptor, Draw/WaterDraw.cpp).
// - interior is ORed into the shader's run-time bits (Water.hlsl, DCLFWaterPermutation).
// WaterPassesTests.cpp toggles every field and fails when a descriptor changes in any other way.

#include <algorithm>
#include <cstdint>

namespace DCLF::Features::Water::Port
{
	// The pass descriptor bits (ShaderCache::WaterShaderFlags) and techniques.
	namespace Flag
	{
		inline constexpr std::uint32_t kVc = 1u << 0;
		inline constexpr std::uint32_t kNormalTexCoord = 1u << 1;
		inline constexpr std::uint32_t kReflections = 1u << 2;
		inline constexpr std::uint32_t kRefractions = 1u << 3;
		inline constexpr std::uint32_t kDepth = 1u << 4;
		inline constexpr std::uint32_t kInterior = 1u << 5;
		inline constexpr std::uint32_t kWading = 1u << 6;
		inline constexpr std::uint32_t kVertexAlphaDepth = 1u << 7;
		inline constexpr std::uint32_t kCubemap = 1u << 8;
		inline constexpr std::uint32_t kFlowmap = 1u << 9;
		inline constexpr std::uint32_t kBlendNormals = 1u << 10;
	}
	inline constexpr std::uint32_t kTechniqueUnderwater = 8;
	inline constexpr std::uint32_t kTechniqueLod = 9;
	inline constexpr std::uint32_t kTechniqueStencil = 10;
	inline constexpr std::uint32_t kTechniqueSimple = 11;
	inline constexpr std::uint32_t kSurfacePassBase = 0x5C000071;

	/** @brief The bits CS's shader lookup drops (State::ModifyShaderLookup). The pixel stage reads them at run time instead. */
	inline constexpr std::uint32_t kRuntimeBits = Flag::kReflections | Flag::kCubemap | Flag::kInterior;
	/** @brief Those of kRuntimeBits Water.hlsl tests. It never tests Cubemap. */
	inline constexpr std::uint32_t kTestedRuntimeBits = Flag::kReflections | Flag::kInterior;

	/** @brief The technique of a raw descriptor: 0 surface, 1-7 lights, 8 underwater, 9 LOD, 10 stencil, 11 simple. */
	constexpr std::uint32_t TechniqueOf(std::uint32_t a_descriptor) { return (a_descriptor >> 11) & 0xF; }
	/** @brief How many lights a light technique carries: the technique when below 8, else 0. */
	constexpr std::uint32_t LightCountOf(std::uint32_t a_descriptor) { return TechniqueOf(a_descriptor) < 8 ? TechniqueOf(a_descriptor) : 0; }

	/** @brief What GetRenderPasses reads of a shape. */
	struct PassShape
	{
		std::uint32_t waterFlags = 0;     // BSWaterShaderProperty +0x88
		std::uint32_t vertexDescLow = 0;  // the geometry's VertexDesc low word (+0x148)
	};

	/** @brief What GetRenderPasses reads of the frame. */
	struct PassFrame
	{
		bool cameraUnderwater = false;
		bool interior = false;
		bool waterEnabled = false;
		bool localMapPasses = false;
	};

	/** @brief The frame a shape is classified with: nothing of the camera or the place. */
	inline constexpr PassFrame kNeutralPassFrame{ .waterEnabled = true };

	/** @brief One pass GetRenderPasses makes. */
	struct PassSpec
	{
		std::uint32_t passEnum = 0;
		std::uint8_t accumulationHint = 0;
		bool present = false;
	};

	/** @brief GetRenderPasses for the main path: the pass list and each pass's raw descriptor, and CS's lookup descriptors. */
	struct RenderPasses
	{
		bool none = false;                    // the water system is off or the render mode takes no water passes
		bool localMap = false;                // the local map's path, not ported here
		std::uint32_t waterFlags = 0;         // the property's flags after kUnderwater follows the camera (GetRenderPasses writes bit 5)
		PassSpec surface;                     // technique 0, 8 (underwater) or 9 (LOD)
		PassSpec stencil;                     // the mask's: 0x5C00006D/6E, or 6F/70 when the surface has hint 13
		PassSpec lights;                      // technique = light count (1-7), only when lit and not underwater
		std::uint32_t surfaceDescriptor = 0;  // the surface pass's raw descriptor
		std::uint32_t lookupDescriptor = 0;   // CS's lookup of it: without kRuntimeBits
	};

	/**
	 * @brief GetRenderPasses as a pure function. a_lightCount is what the property's light data returns for the pass's lights (the
	 * engine's FUN_141310e10), including the first entry: a light pass exists when it is above 1.
	 */
	constexpr RenderPasses DeriveRenderPasses(const PassShape& a_shape, std::uint32_t a_renderMode, std::uint32_t a_lightCount, const PassFrame& a_frame)
	{
		RenderPasses out;
		// Render modes 12-17 take no water passes, nor does a disabled water system.
		if (!a_frame.waterEnabled || (a_renderMode - 0xC) < 4 || (a_renderMode - 0x10) < 2) {
			out.none = true;
			return out;
		}
		if (a_frame.localMapPasses) {
			out.localMap = true;
			return out;
		}
		// GetRenderPasses makes kUnderwater follow the camera, clearing the property's passes when it changes.
		std::uint32_t flags = a_shape.waterFlags;
		flags = a_frame.cameraUnderwater ? (flags | 0x20) : (flags & ~0x20u);
		out.waterFlags = flags;
		const bool underwater = (flags & 0x20) != 0;
		const bool reflections = (flags & 0x40) != 0;
		const bool depth = (flags & 0x4) != 0;
		const bool lod = (flags & 0x2) != 0;
		const bool wading = (flags & 0x1) != 0;  // also the hint 13 surface and the 6F/70 stencil pass
		const bool alphaDepth = (flags & 0x200) != 0;
		const bool vc = (flags & 0x100) != 0 || alphaDepth;
		const bool cubemap = (flags & 0x4000) != 0;
		const bool flowmap = (flags & 0x8000) != 0;
		const bool blendNormals = (flags & 0x10000) != 0;
		const bool hasUv = (a_shape.vertexDescLow & 0xF00) != 0;
		const bool hasColors = ((a_shape.vertexDescLow >> 0x16) & 0x3C) != 0;

		std::uint32_t d = vc ? Flag::kVc : 0;
		if (wading || hasUv)
			d |= Flag::kNormalTexCoord;
		if (reflections)
			d |= Flag::kReflections;
		if (flags & 0x80)
			d |= Flag::kRefractions;
		if (depth)
			d |= Flag::kDepth;
		if (a_frame.interior)
			d |= Flag::kInterior;
		if (wading)
			d |= Flag::kWading;
		if (alphaDepth)
			d |= Flag::kVertexAlphaDepth;
		if (cubemap)
			d |= Flag::kCubemap;
		if (flowmap)
			d |= blendNormals ? (Flag::kFlowmap | Flag::kBlendNormals) : Flag::kFlowmap;
		std::uint32_t technique = 0;
		if (underwater) {
			d = reflections ? (cubemap ? 0x10Eu : 0xEu) : 0xAu;
			if (wading)
				d |= Flag::kWading;
			if (flowmap)
				d |= blendNormals ? (Flag::kFlowmap | Flag::kBlendNormals) : Flag::kFlowmap;
			technique = kTechniqueUnderwater;
		}
		if (lod) {
			d = reflections ? (cubemap ? 0x104u : 0x4u) : 0u;
			technique = kTechniqueLod;
		}
		out.surfaceDescriptor = technique << 11 | d;
		out.surface = { kSurfacePassBase + out.surfaceDescriptor, static_cast<std::uint8_t>(wading ? 13 : 0), true };
		// The stencil pass is cached on the property (+0xC0) the first time, so a later flag change keeps the first id.
		if (wading)
			out.stencil = { hasColors ? 0x5C000070u : 0x5C00006Fu, 0, true };
		else
			out.stencil = { hasColors ? 0x5C00006Eu : 0x5C00006Du, 0, true };
		if (!underwater && a_lightCount > 1) {
			const std::uint32_t lights = std::min(a_lightCount - 1, 7u);
			std::uint32_t l = (vc ? Flag::kVc : 0) | Flag::kNormalTexCoord | lights << 11;
			if (wading)
				l |= Flag::kWading;
			out.lights = { kSurfacePassBase + l, 0, true };
		}
		out.lookupDescriptor = out.surfaceDescriptor & ~kRuntimeBits;
		return out;
	}

	/**
	 * @brief The lookup descriptor a classified surface is drawn with while the camera is under water: GetRenderPasses' technique 8
	 * for the same shape. LOD water keeps its technique under water, so its descriptor is returned as it is. The engine sets
	 * NormalTexCoord for every shape. Here a shape without texture coordinates goes without it, since DCLF's pipelines need every
	 * attribute the program reads; the shader then takes zero coordinates, as the missing attribute would read.
	 */
	constexpr std::uint32_t UnderwaterDescriptor(std::uint32_t a_lookupDescriptor)
	{
		if (TechniqueOf(a_lookupDescriptor) == kTechniqueLod)
			return a_lookupDescriptor;
		return kTechniqueUnderwater << 11 | Flag::kRefractions |
		       (a_lookupDescriptor & (Flag::kNormalTexCoord | Flag::kWading | Flag::kFlowmap | Flag::kBlendNormals));
	}

	/** @brief What a frame draws a classified surface with: the program's lookup descriptor and the run-time bits its shader tests. */
	struct DrawnDescriptors
	{
		std::uint32_t lookup = 0;
		std::uint32_t runtime = 0;
	};

	/**
	 * @brief What DCLF's draw of a surface classified as a_classified comes to in a frame: the program Draw/WaterDraw.cpp picks and the
	 * bits DCLFWaterPermutation leaves. The shader tests Interior in technique 0 only, as the engine sets it there only.
	 */
	constexpr DrawnDescriptors FrameDescriptors(const RenderPasses& a_classified, const PassFrame& a_frame)
	{
		DrawnDescriptors out;
		out.lookup = a_frame.cameraUnderwater ? UnderwaterDescriptor(a_classified.lookupDescriptor) : a_classified.lookupDescriptor;
		out.runtime = a_classified.surfaceDescriptor & kTestedRuntimeBits;
		if (a_frame.interior && TechniqueOf(out.lookup) == 0)
			out.runtime |= Flag::kInterior;
		return out;
	}
}
