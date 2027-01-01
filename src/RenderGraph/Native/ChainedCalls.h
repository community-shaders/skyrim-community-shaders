#pragma once

#include "Utils/VersionedRelocation.h"

#include <array>
#include <cstdint>

/**
 * @brief The calls in engine functions the native renderer never enters that it makes itself, at the same point of the frame and through what
 * the call holds now (Util::VersionedRelocation::GetCallTarget). So a hook that another plugin put over CS's runs there. One CS's hook found there does not, since
 * CS's never calls on.
 */
namespace RenderGraph::Engine::Native::ChainedCalls
{
	struct Call
	{
		std::uint32_t se, ae, ae17;  // the offset in Main::RenderPlayerView
		const char* name;

		std::uintptr_t Site() const { return REL::RelocationID(35560, 36559).address() + Util::VersionedRelocation::Select(se, ae, ae17); }
	};

	inline constexpr Call kSetupSunAndSky{ 0xD3, 0xD3, 0xD3, "SetupSunAndSky" };
	inline constexpr Call kShadowCasterLights{ 0x1C4, 0x1C4, 0x1C4, "CalculateAndDrawShadowCasterLights" };
	inline constexpr Call kRenderShadowMaps{ 0x2EC, 0x2EC, 0x30A, "RenderShadowMaps" };
	inline constexpr Call kRenderDepth{ 0x395, 0x395, 0x3B3, "RenderDepth" };
	inline constexpr Call kRenderShadowMasks{ 0x39C, 0x39C, 0x3BA, "RenderShadowMasks" };
	inline constexpr Call kRenderPrecipitation{ 0x3A1, 0x3A1, 0x3BF, "RenderPrecipitation" };
	inline constexpr Call kRenderWorld{ 0x831, 0x841, 0x85E, "RenderWorld" };
	inline constexpr Call kRenderFirstPersonView{ 0x944, 0x954, 0x971, "RenderFirstPersonView" };
	inline constexpr Call kRenderScreenSplatter{ 0xA6A, 0xA73, 0xA90, "RenderScreenSplatter" };

	/** @brief CalculateAndDrawShadowCasterLights' call after its cull with the full frustum. */
	inline std::uintptr_t AfterFullFrustumSite() { return REL::RelocationID(100414, 107132).address() + (REL::Module::IsAE() ? 0x15A : 0x4B); }

	inline std::array<std::uintptr_t, 10> Sites()
	{
		return { kSetupSunAndSky.Site(), kShadowCasterLights.Site(), kRenderShadowMaps.Site(), kRenderDepth.Site(), kRenderShadowMasks.Site(),
			kRenderPrecipitation.Site(), kRenderWorld.Site(), kRenderFirstPersonView.Site(), kRenderScreenSplatter.Site(), AfterFullFrustumSite() };
	}
}
