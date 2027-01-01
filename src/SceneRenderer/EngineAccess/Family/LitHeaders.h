#pragma once

// The inputs that a forward draw lit like the scene takes besides its material: the header textures and buffers CS binds for its
// features, Light Limit Fix's block and the directional shadow record. Water.hlsl and Particle.hlsl declare them in this order.

#include "EnginePorts/Textures/GpuTextures.h"
#include "RenderGraph/ShaderBindings.h"
#include "RenderGraph/SharedConstants.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>

namespace SceneRenderer::Family::LitHeaders
{
	/**
	 * @brief The header registers the pixel stage reads by handle, in the EXTERN order of WATER_ORG_RESOURCES and
	 * PARTICLE_ORG_RESOURCES. The directional shadow record (t98) is a latch region instead, between 77 and 102 in the push block.
	 */
	inline constexpr std::array<std::uint32_t, 20> kRegisters{ 17, 18, 19, 22, 25, 26, 30, 31, 35, 36, 37, 50, 51, 52, 60, 70, 76, 77, 102, 103 };

	/** @brief Each header register's declared dimension. A buffer is read only when published. */
	inline constexpr std::array<DCLF::GpuTextures::ViewKind, 20> kKinds{
		DCLF::GpuTextures::ViewKind::Texture2D,       // t17 DepthTexture
		DCLF::GpuTextures::ViewKind::Texture2D,       // t18 SharedShadowMap
		DCLF::GpuTextures::ViewKind::Texture3D,       // t19 the fog's near volume
		DCLF::GpuTextures::ViewKind::Texture3D,       // t22 the fog's far volume
		DCLF::GpuTextures::ViewKind::Cube,            // t25 CloudShadowsTexture
		DCLF::GpuTextures::ViewKind::Cube,            // t26 CloudSelfShadowTexture
		DCLF::GpuTextures::ViewKind::Cube,            // t30 EnvReflectionsTexture
		DCLF::GpuTextures::ViewKind::Cube,            // t31 EnvTexture
		DCLF::GpuTextures::ViewKind::Buffer,          // t35 lights
		DCLF::GpuTextures::ViewKind::Buffer,          // t36 lightList
		DCLF::GpuTextures::ViewKind::Buffer,          // t37 lightGrid
		DCLF::GpuTextures::ViewKind::Texture3D,       // t50 SkylightingProbeArray
		DCLF::GpuTextures::ViewKind::Texture3D,       // t51 SkylightingProbeCoverage
		DCLF::GpuTextures::ViewKind::Texture2D,       // t52 SkylightingZenithDepth
		DCLF::GpuTextures::ViewKind::Texture2D,       // t60 ShadowHeightTexture
		DCLF::GpuTextures::ViewKind::Texture2D,       // t70 TexPrecipOcclusion
		DCLF::GpuTextures::ViewKind::Texture2D,       // t76 EnvIBLTexture
		DCLF::GpuTextures::ViewKind::Texture2D,       // t77 SkyIBLTexture
		DCLF::GpuTextures::ViewKind::Buffer,          // t102 LocalShadows
		DCLF::GpuTextures::ViewKind::Texture2DArray,  // t103 LocalShadowMaps
	};

	/** @brief The headers before the directional shadow record in the push block. */
	inline constexpr std::size_t kBeforeShadow = 18;

	/** @brief Light Limit Fix's PS b3 (StrictLightDataValues), 32 bytes. */
	inline constexpr std::size_t kStrictLightBytes = 32;

	/** @brief DirectionalShadowLightData (t98), 352 bytes. */
	inline constexpr std::size_t kDirectionalShadowBytes = 352;

	/** @brief A run's heap index per header register: an import, a published id's or a null view. */
	using Indices = std::array<std::uint32_t, kRegisters.size()>;

	/** @brief One draw's latch region: its values, its Light Limit Fix block, then the directional shadow record. */
	template <class Constants>
	struct DrawLatch
	{
		Constants constants;
		std::byte strictLights[kStrictLightBytes];
		std::byte directionalShadow[kDirectionalShadowBytes];
	};

	/** @brief The push block of WATER_ORG_RESOURCES and PARTICLE_ORG_RESOURCES. */
	struct Block
	{
		::SharedConstants::Handles shared;
		ShaderBindings::Latch draw, strictLights;
		std::array<ShaderBindings::Handle, kBeforeShadow> headers;                          // t17 to t77
		ShaderBindings::Latch directionalShadow;                                            // t98
		std::array<ShaderBindings::Handle, kRegisters.size() - kBeforeShadow> lateHeaders;  // t102, t103
	};
	static_assert(sizeof(Block) == 116, "the push block of Water.hlsl and Particle.hlsl is 116 bytes");

	/** @brief All but shared, for the draw whose DrawLatch is at a_offset of a_run's region. */
	template <class Constants>
	void Fill(Block& a_block, const Indices& a_headers, const org::LatchBlock& a_latch, const org::RunRef& a_run, std::uint32_t a_offset)
	{
		using Latch = DrawLatch<Constants>;
		static_assert(sizeof(Latch) % 16 == 0, "a draw's latch region keeps 16-byte rows");
		a_block.draw = ShaderBindings::LatchOf(a_latch, a_run, a_offset);
		a_block.strictLights = ShaderBindings::LatchOf(a_latch, a_run, a_offset + static_cast<std::uint32_t>(offsetof(Latch, strictLights)));
		a_block.directionalShadow = ShaderBindings::LatchOf(a_latch, a_run, a_offset + static_cast<std::uint32_t>(offsetof(Latch, directionalShadow)));
		std::copy_n(a_headers.begin(), kBeforeShadow, a_block.headers.begin());
		std::copy(a_headers.begin() + kBeforeShadow, a_headers.end(), a_block.lateHeaders.begin());
	}
}
