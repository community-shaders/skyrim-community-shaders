#pragma once

// Physical Sky's pixel-stage resources. DCLF's draws read them as frame textures, and the engine draw families (sky, water) latch their
// heap indices per draw. While the sky does not render, or the clouds have written nothing yet, a draw reads a zero view. Zero adds nothing
// for any reader but the clouds', where it is zero transmittance, so PhysicalSkyPasses::BeginFrame keeps enableVolumetricClouds off until
// they are written.

#include "EnginePorts/Textures/GpuTextures.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "SceneRenderer/Api/Feature.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace DCLF::Integrations::PhysicalSky
{
	// The view medium's cloud depth (Common/ViewMedium.hlsli). t116 is DCLF's pixel object rows.
	inline constexpr std::uint32_t kMediumCloudDepthRegister = 105;

	/** @brief The registers the engine draw families latch, in Common/PhysicalSkyOrgHandles.hlsli's order. */
	inline constexpr std::array<std::uint32_t, 15> kLatchedTextureRegisters{ 61, 62, 63, 64, 66, 67, 69, 106, 109, 110, 111, 112, 113, 114, 115 };

	/**
	 * @brief PhysSkyOrgHandles (Common/PhysicalSkyOrgHandles.hlsli): the textures, SampTr and SampSv, then Atmosphere and Fog's medium
	 * (luminance, transmittance, parameters), which can replace the aerial perspective and the AP shadow.
	 */
	struct LatchedHandles
	{
		std::array<std::uint32_t, 16> textures{};
		std::array<std::uint32_t, 4> samplers{};
		std::array<std::uint32_t, 4> medium{};
		bool operator==(const LatchedHandles&) const = default;
	};
	static_assert(sizeof(LatchedHandles) == 96, "PhysSkyOrgHandles' layout");

	/** @brief The medium ids an engine draw family's client lists: the main view's, or with a_faces the reflection faces'. */
	std::vector<std::string> LatchedMediumIds(bool a_faces = false);

	/** @brief How an engine draw family reads a published id: false when its client cannot, with a_why set. */
	using ReadPublished = std::function<bool(std::string_view a_id, std::uint32_t& a_index, std::string& a_why)>;

	/**
	 * @brief Render thread, per batch. A texture that is not published gets a null view. While Physical Sky is not loaded its handles stay
	 * zero, since no shader declares them then. The medium is the main view's, or with a_faces the reflection faces'. With a_cloudDepth,
	 * medium[3] is the view medium's cloud depth (t105). False with a_why when a handle cannot be read: the batch can't be drawn.
	 */
	bool ResolveLatchedHandles(LatchedHandles& a_out, std::vector<std::shared_ptr<const void>>& a_owners, const ReadPublished& a_read, std::string& a_why,
		bool a_faces = false, bool a_cloudDepth = false);
}
