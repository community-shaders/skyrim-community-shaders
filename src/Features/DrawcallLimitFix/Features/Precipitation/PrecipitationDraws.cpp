// The precipitation family's render graph side. One client at the EngineDraws anchor draws the frame's rain and snow as one run.
// The client is the sun stage's first step, and the pass records its draws at execution.
// The client is declared at setup and registered by the next frame revision.

// volk must precede every Vulkan header in this translation unit.
#include <rhi_interop_vulkan.h>

#include "SceneRenderer/EngineAccess/Family/FamilyClient.h"
#include "EnginePorts/Textures/GpuTextures.h"
#include "Features/DrawcallLimitFix/Features/Precipitation/Precipitation.h"
#include "Features/PhysicalSky/ORGVolumetricClouds.h"
#include "SceneRenderer/Render/Dropped.h"

#include "Globals.h"
#include "EnginePorts/Constants/EngineConstants.h"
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
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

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

namespace DCLF::Features::Precipitation::PrecipitationDraws
{
	namespace
	{
		constexpr const char* kShader = "Particle.hlsl";
		constexpr const char* kClientId = "cs.precipitation";
		constexpr std::uint32_t kDrawStride = static_cast<std::uint32_t>(sizeof(DrawLatch));

		/** @brief Particle.hlsl's push block (PARTICLE_ORG_RESOURCES), laid out as Water.hlsl's. */
		struct ParticleBlock
		{
			SharedConstants::Handles shared;
			ShaderBindings::Latch draw, strictLights;
			std::array<ShaderBindings::Handle, Water::kHeadersBeforeShadow> headers;                                       // t17 to t77
			ShaderBindings::Latch directionalShadow;                                                                       // t98
			std::array<ShaderBindings::Handle, Water::kHeaderRegisters.size() - Water::kHeadersBeforeShadow> lateHeaders;  // t102, t103
		};
		static_assert(sizeof(ParticleBlock) == 112, "Particle.hlsl's push block is 112 bytes");

		struct Client : Family::ClientState<Run>
		{
			// Null where a second target could not be imported.
			std::array<FrameAnchors::Texture, kTargets.size()> colours;
			FrameAnchors::Texture depth;
			// Fixed at setup, so a new Publish needs no new client.
			Family::PublishedInputs inputs;
			// Keyed by run, because the pass may record after the render thread published the next run (guest: in DXVK's stream).
			Family::RunDraws<Run> draws;
		};

		struct Bindings
		{
			SharedConstants::Bindings shared;
			Extensions::DeclaredReads inputs;  // the published inputs (Client::inputs)
			std::array<org::DeclaredViewToken, kTargets.size()> colours{};
			std::array<bool, kTargets.size()> hasColours{};
			org::DeclaredViewToken depth{};
		};

		struct Frame
		{
			std::shared_ptr<const Client> client;
		};

		/** @brief Records a run's draws in engine order. */
		class PrecipitationPass final : public org::TypedRenderGraphPass<PrecipitationPass, Frame, Bindings>
		{
		public:
			// A late recording worker may record it: Record reads its run's committed draws (Find/Skips by Run()), latches by run,
			// and fields the client fixed at setup, so it needs nothing of the frame that follows.
			static constexpr bool kRecordOnWorker = true;

			explicit PrecipitationPass(std::shared_ptr<Client> a_client) :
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
				bindings.inputs = client->inputs.Declare(a_builder);
				return bindings;
			}

			// The pass reads its run at execution, so a kept recording stays current when the draws change.
			void Revision(std::vector<std::uint64_t>&) const {}

