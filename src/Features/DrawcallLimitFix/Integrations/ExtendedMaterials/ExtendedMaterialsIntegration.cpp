// The terrain virtual texture's bake view and its frame textures. Render thread, except the join rules and DrawsLand.

// ViewEpoch.h first, because volk must precede every Vulkan header.
#include "SceneRenderer/Render/Epochs/ViewEpoch.h"

#include "Features/DrawcallLimitFix/Integrations/ExtendedMaterials/ExtendedMaterials.h"
#include "SceneRenderer/Extensions/IntegrationStatus.h"
#include "SceneRenderer/Extensions/ObjectContributors.h"
#include "SceneRenderer/Extensions/Views.h"

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "Features/ExtendedMaterials.h"
#include "Features/ExtendedMaterials/ORGTerrainVT.h"
#include "Features/ExtendedMaterials/TerrainPages.h"
#include "Features/TerrainBlending.h"
#include "RenderGraph/AnchorPasses.h"
#include "SceneRenderer/Gpu/Pipelines/DrawPipelines.h"
#include "SceneRenderer/Render/IndirectDraws.h"
#include "ShaderCache.h"
#include "Snapshot/ShadowCameras.h"
#include "State.h"
#include "Utils/Zones.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <string>

namespace DCLF::Integrations::ExtendedMaterials
{
	namespace
	{
		using ViewSubmit = IndirectDraws::ViewSubmit;

		constexpr std::uint32_t kFaces = ::ORGTerrainVT::kMaxBakes;
		constexpr std::uint32_t kTile = TerrainVT::kTileTexels;
		// The depth range around the world's zero height: more than any worldspace's land.
		constexpr float kHeightRange = 262144.0f;

		// The bake's view set, from its registration at install. Read-only after.
		Api::ViewSetId gView;
		// The fact of a reference that moves over the ground. Set at install before any capture.
		Api::ReferenceFactId movableFact;

		enum Skip : std::uint32_t
		{
			kNotCovered,
			kStaleInputs,
			kNoResources,
			kFailed,
			kSkips,
		};

		/** @brief The view's state. */
		struct BakeState
		{
			IndirectDraws::ViewDrawsSeen seen;
			// The page lane's: read and written only by the land it was told of (TerrainPages::SeeLand), one scene at a time.
			std::shared_ptr<IndirectDraws::ViewBounds> bounds = std::make_shared<IndirectDraws::ViewBounds>();
			// Since the last report.
			std::uint32_t slots = 0, ready = 0, epochs = 0, pages = 0, scenes = 0;
			std::array<std::uint32_t, kSkips> skipped{};
		};
		BakeState& State()
		{
			static BakeState state;
			return state;
		}

