// The menu scenes family's render graph side. One client per batch at the EngineDraws anchor draws its draws in order.
// The menu clients are steps of the UI stage in every frame kind; the world membranes' client is a step of the deferred+water stage.
// The draw list is a frame input stored per run, so the stage's kept recording never changes with the draws.
// The clients are declared at setup and registered by the next frame revision.
// First person's membranes have no client: DCLF's first-person colour epoch holds their pass, between its opaque and blended draws,
// and its commit takes their run.

// volk must precede every Vulkan header in this translation unit.
#include <rhi_interop_vulkan.h>

#include "Features/DrawcallLimitFix/Features/MenuViews/MenuScenes.h"
#include "Features/DrawcallLimitFix/Features/MenuViews/MenuViews.h"
#include "EnginePorts/Engine.h"
#include "EnginePorts/Targets/EngineTargetSet.h"
#include "EnginePorts/UiTargets.h"
#include "RenderGraph/Fatal.h"
#include "Snapshot/EngineReads.h"

#include "SceneRenderer/EngineAccess/Family/FamilyClient.h"
#include "SceneRenderer/Extensions/PassContext.h"
#include "SceneRenderer/Extensions/Views.h"
#include "SceneRenderer/Gpu/FrameValues.h"
#include "SceneRenderer/Render/Epochs/BuildState.h"
#include "SceneRenderer/Render/Resources/FrameSlots.h"

#include "Globals.h"
#include "EnginePorts/Buffers/EngineBuffers.h"
#include "EnginePorts/Constants/EngineConstants.h"
#include "EnginePorts/Tripwire/Tripwire.h"
#include "RenderGraph/Frame/Declare.h"
#include "RenderGraph/Frame/FrameDriver.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/FrameStaging.h"
#include "RenderGraph/RasterProgram.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "RenderGraph/RunGate.h"
#include "RenderGraph/ShaderBindings.h"
#include "RenderGraph/SharedConstants.h"
#include "ShaderCache.h"
#include "Utils/Logging.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

#include <OpenRenderGraph/Host/HostAccess.h>
#include <OpenRenderGraph/Host/HostOptions.h>
#include <Render/PassBuilders.h>
#include <Render/LatchBlock.h>
#include <RenderPasses/Base/TypedRenderGraphPass.h>
#include <Resources/ExternalTextureResource.h>

#include <rhi_helpers.h>

#include <array>
#include <atomic>
#include <cstring>
#include <format>
#include <memory>
#include <optional>
#include <string_view>
#include <utility>

namespace DCLF::Features::MenuViews::Scenes::SceneDraws
{
	namespace
	{
		using ::RenderGraph::Engine::Tripwire::Unwrap;

		constexpr std::size_t kViews = static_cast<std::size_t>(View::Count);
		constexpr std::size_t kMaxImports = 6;

		/** @brief The push block of both builds, in list order. Lighting's UNREAD entries take no words. */
		struct UtilityBlock
		{
			SharedConstants::Handles shared;
			ShaderBindings::Latch draw;
			ShaderBindings::Latch bones;
			ShaderBindings::Latch frame;  // the draw's FrameBuffer rows (ORG_SHARED_FRAMEBUFFER_AT)
		};
		static_assert(sizeof(UtilityBlock) == 40, "the scene builds' push block is 40 bytes");

		struct Client : Family::ClientState<Run>
		{
			View view = View::LocalMap;
			std::array<FrameAnchors::Texture, kMaxImports> colours;
			std::array<std::uint32_t, kMaxImports> colourFormats{};
			std::uint32_t colourCount = 0;
			FrameAnchors::Texture depth;
			std::uint32_t depthFormat = 0;
			std::uint32_t depthTarget = 0;  // RE::RENDER_TARGETS_DEPTHSTENCIL: kMAIN, whose format the local map's own depth has too, or the shadow maps for the shadow batch
			std::uint32_t depthSlices = 1;  // the slices its passes draw into
			// Fixed at setup, so a new Publish needs no new client.
			Family::PublishedInputs inputs;
			// One per instance, so that a later menu scene of the frame keeps what the earlier ones committed.
			std::array<Family::RunDraws<Run>, kMenuScenePlaces> draws;
			std::uint32_t instances = 1;
			bool objectRows = false;  // its draws may read scene objects by slot (ReadsObjectRows)
			// A committed run drew into the interface's target. Its first execution is logged once.
			std::atomic<bool> interfaceCommitted{ false };
			std::atomic<bool> interfaceLogged{ false };
		};

		/** @brief Whether a run has a draw into the interface's target, such as an item menu's model. */
		bool DrawsIntoInterface(const Run& a_run)
		{
			const auto targets = TargetsOf(a_run.view);
			for (const auto& draw : a_run.draws)
				for (std::uint32_t k = 0; k < draw.colourCount; ++k)
					if (draw.program && draw.colours[k] < targets.size() && (targets[draw.colours[k]] == kFramebufferTarget || targets[draw.colours[k]] == kHdrUiTarget))
						return true;
			return false;
		}

