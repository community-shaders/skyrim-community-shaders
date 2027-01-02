// The terrain virtual texture's bake view and its frame textures. Render thread, except the join rules and DrawsLand.

#include "SceneRenderer/Render/Epochs/ViewEpoch.h"

#include "Features/DrawcallLimitFix/Integrations/ExtendedMaterials/ExtendedMaterials.h"
#include "Features/DrawcallLimitFix/Integrations/IntegrationList.h"
#include "SceneRenderer/Extensions/IntegrationStatus.h"
#include "SceneRenderer/Extensions/ObjectContributors.h"
#include "SceneRenderer/Extensions/Views.h"

#include "Features/ExtendedMaterials.h"
#include "Features/ExtendedMaterials/TerrainPages.h"
#include "Features/ExtendedMaterials/TerrainVTPasses.h"
#include "Features/TerrainBlending.h"
#include "RenderGraph/AnchorPasses.h"
#include "SceneRenderer/Gpu/Pipelines/DrawPipelines.h"
#include "SceneRenderer/Render/IndirectDraws.h"
#include "ShaderCache.h"
#include "Snapshot/ShadowCameras.h"
#include "State.h"
#include "Utils/Zones.h"

#include <Render/Runtime/NullViews.h>
#include <algorithm>
#include <array>
#include <cstring>
#include <string>

namespace DCLF::Integrations::ExtendedMaterials
{
	namespace
	{
		using ViewSubmit = IndirectDraws::ViewSubmit;

		constexpr std::uint32_t kFaces = ::TerrainVTPasses::kMaxBakes;
		constexpr std::uint32_t kTile = TerrainVT::kTileTexels;
		// The depth range around the world's zero height: more than any worldspace's land.
		constexpr float kHeightRange = 262144.0f;

		// Set at install.
		Api::ViewSetId gView;
		Api::ReferenceFactId restsFact;

		struct BakeState
		{
			IndirectDraws::ViewDrawsSeen seen;
			// The page lane's: only TerrainPages::SeeLand's callback uses it, one scene at a time.
			std::shared_ptr<IndirectDraws::ViewBounds> bounds = std::make_shared<IndirectDraws::ViewBounds>();
		};
		BakeState& State()
		{
			static BakeState state;
			return state;
		}

		bool LandPipelines(const Api::ProgramKey& a_key, Api::ViewSetPipeline&)
		{
			using Technique = SIE::ShaderCache::LightingShaderTechniques;
			const auto technique = SIE::ShaderCache::GetLightingTechnique(a_key.passDescriptor);
			return technique == Technique::MTLand || technique == Technique::MTLandLODBlend;
		}

		Api::ViewContribution Contribution()
		{
			return { .membership = Api::ViewMembership::LodTechniques,
				// The image is mirrored as a cube face's is (PageCamera), so front faces are the ones that wind the other way.
				.keys = { .keyFlags = kForwardKeyTerrainBake, .cullBackFaces = false, .pixelDefine = "EM_VT_BAKE" },
				.shape = { .faces = kFaces,
					.viewBits = Draws::kViewMain,
					.name = "terrain-vt",
					.prefix = "cs.dclf.terrain-vt",
					.blocks = "page-blocks",
					.target = "land",
					.width = kTile,
					.height = kTile,
					.targets = Api::ViewTargets::Owned },
				.pipelines = &LandPipelines };
		}

		/** @brief Orthographic, straight down, with the page's minimum corner at the tile's first texel, as TerrainVTLodBake.ps.hlsl maps them. */
		ShadowCameras::Camera PageCamera(const TerrainVT::WorldRect& rect)
		{
			ShadowCameras::Camera camera;
			auto& view = camera.view;
			view[0] = view[5] = view[10] = view[15] = 1.0f;
			auto& proj = camera.proj;
			proj[0] = static_cast<float>(2.0 / (rect.maxX - rect.minX));
			proj[5] = static_cast<float>(-2.0 / (rect.maxY - rect.minY));
			proj[10] = -1.0f / kHeightRange;
			proj[14] = 0.5f;
			proj[15] = 1.0f;
			camera.viewProj = proj;
			camera.eye = { static_cast<float>((rect.minX + rect.maxX) * 0.5), static_cast<float>((rect.minY + rect.maxY) * 0.5), 0.0f };
			return camera;
		}

