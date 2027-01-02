#include "Features/DrawcallLimitFix/Integrations/IntegrationList.h"
#include "Features/DrawcallLimitFix/Integrations/PhysicalSky/PhysicalSky.h"
#include "Features/DrawcallLimitFix/Integrations/PhysicalSky/StormReplacement.h"
#include "SceneRenderer/Extensions/IntegrationStatus.h"

#include "Globals.h"

#include "Features/PhysicalSky.h"
#include "Features/PhysicalSky/PhysicalSkyPasses.h"
#include "Features/PhysicalSky/VolumetricCloudsPasses.h"
#include "Features/ViewAtmosphere.h"
#include "Features/ViewAtmosphere/ViewAtmospherePasses.h"
#include "Features/ViewAtmosphere/ViewAtmosphereReflection.h"
#include "RenderGraph/PublishedResources.h"

#include <Render/Runtime/NullViews.h>

#include <format>
#include <utility>

namespace DCLF::Integrations::PhysicalSky
{
	namespace
	{
		using PhysSkyKind = GpuTextures::ViewKind;

		struct PhysSkySlot
		{
			std::string_view name;
			std::string_view id;
			PhysSkyKind kind = PhysSkyKind::Texture2D;  // as Physical Sky's header declares the register
			bool cloud = false;                         // one of the clouds' outputs
		};

		// In kLatchedTextureRegisters' order. The two cloud targets of the main view are the filtered ones.
		constexpr std::array<PhysSkySlot, kLatchedTextureRegisters.size()> kPhysSkySlots{ {
			{ "physical sky transmittance", PhysicalSkyPasses::kTransmittanceLutId },
			{ "physical sky sky-view", PhysicalSkyPasses::kSkyViewLutId },
			{ "physical sky aerial perspective", PhysicalSkyPasses::kApLutId, PhysSkyKind::Texture3D },
			{ "physical sky aerial perspective shadow", PhysicalSkyPasses::kApShadowId },
			{ "physical sky sky tail", PhysicalSkyPasses::kSkyTailId },
			{ "physical sky cloud cube depth", VolumetricCloudsPasses::kVolCubeDepthId, PhysSkyKind::Cube, true },
			{ "physical sky cloud shadow mean", VolumetricCloudsPasses::kCloudShadowMeanId, PhysSkyKind::Texture2D, true },
			{ "physical sky disk phase", PhysicalSkyPasses::kDiskPhaseLutId },
			{ "physical sky lightning reflection", VolumetricCloudsPasses::kLightningReflectionId, PhysSkyKind::Cube, true },
			{ "physical sky cloud transmittance", VolumetricCloudsPasses::kVolTrId, PhysSkyKind::Texture2D, true },
			{ "physical sky cloud luminance", VolumetricCloudsPasses::kVolLumId, PhysSkyKind::Texture2D, true },
			{ "physical sky cloud shadow volume", VolumetricCloudsPasses::kShadowVolumeId, PhysSkyKind::Texture3D, true },
			{ "physical sky lightning channels", VolumetricCloudsPasses::kLightningChannelsId, PhysSkyKind::Texture2D, true },
			{ "physical sky cloud cube transmittance", VolumetricCloudsPasses::kVolCubeTrId, PhysSkyKind::Cube, true },
			{ "physical sky cloud cube luminance", VolumetricCloudsPasses::kVolCubeLumId, PhysSkyKind::Cube, true },
		} };

		// Empty for a zero view. The clouds' outputs hold nothing before the cloud client's first run.
		std::string_view PhysSkyIdOf(const PhysSkySlot& a_slot)
		{
			const auto& sky = globals::features::physicalSky;
			if (!sky.loaded || !sky.cbData.enabled || (a_slot.cloud && !VolumetricCloudsPasses::OutputsWritten()))
				return {};
			return a_slot.id;
		}

		std::string_view PhysSkyMediumCloudDepthId()
		{
			const auto& sky = globals::features::physicalSky;
			return sky.IsActive() && sky.VolumetricCloudsEnabled() && VolumetricCloudsPasses::OutputsWritten() ? VolumetricCloudsPasses::kVolAuxId : std::string_view{};
		}

		std::string_view PhysSkyDirLightTransmittanceId()
		{
			const auto& sky = globals::features::physicalSky;
			return sky.loaded && sky.cbData.enabled ? PhysicalSkyPasses::kDirLightTransmittanceId : std::string_view{};
		}

		template <std::size_t Slot>
		void RegisterPhysSkySlot(Api::InstallContext& a_context)
		{
			constexpr PhysSkySlot slot = kPhysSkySlots[Slot];
			a_context.RegisterFrameTexture({ .name = slot.name,
				.textureRegister = kLatchedTextureRegisters[Slot],
				.faces = true,
				.graphResources = { slot.id },
				.graphId = [] { return PhysSkyIdOf(kPhysSkySlots[Slot]); },
				.declared = GpuTextures::NullKindOf(slot.kind) });
		}