			Frame Prepare(const Bindings& a_bindings, const org::PassPrepareContext& a_preparation) const
			{
				Extensions::CheckDeclaredReads(a_bindings.inputs, a_preparation, kClientId);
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
				const auto shared = SharedConstants::Index(a_recording, a_bindings.shared);
				const auto& headers = run.headerIndices;
				for (std::uint32_t i = 0; i < run.draws.size(); ++i) {
					const auto& draw = run.draws[i];
					if (!draw.program)
						continue;
					const auto& program = *static_cast<const RasterProgram*>(draw.program.get());
					const std::uint32_t offset = i * kDrawStride;
					ParticleBlock block{};
					block.shared = shared;
					block.draw = ShaderBindings::LatchOf(*storage.latch, latchRun, offset);
					block.strictLights = ShaderBindings::LatchOf(*storage.latch, latchRun, offset + static_cast<std::uint32_t>(offsetof(DrawLatch, strictLights)));
					block.directionalShadow = ShaderBindings::LatchOf(*storage.latch, latchRun, offset + static_cast<std::uint32_t>(offsetof(DrawLatch, directionalShadow)));
					std::copy_n(headers.begin(), Water::kHeadersBeforeShadow, block.headers.begin());
					std::copy(headers.begin() + Water::kHeadersBeforeShadow, headers.end(), block.lateHeaders.begin());

					std::array<RasterProgram::Colour, kMaxColours> colours{};
					bool targetsOk = draw.colourCount > 0 && draw.colourCount <= kMaxColours;
					for (std::uint32_t k = 0; targetsOk && k < draw.colourCount; ++k) {
						const auto target = draw.colours[k];
						targetsOk = target < a_bindings.colours.size() && a_bindings.hasColours[target];
						if (targetsOk)
							colours[k] = { .view = &a_bindings.colours[target] };
					}
					if (!targetsOk) {
						NoteDropped("precipitation", "a draw names a colour target the pass does not bind", "precipitation");
						continue;
					}
					const RasterProgram::Depth depth{ .view = &a_bindings.depth, .readOnly = false };
					program.Draw(a_recording, { .colours = std::span<const RasterProgram::Colour>(colours.data(), draw.colourCount),
												  .depth = &depth,
												  .viewport = { .x = draw.viewport.rect[0], .y = draw.viewport.rect[1], .width = draw.viewport.rect[2], .height = draw.viewport.rect[3],
													  .minDepth = draw.viewport.depthRange[0], .maxDepth = draw.viewport.depthRange[1] },
												  .constants = ShaderBindings::Data(block),
												  .debugName = "Precipitation",
												  .stencilReference = draw.stencilRef,
												  .indirect = &storage.gate->Latch(),
												  .indirectOffset = storage.gate->Offset(i) });
				}
			}

		private:
			std::shared_ptr<Client> client;
		};

		/** @brief The ENVCUBE pixel descriptors are programs. Both stages take their defines. */
		void StagesOf(bool a_pixel, std::uint32_t a_descriptor, std::vector<Family::StageRequest>& a_out)
		{
			if (a_pixel && PrecipitationTechnique(a_descriptor))
				a_out.push_back({ .descriptor = a_descriptor, .stage = Family::DefineStage::Pixel });
		}

		/** @brief Render-thread state. */
		struct DrawsState
		{
			Family::Client<Run, Client> clients{ "precipitation" };
			Family::EngineDrawPrograms programs{ "precipitation", { .source = kShader,
																	  .languageVersion = L"2018",  // FXC's semantics: Particle.hlsl selects with vector ?: as FXC does
																	  .constantWords = ShaderBindings::Words<ParticleBlock>(),
																	  .shaderType = static_cast<std::uint32_t>(RE::BSShader::Type::Particle),
																	  .stagesOf = &StagesOf } };
		};

		DrawsState& GetState()
		{
			static DrawsState state;
			return state;
		}

		/** @brief Every published id the draws can read, listed at setup. Exporting an unlisted id is refused and logged once. */
		void ListInputs(Family::PublishedInputs& a_inputs)
		{
			using Colour = RE::RENDER_TARGET;
			using Depth = RE::RENDER_TARGET_DEPTHSTENCIL;
			a_inputs.Add(Family::RegisteredIdsAt(Water::kHeaderRegisters));
			// The clouds' shade on the sun's light reads Physical Sky's shadow volume.
			a_inputs.Add(Family::RegisteredIdsAt(Integrations::PhysicalSky::kOrgTextureRegisters));
			a_inputs.Add(Integrations::PhysicalSky::OrgMediumIds());
			a_inputs.Add(ORGVolumetricClouds::kVolAuxId);
			for (const auto depth : { Depth::kPOST_ZPREPASS_COPY, Depth::kMAIN_COPY, Depth::kPRECIPITATION_OCCLUSION_MAP })
				a_inputs.AddEngine(depth);
			a_inputs.AddEngine(Colour::kUNDERWATER_MASK);
		}