		/** @brief Only landscape slots, with their own descriptors: the engine's two landscape techniques. */
		bool LandPipelines(const Api::ViewSetSlot& a_slot, Api::ViewSetPipeline&)
		{
			using Technique = SIE::ShaderCache::LightingShaderTechniques;
			const auto technique = static_cast<Technique>((a_slot.passDescriptor >> 24) & 0x3Fu);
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
					.labels = { "terrain bake bucket map", "terrain bake bucket tables", "terrain bake culling latches", "terrain bake page per-frame data",
						"terrain bake tree rows" },
					.width = kTile,
					.height = kTile,
					.pipeline = { .cull = Api::ViewPipeline::Cull::Frustum } },
				.targetImport = Api::ViewTargetImport::Owned,
				.pipelines = &LandPipelines };
		}

		/**
		 * @brief The page's camera: orthographic, straight down, with the page's minimum corner at the tile's first texel in both
		 * axes, as TerrainVTLodBake.ps.hlsl maps texels.
		 */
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

		/** @brief At the frame's start: the faces' targets and pipelines while the texture is on, none otherwise. */
		void Prepare(const Api::ViewPointContext& a_context)
		{
			auto& draws = IndirectDraws::Get();
			const auto* state = draws.ViewState(gView);
			if (!state)
				return;
			const auto& feature = globals::features::extendedMaterials;
			const auto* land = ::ORGTerrainVT::Get().LandTarget();
			if (!feature.loaded || !land || !feature.TerrainVTActive()) {
				draws.DropViewPipelines(gView);
				return;
			}
			const ForwardTargets targets{ ::ORGTerrainVT::kLandFormat, DXGI_FORMAT_D32_FLOAT };
			if (!(state->targets == targets)) {
				draws.SetViewOwnedTarget(gView, ::RenderGraph::AnchorPasses::TextureOf(*land));
				draws.SetViewTargets(gView, targets);
				draws.PostViewInputs();
			}
			auto& pipelines = DrawPipelines::Get();
			pipelines.SetViewForwardTargets(gView, targets);
			const auto counts = draws.ResolveViewPipelines(gView, *a_context.tables, a_context.catalog, {}, true);
			pipelines.NoteForwardWait(counts.waited);
			State().slots = counts.slots;
			State().ready = counts.ready;
			if (draws.SetUpView(gView))
				draws.ImportViewTarget(gView);
		}

		/** @brief After the depth pass: draws the loaded land of this frame's pages, a face per page. */
		void Execute(const Api::ViewPointContext&)
		{
			auto& feature = globals::features::extendedMaterials;
			auto& draws = IndirectDraws::Get();
			if (!feature.terrainPages || !draws.ViewState(gView) || !feature.TerrainVTActive())
				return;
			DCLF_ZONE("CS.DCLF.ExecuteTerrainBake");
			auto& state = State();
			// Indoors there is no land to page. The next scene outdoors is another one, so it is captured.
			if (!feature.terrainPages->HasWorld())
				return;
			// The scene first, also in a frame without pages: a quad whose textures sharpened makes its pages stale.
			if (auto scene = draws.CaptureViewDraws(gView, 0, state.seen)) {
				++state.scenes;
				feature.terrainPages->SeeLand([scene = std::move(scene), bounds = state.bounds](std::vector<TerrainVTBake::GraphQuad>& a_quads) {
					IndirectDraws::VisitViewDraws(*scene, kObjectLandBlend, *bounds, [&](const IndirectDraws::ViewDraw& a_draw) {
						a_quads.push_back({ a_draw.bound[0], a_draw.bound[1], a_draw.materialVersion });
					});
				});
			}
			const auto* plan = feature.terrainPages->LandToDraw();
			if (!plan)
				return;
			auto skip = [&](Skip a_cause) { ++state.skipped[a_cause]; };
			if (!draws.ViewCovered(gView))
				return skip(kNotCovered);
			static std::array<std::array<std::byte, Draws::kViewBlockBytes>, kFaces> blocks;
			std::array<Draws::ViewFace, kFaces> faces{};
			std::uint32_t count = 0;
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
				++count;
			}
			IndirectDraws::ViewListed listed;
			if (draws.TakeViewInputs(gView, IndirectDraws::ViewInputsFrom::DepthThisFrame, listed) != IndirectDraws::ViewInputsTaken::Taken)
				return skip(kStaleInputs);
			if (!FrameIndirectStateValid())
				return skip(kNoResources);
			switch (draws.SubmitViewEpoch(gView, 0, listed, faces)) {
			case ViewSubmit::NoRevision:
				return skip(kNotCovered);
			case ViewSubmit::NoOwners:
				return skip(kNoResources);
			case ViewSubmit::Failed:
				logger::error("[DCLF] the terrain bake's epoch failed");
				return skip(kFailed);
			case ViewSubmit::Submitted:
				break;
			}
			feature.terrainPages->LandDrawn();
			++state.epochs;
			state.pages += count;
		}

		void Lines(std::string& a_text)
		{
			if (!globals::features::extendedMaterials.loaded || !::ORGTerrainVT::Get().LandTarget())
				return;
			auto& state = State();
			const auto& s = state.skipped;
			a_text += fmt::format(
				"[DCLF] terrain bake: {} land pipeline slots, {} ready; {} scenes listed; {} epochs drew {} pages; not drawn: {} not covered, "
				"{} stale inputs, {} without resources, {} failed{}\n",
				state.slots, state.ready, state.scenes, state.epochs, state.pages, s[kNotCovered], s[kStaleInputs],
				s[kNoResources], s[kFailed], s[kFailed] ? " <- EPOCH FAILED" : "");
			state.scenes = state.epochs = state.pages = 0;
			state.skipped = {};
		}

		// The published ids, so commits read the graph resources, ordered after the bake at Prepass. They have no D3D11 views.
		template <const std::string_view& Id>
		std::string_view VirtualTextureId()
		{
			auto& port = ::ORGTerrainVT::Get();
			if (!port.LandTarget())
				return {};
			// Lighting is built with EM_TERRAIN_VT exactly while the texture is active.
			if (Id == ::ORGTerrainVT::kPoolId && globals::features::extendedMaterials.TerrainVTActive())
				port.NoteRead();
			return Id;
		}
		void* NoView() { return nullptr; }

		template <const std::string_view& Id>
		void RegisterTexture(Api::InstallContext& a_context, std::string_view a_name, std::uint32_t a_register)
		{
			a_context.RegisterFrameTexture({ .name = a_name, .textureRegister = a_register, .view = &NoView, .graphResources = { Id }, .facesGraphResources = { Id }, .graphId = &VirtualTextureId<Id> });
		}

		// Copy group member. As TerrainBlending's hook tells the passes that draw over the ground without fading into it.
		bool MovesOverGround(const RE::TESObjectREFR& a_reference)
		{
			if (a_reference.IsActor())
				return true;
			const auto* base = const_cast<RE::TESObjectREFR&>(a_reference).GetBaseObject();
			return base && base->IsInventoryObject();
		}

		std::uint32_t KeyBits(const Api::LightingJoinView& a_view)
		{
			using Flag = RE::BSShaderProperty::EShaderPropertyFlag;
			if (!::ORGTerrainVT::Get().LandTarget())
				return 0;
			const bool optedOut = (a_view.PropertyFlags() & static_cast<std::uint64_t>(Flag::kNoTransparencyMultiSample)) != 0;
			return optedOut || a_view.Fact(movableFact) ? kNoBlendKeyValue : 0u;
		}
		std::uint32_t Permutation(std::uint32_t a_keyBits)
		{
			return a_keyBits == kNoBlendKeyValue ? static_cast<std::uint32_t>(::State::ExtraFeatureDescriptors::TerrainNoBlend) : 0u;
		}

		void Install(Api::InstallContext& a_context)
		{
			gView = a_context.RegisterView(Contribution());
			a_context.RegisterViewWork({ .view = gView, .point = Api::ViewPoint::FrameStartAfterTreeLod, .run = &Prepare });
			a_context.RegisterViewWork({ .view = gView, .point = Api::ViewPoint::DepthSubmitted, .run = &Execute });
			a_context.RegisterReportLines({ .name = "terrain bake", .point = Api::ReportPoint::AsyncWorkViews, .text = &Lines });

			RegisterTexture<::ORGTerrainVT::kPageTableId>(a_context, "terrain virtual texture page table", kPageTableRegister);
			RegisterTexture<::ORGTerrainVT::kLodDataId>(a_context, "LOD terrain data", kLodDataRegister);
			RegisterTexture<::ORGTerrainVT::kPoolId>(a_context, "terrain virtual texture pool", kPoolRegister);
			RegisterTexture<::ORGTerrainVT::kAlbedoId>(a_context, "terrain virtual texture albedo", kAlbedoRegister);
			RegisterTexture<::ORGTerrainVT::kHeightId>(a_context, "terrain virtual texture height", kHeightRegister);
			RegisterTexture<::ORGTerrainVT::kLodConstantsId>(a_context, "LOD terrain constants", kLodConstantsRegister);

			movableFact = a_context.RegisterReferenceFact({ .name = "moves over the ground", .none = false, .sample = &MovesOverGround });
			// After Extended Translucency in the list, whose blended objects keep their model.
			a_context.RegisterLightingKeyBits({ .keyBits = &KeyBits, .permutation = &Permutation });
			InstallProjectedMultilayer(a_context);
		}
	}

	Api::Feature Integration()
	{
		return { .name = "extended materials", .install = &Install, .status = [] { return FeatureStatus(globals::features::extendedMaterials); } };
	}
}