		/** @brief What a pass draws into. */
		struct PassTargets
		{
			std::array<FrameAnchors::Texture, kMaxImports> colours;
			std::uint32_t colourCount = 0;
			FrameAnchors::Texture depth;
			std::uint32_t depthSlices = 1;
		};

		PassTargets TargetsOfClient(const Client& a_client) { return { a_client.colours, a_client.colourCount, a_client.depth, a_client.depthSlices }; }

		/**
		 * @brief The scene's frame constants, for a pass in one of DCLF's epochs. The shared constants are a stage step's, so such a pass
		 * reads CS's SharedData and FeatureData where the epoch's other draws do.
		 */
		struct SceneConstants
		{
			std::shared_ptr<org::Buffer> buffer;
			std::shared_ptr<const Draws::FrameBlockViews> blocks;

			/** @brief The push block's shared handles. The draws read FrameBuffer and Permutation from their latch, so those two only name a block. */
			SharedConstants::Handles Handles() const
			{
				const auto at = [&](std::uint32_t a_register) { return blocks->indices[Draws::FrameBlockOrdinal(true, a_register)]; };
				const auto sharedData = at(kSharedDataRegister);
				return { .frameBuffer = sharedData, .sharedData = sharedData, .featureData = at(kFeatureDataRegister), .permutation = sharedData };
			}
		};

		struct Bindings
		{
			SharedConstants::Bindings shared;  // unused by a pass with SceneConstants
			Extensions::DeclaredReads inputs;  // the published inputs (Client::inputs)
			std::array<org::DeclaredViewToken, kMaxImports> colours{};
			std::array<org::DeclaredViewToken, kMaxShadowSlices> depth{};  // a view per slice
		};

		struct Frame
		{
			std::shared_ptr<const Client> client;
			std::uint32_t instance = 0;
			std::shared_ptr<const SceneConstants> scene;  // a pass of a DCLF epoch's
		};

		const char* DebugName(View a_view)
		{
			switch (a_view) {
			case View::LocalMap:
				return "LocalMap";
			case View::LocalMapFog:
				return "LocalMapFog";
			case View::MenuDepth:
				return "MenuDepth";
			case View::MenuShadow:
				return "MenuShadow";
			case View::WorldMembrane:
				return "WorldMembrane";
			case View::FirstPersonMembrane:
				return "FirstPersonMembrane";
			default:
				return "MenuColour";
			}
		}

		/** @brief Records a run's draws in engine order. */
		class ScenePass final : public org::TypedRenderGraphPass<ScenePass, Frame, Bindings>
		{
		public:
			/** @brief A client's pass, in a stage's step. */
			ScenePass(std::shared_ptr<Client> a_client, std::uint32_t a_instance) :
				client(std::move(a_client)), targets(TargetsOfClient(*client)), instance(a_instance) {}

			/** @brief A pass of a DCLF epoch, which gives the targets and the constants. */
			ScenePass(std::shared_ptr<Client> a_client, PassTargets a_targets, SceneConstants a_scene) :
				client(std::move(a_client)), targets(std::move(a_targets)), scene(std::make_shared<const SceneConstants>(std::move(a_scene))) {}

			Bindings Declare(org::PassBuilder& a_builder)
			{
				Bindings bindings{};
				if (scene) {
					a_builder.PreferQueue(org::QueueKind::Graphics);
					a_builder.ShaderResource(scene->buffer, std::span<const org::SrvView>{});
				} else
					bindings.shared = SharedConstants::Declare(a_builder);
				for (std::uint32_t i = 0; i < targets.colourCount; ++i)
					bindings.colours[i] = a_builder.RenderTarget(targets.colours[i]).View();
				std::array<org::DsvView, kMaxShadowSlices> slices{};
				for (std::uint32_t slice = 0; slice < targets.depthSlices; ++slice)
					slices[slice].slice = slice;
				const auto declared = a_builder.DepthReadWrite(targets.depth, std::span<const org::DsvView>(slices.data(), targets.depthSlices));
				for (std::uint32_t slice = 0; slice < targets.depthSlices; ++slice)
					bindings.depth[slice] = declared.View(slice);
				bindings.inputs = client->inputs.Declare(a_builder);
				// A geometry's buffer may be a chunk of the engine's dynamic ring.
				::RenderGraph::Engine::Buffers::DeclareRingRead(a_builder);
				// A DCLF epoch's graph is recorded again when the frame values' buffers change, so its passes declare them.
				if (client->objectRows && scene)
					FrameValues::Get().DeclareReads(a_builder);
				else if (client->objectRows)
					FrameValues::Get().DeclareReadsBySlot(a_builder);
				return bindings;
			}

