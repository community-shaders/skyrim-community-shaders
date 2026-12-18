// The water family's render graph side. One client per view at the EngineDraws anchor, made once, draws a batch's latched draws in
// engine order with the engine's stencil state and reference per draw.
// The clients are declared at setup and registered by the next frame revision (frame revision plan, 6.19).

// volk must precede every Vulkan header in this translation unit.
#include <rhi_interop_vulkan.h>

#include "Features/DrawcallLimitFix/Diagnostics/Zones.h"
#include "Features/DrawcallLimitFix/Core/Engine/Family/FamilyClient.h"
#include "Features/DrawcallLimitFix/Core/Extensions/DeferredRanges.h"
#include "Features/DrawcallLimitFix/Core/Render/Direct/Sites.h"
#include "Features/DrawcallLimitFix/Core/Render/Passes/DeferredRanges.h"
#include "Features/DrawcallLimitFix/Core/Gpu/GpuTextures.h"
#include "Features/DrawcallLimitFix/Features/Water/Water.h"

#include "Globals.h"
#include "RenderGraph/Engine/Constants/EngineConstants.h"
#include "RenderGraph/Engine/ImageSpace/ImageSpace.h"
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
#include <Render/PassBuilders.h>
#include <Render/LatchBlock.h>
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
		constexpr std::uint32_t kDrawStride = static_cast<std::uint32_t>(sizeof(DrawLatch));
		constexpr std::size_t kViews = static_cast<std::size_t>(View::Count);

		/** @brief Water.hlsl's push block (WATER_ORG_RESOURCES), in list order. */
		struct WaterBlock
		{
			SharedConstants::Handles shared;
			ShaderBindings::Latch draw, strictLights;
			std::array<ShaderBindings::Handle, kHeadersBeforeShadow> headers;                                // t17 to t77
			ShaderBindings::Latch directionalShadow;                                                         // t98
			std::array<ShaderBindings::Handle, kHeaderRegisters.size() - kHeadersBeforeShadow> lateHeaders;  // t102, t103
		};
		static_assert(sizeof(WaterBlock) == 112, "Water.hlsl's push block is 112 bytes");

		/**
		 * @brief A commit's DCLF water (Run::claimed) and its range. It is drawn just before the committed run's draw number at, which
		 * is the first draw of its own batch, so the draws of a batch committed earlier into the same run (geometry group 10's wading
		 * surface) come first, as they do in the engine.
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
			// Fixed at setup, so a new Publish needs no new client.
			Family::PublishedInputs inputs;
			// The run each commit drew. The pass may record after the render thread published the next run (guest mode: in DXVK's stream).
			Family::RunDraws<Run> draws;
			// The DCLF water each commit took (Run::claimed), by the same runs.
			::RenderGraph::RunSlots<ClaimedDraws> claimedRuns;
			// The draws committed into the declared segment's run so far this frame.
			std::shared_ptr<const Run> committed;
			std::uint64_t committedFrame = UINT64_MAX;
		};

		struct Bindings
		{
			SharedConstants::Bindings shared;
			Extensions::DeclaredReads inputs;  // the published inputs (Client::inputs)
			std::array<org::DeclaredViewToken, 3> colours{};
			std::array<bool, 3> hasColours{};
			org::DeclaredViewToken depth{};
		};

		struct Frame
		{
			std::shared_ptr<const Client> client;
		};

		/** @brief Records a run's draws in engine order. */
		class WaterPass final : public org::TypedRenderGraphPass<WaterPass, Frame, Bindings>
		{
		public:
			// A late recording worker may record it: Record reads its run's committed draws (Find/Skips by Run()), latches by run,
			// and fields the client fixed at setup, so it needs nothing of the frame that follows.
			static bool RecordOnWorker() { return ::RenderGraph::AnchorPassesRecordOnWorker(); }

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
				// Every registered input is declared, read this frame or not, so a new Publish needs no new client.
				bindings.inputs = client->inputs.Declare(a_builder);
				return bindings;
			}

			// The pass reads its run at execution, so a kept recording stays current when the draws change.
			void Revision(std::vector<std::uint64_t>&) const {}

			Frame Prepare(const Bindings& a_bindings, const org::PassPrepareContext& a_preparation) const
			{
				Extensions::CheckDeclaredReads(a_bindings.inputs, a_preparation, client->id);
				return { client };
			}

			/** @brief A run whose commit opened no draw and took no DCLF water records only the pass's barriers. */
			static bool SkipsAtExecution(const Bindings&, const Frame& a_frame, const org::PassRecordContext& a_recording)
			{
				return !a_frame.client || (!a_frame.client->claimedRuns.Holds(a_recording.Run()) && a_frame.client->draws.Skips(a_recording.Run()));
			}

			static void Record(const Bindings& a_bindings, const Frame& a_frame, org::PassRecordContext& a_recording)
			{
				if (!a_frame.client)
					return;
				// DCLF's claimed water before the batch's own draws, as its epoch draws it before the engine's batch.
				// Taken: it is drawn once, and a CPU-driven frame's slot may retire after this run's submission.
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
				const auto shared = SharedConstants::Index(a_recording, a_bindings.shared);
				const auto& headers = run.headerIndices;
				for (std::uint32_t i = 0; i < run.draws.size(); ++i) {
					if (claimed && i == claimed->at)
						RecordClaimed(a_bindings, *a_frame.client, *claimed, a_recording);
					const auto& draw = run.draws[i];
					if (!draw.program)
						continue;
					const auto& program = *static_cast<const RasterProgram*>(draw.program.get());
					const std::uint32_t offset = i * kDrawStride;
					WaterBlock block{};
					block.shared = shared;
					block.draw = ShaderBindings::LatchOf(*storage.latch, latchRun, offset);
					block.strictLights = ShaderBindings::LatchOf(*storage.latch, latchRun, offset + static_cast<std::uint32_t>(offsetof(DrawLatch, strictLights)));
					block.directionalShadow = ShaderBindings::LatchOf(*storage.latch, latchRun, offset + static_cast<std::uint32_t>(offsetof(DrawLatch, directionalShadow)));
					std::copy_n(headers.begin(), kHeadersBeforeShadow, block.headers.begin());
					std::copy(headers.begin() + kHeadersBeforeShadow, headers.end(), block.lateHeaders.begin());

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
					program.Draw(a_recording, { .colours = std::span<const RasterProgram::Colour>(colours.data(), colourCount),
												  .depth = &depth,
												  .viewport = { .x = draw.viewport.rect[0], .y = draw.viewport.rect[1], .width = draw.viewport.rect[2], .height = draw.viewport.rect[3],
													  .minDepth = draw.viewport.depthRange[0], .maxDepth = draw.viewport.depthRange[1] },
												  .constants = ShaderBindings::Data(block),
												  .debugName = run.view == View::Mask ? "WaterMask" : "Water",
												  .stencilReference = draw.stencilRef,
												  .indirect = &storage.gate->Latch(),
												  .indirectOffset = storage.gate->Offset(i) });
				}
				if (claimed && claimed->at >= run.draws.size())
					RecordClaimed(a_bindings, *a_frame.client, *claimed, a_recording);
			}

		private:
			/** @brief DCLF's draws of a_claimed's range, into its target set: each target found among the pass's declared ones. */
			static void RecordClaimed(const Bindings& a_bindings, const Client& a_client, const ClaimedDraws& a_claimed, org::PassRecordContext& a_recording)
			{
				const auto& entry = Extensions::DeferredRanges()[a_claimed.range];
				if (!entry.taken || !entry.contribution.target)
					return;
				std::array<Direct::WaterTarget, Api::kDeferredRangeTargets> colours{};
				std::uint32_t count = 0;
				for (std::uint32_t i = 0; i < Api::kDeferredRangeTargets; ++i) {
					const auto target = entry.contribution.target(a_claimed.water.variant, i);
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
				const Direct::WaterTarget depth{ a_recording.View(a_bindings.depth), a_recording.Resolve(a_bindings.depth.Resource()).GetHandle() };
				if (a_claimed.water.gpuRange)
					Draws::RecordGpuRange(*a_claimed.water.gpuRange, a_recording.Commands(), std::span<const Direct::WaterTarget>(colours.data(), count), depth);
				else
					(void)Direct::RecordWaterDraws(a_claimed.water.cpuRun, a_recording.Commands(), std::span(colours.data(), count), depth);
			}

			std::shared_ptr<Client> client;
		};

		/** @brief The programs a water vertex descriptor can be drawn with. Programs are keyed by the vertex descriptor. */
		void StagesOf(bool a_pixel, std::uint32_t a_descriptor, std::vector<Family::StageRequest>& a_out)
		{
			if (!a_pixel)
				a_out.push_back({ .descriptor = a_descriptor, .stage = Family::DefineStage::Vertex });
		}

		/** @brief Render-thread state. */
		struct DrawsState
		{
			Family::Client<Run, Client, kViews> clients{ "water" };
			Family::EngineDrawPrograms programs{ "water", { .source = kShader,
															  .constantWords = ShaderBindings::Words<WaterBlock>(),
															  .shaderType = static_cast<std::uint32_t>(RE::BSShader::Type::Water),
															  .stagesOf = &StagesOf } };
		};

		/**
		 * @brief Every published id a_view's draws can read, listed at setup. The mask reads none.
		 * Exporting an id not listed here is refused and logged once. Add the id here.
		 */
		void ListInputs(View a_view, Family::PublishedInputs& a_inputs)
		{
			if (!HeadersRead(a_view))
				return;
			using Colour = RE::RENDER_TARGET;
			using Depth = RE::RENDER_TARGET_DEPTHSTENCIL;
			a_inputs.Add(Family::RegisteredIdsAt(kHeaderRegisters));
			a_inputs.Add(Family::RegisteredIdsAt(Integrations::PhysicalSky::kOrgTextureRegisters));
			a_inputs.Add(Integrations::PhysicalSky::OrgMediumIds());
			// The view medium's cloud depth, which Extended Horizon's far water reads (Water.hlsl, ApplyFarWaterMedium).
			constexpr std::array<std::uint32_t, 1> kCloudDepthRegister{ Integrations::PhysicalSky::kMediumCloudDepthRegister };
			a_inputs.Add(Family::RegisteredIdsAt(kCloudDepthRegister));
			for (const auto depth : { Depth::kPOST_ZPREPASS_COPY, Depth::kMAIN_COPY, Depth::kPRECIPITATION_OCCLUSION_MAP })
				a_inputs.AddEngine(depth);
			for (const auto colour : { Colour::kMAIN_COPY, Colour::kREFRACTION_NORMALS, Colour::kWATER_DISPLACEMENT, Colour::kWATER_DISPLACEMENT_SWAP,
					 Colour::kWATER_FLOW, Colour::kSSR, Colour::kSSR_RAW, Colour::kSSR_BLURRED0 })
				a_inputs.AddEngine(colour);
			a_inputs.AddEngine(RE::RENDER_TARGET_CUBEMAP::kREFLECTIONS);
			// The refraction at t1, kMAIN's copy, which the engine fills before the water draws.
			a_inputs.AddEngineCopy(Colour::kMAIN);
			// The flow map at t8, written by the ImageSpace port's flow copies. Not published with Unified Water, whose map is a file's.
			a_inputs.Add(::RenderGraph::Engine::ImageSpace::kFlowMapId);
		}

		DrawsState& GetState()
		{
			static DrawsState state;
			return state;
		}

		/** @brief Makes the client for a_shape's view. Fatal when a target cannot be imported. */
		std::shared_ptr<Client> MakeClient(const Shape& a_shape)
		{
			auto client = std::make_shared<Client>();
			client->shape = a_shape;
			client->id = a_shape.view == View::Mask ? "cs.water.mask" : "cs.water.surface";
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

		/** @brief The registration of a_client. Its targets were imported at setup. */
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
				auto* host = RenderGraphRuntime::Get().Host();
				if (!host)
					return;
				const org::RunRef latchRun = org::host::CurrentRun(*host);
				// A frame's surface batches share a stage run: a later one's draws follow those committed before.
				const auto frame = ::RenderGraph::Frame::Driver::Current().frame;
				auto drawn = run;
				std::size_t written = 0;
				if (run && FrameAnchors::TapInstance() > 0 && client->committedFrame == frame && client->committed) {
					const auto& earlier = *client->committed;
					if (earlier.headerIndices != run->headerIndices) {
						logger::error("[DCLF] water: a second {} run in one segment run reads other headers; it draws nothing", client->id);
						return;
					}
					written = earlier.draws.size();
					auto merged = std::make_shared<Run>();
					merged->view = run->view;
					merged->headerIndices = run->headerIndices;
					merged->draws.reserve(written + run->draws.size());
					merged->draws.insert(merged->draws.end(), earlier.draws.begin(), earlier.draws.end());
					merged->draws.insert(merged->draws.end(), run->draws.begin(), run->draws.end());
					drawn = std::move(merged);
				}
				client->committed = drawn;
				client->committedFrame = frame;
				client->draws.Commit(client->id, latchRun, drawn, [](const Draw& a_draw) -> const DrawLatch& { return a_draw.latch; }, written);
				if (run && run->claimed && !run->claimedHanded.exchange(true, std::memory_order_acq_rel))
					client->claimedRuns.Store(latchRun, std::make_shared<const ClaimedDraws>(ClaimedDraws{ run->claimed, client->shape.view == View::Mask ? 0u : 1u, written }));
			};
			a_desc.repeats = true;
			a_desc.executed = [client = a_client](const FrameAnchors::Point&) {
				if (client->CountExecuted())
					logger::info("[DCLF] water: the first {} run drawn by the graph", client->id);
			};
			a_desc.active = [client = a_client] { return client->pending; };
			a_desc.segmentOnly = true;
			const auto late = a_client->inputs.Unregistered();
			logger::info("[DCLF] water: the {} client is made (published inputs it may read: {}{})", a_client->id, a_client->inputs.Describe(),
				late.empty() ? std::string() : std::format("; not published yet: {}", late));
			return true;
		}
	}

	void Setup()
	{
		auto& state = GetState();
		state.programs.Prebuild();
		namespace RF = ::RenderGraph::Frame;
		for (const auto view : { View::Mask, View::Surface }) {
			const auto client = MakeClient({ .view = view });
			// The targets are the engine's, made once with its other targets, and imported above.
			state.clients.Declare<Family::NoKey>(
				static_cast<std::size_t>(view), client, RF::DependsOn(), [](const RF::Inputs&) -> std::optional<Family::NoKey> { return Family::NoKey{}; },
				[client](const Family::NoKey&, FrameAnchors::ClientDesc& a_desc) { return MakeDesc(client, a_desc); });
		}
	}

	bool CanTake(View a_view)
	{
		// The mask and the above-water surface are the deferred+water stage's. Under water the surface is the sun stage's.
		return GetState().clients.CanTake(static_cast<std::size_t>(a_view), static_cast<std::uint32_t>(::RenderGraph::Frame::SegmentId::Deferred));
	}

	bool Registered(View a_view)
	{
		return GetState().clients.Registered(static_cast<std::size_t>(a_view));
	}

	Family::InputResult ReadPublished(View a_view, std::string_view a_id, std::uint32_t& a_index)
	{
		const auto& client = GetState().clients.At(static_cast<std::size_t>(a_view));
		return client ? client->inputs.Resolve(a_id, a_index) : Family::InputResult::NotListed;
	}

	std::shared_ptr<const void> Program(const Family::ProgramKey& a_key, const RE::BSShader& a_shader, bool* a_building)
	{
		DCLF_ZONE("CS.DCLF.Water.Program");
		return GetState().programs.Get(a_key, a_shader, a_building);
	}

	std::uint64_t ProgramEpoch()
	{
		return GetState().programs.Epoch();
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

	std::string Status()
	{
		const auto& state = GetState();
		return fmt::format("{} runs ({} drawn), {} draws, {} programs", state.clients.Runs(), state.clients.Executed(), state.clients.Draws(), state.programs.Built());
	}
}
