// Physical Sky: its pixel-stage resources as frame textures, and as the engine draw families' handles. The render thread's
// callbacks read the feature live.

// volk must precede every Vulkan header in this translation unit.
#include <rhi_interop_vulkan.h>

#include "Features/DrawcallLimitFix/Integrations/PhysicalSky/PhysicalSky.h"
#include "SceneRenderer/EngineAccess/Family/EngineDrawFamily.h"
#include "SceneRenderer/Extensions/IntegrationStatus.h"

#include "Globals.h"

#include "Features/PhysicalSky.h"
#include "Features/PhysicalSky/ORGPhysicalSky.h"
#include "Features/PhysicalSky/ORGVolumetricClouds.h"
#include "Features/ViewAtmosphere/ORGViewAtmosphere.h"
#include "Features/ViewAtmosphere/ORGViewAtmosphereReflection.h"
#include "RenderGraph/Native/Native.h"
#include "RenderGraph/PublishedResources.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

#include <format>

namespace DCLF::Integrations::PhysicalSky
{
	namespace
	{
		using PhysSkyKind = GpuTextures::ViewKind;

		template <class T>
		ID3D11ShaderResourceView* PhysSkySrvOf(const T& a_texture)
		{
			return a_texture ? a_texture->srv.get() : nullptr;
		}

		/** @brief Where a slot's texture comes from. */
		struct PhysSkySlot
		{
			bool lut = false;  // a graph twin, exported, in every graph mode
			ID3D11ShaderResourceView* (*srv)(const ::PhysicalSky& a_sky) = nullptr;
		};

		// kOrgTextureRegisters' textures, in that order.
		const std::array<PhysSkySlot, kOrgTextureRegisters.size()> kPhysSkySlots{ {
			{ true, [](const ::PhysicalSky& a_sky) { return PhysSkySrvOf(a_sky.texTrLut); } },
			{ true, [](const ::PhysicalSky& a_sky) { return PhysSkySrvOf(a_sky.texSvLut); } },
			{ true, [](const ::PhysicalSky& a_sky) { return PhysSkySrvOf(a_sky.texApLut); } },
			{ false, [](const ::PhysicalSky& a_sky) { return PhysSkySrvOf(a_sky.texApShadow); } },
			{ false, [](const ::PhysicalSky& a_sky) { return PhysSkySrvOf(a_sky.texSkyTail); } },
			{ false, [](const ::PhysicalSky& a_sky) { return PhysSkySrvOf(a_sky.texVolCubeAux); } },
			{ false, [](const ::PhysicalSky& a_sky) { return PhysSkySrvOf(a_sky.texCloudShadowMean); } },
			{ true, [](const ::PhysicalSky& a_sky) { return PhysSkySrvOf(a_sky.texDiskPhaseLut); } },
			{ false, [](const ::PhysicalSky& a_sky) { return PhysSkySrvOf(a_sky.texLightningCubeLum); } },
			// The filtered targets, which the feature binds at t110 and t111 for engine draws.
			{ false, [](const ::PhysicalSky& a_sky) { return PhysSkySrvOf(a_sky.texVolFilteredTr); } },
			{ false, [](const ::PhysicalSky& a_sky) { return PhysSkySrvOf(a_sky.texVolFilteredLum); } },
			{ false, [](const ::PhysicalSky& a_sky) { return PhysSkySrvOf(a_sky.texShadowVolume); } },
			{ false, [](const ::PhysicalSky& a_sky) { return PhysSkySrvOf(a_sky.texLightningChannels); } },
			{ false, [](const ::PhysicalSky& a_sky) { return PhysSkySrvOf(a_sky.texVolCubeTr); } },
			{ false, [](const ::PhysicalSky& a_sky) { return PhysSkySrvOf(a_sky.texVolCubeLum); } },
		} };