			// The pass reads its run at execution, so a kept recording stays current when the draws change.
			void Revision(std::vector<std::uint64_t>&) const {}

			// A late recording worker may record it: Record reads its run's committed draws and latches by run, and fields the client
			// fixed at setup.
			static constexpr bool kRecordOnWorker = true;

			Frame Prepare(const Bindings& a_bindings, const org::PassPrepareContext& a_preparation) const
			{
				Extensions::CheckDeclaredReads(a_bindings.inputs, a_preparation, client->id);
				return { client, instance, scene };
			}

			/** @brief A run whose commit opened no draw records only the pass's barriers. */
			static bool SkipsAtExecution(const Bindings&, const Frame& a_frame, const org::PassRecordContext& a_recording)
			{
				return !a_frame.client || a_frame.client->draws[a_frame.instance].Skips(a_recording.Run());
			}

			static void Record(const Bindings& a_bindings, const Frame& a_frame, org::PassRecordContext& a_recording)
			{
				if (!a_frame.client)
					return;
				const org::RunRef latchRun = a_recording.Run();
				const auto committed = a_frame.client->draws[a_frame.instance].Find(latchRun);
				if (!committed)
					return;
				const auto& run = *committed->run;
				const auto& storage = *committed->storage;
				const auto& c = *a_frame.client;
				const auto shared = a_frame.scene ? a_frame.scene->Handles() : SharedConstants::Index(a_recording, a_bindings.shared);
				// The first menu scene's depth is cleared by the skeleton's step before it. A later one clears its own, and so do the local
				// map's land and objects. The fog of war neither tests nor writes depth.
				bool clearDepth = a_frame.instance > 0 || c.view == View::LocalMap;
				for (std::uint32_t i = 0; i < run.draws.size(); ++i) {
					const auto& draw = run.draws[i];
					if (!draw.program || draw.depthSlice >= c.depthSlices)
						continue;
					const auto& program = *static_cast<const RasterProgram*>(draw.program.get());
					std::array<RasterProgram::Colour, kMaxColours> colours{};
					bool targetsOk = true;
					for (std::uint32_t k = 0; k < draw.colourCount; ++k) {
						targetsOk = targetsOk && draw.colours[k] < c.colourCount;
						if (targetsOk)
							colours[k] = { .view = &a_bindings.colours[draw.colours[k]] };
					}
					if (!targetsOk)
						continue;
					const RasterProgram::Depth depth{ .view = &a_bindings.depth[draw.depthSlice],
						.readOnly = false,
						.load = clearDepth ? rhi::LoadOp::Clear : rhi::LoadOp::Load,
						.clearStencil = clearDepth };
					clearDepth = false;
					const UtilityBlock block{ shared, ShaderBindings::LatchOf(*storage.latch, latchRun, draw.latchOffset), ShaderBindings::LatchOf(*storage.latch, latchRun, draw.bonesOffset),
						ShaderBindings::LatchOf(*storage.latch, latchRun, draw.frameOffset) };
					program.Draw(a_recording, { .colours = std::span<const RasterProgram::Colour>(colours.data(), draw.colourCount),
												  .depth = &depth,
												  .viewport = { .x = draw.viewport.rect[0], .y = draw.viewport.rect[1], .width = draw.viewport.rect[2], .height = draw.viewport.rect[3], .minDepth = draw.viewport.depthRange[0], .maxDepth = draw.viewport.depthRange[1] },
												  .constants = ShaderBindings::Data(block),
												  .debugName = DebugName(c.view),
												  .stencilReference = draw.stencilRef,
												  .indirect = &storage.gate->Latch(),
												  .indirectOffset = storage.gate->Offset(i) });
				}
			}

		private:
			std::shared_ptr<Client> client;
			PassTargets targets;
			std::uint32_t instance = 0;
			std::shared_ptr<const SceneConstants> scene;
		};

		/** @brief The programs a Utility vertex descriptor can be drawn with. Programs are keyed by the vertex descriptor. */
		void UtilityStagesOf(bool a_pixel, std::uint32_t a_descriptor, std::vector<Family::StageRequest>& a_out)
		{
			using Flags = SIE::ShaderCache::UtilityShaderFlags;
			constexpr auto kScene = static_cast<std::uint32_t>(Flags::RenderBaseTexture) | static_cast<std::uint32_t>(Flags::LocalMapFogOfWar) |
			                        static_cast<std::uint32_t>(Flags::RenderDepth) | static_cast<std::uint32_t>(Flags::RenderShadowmap);
			constexpr auto kNot = static_cast<std::uint32_t>(Flags::RenderShadowmask) | static_cast<std::uint32_t>(Flags::RenderShadowmaskSpot) |
			                      static_cast<std::uint32_t>(Flags::RenderShadowmaskPb) | static_cast<std::uint32_t>(Flags::RenderShadowmaskDpb) |
			                      static_cast<std::uint32_t>(Flags::RenderNormal) | static_cast<std::uint32_t>(Flags::RenderNormalClear) |
			                      static_cast<std::uint32_t>(Flags::DebugShadowSplit) | static_cast<std::uint32_t>(Flags::DebugColor);
			if (!a_pixel && (a_descriptor & kScene) && !(a_descriptor & kNot))
				a_out.push_back({ .descriptor = a_descriptor, .stage = Family::DefineStage::Vertex });
		}

