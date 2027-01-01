// The masks' render graph side: one client per view at the EngineDraws anchor.

#include "EnginePorts/Targets/EngineTargetSet.h"
#include "Features/DrawcallLimitFix/Features/ShadowMask/ShadowMask.h"
#include "Features/DrawcallLimitFix/Integrations/InteriorSun/WindowEntries.h"

#include "SceneRenderer/EngineAccess/Family/DrawPass.h"

#include "Features/TerrainBlending/TerrainBlendingPasses.h"
#include "Globals.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/Frame/Declare.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/PublishedResources.h"
#include "RenderGraph/ShaderBindings.h"
#include "RenderGraph/SharedConstants.h"
#include "ShaderCache.h"

#include <Render/PassBuilders.h>
#include <Resources/GloballyIndexedResource.h>

#include <array>
#include <atomic>
#include <format>
#include <optional>

namespace DCLF::Features::ShadowMask::ShadowMaskDraws
{
	namespace
	{
		constexpr const char* kShader = "Utility.hlsl";

		/** @brief Utility.hlsl's push block (UTILITY_ORG_RESOURCES), in list order. */
		struct ShadowMaskBlock
		{
			SharedConstants::Handles shared;
			ShaderBindings::Handle draw;
		};
		static_assert(sizeof(ShadowMaskBlock) == 16, "Utility.hlsl's ORG push block is 16 bytes");

		/** @brief The published id of the main depth, whose stencil the focus masks read. The menu view draws after the upscale, where it is the display pair's. */
		std::string MainDepthIdOf(View a_view)
		{
			if (a_view == View::Menu)
				if (const auto display = ::RenderGraph::Engine::Targets::DisplayTwinOf(FrameAnchors::Depth(static_cast<std::uint32_t>(RE::RENDER_TARGET_DEPTHSTENCIL::kMAIN))))
					return display.Id();
			return Family::EngineTargetId(RE::RENDER_TARGET_DEPTHSTENCIL::kMAIN);
		}

		struct Traits
		{
			using Run = ShadowMask::Run;
			using Block = ShadowMaskBlock;
			static constexpr const char* kDebugName = "ShadowMask";
			static const DrawConstants& Constants(const Draw& a_draw) { return a_draw.constants; }
			static void Fill(ShadowMaskBlock& a_block, const Run&, const org::LatchBlock& a_latch, const org::RunRef& a_run, std::uint32_t a_offset)
			{
				a_block.draw = ShaderBindings::ConstantsOf(a_latch, a_run, a_offset);
			}
		};

		/** @brief The main depth's stencil, which the focus masks read at t5. On D3D12 it is a subresource of its own. */
		struct StencilRead
		{
			std::string depthId;
			// Set by a build that declared the stencil view, read by the render thread.
			std::atomic<bool> declared{ false };

			void Declare(org::PassBuilder& a_builder)
			{
				if (!PublishedResources::IsRegistered(depthId))
					return;
				const org::SrvView stencil{ .variant = static_cast<std::uint32_t>(org::SRVViewType::Texture2DStencil) };
				(void)a_builder.ShaderResource(org::ResourceIdentifier(depthId), stencil);
				declared.store(true, std::memory_order_release);
			}
		};

		/** @brief The shadow mask programs a Utility pixel descriptor can be drawn with: a RenderShadowmask* bit plus RenderDepth. */
		void StagesOf(bool a_pixel, std::uint32_t a_descriptor, std::vector<Family::StageRequest>& a_out)
		{
			using Flags = SIE::ShaderCache::UtilityShaderFlags;
			constexpr auto kMasks = static_cast<std::uint32_t>(Flags::RenderShadowmask) | static_cast<std::uint32_t>(Flags::RenderShadowmaskSpot) |
			                        static_cast<std::uint32_t>(Flags::RenderShadowmaskPb) | static_cast<std::uint32_t>(Flags::RenderShadowmaskDpb);
			// A mask bit without RenderDepth is another technique whose bits overlap in the legacy layouts. The family never draws it.
			if (a_pixel && (a_descriptor & kMasks) && (a_descriptor & static_cast<std::uint32_t>(Flags::RenderDepth)))
				a_out.push_back({ .descriptor = a_descriptor, .stage = Family::DefineStage::Pixel });
		}