		// The graph twins' published ids, by slot: the LUTs, the AP shadow, the sky tail and the clouds' outputs.
		constexpr std::array<std::string_view, kOrgTextureRegisters.size()> kPhysSkySlotIds{ ORGPhysicalSky::kTransmittanceLutId, ORGPhysicalSky::kSkyViewLutId,
			ORGPhysicalSky::kApLutId, ORGPhysicalSky::kApShadowId, ORGPhysicalSky::kSkyTailId, ORGVolumetricClouds::kVolCubeDepthId,
			ORGVolumetricClouds::kCloudShadowMeanId, ORGPhysicalSky::kDiskPhaseLutId, ORGVolumetricClouds::kLightningReflectionId, ORGVolumetricClouds::kVolTrId,
			ORGVolumetricClouds::kVolLumId, ORGVolumetricClouds::kShadowVolumeId, ORGVolumetricClouds::kLightningChannelsId, ORGVolumetricClouds::kVolCubeTrId,
			ORGVolumetricClouds::kVolCubeLumId };

		constexpr std::size_t PhysSkySlotOf(std::uint32_t a_register)
		{
			for (std::size_t i = 0; i < kOrgTextureRegisters.size(); ++i)
				if (kOrgTextureRegisters[i] == a_register)
					return i;
			return kOrgTextureRegisters.size();
		}

		template <std::uint32_t Register>
		void* PhysSkyFrameView()
		{
			// A null view keeps the commit's capture, which in guest mode is what the feature binds.
			return OrgView(PhysSkySlotOf(Register));
		}

		// The view medium's cloud depth. D3D11 binds it at t116 after the medium composite, so no capture holds it at t105.
		// It is the clouds' published filtered aux target in every graph mode.
		void* PhysSkyMediumCloudDepthView()
		{
			const auto& sky = globals::features::physicalSky;
			auto* srv = sky.IsActive() && sky.VolumetricCloudsEnabled() && sky.texVolFilteredAux && ORGVolumetricClouds::OutputsWritten() ?
			                sky.texVolFilteredAux->srv.get() :
			                nullptr;
			return srv && PublishedResources::IsExportOf(srv, ORGVolumetricClouds::kVolAuxId) ? srv : GpuTextures::NullView(PhysSkyKind::Texture2D);
		}

		template <std::uint32_t Register>
		void RegisterPhysSkySlot(Api::InstallContext& a_context, std::string_view a_name)
		{
			constexpr std::size_t slot = PhysSkySlotOf(Register);
			static_assert(slot < kOrgTextureRegisters.size());
			a_context.RegisterFrameTexture(
				{ .name = a_name, .textureRegister = Register, .view = &PhysSkyFrameView<Register>, .capturedWhenNull = true, .graphResources = { kPhysSkySlotIds[slot] } });
		}

		// The LUTs' views are the twins' exports, so commits read them ordered after the LUT passes at EarlyPrepass.
		void Install(Api::InstallContext& a_context)
		{
			RegisterPhysSkySlot<kTransmittanceRegister>(a_context, "physical sky transmittance");
			RegisterPhysSkySlot<kSkyViewRegister>(a_context, "physical sky sky-view");
			RegisterPhysSkySlot<kAerialPerspectiveRegister>(a_context, "physical sky aerial perspective");
			RegisterPhysSkySlot<kApShadowRegister>(a_context, "physical sky aerial perspective shadow");
			RegisterPhysSkySlot<kSkyTailRegister>(a_context, "physical sky sky tail");
			RegisterPhysSkySlot<kVolCubeDepthRegister>(a_context, "physical sky cloud cube depth");
			RegisterPhysSkySlot<kShadowMeanRegister>(a_context, "physical sky cloud shadow mean");
			RegisterPhysSkySlot<kDiskPhaseRegister>(a_context, "physical sky disk phase");
			RegisterPhysSkySlot<kLightningReflectionRegister>(a_context, "physical sky lightning reflection");
			RegisterPhysSkySlot<kVolTrRegister>(a_context, "physical sky cloud transmittance");
			RegisterPhysSkySlot<kVolLumRegister>(a_context, "physical sky cloud luminance");
			RegisterPhysSkySlot<kShadowVolumeRegister>(a_context, "physical sky cloud shadow volume");
			RegisterPhysSkySlot<kLightningChannelsRegister>(a_context, "physical sky lightning channels");
			RegisterPhysSkySlot<kVolCubeTrRegister>(a_context, "physical sky cloud cube transmittance");
			RegisterPhysSkySlot<kVolCubeLumRegister>(a_context, "physical sky cloud cube luminance");
			a_context.RegisterFrameTexture({ .name = "physical sky medium cloud depth",
				.textureRegister = kMediumCloudDepthRegister,
				.view = &PhysSkyMediumCloudDepthView,
				.graphResources = { ORGVolumetricClouds::kVolAuxId } });
		}
	}