		void Install(Api::InstallContext& a_context)
		{
			[&]<std::size_t... Slots>(std::index_sequence<Slots...>) {
				(RegisterPhysSkySlot<Slots>(a_context), ...);
			}(std::make_index_sequence<kPhysSkySlots.size()>{});
			// Only the object and grass shaders read it (PHYSSKY_CACHED_DIRLIGHT_TR).
			a_context.RegisterFrameTexture({ .name = "physical sky sun transmittance",
				.textureRegister = 54,
				.faces = true,
				.graphResources = { PhysicalSkyPasses::kDirLightTransmittanceId },
				.graphId = &PhysSkyDirLightTransmittanceId });
			a_context.RegisterFrameTexture({ .name = "physical sky medium cloud depth",
				.textureRegister = kMediumCloudDepthRegister,
				.faces = true,
				.graphResources = { VolumetricCloudsPasses::kVolAuxId },
				.graphId = &PhysSkyMediumCloudDepthId });
			StormReplacement::Register(a_context);
		}
	}

	namespace
	{
		using MediumIds = std::array<std::string_view, 3>;
		constexpr MediumIds kMainMediumIds{ ViewAtmospherePasses::kLuminanceId, ViewAtmospherePasses::kTransmittanceId, ViewAtmospherePasses::kParametersId };
		constexpr MediumIds kFacesMediumIds{ ViewAtmosphereReflection::kLuminanceId, ViewAtmosphereReflection::kTransmittanceId, ViewAtmosphereReflection::kParametersId };

		/** @brief As DCLF's frame textures at t104, t107 and t108 (ViewAtmosphereIntegration.cpp). Null views read as no medium. */
		bool ResolveMedium(LatchedHandles& a_out, const ReadPublished& a_read, std::string& a_why, bool a_faces)
		{
			const bool published = a_faces ? PublishedResources::IsPublished(ViewAtmosphereReflection::kParametersId) : globals::features::viewAtmosphere.loaded;
			if (published) {
				const auto& ids = a_faces ? kFacesMediumIds : kMainMediumIds;
				for (std::size_t i = 0; i < ids.size(); ++i) {
					std::string why;
					if (!a_read(ids[i], a_out.medium[i], why)) {
						a_why = std::format("Atmosphere and Fog's '{}': {}", ids[i], why);
						return false;
					}
				}
				return true;
			}
			constexpr std::array kKinds{ PhysSkyKind::Texture3D, PhysSkyKind::Texture3D, PhysSkyKind::Buffer };
			for (std::size_t i = 0; i < kKinds.size(); ++i)
				a_out.medium[i] = GpuTextures::Get().NullIndex(kKinds[i]);
			return true;
		}

		/** @brief a_id while it is published, else the null view of a_kind. */
		bool ResolveTexture(std::string_view a_id, PhysSkyKind a_kind, std::uint32_t a_register, std::uint32_t& a_out,
			const ReadPublished& a_read, std::string& a_why)
		{
			if (!a_id.empty() && PublishedResources::IsPublished(a_id)) {
				std::string why;
				if (a_read(a_id, a_out, why))
					return true;
				a_why = std::format("Physical Sky's t{} holds '{}': {}", a_register, a_id, why);
				return false;
			}
			a_out = GpuTextures::Get().NullIndex(a_kind);
			return true;
		}
	}

	std::vector<std::string> LatchedMediumIds(bool a_faces)
	{
		const auto& ids = a_faces ? kFacesMediumIds : kMainMediumIds;
		return std::vector<std::string>(ids.begin(), ids.end());
	}

	bool ResolveLatchedHandles(LatchedHandles& a_out, std::vector<std::shared_ptr<const void>>& a_owners, const ReadPublished& a_read, std::string& a_why, bool a_faces,
		bool a_cloudDepth)
	{
		a_out = {};
		// The medium is Atmosphere and Fog's, which height fog alone can run, so it is resolved without Physical Sky too.
		if (!ResolveMedium(a_out, a_read, a_why, a_faces))
			return false;
		if (!globals::features::physicalSky.loaded)
			return true;
		if (a_cloudDepth &&
			!ResolveTexture(PhysSkyMediumCloudDepthId(), PhysSkyKind::Texture2D, kMediumCloudDepthRegister, a_out.medium[3], a_read, a_why))
			return false;
		for (std::size_t i = 0; i < kLatchedTextureRegisters.size(); ++i)
			if (!ResolveTexture(PhysSkyIdOf(kPhysSkySlots[i]), kPhysSkySlots[i].kind, kLatchedTextureRegisters[i], a_out.textures[i], a_read, a_why))
				return false;
		const auto& graph = PhysicalSkyPasses::Get();
		for (const auto [at, which] : { std::pair{ 0, PhysicalSkyPasses::Sampler::Transmittance }, std::pair{ 1, PhysicalSkyPasses::Sampler::SkyView } }) {
			const auto& sampler = graph.SamplerOf(which);
			a_out.samplers[at] = sampler.Index();
			a_owners.push_back(sampler.Owner());
		}
		return true;
	}

	Api::Feature Integration()
	{
		return { .name = "physical sky", .install = &Install, .status = [] { return FeatureStatus(globals::features::physicalSky); } };
	}
}
