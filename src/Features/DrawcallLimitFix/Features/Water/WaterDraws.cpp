// The water's graph clients, one per view at the EngineDraws anchor. They are declared at setup and registered by the next frame revision.

#include "EnginePorts/Textures/GpuTextures.h"
#include "Features/DrawcallLimitFix/Features/Water/Water.h"
#include "SceneRenderer/EngineAccess/Family/DrawPass.h"
#include "SceneRenderer/Extensions/DeferredRanges.h"
#include "SceneRenderer/Render/Direct/Sites.h"
#include "SceneRenderer/Render/Passes/DeferredRanges.h"
#include "Utils/Zones.h"

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "Features/UnifiedWater/WorldFlowMap.h"
#include "Globals.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/Frame/Declare.h"
#include "RenderGraph/Frame/FrameDriver.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/FrameStaging.h"
#include "RenderGraph/RasterProgram.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "RenderGraph/RunGate.h"
#include "RenderGraph/ShaderBindings.h"
#include "RenderGraph/SharedConstants.h"
#include "Utils/Logging.h"

#include <OpenRenderGraph/Host/HostAccess.h>
#include <Render/LatchBlock.h>
#include <Render/PassBuilders.h>
#include <RenderPasses/Base/TypedRenderGraphPass.h>
#include <Resources/ExternalTextureResource.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstring>
#include <format>
#include <string_view>

namespace DCLF::Features::Water::WaterDraws
{
	namespace
	{
		constexpr const char* kShader = "Water.hlsl";

		/**
		 * @brief A commit's DCLF water, drawn just before the run's draw number at, the first of its own batch. The draws of a batch committed
		 * earlier into the same run (geometry group 10's wading surface) come first, as in the engine.
		 */
		struct ClaimedDraws
		{
			ClaimedWater water;
			std::uint32_t range = 0;
			std::size_t at = 0;
		};

		const std::array<std::int32_t, 3>& TargetListOf(const Shape& a_shape) { return a_shape.view == View::Mask ? kMaskTargets : kSurfaceTargets; }

		struct Client : Family::ClientState<Run>
		{
			Shape shape;
			std::array<FrameAnchors::Texture, 3> colours;
			FrameAnchors::Texture depth;
			// Kept per run, since the pass may record after the render thread published the next one.
			Family::RunDraws<Run> draws;
			::RenderGraph::RunSlots<ClaimedDraws> claimedRuns;
			// Committed into the declared segment's run so far this frame.
			std::shared_ptr<const Run> committed;
			std::uint64_t committedFrame = UINT64_MAX;
		};

		struct Bindings
		{
			SharedConstants::Bindings shared;
			std::array<org::DeclaredViewToken, 3> colours{};
			std::array<bool, 3> hasColours{};
			org::DeclaredViewToken depth{};
		};

		struct Frame
		{
			std::shared_ptr<const Client> client;
		};

		class WaterPass final : public org::TypedRenderGraphPass<WaterPass, Frame, Bindings>
		{
		public:
			// Record reads only its run's committed draws and latches, and fields the client fixed at setup.
			static constexpr bool kRecordOnWorker = true;

			explicit WaterPass(std::shared_ptr<Client> a_client) :
				client(std::move(a_client)) {}

			Bindings Declare(org::PassBuilder& a_builder)
			{
				Bindings bindings{};
				bindings.shared = SharedConstants::Declare(a_builder);
				const auto& c = *client;
				for (std::size_t i = 0; i < c.colours.size(); ++i) {
					if (!c.colours[i])
						continue;
					bindings.colours[i] = a_builder.RenderTarget(c.colours[i]).View();
					bindings.hasColours[i] = true;
				}
				bindings.depth = a_builder.DepthReadWrite(c.depth).View();
				client->inputs.Declare(a_builder);
				return bindings;
			}

			void Revision(std::vector<std::uint64_t>&) const {}

			Frame Prepare(const Bindings&, const org::PassPrepareContext&) const
			{
				return { client };
			}

			static bool SkipsAtExecution(const Bindings&, const Frame& a_frame, const org::PassRecordContext& a_recording)
			{
				return !a_frame.client->claimedRuns.Holds(a_recording.Run()) && a_frame.client->draws.Skips(a_recording.Run());
			}