	ID3D11ShaderResourceView* OrgView(std::size_t a_slot)
	{
		if (a_slot >= kPhysSkySlots.size())
			return nullptr;
		const auto& sky = globals::features::physicalSky;
		const auto& slot = kPhysSkySlots[a_slot];
		auto* srv = sky.loaded && sky.cbData.enabled ? slot.srv(sky) : nullptr;
		if (!srv)
			return GpuTextures::NullView(kOrgTextureKinds[a_slot]);
		// The clouds' outputs hold nothing before the cloud client's first run writes them.
		const auto id = kPhysSkySlotIds[a_slot];
		const bool cloud = !slot.lut && id != ORGPhysicalSky::kApShadowId && id != ORGPhysicalSky::kSkyTailId;
		if (cloud && !ORGVolumetricClouds::OutputsWritten())
			return GpuTextures::NullView(kOrgTextureKinds[a_slot]);
		// The LUTs are graph textures in every graph mode. So are the AP shadow, the sky tail and the clouds' outputs while their
		// twins are the textures.
		if (slot.lut || (!kPhysSkySlotIds[a_slot].empty() && PublishedResources::IsExportOf(srv, kPhysSkySlotIds[a_slot])))
			return srv;
		// Native mode runs none of the D3D11 passes that write the rest.
		if (RenderGraph::Engine::Native::Active())
			return GpuTextures::NullView(kOrgTextureKinds[a_slot]);
		return nullptr;
	}

	std::vector<std::string> OrgMediumIds(bool a_faces)
	{
		if (a_faces)
			return { std::string(ORGViewAtmosphereReflection::kLuminanceId), std::string(ORGViewAtmosphereReflection::kTransmittanceId),
				std::string(ORGViewAtmosphereReflection::kParametersId) };
		return { std::string(ORGViewAtmosphere::kLuminanceId), std::string(ORGViewAtmosphere::kTransmittanceId), std::string(ORGViewAtmosphere::kParametersId) };
	}

	namespace
	{
		/**
		 * @brief The medium's handles, as DCLF's frame textures at t104, t107 and t108 pick them: the main medium while it is published,
		 * the reflection medium (published at setup, its parameters saying no medium on runs it does not run) for the faces, else null
		 * views, which read as no medium.
		 */
		bool ResolveMedium(OrgHandles& a_out, std::vector<std::shared_ptr<const void>>& a_owners, const ReadPublished& a_read, std::string& a_why, bool a_faces)
		{
			const bool published = a_faces ? PublishedResources::IsPublished(ORGViewAtmosphereReflection::kParametersId) : ORGViewAtmosphere::Get().MediumPublished();
			if (published) {
				const std::array<std::string_view, 3> main{ ORGViewAtmosphere::kLuminanceId, ORGViewAtmosphere::kTransmittanceId, ORGViewAtmosphere::kParametersId };
				const std::array<std::string_view, 3> faces{ ORGViewAtmosphereReflection::kLuminanceId, ORGViewAtmosphereReflection::kTransmittanceId,
					ORGViewAtmosphereReflection::kParametersId };
				const auto& ids = a_faces ? faces : main;
				for (std::size_t i = 0; i < ids.size(); ++i) {
					std::string why;
					if (!a_read(ids[i], a_out.medium[i], why)) {
						a_why = std::format("Atmosphere and Fog's '{}': {}", ids[i], why);
						return false;
					}
				}
				return true;
			}
			const std::array<GpuTextures::ViewKind, 3> kinds{ GpuTextures::ViewKind::Texture3D, GpuTextures::ViewKind::Texture3D, GpuTextures::ViewKind::Buffer };
			for (std::size_t i = 0; i < kinds.size(); ++i) {
				auto binding = GpuTextures::Get().NullOf(kinds[i]);
				if (binding.index == GpuTextures::kInvalid) {
					a_why = "Atmosphere and Fog's medium has no null view";
					return false;
				}
				a_out.medium[i] = binding.index;
				if (binding.owner)
					a_owners.push_back(std::move(binding.owner));
			}
			return true;
		}