		/** @brief The water programs, keyed by the vertex descriptor as the water family's (the vertex stage reads Wading). */
		void WaterStagesOf(bool a_pixel, std::uint32_t a_descriptor, std::vector<Family::StageRequest>& a_out)
		{
			if (!a_pixel)
				a_out.push_back({ .descriptor = a_descriptor, .stage = Family::DefineStage::Vertex });
		}

		/** @brief Every water program of this family is Water.hlsl's menu scene build. */
		Family::Defines WaterDefines(std::uint32_t)
		{
			return { { L"WATER_ORG_SCENE", L"" } };
		}

		/** @brief ProgramKey::variant's defines for Lighting: LIGHTING_ORG_LINEAR, and LIGHTING_ORG_OPAQUE for kLightingOpaqueVariant. */
		Family::Defines LightingVariantDefines(std::uint32_t a_variant)
		{
			if (a_variant == kLightingLinearVariant)
				return { { L"LIGHTING_ORG_LINEAR", L"" } };
			if (a_variant == kLightingOpaqueVariant)
				return { { L"LIGHTING_ORG_LINEAR", L"" }, { L"LIGHTING_ORG_OPAQUE", L"" } };
			return {};
		}

		/** @brief ProgramKey::variant's defines for Effect: EFFECT_ORG_OBJECT_ROWS for kEffectObjectRowsVariant, EFFECT_ORG_OPAQUE for kEffectOpaqueVariant. */
		Family::Defines EffectVariantDefines(std::uint32_t a_variant)
		{
			if (a_variant == kEffectObjectRowsVariant)
				return { { L"EFFECT_ORG_OBJECT_ROWS", L"" } };
			if (a_variant == kEffectOpaqueVariant)
				return { { L"EFFECT_ORG_OPAQUE", L"" } };
			return {};
		}

		/** @brief First person's membranes: what its epoch's pass and its programs read. Setup gives the formats. */
		std::shared_ptr<Client> MakeFirstPersonClient()
		{
			auto client = std::make_shared<Client>();
			client->view = View::FirstPersonMembrane;
			client->id = std::string("cs.menu-scenes.") + NameOf(client->view);
			client->objectRows = ReadsObjectRows(client->view);
			client->depthTarget = static_cast<std::uint32_t>(RE::RENDER_TARGETS_DEPTHSTENCIL::kPOST_ZPREPASS_COPY);
			return client;
		}

		/** @brief Render-thread state. */
		struct DrawsState
		{
			Family::Client<Run, Client, kViews> clients{ "menu scenes" };
			// First person's membranes: no client of the frame's, so it is never declared. Its pass takes its targets from its epoch.
			std::shared_ptr<Client> firstPerson = MakeFirstPersonClient();
			std::shared_ptr<const Run> firstPersonStaged;  // for the epoch being submitted
			Family::EngineDrawPrograms utility{ "menu scenes (Utility)", { .source = "Utility.hlsl",
																			 .constantWords = ShaderBindings::Words<UtilityBlock>(),
																			 .shaderType = static_cast<std::uint32_t>(RE::BSShader::Type::Utility),
																			 .stagesOf = &UtilityStagesOf } };
			// Lighting has thousands of descriptors, so a key is built at its first draw and prebuilt from the manifest next session.
			Family::EngineDrawPrograms lighting{ "menu scenes (Lighting)", { .source = "Lighting.hlsl",
																			   .languageVersion = L"2018",  // FXC's semantics, as DCLF compiles it
																			   .constantWords = ShaderBindings::Words<UtilityBlock>(),
																			   .shaderType = static_cast<std::uint32_t>(RE::BSShader::Type::Lighting),
																			   .variantDefines = &LightingVariantDefines } };
			Family::EngineDrawPrograms effect{ "menu scenes (Effect)", { .source = "Effect.hlsl",
																		   .languageVersion = L"2018",
																		   .constantWords = ShaderBindings::Words<UtilityBlock>(),
																		   .shaderType = static_cast<std::uint32_t>(RE::BSShader::Type::Effect),
																		   .variantDefines = &EffectVariantDefines } };
			// The local map's water (technique LOD), with the menu scenes' push block (WATER_ORG_SCENE).
			Family::EngineDrawPrograms water{ "menu scenes (Water)", { .source = "Water.hlsl",
																		 .constantWords = ShaderBindings::Words<UtilityBlock>(),
																		 .shaderType = static_cast<std::uint32_t>(RE::BSShader::Type::Water),
																		 .variantDefines = &WaterDefines,
																		 .stagesOf = &WaterStagesOf } };
		};