		void Prepare(const Api::ViewPointContext& a_context)
		{
			auto& draws = IndirectDraws::Get();
			const auto* state = draws.ViewState(gView);
			if (!state)
				return;
			const auto& feature = globals::features::extendedMaterials;
			const auto* land = ::TerrainVTPasses::Get().LandTarget();
			if (!feature.TerrainVTActive())
				return;
			const ForwardTargets targets{ ::TerrainVTPasses::kLandFormat, DXGI_FORMAT_D32_FLOAT };
			if (!(state->targets == targets)) {
				draws.SetViewOwnedTarget(gView, ::RenderGraph::AnchorPasses::TextureOf(*land));
				draws.SetViewTargets(gView, targets);
				draws.PostViewInputs();
			}
			DrawPipelines::Get().SetViewForwardTargets(gView, targets);
			(void)draws.ResolveViewPipelines(gView, *a_context.tables, a_context.catalog, {});
			if (draws.SetUpView(gView))
				draws.ImportViewTarget(gView);
		}

		void Execute(const Api::ViewPointContext&)
		{
			auto& feature = globals::features::extendedMaterials;
			auto& draws = IndirectDraws::Get();
			if (!draws.ViewState(gView) || !feature.TerrainVTActive())
				return;
			DCLF_ZONE("CS.DCLF.ExecuteTerrainBake");
			auto& state = State();
			// Indoors there is no land to page. The next scene outdoors is another one, so it is captured.
			if (!feature.terrainPages->HasWorld())
				return;
			// The scene first, also in a frame without pages: a quad whose textures sharpened makes its pages stale.
			if (auto scene = draws.CaptureViewDraws(gView, 0, state.seen)) {
				feature.terrainPages->SeeLand([scene = std::move(scene), bounds = state.bounds](std::vector<TerrainVTBake::GraphQuad>& a_quads) {
					IndirectDraws::VisitViewDraws(*scene, kObjectLandBlend, *bounds, [&](const IndirectDraws::ViewDraw& a_draw) {
						a_quads.push_back({ a_draw.bound[0], a_draw.bound[1], a_draw.materialVersion });
					});
				});
			}
			const auto* plan = feature.terrainPages->LandToDraw();
			if (!plan)
				return;
			using NotDrawn = ::TerrainPages::NotDrawn;
			const auto skip = [&](NotDrawn a_why) { feature.terrainPages->LandNotDrawn(a_why); };
			if (!draws.ViewCovered(gView))
				return skip(NotDrawn::NotCovered);
			static std::array<std::array<std::byte, Draws::kViewBlockBytes>, kFaces> blocks;
			std::array<Draws::ViewFace, kFaces> faces{};
			for (std::uint32_t i = 0; i < std::min<std::size_t>(plan->pages.size(), kFaces); ++i) {
				if (!plan->pages[i].land)
					continue;
				const auto camera = PageCamera(plan->pages[i].rect);
				Draws::PerFrameBlock(camera, Draws::FrameBlockNow(), false, nullptr, blocks[i].data());
				const auto* floats = reinterpret_cast<const float*>(blocks[i].data());
				auto& face = faces[i];
				face.drawn = true;
				face.block = std::span(blocks[i].data(), ShadowCameras::kBlockBytes);
				std::memcpy(face.viewProj.data(), floats + 32, sizeof(face.viewProj));
				face.eye = { camera.eye[0], camera.eye[1], camera.eye[2] };
			}
			IndirectDraws::ViewListed listed;
			if (draws.TakeViewInputs(gView, IndirectDraws::ViewInputsFrom::DepthThisFrame, listed) != IndirectDraws::ViewInputsTaken::Taken)
				return skip(NotDrawn::StaleInputs);
			if (!FrameIndirectStateValid())
				return skip(NotDrawn::NoResources);
			switch (draws.SubmitViewEpoch(gView, 0, listed, faces)) {
			case ViewSubmit::NoRevision:
				return skip(NotDrawn::NotCovered);
			case ViewSubmit::NoOwners:
				return skip(NotDrawn::NoResources);
			case ViewSubmit::Failed:
				logger::error("[DCLF] the terrain bake's epoch failed");
				return skip(NotDrawn::Failed);
			case ViewSubmit::Submitted:
				break;
			}
			feature.terrainPages->LandDrawn();
		}

