#pragma once

#include "Deferred.h"
#include "RenderGraph/Port.h"

#include <Render/OwnedDescriptorBinding.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <d3d11.h>
#include <memory>
#include <string_view>

struct PhysicalSky;

/**
* @brief Physical Sky on the render graph.
*
* - cs.physical-sky.luts at EarlyPrepass: the LUTs.
* - cs.physical-sky at Prepass: the aerial perspective shadow and the sky tail.
* - cs.physical-sky.composite at DeferredComposite, after cs.deferred: the aerial perspective and clouds on kMAIN.
* Run gates hold the dispatches, so a frame with the feature off dispatches nothing. A setup failure is fatal. Render thread.
*/
class PhysicalSkyPasses : public RenderGraph::Port<PhysicalSkyPasses>
{
public:
	static constexpr std::string_view kName = "Physical Sky";

	// Published ids.
	static constexpr std::string_view kDiskPhaseLutId = "PhysicalSky::DiskPhaseLut";
	static constexpr std::string_view kDirLightTransmittanceId = "PhysicalSky::DirLightTr";
	static constexpr std::string_view kTransmittanceLutId = "PhysicalSky::TransmittanceLut";
	static constexpr std::string_view kMultiscatterLutId = "PhysicalSky::MultiscatterLut";
	static constexpr std::string_view kSkyViewLutId = "PhysicalSky::SkyViewLut";
	static constexpr std::string_view kApLutId = "PhysicalSky::ApLut";
	static constexpr std::string_view kApShadowId = "PhysicalSky::ApShadow";
	static constexpr std::string_view kSkyTailId = "PhysicalSky::SkyTail";

	// LutGen's LUTGEN order, then the LUTs made elsewhere. DirLightTransmittance is one texel, written with the sky view.
	enum class Lut : std::uint32_t
	{
		Transmittance,
		Multiscatter,
		SkyView,
		AerialPerspective,
		DiskPhase,
		DirLightTransmittance,
		Count
	};

	/** @brief ShadowAccum's latch, and a region of the clouds' own. */
	struct ShadowLatch
	{
		Deferred::DirectionalShadowLightData light{};
		std::uint32_t lightCount = 0;
		std::uint32_t clear = 0;
		std::uint32_t pad0 = 0, pad1 = 0;
	};
	static_assert(sizeof(ShadowLatch) == 368 && offsetof(ShadowLatch, lightCount) == 352, "PhysicalSky/ApShadow.hlsli's latch layout");

	/** @brief Before Setup. The AP shadow is as large as a_main, the main target. */
	static void MakeTextures(const D3D11_TEXTURE2D_DESC& a_main);

	void Setup();

	// All linear.
	enum class Sampler : std::uint32_t
	{
		Transmittance,  // clamps
		SkyView,        // wraps around the horizon, clamps in height
		Noise,          // wraps
	};

	/** @brief After Setup. Its owner keeps the descriptor alive. */
	const org::OwnedDescriptorBinding& SamplerOf(Sampler a_sampler) const;

	/** @brief Queues the LUTs at EarlyPrepass. The disk phase LUT only when its constants changed. */
	void GenerateLuts(PhysicalSky& a_feature);

	/** @brief Stages the AP shadow at the feature's Prepass. */
	void AccumShadow(const PhysicalSky& a_feature);

	/** @brief Stages the AP composite at the feature's Prepass. */
	void StageComposite();

	/** @brief When ViewAtmosphere's composite asks for the sky tail. */
	void GenerateSkyTail();
	~PhysicalSkyPasses();

	struct Impl;

private:
	friend class RenderGraph::Port<PhysicalSkyPasses>;
	PhysicalSkyPasses();

	std::shared_ptr<Impl> impl;
};
