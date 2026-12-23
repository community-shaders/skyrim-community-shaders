// The blood splatter render graph side. One client at the EngineDraws anchor draws the latched draws into the finished scene
// (Engine::UiTargets::Targets::sceneTarget): the back buffer, or HDR Display's scene texture while HDR is on.
// It is the UI stage's first step, and its pass records at execution because the draws are only known then.
// The client is declared on the display size, the presenter's format and HDR. A new target slot registers it again with the
// next frame revision.

// volk must precede every Vulkan header in this translation unit.
#include <rhi_interop_vulkan.h>

#include "Features/DrawcallLimitFix/Features/BloodSplatter/BloodSplatter.h"

#include "SceneRenderer/EngineAccess/Family/FamilyClient.h"

#include "Globals.h"
#include "EnginePorts/Constants/EngineConstants.h"
#include "EnginePorts/UiTargets.h"
#include "RenderGraph/Native/Native.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/Frame/Declare.h"
#include "RenderGraph/Frame/FrameDriver.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/FrameStaging.h"
#include "RenderGraph/RasterProgram.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "RenderGraph/RunGate.h"
#include "RenderGraph/ShaderBindings.h"
#include "Utils/Logging.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

#include <OpenRenderGraph/Host/HostAccess.h>
#include <Render/PassBuilders.h>
#include <Render/LatchBlock.h>
#include <RenderPasses/Base/TypedRenderGraphPass.h>
#include <Resources/ExternalTextureResource.h>

#include <atomic>
#include <cstring>
#include <optional>

namespace DCLF::Features::BloodSplatter::BloodSplatterDraws
{
	namespace
	{
		constexpr const char* kShader = "BloodSplatter.hlsl";
		constexpr const char* kClientId = "cs.blood-splatter";
		constexpr std::uint32_t kDrawStride = static_cast<std::uint32_t>(sizeof(DrawConstants));

		/** @brief Must match BLOOD_SPLATTER_ORG_RESOURCES in BloodSplatter.hlsl. */
		struct BloodBlock
		{
			ShaderBindings::Latch draw;
		};
		static_assert(sizeof(BloodBlock) == 8, "BloodSplatter.hlsl's push block is 8 bytes");

		struct Client : Family::ClientState<Run>
		{
			// Keyed by run, because the pass may record after the render thread published the next run (guest: in DXVK's stream).
			Family::RunDraws<Run> draws;
			// The engine targets the flare's luminance may be (the HDR effect's last luminance levels).
			Family::PublishedInputs inputs;
		};

		/**
		* @brief What a registration is made for: the scene target's graph slot. A new swap chain image of the same format is the
		* slot's next version and keeps the key. Another format, or a native back buffer made again, is a new slot.
		*/
		struct TargetKey
		{
			FrameAnchors::Texture target;
			bool operator==(const TargetKey&) const = default;
		};

		struct Bindings
		{
			org::DeclaredViewToken target{};
		};

		struct Frame
		{
			std::shared_ptr<const Client> client;
		};

		/** @brief One render pass and one draw per latched draw, in the engine's order. */
		class BloodPass final : public org::TypedRenderGraphPass<BloodPass, Frame, Bindings>
		{
		public:
			// A late recording worker may record it: Record reads its run's committed draws (Find/Skips by Run()), latches by run,
			// and fields the client fixed at setup, so it needs nothing of the frame that follows.
			static constexpr bool kRecordOnWorker = true;

			BloodPass(std::shared_ptr<Client> a_client, FrameAnchors::Texture a_target) :
				client(std::move(a_client)), target(std::move(a_target)) {}

			Bindings Declare(org::PassBuilder& a_builder)
			{
				client->inputs.Declare(a_builder);
				return { a_builder.RenderTarget(target).View() };
			}

			// The pass reads its run at execution, so a kept recording stays current when the draws change.
			void Revision(std::vector<std::uint64_t>&) const {}

			Frame Prepare(const Bindings&, const org::PassPrepareContext&) const
			{
				return { client };
			}

			/** @brief A run whose commit opened no draw records only the pass's barriers. */
			static bool SkipsAtExecution(const Bindings&, const Frame& a_frame, const org::PassRecordContext& a_recording)
			{
				return !a_frame.client || a_frame.client->draws.Skips(a_recording.Run());
			}

			static void Record(const Bindings& a_bindings, const Frame& a_frame, org::PassRecordContext& a_recording)
			{
				if (!a_frame.client)
					return;
				const org::RunRef latchRun = a_recording.Run();
				const auto committed = a_frame.client->draws.Find(latchRun);
				if (!committed)
					return;
				const auto& run = *committed->run;
				const auto& storage = *committed->storage;
				// Consecutive draws into the same target share one rendering pass.
				RasterProgram::PassRun passes(a_recording);
				for (std::uint32_t i = 0; i < run.draws.size(); ++i) {
					const auto& draw = run.draws[i];
					if (!draw.program)
						continue;
					const auto& program = *static_cast<const RasterProgram*>(draw.program.get());
					const BloodBlock block{ ShaderBindings::LatchOf(*storage.latch, latchRun, i * kDrawStride) };
					const RasterProgram::Colour colour{ .view = &a_bindings.target };
					program.Draw(passes, { .colours = std::span<const RasterProgram::Colour>(&colour, 1),
											 .viewport = { .x = draw.viewport.rect[0], .y = draw.viewport.rect[1], .width = draw.viewport.rect[2], .height = draw.viewport.rect[3] },
											 .constants = ShaderBindings::Data(block),
											 .debugName = "BloodSplatter",
											 // The counts come from the gate, which this client's commit opens for this run only.
											 .indirect = &storage.gate->Latch(),
											 .indirectOffset = storage.gate->Offset(i) });
				}
			}