		DrawsState& GetState()
		{
			static DrawsState state;
			return state;
		}

		std::uint32_t FormatOf(ID3D11RenderTargetView* a_rtv)
		{
			if (!a_rtv)
				return 0;
			D3D11_RENDER_TARGET_VIEW_DESC desc{};
			a_rtv->GetDesc(&desc);
			return static_cast<std::uint32_t>(rhi::helpers::ToRHI(desc.Format));
		}

		std::uint32_t FormatOf(ID3D11DepthStencilView* a_dsv)
		{
			if (!a_dsv)
				return 0;
			D3D11_DEPTH_STENCIL_VIEW_DESC desc{};
			a_dsv->GetDesc(&desc);
			return static_cast<std::uint32_t>(rhi::helpers::ToRHI(desc.Format));
		}

		/**
		 * @brief Every published id a batch's draws can read. Material textures are imports, so only engine targets are listed.
		 * Exporting an id not listed here is refused and logged once. Add the id here.
		 */
		void ListInputs(View a_view, Family::PublishedInputs& a_inputs)
		{
			// Membranes sample material and effect textures only, which are imports.
			if (DrawsInWorld(a_view))
				return;
			a_inputs.AddEngine(RE::RENDER_TARGET::kSHADOW_MASK);
			// An Effect draw's soft depth (t3): the depth copy, or kMAIN's.
			a_inputs.AddEngine(RE::RENDER_TARGET_DEPTHSTENCIL::kPOST_ZPREPASS_COPY);
			a_inputs.AddEngine(RE::RENDER_TARGET_DEPTHSTENCIL::kMAIN_COPY);
			// The book's pages: its model's page material samples the kBOOK_TEXT targets the page copies and Scaleform drew.
			for (const auto page : { RE::RENDER_TARGET::kBOOK_TEXT_0, RE::RENDER_TARGET::kBOOK_TEXT_1, RE::RENDER_TARGET::kBOOK_TEXT_2, RE::RENDER_TARGET::kBOOK_TEXT_3 })
				a_inputs.AddEngine(page);
		}

		/** @brief Makes the client of a_view. Fatal when a target cannot be imported. */
		std::shared_ptr<Client> MakeClient(View a_view)
		{
			auto* renderer = CS_ENGINE_READ(Renderer, RecordTime, globals::game::renderer);
			auto client = std::make_shared<Client>();
			client->view = a_view;
			client->instances = a_view == View::MenuColour ? kMenuScenePlaces : 1;
			client->objectRows = ReadsObjectRows(a_view);
			client->id = std::string("cs.menu-scenes.") + NameOf(a_view);
			// The world's membranes draw into the world's targets. Every other view is in the UI stage, after the upscale, where kMAIN and
			// its depth are the display pair's.
			const bool afterUpscale = a_view != View::WorldMembrane;
			for (const auto target : TargetsOf(a_view)) {
				if (client->colourCount >= kMaxImports)
					break;
				if (target == kFramebufferTarget || target == kHdrUiTarget) {
					// Both of the interface's targets are imported for the session. A draw takes the one its frame has (MapColours).
					const auto ui = ::RenderGraph::Engine::UiTargets::With(target == kHdrUiTarget);
					// Without HDR Display there is no UI texture. It is its view's last target, so the others keep their indices.
					if (target == kHdrUiTarget && !ui.hdr)
						break;
					client->colours[client->colourCount] = ui.uiTarget;
					client->colourFormats[client->colourCount] = static_cast<std::uint32_t>(rhi::helpers::ToRHI(ui.uiFormat));
					if (!client->colours[client->colourCount] || !client->colourFormats[client->colourCount])
						::RenderGraph::Fatal("menu scenes", std::format("the interface's target cannot be imported for {}", client->id));
					++client->colourCount;
					continue;
				}
				const auto index = client->colourCount++;
				client->colours[index] = afterUpscale ? ::RenderGraph::Engine::Targets::DisplayTwinOf(::RenderGraph::Engine::Targets::Colour(static_cast<std::uint32_t>(target))) :
				                                        FrameAnchors::Texture{};
				if (!client->colours[index])
					client->colours[index] = FrameAnchors::EngineTexture(FrameAnchors::Colour(static_cast<std::uint32_t>(target)));
				client->colourFormats[index] = FormatOf(REX::W32::AsReal(renderer->GetRuntimeData().renderTargets[target].RTV));
				if (!client->colours[index] || !client->colourFormats[index])
					::RenderGraph::Fatal("menu scenes", std::format("render target {} cannot be imported for {}", target, client->id));
			}
			client->depthTarget = static_cast<std::uint32_t>(a_view == View::MenuShadow ? RE::RENDER_TARGETS_DEPTHSTENCIL::kSHADOWMAPS : RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN);
			const auto& depthData = renderer->GetDepthStencilData().depthStencils[client->depthTarget];
			// The local map can be drawn in a world frame, whose depth is still read, so it has a depth of its own.
			const bool localMap = a_view == View::LocalMap || a_view == View::LocalMapFog;
			client->depth = localMap     ? ::RenderGraph::Engine::Targets::LocalMapDepth() :
			                afterUpscale ? ::RenderGraph::Engine::Targets::DisplayTwinOf(::RenderGraph::Engine::Targets::Depth(client->depthTarget)) :
			                               FrameAnchors::Texture{};
			if (!client->depth && !localMap)
				client->depth = FrameAnchors::EngineTexture(FrameAnchors::Depth(client->depthTarget));
			client->depthFormat = FormatOf(REX::W32::AsReal(depthData.views[0]));
			if (a_view == View::MenuShadow && depthData.texture) {
				D3D11_TEXTURE2D_DESC desc{};
				REX::W32::AsReal(depthData.texture)->GetDesc(&desc);
				client->depthSlices = (std::min)(desc.ArraySize, kMaxShadowSlices);
			}
			if (!client->depth || !client->depthFormat || !client->depthSlices)
				::RenderGraph::Fatal("menu scenes", std::format("depth target {} cannot be imported for {}", client->depthTarget, client->id));
			ListInputs(a_view, client->inputs);
			return client;
		}