			/** @brief Waits for the claimed water's culls, so a worker never waits on the pool work that makes them. */
			static void WhenRecordable(const Bindings&, const Frame& a_frame, const org::PassRecordContext& a_recording, std::function<void()> a_ready)
			{
				const auto claimed = a_frame.client->claimedRuns.Find(a_recording.Run());
				if (claimed && claimed->water.cpuRun)
					Direct::WhenWaterRunRecordable(*claimed->water.cpuRun, std::move(a_ready));
				else
					a_ready();
			}

			static void Record(const Bindings& a_bindings, const Frame& a_frame, org::PassRecordContext& a_recording)
			{
				// Taken, because it is drawn once and a CPU-driven frame's slot may retire after this run's submission.
				const auto claimed = a_frame.client->claimedRuns.Take(a_recording.Run());
				const org::RunRef latchRun = a_recording.Run();
				const auto committed = a_frame.client->draws.Find(latchRun);
				if (!committed) {
					if (claimed)
						RecordClaimed(a_bindings, *a_frame.client, *claimed, a_recording);
					return;
				}
				const auto& run = *committed->run;
				const auto& storage = *committed->storage;
				Family::LitHeaders::Block block{ .shared = SharedConstants::Index(a_recording, a_bindings.shared) };
				for (std::uint32_t i = 0; i < run.draws.size(); ++i) {
					if (claimed && i == claimed->at)
						RecordClaimed(a_bindings, *a_frame.client, *claimed, a_recording);
					const auto& draw = run.draws[i];
					const auto& program = *static_cast<const RasterProgram*>(draw.program.get());
					Family::LitHeaders::Fill<DrawConstants>(block, run.headerIndices, *storage.latch, latchRun, i * static_cast<std::uint32_t>(sizeof(DrawLatch)));

					std::array<RasterProgram::Colour, 2> colours{};
					const std::uint32_t colourCount = Water::TargetsOf(run.view);
					bool targetsOk = true;
					for (std::uint32_t k = 0; k < colourCount; ++k) {
						const auto target = draw.colours[k];
						targetsOk = targetsOk && target < a_bindings.colours.size() && a_bindings.hasColours[target];
						if (targetsOk)
							colours[k] = { .view = &a_bindings.colours[target] };
					}
					if (!targetsOk)
						continue;
					const RasterProgram::Depth depth{ .view = &a_bindings.depth, .readOnly = false };
					auto desc = Family::DescOf(draw, storage, i);
					desc.colours = std::span<const RasterProgram::Colour>(colours.data(), colourCount);
					desc.depth = &depth;
					desc.constants = ShaderBindings::Data(block);
					desc.debugName = run.view == View::Mask ? "WaterMask" : "Water";
					program.Draw(a_recording, desc);
				}
				if (claimed && claimed->at >= run.draws.size())
					RecordClaimed(a_bindings, *a_frame.client, *claimed, a_recording);
			}

		private:
			/** @brief Draws a_claimed's range into its target set. */
			static void RecordClaimed(const Bindings& a_bindings, const Client& a_client, const ClaimedDraws& a_claimed, org::PassRecordContext& a_recording)
			{
				const auto& entry = Extensions::DeferredRanges()[a_claimed.range];
				std::array<Direct::Attachment, Api::kDeferredRangeTargets> colours{};
				std::uint32_t count = 0;
				for (std::uint32_t i = 0; i < Api::kDeferredRangeTargets; ++i) {
					const auto target = entry.target(a_claimed.water.variant, i);
					if (!target)
						break;
					std::size_t k = 0;
					while (k < a_client.colours.size() && !(a_bindings.hasColours[k] && a_client.colours[k] == target))
						++k;
					if (k == a_client.colours.size()) {
						static std::atomic<bool> logged{ false };
						if (!logged.exchange(true))
							logger::error("[DCLF] water: the {} pass does not declare target {} of deferred range {}'s set {}; its DCLF water draws nothing <- WATER TARGETS",
								a_client.id, i, entry.name, a_claimed.water.variant);
						return;
					}
					colours[count++] = { a_recording.View(a_bindings.colours[k]), a_recording.Resolve(a_bindings.colours[k].Resource()).GetHandle() };
				}
				const Direct::Attachment depth{ a_recording.View(a_bindings.depth), a_recording.Resolve(a_bindings.depth.Resource()).GetHandle() };
				if (a_claimed.water.gpuRange)
					Draws::RecordGpuRange(*a_claimed.water.gpuRange, a_recording.Commands(), std::span<const Direct::Attachment>(colours.data(), count), depth);
				else
					Direct::RecordWaterDraws(a_claimed.water.cpuRun, a_recording.Commands(), std::span(colours.data(), count), depth);
			}