		/** @brief The registration of a_client. Its targets were imported at setup. */
		bool MakeDesc(const std::shared_ptr<Client>& a_client, FrameAnchors::ClientDesc& a_desc)
		{
			a_desc.id = kClientId;
			a_desc.sharedConstants = true;
			a_desc.passes.push_back({ .name = std::string(kClientId) + ".draws",
				.anchor = FrameAnchors::Anchor::EngineDraws,
				.order = 3,
				.kind = FrameAnchors::PassKind::Render,
				.make = [client = a_client]() -> std::shared_ptr<org::RenderPass> {
					return std::make_shared<PrecipitationPass>(client);
				},
				.atExecution = true });
			a_desc.commit = [client = a_client](const FrameAnchors::Point&) {
				const auto run = client->Current();
				auto* host = RenderGraphRuntime::Get().Host();
				if (!host)
					return;
				const org::RunRef latchRun = org::host::CurrentRun(*host);
				client->draws.Commit(client->id, latchRun, run, [](const Draw& a_draw) -> const DrawLatch& { return a_draw.latch; });
			};
			a_desc.repeats = true;
			a_desc.segmentOnly = true;
			a_desc.executed = [client = a_client](const FrameAnchors::Point&) {
				if (client->CountExecuted())
					logger::info("[DCLF] precipitation: the first precipitation run drawn by the graph");
			};
			a_desc.active = [client = a_client] { return client->pending; };
			const auto late = a_client->inputs.Unregistered();
			logger::info("[DCLF] precipitation: the {} client is made (published inputs it may read: {}{})", kClientId, a_client->inputs.Describe(),
				late.empty() ? std::string() : std::format("; not published yet: {}", late));
			return true;
		}
	}

	void Setup()
	{
		auto& state = GetState();
		state.programs.Prebuild();
		auto client = std::make_shared<Client>();
		client->id = kClientId;
		for (std::size_t i = 0; i < kTargets.size(); ++i) {
			client->colours[i] = FrameAnchors::EngineTexture(FrameAnchors::Colour(static_cast<std::uint32_t>(kTargets[i])));
			if (!client->colours[i] && i == 0)
				::RenderGraph::Fatal("precipitation", "kMAIN cannot be imported");
		}
		client->depth = FrameAnchors::EngineTexture(FrameAnchors::Depth(static_cast<std::uint32_t>(RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN)));
		if (!client->depth)
			::RenderGraph::Fatal("precipitation", "the main depth cannot be imported");
		ListInputs(client->inputs);
		namespace RF = ::RenderGraph::Frame;
		// The targets are the engine's, made once with its other targets, and imported above.
		state.clients.Declare<Family::NoKey>(
			0, client, RF::DependsOn(), [](const RF::Inputs&) -> std::optional<Family::NoKey> { return Family::NoKey{}; },
			[client](const Family::NoKey&, FrameAnchors::ClientDesc& a_desc) { return MakeDesc(client, a_desc); });
	}

	bool CanTake()
	{
		return GetState().clients.CanTake(0, static_cast<std::uint32_t>(::RenderGraph::Frame::SegmentId::Sun));
	}

	Family::InputResult ReadPublished(std::string_view a_id, std::uint32_t& a_index)
	{
		const auto& client = GetState().clients.At(0);
		return client ? client->inputs.Resolve(a_id, a_index) : Family::InputResult::NotListed;
	}

	std::shared_ptr<const void> Program(const Family::ProgramKey& a_key, const RE::BSShader& a_shader, bool* a_building)
	{
		return GetState().programs.Get(a_key, a_shader, a_building);
	}

	void Keep(Family::Owners&& a_owners)
	{
		GetState().clients.Keep(std::move(a_owners));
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