		/** @brief In a commit: what a_draws draw in the run being committed. A null a_run draws nothing. */
		void CommitRun(const std::string& a_id, Family::RunDraws<Run>& a_draws, const std::shared_ptr<const Run>& a_run, const org::RunRef& a_at)
		{
			const auto storage = a_draws.Store(a_id, a_at, a_run, a_run ? a_run->latch.size() : 0);
			if (!storage)
				return;
			if (!a_run->latch.empty())
				storage->latch->Write(a_at, 0, std::span<const std::byte>(a_run->latch));
			for (std::uint32_t i = 0; i < a_run->draws.size(); ++i)
				if (a_run->draws[i].program)
					storage->gate->OpenDraw(a_at, i, a_run->draws[i].indexCount, 1);
		}

		/** @brief The registration of a_client. Its targets were imported at setup. */
		bool MakeDesc(const std::shared_ptr<Client>& a_client, FrameAnchors::ClientDesc& a_desc)
		{
			a_desc.id = a_client->id;
			a_desc.sharedConstants = true;
			// The local map's two batches tap their UI step one after the other, each client once.
			a_desc.repeats = a_client->view == View::LocalMap || a_client->view == View::LocalMapFog;
			FrameAnchors::PassDesc pass{ .name = a_client->id + ".draws",
				.anchor = FrameAnchors::Anchor::EngineDraws,
				.order = 5 + static_cast<int>(a_client->view),
				.kind = FrameAnchors::PassKind::Render,
				.atExecution = true };
			if (a_client->instances > 1) {
				pass.makeInstance = [client = a_client](std::uint32_t a_instance) -> std::shared_ptr<org::RenderPass> {
					return a_instance < client->instances ? std::make_shared<ScenePass>(client, a_instance) : nullptr;
				};
				// All are declared, since how many scenes a frame draws is known only once its menus have drawn. Unused ones stay closed.
				a_desc.maxInstances = a_client->instances;
				a_desc.instances = [n = a_client->instances] { return n; };
			} else {
				pass.make = [client = a_client]() -> std::shared_ptr<org::RenderPass> { return std::make_shared<ScenePass>(client, 0); };
			}
			a_desc.passes.push_back(std::move(pass));
			a_desc.commit = [client = a_client](const FrameAnchors::Point&) {
				const auto run = client->Current();
				auto* host = RenderGraphRuntime::Get().Host();
				if (!host)
					return;
				const org::RunRef latchRun = org::host::CurrentRun(*host);
				const std::uint32_t instance = client->instances > 1 ? FrameAnchors::TapInstance() : 0;
				if (instance >= client->instances)
					return;
				CommitRun(client->id, client->draws[instance], run, latchRun);
				if (!run)
					return;
				if (!client->interfaceLogged.load(std::memory_order_relaxed) && DrawsIntoInterface(*run))
					client->interfaceCommitted.store(true, std::memory_order_relaxed);
			};
			a_desc.executed = [client = a_client](const FrameAnchors::Point&) {
				if (client->CountExecuted())
					logger::info("[DCLF] menu scenes: the first {} run drawn by the graph", client->id);
				// The model lands in the interface's target after its menu's movie.
				if (client->interfaceCommitted.exchange(false, std::memory_order_relaxed) && !client->interfaceLogged.exchange(true, std::memory_order_relaxed))
					logger::info("[DCLF] menu scenes: the first {} run into the interface's target drawn by the graph, such as an item menu's model", client->id);
			};
			a_desc.active = [client = a_client] { return client->pending; };
			// Its stage's passes only (SegmentOf). A batch while no open stage holds the client is a mismatch.
			a_desc.segmentOnly = true;
			logger::info("[DCLF] menu scenes: the {} client is made", a_client->id);
			return true;
		}