			std::shared_ptr<Client> client;
		};

		/** @brief Programs are keyed by the vertex descriptor. */
		void StagesOf(bool a_pixel, std::uint32_t a_descriptor, std::vector<Family::StageRequest>& a_out)
		{
			if (!a_pixel)
				a_out.push_back({ .descriptor = a_descriptor, .stage = Family::DefineStage::Vertex });
		}

		/** @brief Render thread. */
		struct DrawsState
		{
			Family::Client<Run, View> clients{ "water" };
			Family::EngineDrawPrograms programs{ "water", { .source = kShader,
															  .constantWords = ShaderBindings::Words<Family::LitHeaders::Block>(),
															  .shaderType = static_cast<std::uint32_t>(RE::BSShader::Type::Water),
															  .stagesOf = &StagesOf } };
		};

		/** @brief Every published id a_view's draws can read. Exporting an id not listed here is refused and logged once. */
		void ListInputs(View a_view, Family::PublishedInputs& a_inputs)
		{
			if (!HeadersRead(a_view))
				return;
			using Colour = RE::RENDER_TARGET;
			using Depth = RE::RENDER_TARGET_DEPTHSTENCIL;
			a_inputs.Add(Family::RegisteredIdsAt(Family::LitHeaders::kRegisters));
			a_inputs.Add(Family::RegisteredIdsAt(Integrations::PhysicalSky::kLatchedTextureRegisters));
			a_inputs.Add(Integrations::PhysicalSky::LatchedMediumIds());
			// For Extended Horizon's far water (Water.hlsl, ApplyFarWaterMedium).
			constexpr std::array<std::uint32_t, 1> kCloudDepthRegister{ Integrations::PhysicalSky::kMediumCloudDepthRegister };
			a_inputs.Add(Family::RegisteredIdsAt(kCloudDepthRegister));
			for (const auto depth : { Depth::kPOST_ZPREPASS_COPY, Depth::kMAIN_COPY, Depth::kPRECIPITATION_OCCLUSION_MAP })
				a_inputs.AddEngine(depth);
			for (const auto colour : { Colour::kMAIN_COPY, Colour::kREFRACTION_NORMALS, Colour::kWATER_DISPLACEMENT, Colour::kWATER_DISPLACEMENT_SWAP,
					 Colour::kWATER_FLOW, Colour::kSSR, Colour::kSSR_RAW, Colour::kSSR_BLURRED0 })
				a_inputs.AddEngine(colour);
			a_inputs.AddEngine(RE::RENDER_TARGET_CUBEMAP::kREFLECTIONS);
			// t1: the engine copies kMAIN before the water draws.
			a_inputs.AddEngineCopy(Colour::kMAIN);
			a_inputs.Add(WaterFlowMap::kId);
		}

		DrawsState& GetState()
		{
			static DrawsState state;
			return state;
		}