		private:
			std::shared_ptr<Client> client;
			FrameAnchors::Texture target;  // the registration's scene target slot
		};

		// Every BSBloodSplatterShader pixel descriptor CS loads gets a program.
		void StagesOf(bool a_pixel, std::uint32_t a_descriptor, std::vector<Family::StageRequest>& a_out)
		{
			if (a_pixel)
				a_out.push_back({ .descriptor = a_descriptor, .stage = Family::DefineStage::Pixel });
		}

		struct DrawsState
		{
			Family::Client<Run, Client> clients{ "blood splatter" };
			Family::EngineDrawPrograms programs{ "blood splatter", { .source = kShader,
																	   .constantWords = ShaderBindings::Words<BloodBlock>(),
																	   .shaderType = static_cast<std::uint32_t>(RE::BSShader::Type::BloodSplatter),
																	   .stagesOf = &StagesOf } };
		};

		DrawsState& GetState()
		{
			static DrawsState state;
			return state;
		}

		/** @brief The registration for a_target. False, logged, when it was not imported. */
		bool MakeDesc(const std::shared_ptr<Client>& a_client, const FrameAnchors::Texture& a_target, FrameAnchors::ClientDesc& a_desc)
		{
			if (!a_target) {
				logger::error("[DCLF] blood splatter: the scene target cannot be imported for the {} client", kClientId);
				return false;
			}
			a_desc.id = kClientId;
			a_desc.passes.push_back({ .name = std::string(kClientId) + ".draws",
				.anchor = FrameAnchors::Anchor::EngineDraws,
				.order = 2,
				.kind = FrameAnchors::PassKind::Render,
				.make = [client = a_client, target = a_target]() -> std::shared_ptr<org::RenderPass> {
					return std::make_shared<BloodPass>(client, target);
				},
				// The draws are only known after the commit.
				.atExecution = true });
			a_desc.commit = [client = a_client](const FrameAnchors::Point&) {
				const auto run = client->Current();
				auto* host = RenderGraphRuntime::Get().Host();
				if (!host)
					return;
				const org::RunRef latchRun = org::host::CurrentRun(*host);
				client->draws.Commit(client->id, latchRun, run, [](const Draw& a_draw) -> const DrawConstants& { return a_draw.constants; });
			};
			a_desc.executed = [client = a_client](const FrameAnchors::Point&) {
				if (client->CountExecuted())
					logger::info("[DCLF] blood splatter: the first screen blood run drawn by the graph");
			};
			a_desc.active = [client = a_client] { return client->pending; };
			// The anchor has no epoch of its own.
			a_desc.segmentOnly = true;
			logger::info("[DCLF] blood splatter: the {} client is made for the scene target {}", kClientId, a_target.Id());
			return true;
		}
	}

	void Setup()
	{
		auto& state = GetState();
		state.programs.Prebuild();
		auto client = std::make_shared<Client>();
		client->id = kClientId;
		// The flare's t3, the adapted luminance, is one of the HDR effect's luminance targets.
		for (auto t = static_cast<std::int32_t>(RE::RENDER_TARGET::kHDR_DOWNSAMPLE1); t <= static_cast<std::int32_t>(RE::RENDER_TARGET::kHDR_DOWNSAMPLE13); ++t)
			client->inputs.AddEngine(static_cast<RE::RENDER_TARGET>(t));
		namespace UiTargets = ::RenderGraph::Engine::UiTargets;
		if (!UiTargets::With(false).sceneTarget)
			::RenderGraph::Fatal("blood splatter", "the back buffer cannot be imported");
		namespace RF = ::RenderGraph::Frame;
		// The key names the scene target when a revision starts. A revision that carries a new slot registers the client again
		// and waits for the UI stage's build, so a batch never meets a graph built for another target.
		state.clients.Declare<TargetKey>(
			0, client, RF::DependsOn(RF::Vars::DisplaySize(), RF::Vars::PresenterFormat(), RF::Vars::HdrEnabled()),
			[](const RF::Inputs& a_in) -> std::optional<TargetKey> { return TargetKey{ UiTargets::Current(a_in).sceneTarget }; },
			[client](const TargetKey& a_key, FrameAnchors::ClientDesc& a_desc) { return MakeDesc(client, a_key.target, a_desc); });
	}

	bool CanTake()
	{
		return GetState().clients.CanTake(0, static_cast<std::uint32_t>(::RenderGraph::Frame::SegmentId::Ui));
	}

	std::shared_ptr<const void> Program(const Family::ProgramKey& a_key, const RE::BSShader& a_shader, bool* a_building)
	{
		return GetState().programs.Get(a_key, a_shader, a_building);
	}

	void Keep(Family::Owners&& a_owners)
	{
		GetState().clients.Keep(std::move(a_owners));
	}

	Family::InputResult ReadPublished(std::string_view a_id, std::uint32_t& a_index)
	{
		const auto& client = GetState().clients.At(0);
		return client ? client->inputs.Resolve(a_id, a_index) : Family::InputResult::NotListed;
	}

	bool Submit(std::shared_ptr<Run> a_run)
	{
		return GetState().clients.Submit(0, std::move(a_run));
	}

	std::string Status()
	{
		const auto& state = GetState();
		return fmt::format("{} runs ({} drawn), {} draws, {} programs", state.clients.Runs(), state.clients.Executed(), state.clients.Draws(),
			state.programs.Built());
	}
}