		void Lines(std::string& a_text)
		{
			if (const auto& pages = globals::features::extendedMaterials.terrainPages)
				a_text += pages->Describe() + "\n";
		}

		// On the capturing thread. What rests on the ground rather than grows out of it, so it doesn't fade into it.
		bool RestsOnGround(const RE::TESObjectREFR& a_reference)
		{
			if (a_reference.IsActor())
				return true;
			const auto* base = const_cast<RE::TESObjectREFR&>(a_reference).GetBaseObject();
			return base && (base->IsInventoryObject() || base->Is(RE::FormType::Container, RE::FormType::MovableStatic, RE::FormType::Furniture, RE::FormType::Door));
		}

		bool KeepsOutOfGround(const Api::LightingJoinView& a_view)
		{
			using Flag = RE::BSShaderProperty::EShaderPropertyFlag;
			if (!globals::features::extendedMaterials.terrainPages)
				return false;
			// A decal lies on what is under it, a few units above the ground at most, so the ground would cover it in patches. A mesh's snow layer
			// can have the flag too, but it fades with its mesh.
			constexpr auto kNoBlend = static_cast<std::uint64_t>(Flag::kNoTransparencyMultiSample) | static_cast<std::uint64_t>(Flag::kDynamicDecal);
			constexpr auto kDecal = static_cast<std::uint64_t>(Flag::kDecal), kSnowLayer = static_cast<std::uint64_t>(Flag::kMultiIndexSnow);
			const std::uint64_t flags = a_view.PropertyFlags();
			return (flags & kNoBlend) != 0 || (flags & (kDecal | kSnowLayer)) == kDecal || a_view.Fact(restsFact);
		}

		void Install(Api::InstallContext& a_context)
		{
			gView = a_context.RegisterView(Contribution());
			a_context.RegisterViewWork({ .view = gView, .point = Api::ViewPoint::FrameStartAfterTreeLod, .run = &Prepare });
			a_context.RegisterViewWork({ .view = gView, .point = Api::ViewPoint::DepthSubmitted, .run = &Execute });
			a_context.RegisterReportLines({ .name = "terrain pages", .text = &Lines });

			using NullKind = org::runtime::NullViewKind;
			using Passes = ::TerrainVTPasses;
			a_context.RegisterFrameTexture({ .name = "terrain virtual texture page table", .textureRegister = 23, .faces = true, .graphResources = { Passes::kPageTableId }, .declared = NullKind::Texture2DArray });
			a_context.RegisterFrameTexture({ .name = "terrain virtual texture pool", .textureRegister = 32, .faces = true, .graphResources = { Passes::kPoolId }, .declared = NullKind::Texture2DArray });
			a_context.RegisterFrameTexture({ .name = "terrain virtual texture albedo", .textureRegister = 57, .faces = true, .graphResources = { Passes::kAlbedoId } });
			a_context.RegisterFrameTexture({ .name = "terrain virtual texture height", .textureRegister = 68, .faces = true, .graphResources = { Passes::kHeightId } });
			// LOD land's vertex stage takes the land's heights from the LOD terrain data, in the depth pass too.
			a_context.RegisterFrameTexture({ .name = "LOD terrain data", .textureRegister = 27, .faces = true, .graphResources = { Passes::kLodDataId }, .depth = true });
			a_context.RegisterFrameTexture({ .name = "LOD terrain constants", .textureRegister = 33, .faces = true, .graphResources = { Passes::kLodConstantsId }, .depth = true, .declared = NullKind::StructuredBuffer });

			restsFact = a_context.RegisterReferenceFact({ .name = "rests on the ground", .none = false, .sample = &RestsOnGround });
			a_context.RegisterFeatureObjectBit({ .bit = kFeatureNoGroundBlend, .applies = &KeepsOutOfGround, .recordFlag = kRecordNoGroundBlend });
			InstallParallaxMaterials(a_context);
		}
	}

	Api::Feature Integration()
	{
		return { .name = "extended materials", .install = &Install, .status = [] { return FeatureStatus(globals::features::extendedMaterials); } };
	}
}