		/** @brief At setup: the formats a client without a registration draws into, those of its view's engine targets. */
		void SetFormats(Client& a_client)
		{
			auto* renderer = CS_ENGINE_READ(Renderer, RecordTime, globals::game::renderer);
			for (const auto target : TargetsOf(a_client.view))
				if (!(a_client.colourFormats[a_client.colourCount++] = FormatOf(REX::W32::AsReal(renderer->GetRuntimeData().renderTargets[target].RTV))))
					::RenderGraph::Fatal("menu scenes", std::format("render target {} of {} has no format", target, a_client.id));
			a_client.depthFormat = FormatOf(REX::W32::AsReal(renderer->GetDepthStencilData().depthStencils[a_client.depthTarget].views[0]));
			if (!a_client.depthFormat)
				::RenderGraph::Fatal("menu scenes", std::format("depth target {} of {} has no format", a_client.depthTarget, a_client.id));
		}

		const std::shared_ptr<Client>& ClientOf(View a_view)
		{
			if (a_view == View::FirstPersonMembrane)
				return GetState().firstPerson;
			return GetState().clients.At(static_cast<std::size_t>(a_view));
		}
	}

	void Setup()
	{
		auto& state = GetState();
		state.utility.Prebuild();
		state.lighting.Prebuild();
		state.effect.Prebuild();
		state.water.Prebuild();
		SetFormats(*state.firstPerson);
		namespace RF = ::RenderGraph::Frame;
		for (std::size_t v = 0; v < kViews; ++v) {
			if (static_cast<View>(v) == View::FirstPersonMembrane)
				continue;
			const auto client = MakeClient(static_cast<View>(v));
			state.clients.Declare<Family::NoKey>(
				v, client, RF::DependsOn(), [](const RF::Inputs&) -> std::optional<Family::NoKey> { return Family::NoKey{}; },
				[client](const Family::NoKey&, FrameAnchors::ClientDesc& a_desc) { return MakeDesc(client, a_desc); });
		}
		// The local map's programs are queued now, so its first render draws every pass.
		Native::QueueLocalMapPrograms();
	}

	bool CanTake(View a_view)
	{
		return GetState().clients.CanTake(static_cast<std::size_t>(a_view), SegmentOf(a_view));
	}

	Family::InputResult ReadPublished(View a_view, std::string_view a_id, std::uint32_t& a_index)
	{
		const auto& client = ClientOf(a_view);
		return client ? client->inputs.Resolve(a_id, a_index) : Family::InputResult::NotListed;
	}

	std::shared_ptr<const void> UtilityProgram(const Family::ProgramKey& a_key, const RE::BSShader& a_shader, bool* a_building)
	{
		return GetState().utility.Get(a_key, a_shader, a_building);
	}

	std::shared_ptr<const void> LightingProgram(const Family::ProgramKey& a_key, const RE::BSShader& a_shader, bool* a_building)
	{
		return GetState().lighting.Get(a_key, a_shader, a_building);
	}

	std::shared_ptr<const void> EffectProgram(const Family::ProgramKey& a_key, const RE::BSShader& a_shader, bool* a_building)
	{
		return GetState().effect.Get(a_key, a_shader, a_building);
	}

	std::shared_ptr<const void> WaterProgram(const Family::ProgramKey& a_key, const RE::BSShader& a_shader, bool* a_building)
	{
		return GetState().water.Get(a_key, a_shader, a_building);
	}

	std::uint32_t ColourFormat(View a_view, std::uint32_t a_index)
	{
		const auto& client = ClientOf(a_view);
		return client && a_index < client->colourCount ? client->colourFormats[a_index] : 0;
	}

	std::uint32_t DepthFormat(View a_view)
	{
		const auto& client = ClientOf(a_view);
		return client ? client->depthFormat : 0;
	}

	void Keep(Family::Owners&& a_owners)
	{
		GetState().clients.Keep(std::move(a_owners));
	}

	bool Submit(std::shared_ptr<Run> a_run)
	{
		if (!a_run)
			return false;
		const auto view = static_cast<std::size_t>(a_run->view);
		return GetState().clients.Submit(view, std::move(a_run));
	}

	bool Hand(std::shared_ptr<Run> a_run)
	{
		if (CanTake(a_run->view))
			return Submit(std::move(a_run));
		Keep(std::move(a_run->owners));
		return false;
	}