		struct DrawsState
		{
			Family::Client<Run, View> clients{ "shadow mask" };
			std::array<StencilRead, static_cast<std::size_t>(View::Count)> stencils;
			Family::EngineDrawPrograms programs{ "shadow mask", { .source = kShader,
																	.constantWords = ShaderBindings::Words<ShadowMaskBlock>(),
																	.shaderType = static_cast<std::uint32_t>(RE::BSShader::Type::Utility),
																	.stagesOf = &StagesOf } };
		};

		DrawsState& GetState()
		{
			static DrawsState state;
			return state;
		}

		/** @brief Every published id a view's draws can read. Exporting one not listed here is refused and logged once. */
		void ListInputs(View a_view, Family::PublishedInputs& a_inputs)
		{
			using Depth = RE::RENDER_TARGET_DEPTHSTENCIL;
			if (a_view == View::Menu)
				a_inputs.AddEngineAfterUpscale(Depth::kMAIN);
			else
				a_inputs.AddEngine(Depth::kMAIN);
			for (const auto depth : { Depth::kMAIN_COPY, Depth::kPOST_ZPREPASS_COPY, Depth::kSHADOWMAPS, Depth::kSHADOWMAPS_ESRAM,
					 Depth::kVOLUMETRIC_LIGHTING_SHADOWMAPS_ESRAM, Depth::kFOCUS_NEO })
				a_inputs.AddEngine(depth);
			a_inputs.Add(TerrainBlendingPasses::kBlendedDepthId);
			// Interior Sun's window entry maps, which the sun's masks read at t1, t3 and t7.
			if (Integrations::InteriorSun::WindowEntries::Declared())
				for (const auto id : Integrations::InteriorSun::WindowEntries::kEntryIds)
					a_inputs.Add(id);
			constexpr std::array<std::uint32_t, 1> kSceneDepthRegister{ 17 };
			a_inputs.Add(Family::RegisteredIdsAt(kSceneDepthRegister));
		}
	}

	void Setup()
	{
		auto& state = GetState();
		state.programs.Prebuild();
		if (!FrameAnchors::EngineTexture(FrameAnchors::Colour(kShadowMaskTarget)))
			::RenderGraph::Fatal("shadow masks", "kSHADOW_MASK cannot be imported");
		namespace RF = ::RenderGraph::Frame;
		for (const auto view : { View::World, View::Menu }) {
			auto& stencil = state.stencils[static_cast<std::size_t>(view)];
			stencil.depthId = MainDepthIdOf(view);
			auto client = std::make_shared<Family::DrawClient<Run>>();
			client->id = std::string("cs.shadow-mask.") + NameOf(view);
			client->segment = view == View::World ? RF::SegmentId::PreMain : RF::SegmentId::Ui;
			client->order = view == View::World ? 3 : 4;
			client->declareMore = [&stencil](org::PassBuilder& a_builder) { stencil.Declare(a_builder); };
			ListInputs(view, client->inputs);
			// The engine remakes kSHADOW_MASK with its other targets, which raises the display size. A new texture of the same format keeps the
			// slot. Another format is a new slot, and the key then imports it.
			Family::DeclareDraws<Traits>(state.clients, view, client, RF::DependsOn(RF::Vars::DisplaySize()), [](const RF::Inputs&) -> std::optional<Family::DrawTargets> {
				return Family::DrawTargets{ .colours = { FrameAnchors::EngineTexture(FrameAnchors::Colour(kShadowMaskTarget)) } };
			});
		}
	}

	bool ReadMainStencil(View a_view, std::uint32_t& a_index, std::string& a_why)
	{
		const auto& state = GetState();
		const auto& stencil = state.stencils[static_cast<std::size_t>(a_view)];
		if (!stencil.declared.load(std::memory_order_acquire)) {
			a_why = "no build declared the main depth's stencil";
			return false;
		}
		std::uint32_t depth = 0;
		if (const auto result = state.clients.ReadPublished(stencil.depthId, depth, a_view); result != Family::InputResult::Graph) {
			a_why = std::format("the main depth: {}", Family::ReasonOf(result));
			return false;
		}
		if (!PublishedResources::StencilResourceIndex(stencil.depthId, a_index)) {
			a_why = "the main depth has no stencil view";
			return false;
		}
		return true;
	}

	Family::Client<Run, View>& Clients() { return GetState().clients; }
	Family::EngineDrawPrograms& Programs() { return GetState().programs; }
}