		std::shared_ptr<Client> MakeClient(const Shape& a_shape)
		{
			auto client = std::make_shared<Client>();
			client->shape = a_shape;
			client->id = a_shape.view == View::Mask ? "cs.water.mask" : "cs.water.surface";
			// The mask and the above-water surface belong to the deferred+water stage, the surface under water to the sun stage.
			client->segment = ::RenderGraph::Frame::SegmentId::Deferred;
			const auto& targets = TargetListOf(a_shape);
			for (std::size_t i = 0; i < targets.size(); ++i) {
				if (targets[i] < 0)
					continue;
				client->colours[i] = FrameAnchors::EngineTexture(FrameAnchors::Colour(static_cast<std::uint32_t>(targets[i])));
				if (!client->colours[i])
					::RenderGraph::Fatal("water", std::format("the engine target {} cannot be imported for {}", targets[i], client->id));
			}
			client->depth = FrameAnchors::EngineTexture(FrameAnchors::Depth(static_cast<std::uint32_t>(RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN)));
			if (!client->depth)
				::RenderGraph::Fatal("water", std::format("the main depth cannot be imported for {}", client->id));
			ListInputs(a_shape.view, client->inputs);
			return client;
		}

		bool MakeDesc(const std::shared_ptr<Client>& a_client, FrameAnchors::ClientDesc& a_desc)
		{
			a_desc.id = a_client->id;
			a_desc.sharedConstants = true;
			a_desc.passes.push_back({ .name = a_client->id + ".draws",
				.anchor = FrameAnchors::Anchor::EngineDraws,
				.order = a_client->shape.view == View::Mask ? 0 : 1,
				.kind = FrameAnchors::PassKind::Render,
				.make = [client = a_client]() -> std::shared_ptr<org::RenderPass> {
					return std::make_shared<WaterPass>(client);
				},
				.atExecution = true });
			a_desc.commit = [client = a_client](const FrameAnchors::Point&) {
				const auto run = client->Current();
				const org::RunRef latchRun = Family::CommittingRun();
				// A frame's surface batches share a stage run, so a later one's draws follow the earlier ones.
				const auto frame = ::RenderGraph::Frame::Driver::Current().frame;
				auto drawn = run;
				std::size_t written = 0;
				if (run && FrameAnchors::TapInstance() > 0 && client->committedFrame == frame && client->committed) {
					const auto& earlier = *client->committed;
					written = earlier.draws.size();
					// Its claimed water is still handed over below.
					if (run->draws.empty()) {
						drawn = client->committed;
					} else if (written && earlier.headerIndices != run->headerIndices) {
						logger::error("[DCLF] water: a second {} run in one segment run reads other headers; its computed water is not drawn", client->id);
						drawn = client->committed;
					} else {
						auto merged = std::make_shared<Run>();
						merged->view = run->view;
						merged->headerIndices = run->headerIndices;
						merged->draws.reserve(written + run->draws.size());
						merged->draws.insert(merged->draws.end(), earlier.draws.begin(), earlier.draws.end());
						merged->draws.insert(merged->draws.end(), run->draws.begin(), run->draws.end());
						drawn = std::move(merged);
					}
				}
				client->committed = drawn;
				client->committedFrame = frame;
				client->draws.Commit(client->id, latchRun, drawn, [](const Draw& a_draw) -> const DrawLatch& { return a_draw.latch; }, written);
				if (run && run->claimed && !run->claimedHanded.exchange(true, std::memory_order_acq_rel))
					client->claimedRuns.Store(latchRun, std::make_shared<const ClaimedDraws>(ClaimedDraws{ run->claimed, client->shape.view == View::Mask ? 0u : 1u, written }));
			};
			a_desc.repeats = true;
			logger::info("[DCLF] water: the {} client is made (published inputs it may read: {})", a_client->id, a_client->inputs.Describe());
			return true;
		}
	}

	void Setup()
	{
		auto& state = GetState();
		state.programs.Prebuild();
		WaterFlowMap::Setup();
		namespace RF = ::RenderGraph::Frame;
		for (const auto view : { View::Mask, View::Surface }) {
			const auto client = MakeClient({ .view = view });
			state.clients.Declare<Family::NoKey>(
				view, client, RF::DependsOn(), [](const RF::Inputs&) -> std::optional<Family::NoKey> { return Family::NoKey{}; },
				[client](const Family::NoKey&, FrameAnchors::ClientDesc& a_desc) { return MakeDesc(client, a_desc); });
		}
	}

	Family::Client<Run, View>& Clients() { return GetState().clients; }
	Family::EngineDrawPrograms& Programs() { return GetState().programs; }
}
