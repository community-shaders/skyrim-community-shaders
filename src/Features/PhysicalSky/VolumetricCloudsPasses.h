#pragma once

#include "Features/PhysicalSky.h"
#include "RenderGraph/Port.h"

#include <array>
#include <cstdint>
#include <d3d11.h>
#include <memory>
#include <optional>
#include <string_view>

namespace GraphResources
{
	class Texture2D;
	class Texture3D;
}

namespace CloudInputs
{
	struct Inputs;
}

/**
* @brief Physical Sky's volumetric clouds, one client at the Prepass anchor before cs.physical-sky.
*
* Every dispatch a frame may take is a gated step, and the commit opens those the frame takes. The shadow volume and the cube are
* fixed targets that a copy at the end of the frame refreshes, so every reader reads one resource under one id.
* The full-resolution targets shrink to one texel while the clouds are off or idle, so their ids are always published.
* Render thread throughout.
*/
class VolumetricCloudsPasses : public RenderGraph::Port<VolumetricCloudsPasses>
{
public:
	static constexpr std::string_view kName = "Physical Sky clouds";

	// Published ids.
	static constexpr std::string_view kShadowVolumeId = "PhysicalSky::ShadowVolume";
	static constexpr std::string_view kCloudShadowMeanId = "PhysicalSky::CloudShadowMean";
	static constexpr std::string_view kVolTrId = "PhysicalSky::VolTr";
	static constexpr std::string_view kVolLumId = "PhysicalSky::VolLum";
	static constexpr std::string_view kVolAuxId = "PhysicalSky::VolAux";
	// Before the filter, for the deferred composite's aerial perspective. The runs write the two sets in turn (WrittenSlot).
	static constexpr std::string_view kVolTrCurrentId = "PhysicalSky::CloudTr";
	static constexpr std::string_view kVolLumCurrentId = "PhysicalSky::CloudLum";
	static constexpr std::string_view kVolTrCurrent1Id = "PhysicalSky::CloudHistoryTr";
	static constexpr std::string_view kVolLumCurrent1Id = "PhysicalSky::CloudHistoryLum";
	static constexpr std::string_view kVolCubeTrId = "PhysicalSky::VolCubeTr";
	static constexpr std::string_view kVolCubeLumId = "PhysicalSky::VolCubeLum";
	static constexpr std::string_view kVolCubeDepthId = "PhysicalSky::VolCubeDepth";
	static constexpr std::string_view kLightningChannelsId = "PhysicalSky::LightningChannels";
	static constexpr std::string_view kLightningReflectionId = "PhysicalSky::LightningReflection";

	/**
	* @brief Whether a submitted run wrote the bound versions of the screen targets, so that readers may read the published ids.
	* False from the frame a new version is bound, and while the clouds are off.
	*/
	static bool OutputsWritten();

	/** @brief The map sets of the adopted registration, for CloudPlacement::Bind. */
	static std::optional<CloudMapSets> AdoptedMapSets();

	/** @brief What the last staged frame read, for the settings page's preview. Null before the first. */
	static const CloudInputs::Inputs* LatestInputs();

	/** @brief The set the last committed run wrote: 0 for kVolTrCurrentId, 1 for kVolTrCurrent1Id. */
	static std::uint32_t WrittenSlot();

	/** @brief A cloud texture of a fixed size, born a_neutral, and published when a_publishedId is given. */
	static const GraphResources::Texture2D* MakeTexture2D(const D3D11_TEXTURE2D_DESC& a_desc, const char* a_name, std::string_view a_publishedId = {},
		const std::array<float, 4>& a_neutral = {});
	static const GraphResources::Texture3D* MakeTexture3D(const D3D11_TEXTURE3D_DESC& a_desc, const char* a_name, std::string_view a_publishedId = {},
		const std::array<float, 4>& a_neutral = {});

	/**
	* @brief A render-size target, born a_neutral. It has one texel while the clouds are off or don't hold their memory.
	* With a_lightning it also needs the lightning's memory, and its versions don't restart the clouds' history.
	*/
	static const GraphResources::Texture2D* MakeScreenTarget(const D3D11_TEXTURE2D_DESC& a_desc, const char* a_name, std::string_view a_publishedId,
		const std::array<float, 4>& a_neutral, bool a_lightning);

	/**
	* @brief A trace target, born a_neutral: a quarter of the render size, or that in tiles of a_tile texels.
	* A run writes it before it reads it, so a new version restarts nothing.
	*/
	static const GraphResources::Texture2D* MakeTraceTarget(const D3D11_TEXTURE2D_DESC& a_desc, const char* a_name, std::uint32_t a_tile,
		const std::array<float, 4>& a_neutral);

	/** @brief Keeps the screen targets' memory. Called in every frame the clouds are wanted. */
	static void WantScreenTargets();
	/** @brief Restarts the clouds' history in a frame that binds new versions of the screen targets. */
	void FollowVersions(PhysicalSky& a_feature);

	/** @brief Once a session, after the textures were made. A failure is fatal. */
	void Setup(const PhysicalSky& a_feature);

	struct Frame
	{
		const PhysicalSky::VolumetricCloudCB* cloud = nullptr;
		float2 textureDim, frameDim;
		std::uint32_t renderW = 0, renderH = 0, lowW = 0, lowH = 0;
		float3 camera;
		float2 boundaryOrigin, boundarySpacing, noiseWindOffset;
		float4 ambientPhase;  // AmbientPhase(msAlbedo) of the low cloud phase
		bool renderCirrus = false;
		bool voxelActive = false;
	};

	/** @brief Stages the frame's steps for the client's commit. The frame renders nothing until a registration is adopted. */
	void Stage(PhysicalSky& a_feature, const Frame& a_frame);

	/** @brief Adds the lightning query to the staged frame. False when the frame has none. */
	bool QueueLightningQuery();

	/** @brief The candidates of the last query. False until they arrive. */
	bool TakeLightningCandidates(std::array<float4, SkyLightning::kCandidates>& a_out);
	~VolumetricCloudsPasses();

	struct Impl;

private:
	friend class RenderGraph::Port<VolumetricCloudsPasses>;
	VolumetricCloudsPasses();

	std::shared_ptr<Impl> impl;
};