		/** @brief The view medium's cloud depth into medium[3], as DCLF's frame texture at t105 picks it. */
		bool ResolveCloudDepth(OrgHandles& a_out, std::vector<std::shared_ptr<const void>>& a_owners, const ReadPublished& a_read, std::string& a_why)
		{
			const auto tag = GpuTextures::Tag(GpuTextures::Source::FamilyHeader, 4 + static_cast<std::uint32_t>(kOrgTextureRegisters.size()));
			auto* view = static_cast<ID3D11ShaderResourceView*>(PhysSkyMediumCloudDepthView());
			Family::Header header;
			GpuTextures::ResolveFailure failure = GpuTextures::ResolveFailure::None;
			if (Family::ResolveHeaderView(view, PhysSkyKind::Texture2D, tag, header, a_owners, &failure) != Family::HeaderResult::Ok) {
				a_why = std::format("Physical Sky's t{} cannot be read: {}", kMediumCloudDepthRegister,
					GpuTextures::DescribeFailure(view, kMediumCloudDepthRegister, failure));
				return false;
			}
			a_out.medium[3] = header.index;
			if (header.publishedId.empty())
				return true;
			std::string why;
			if (!a_read(header.publishedId, a_out.medium[3], why)) {
				a_why = std::format("Physical Sky's t{} holds '{}': {}", kMediumCloudDepthRegister, header.publishedId, why);
				return false;
			}
			return true;
		}
	}

	bool ResolveOrgHandles(OrgHandles& a_out, std::vector<std::shared_ptr<const void>>& a_owners, const ReadPublished& a_read, std::string& a_why, bool a_faces,
		bool a_cloudDepth)
	{
		a_out = {};
		// The medium is Atmosphere and Fog's, which height fog alone can run, so it is resolved without Physical Sky too.
		if (!ResolveMedium(a_out, a_owners, a_read, a_why, a_faces))
			return false;
		if (!globals::features::physicalSky.loaded)
			return true;
		if (a_cloudDepth && !ResolveCloudDepth(a_out, a_owners, a_read, a_why))
			return false;
		for (std::size_t i = 0; i < kOrgTextureRegisters.size(); ++i) {
			const std::uint32_t r = kOrgTextureRegisters[i];
			const auto tag = GpuTextures::Tag(GpuTextures::Source::FamilyHeader, 4 + static_cast<std::uint32_t>(i));
			// The graph's view, else the feature's own texture, which D3D11 binds there in guest mode.
			auto* view = OrgView(i);
			if (!view)
				view = kPhysSkySlots[i].srv(globals::features::physicalSky);
			Family::Header header;
			GpuTextures::ResolveFailure failure = GpuTextures::ResolveFailure::None;
			const auto result = Family::ResolveHeaderView(view, kOrgTextureKinds[i], tag, header, a_owners, &failure);
			if (result != Family::HeaderResult::Ok) {
				a_why = std::format("Physical Sky's t{} cannot be read: {}", r,
					result == Family::HeaderResult::Buffer ? std::string("a D3D11 buffer") : GpuTextures::DescribeFailure(view, r, failure));
				return false;
			}
			const auto& published = header.publishedId;
			a_out.textures[i] = header.index;
			if (published.empty())
				continue;
			std::string why;
			if (!a_read(published, a_out.textures[i], why)) {
				a_why = std::format("Physical Sky's t{} holds '{}': {}", r, published, why);
				return false;
			}
		}
		const auto& graph = ORGPhysicalSky::Get();
		for (const auto [at, which] : { std::pair{ 0, ORGPhysicalSky::Sampler::Transmittance }, std::pair{ 1, ORGPhysicalSky::Sampler::SkyView } }) {
			std::shared_ptr<const void> owner;
			a_out.samplers[at] = graph.SamplerIndex(which, &owner);
			if (a_out.samplers[at] == ORGPhysicalSky::kNoSampler) {
				a_why = "Physical Sky's samplers are not on the render graph (its LUTs stayed on D3D11)";
				return false;
			}
			a_owners.push_back(std::move(owner));
		}
		return true;
	}

	Api::Feature Integration()
	{
		return { .name = "physical sky", .install = &Install, .status = [] { return FeatureStatus(globals::features::physicalSky); } };
	}
}