	std::shared_ptr<org::RenderPass> MakeFirstPersonPass(const Api::PassContext& a_context)
	{
		// The build state's targets and main resources, since the render thread imports the live ones.
		const auto* view = a_context.Build().ViewOf(a_context.View().get());
		if (!view || !view->main || !view->target || !view->main->native[0] || !view->main->native[1] || !view->main->frameConstants || !view->main->frameBlocks)
			return nullptr;
		PassTargets targets{ .colourCount = 2, .depth = view->target };
		targets.colours[0] = view->main->native[0];
		targets.colours[1] = view->main->native[1];
		return std::make_shared<ScenePass>(GetState().firstPerson, std::move(targets), SceneConstants{ view->main->frameConstants, view->main->frameBlocks });
	}

	void StageFirstPerson(std::shared_ptr<Run> a_run, std::vector<std::shared_ptr<const void>>& a_owners)
	{
		auto& state = GetState();
		state.firstPersonStaged = nullptr;
		if (!a_run)
			return;
		a_owners.insert(a_owners.end(), a_run->owners.begin(), a_run->owners.end());
		state.clients.Keep(std::move(a_run->owners));
		state.firstPersonStaged = std::move(a_run);
	}

	void CommitFirstPerson(const Api::ViewPointContext&)
	{
		auto& state = GetState();
		const auto run = std::exchange(state.firstPersonStaged, nullptr);
		CommitRun(state.firstPerson->id, state.firstPerson->draws[0], run, org::host::CurrentRun(*RenderGraphRuntime::Get().Host()));
	}

	std::string Status()
	{
		const auto& state = GetState();
		return fmt::format("{} runs ({} drawn), {} draws, {} Utility, {} Lighting, {} Effect and {} Water programs", state.clients.Runs(), state.clients.Executed(),
			state.clients.Draws(), state.utility.Built(), state.lighting.Built(), state.effect.Built(), state.water.Built());
	}
}

namespace DCLF::Features::MenuViews::Scenes
{
	namespace
	{
		constexpr std::array<std::int32_t, 1> kLocalMapTargets{ kLocalMapSwapTarget };
		constexpr std::array<std::int32_t, 4> kMenuTargets{ kMainTarget, kMotionVectorTarget, kNormalTaaMaskTarget, kNormalTaaMaskSwapTarget };
		// An item menu's model (scene types 0-2 and 7) draws straight into the target its menu's movie drew into, the interface's.
		// UI3DSceneManager::Render (AE 0x140972590) binds no colour target for it.
		constexpr std::array<std::int32_t, 6> kMenuColourTargets{ kMainTarget, kMotionVectorTarget, kNormalTaaMaskTarget, kNormalTaaMaskSwapTarget,
			kFramebufferTarget, kHdrUiTarget };
		// First person's opaque draws' targets. A membrane writes only the first.
		constexpr std::array<std::int32_t, 2> kFirstPersonTargets{ kMainTarget, kMotionVectorTarget };
		// The world pass's forward targets after the deferred composite (Deferred::EndDeferred restores them): kMAIN, the motion vectors and
		// the normals target, which alternates between the two TAA mask targets (WorldPass::NormalsTarget).
		constexpr std::array<std::int32_t, 4> kWorldTargets{ kMainTarget, kMotionVectorTarget, kNormalTaaMaskTarget, kNormalTaaMaskSwapTarget };
	}

	const char* NameOf(View a_view)
	{
		switch (a_view) {
		case View::LocalMap:
			return "local-map";
		case View::LocalMapFog:
			return "local-map-fog";
		case View::MenuDepth:
			return "menu-depth";
		case View::MenuColour:
			return "menu-colour";
		case View::MenuShadow:
			return "menu-shadow";
		case View::WorldMembrane:
			return "world-membrane";
		case View::FirstPersonMembrane:
			return "first-person-membrane";
		default:
			return "?";
		}
	}

	std::span<const std::int32_t> TargetsOf(View a_view)
	{
		if (a_view == View::LocalMap || a_view == View::LocalMapFog)
			return kLocalMapTargets;
		if (a_view == View::MenuShadow)
			return {};
		if (a_view == View::MenuColour)
			return kMenuColourTargets;
		if (a_view == View::WorldMembrane)
			return kWorldTargets;
		if (a_view == View::FirstPersonMembrane)
			return kFirstPersonTargets;
		return kMenuTargets;
	}

	bool ReadsObjectRows(View a_view)
	{
		return DrawsInWorld(a_view);
	}

	std::uint32_t SegmentOf(View a_view)
	{
		return static_cast<std::uint32_t>(a_view == View::WorldMembrane ? ::RenderGraph::Frame::SegmentId::Deferred : ::RenderGraph::Frame::SegmentId::Ui);
	}
}
