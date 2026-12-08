// The precipitation family's render graph side. One client at the EngineDraws anchor draws each latched draw as its own run.
// The client is the sun stage's first step. Each draw of a frame is a tap appended to the earlier ones, and the pass records them
// all at execution. A frame with more draws than the registration holds raises its capacity, and the next revision registers it again
// with room for them. Until then guest leaves the frame's later draws to the engine.
// The client is declared at setup and registered by the next frame revision (frame revision plan, 6.19).

// volk must precede every Vulkan header in this translation unit.
#include <rhi_interop_vulkan.h>

#include "RenderGraph/Engine/Buffers/EngineBuffers.h"
#include "RenderGraph/Engine/Engine.h"
#include "Features/DrawcallLimitFix/Core/Engine/Family/FamilyClient.h"
#include "Features/DrawcallLimitFix/Core/Gpu/GpuTextures.h"
#include "Features/DrawcallLimitFix/Features/Precipitation/Precipitation.h"

#include "Globals.h"
#include "RenderGraph/Engine/Constants/EngineConstants.h"
#include "RenderGraph/Frame/Declare.h"
#include "RenderGraph/Frame/FrameDriver.h"
#include "RenderGraph/Frame/Observed.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/FrameStaging.h"
#include "RenderGraph/RasterProgram.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "RenderGraph/RunGate.h"
#include "RenderGraph/ShaderBindings.h"
#include "RenderGraph/SharedConstants.h"
#include "Utils/Hash.h"
#include "Utils/Logging.h"
#include "Utils/Switches.h"

#include <OpenRenderGraph/GraphHost.h>
#include <Render/LatchBlock.h>
#include <Render/RenderGraph/RenderGraph.h>
#include <RenderPasses/Base/TypedRenderGraphPass.h>
#include <Resources/ExternalTextureResource.h>

#include <algorithm>
#include <atomic>
#include <charconv>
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
		/** @brief The capacity a registration starts with: kInitialRunDraws, or CS_DCLF_PRECIPITATION_DRAWS (1 to kMaxRunDraws). */
		std::uint32_t InitialRunDraws()
		{
			static const std::uint32_t initial = [] {
				const auto text = ::Switches::Value("CS_DCLF_PRECIPITATION_DRAWS");
				std::uint32_t value = 0;
				const auto result = std::from_chars(text.data(), text.data() + text.size(), value);
				if (text.empty() || result.ec != std::errc{})
					return kInitialRunDraws;
				return std::clamp<std::uint32_t>(value, 1, kMaxRunDraws);
			}();
			return initial;
		}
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

		/**
		 * @brief A registration's latch and gate, made for its capacity. Each registration owns its own, so a revision with a larger
		 * capacity never resizes what an older recording still reads.
		 */
		struct Storage
		{
			std::uint32_t capacity = 0;  // the draws a frame's stage run holds
			std::shared_ptr<org::LatchBlock> latch;
			// Only this registration's commit opens the gate, so a run another client keeps draws nothing of this client's older run.
			std::shared_ptr<::RenderGraph::RunGate> gate;
		};

		struct Client : Family::ClientState<Run>
		{
			// The draws a registration holds, raised by a frame that had more. The key reads it, so a change registers again.
			std::unique_ptr<::RenderGraph::Frame::Observed<std::uint32_t>> capacity;
			std::uint32_t requested = 0;   // the last capacity observed
			bool overLimitLogged = false;  // past kMaxRunDraws, logged once
			// Null where a second target could not be imported.
			std::array<FrameAnchors::Texture, kTargets.size()> colours;
			FrameAnchors::Texture depth;
			// Fixed at setup, so a new Publish needs no new client.
			Family::PublishedInputs inputs;
			// The draws each commit committed. The pass may record after the render thread published the next run (guest: in DXVK's stream).
			::RenderGraph::RunSlots<Run> runs;
			std::shared_ptr<const Run> committed;
			std::uint64_t committedFrame = UINT64_MAX;
			std::uint32_t committedCapacity = 0;  // the capacity of the registration whose commit made committed
			std::size_t frameDraws = 0;           // every draw the frame had, those past the capacity too
			std::uint64_t refusedFull = 0;        // draws left to the engine because the frame's run was full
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
			std::shared_ptr<const Run> run;  // null when the pass records at execution: Record reads the client's run then
			std::shared_ptr<const Client> client;
			std::shared_ptr<const Storage> storage;
		};

		/** @brief Records a run's draws in engine order. */
		class PrecipitationPass final : public org::TypedRenderGraphPass<PrecipitationPass, Frame, Bindings>
		{
		public:
			PrecipitationPass(std::shared_ptr<Client> a_client, std::shared_ptr<const Storage> a_storage, bool a_atExecution) :
				client(std::move(a_client)), storage(std::move(a_storage)), atExecution(a_atExecution) {}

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
				// An effect particles draw pulls its vertices from the engine's dynamic ring.
				::RenderGraph::Engine::Buffers::DeclareRingRead(a_builder);
				return bindings;
			}

			// The pass reads the run at execution, so the run is not part of the revision.
			void Revision(std::vector<std::uint64_t>& a_out) const
			{
				if (atExecution)
					return;
				const auto run = client->Current();
				a_out.push_back(run ? run->revision : 0);
			}

			Frame Prepare(const Bindings& a_bindings, const org::PassPrepareContext& a_preparation) const
			{
				Extensions::CheckDeclaredReads(a_bindings.inputs, a_preparation, kClientId);
				return { atExecution ? nullptr : client->Current(), client, storage };
			}

			/** @brief A run whose commits opened none of the gate entries records only the pass's barriers. */
			static bool SkipsAtExecution(const Bindings&, const Frame& a_frame, const org::PassRecordContext& a_recording)
			{
				if (!a_frame.client || !a_frame.storage)
					return true;
				const auto run = a_frame.run ? a_frame.run : a_frame.client->runs.Find(a_recording.Run());
				if (!run)
					return true;
				for (std::uint32_t i = 0; i < run->draws.size(); ++i)
					if (a_frame.storage->gate->IsOpen(a_recording.Run(), i))
						return false;
				return true;
			}

			static void Record(const Bindings& a_bindings, const Frame& a_frame, org::PassRecordContext& a_recording)
			{
				if (!a_frame.client || !a_frame.storage)
					return;
				const auto runRef = a_frame.run ? a_frame.run : a_frame.client->runs.Find(a_recording.Run());
				if (!runRef)
					return;
				const auto& run = *runRef;
				const auto& storage = *a_frame.storage;
				const auto shared = SharedConstants::Index(a_recording, a_bindings.shared);
				const auto& headers = run.headerIndices;
				const org::RunRef latchRun = a_recording.Run();
				for (std::uint32_t i = 0; i < run.draws.size() && i < storage.capacity; ++i) {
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
					if (!targetsOk)
						continue;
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
			std::shared_ptr<const Storage> storage;
			bool atExecution = false;  // FrameAnchors::RecordsAtExecution at the build
		};

		/** @brief The ENVCUBE and Particle pixel descriptors are programs. Both stages take their defines. */
		void StagesOf(bool a_pixel, std::uint32_t a_descriptor, std::vector<Family::StageRequest>& a_out)
		{
			if (a_pixel && (PrecipitationTechnique(a_descriptor) || EffectParticleTechnique(a_descriptor)))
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
			const std::array<std::uint32_t, 1> raindrop{ kRaindropRegister };
			a_inputs.Add(Family::RegisteredIdsAt(raindrop));
			for (const auto depth : { Depth::kPOST_ZPREPASS_COPY, Depth::kMAIN_COPY, Depth::kPRECIPITATION_OCCLUSION_MAP })
				a_inputs.AddEngine(depth);
			a_inputs.AddEngine(Colour::kUNDERWATER_MASK);
		}

		/** @brief What a registration is made for: how many draws a frame's stage run holds. */
		struct ClientKey
		{
			std::uint32_t capacity = 0;
			bool operator==(const ClientKey&) const = default;
		};

		/** @brief The capacity that holds a_draws: the next power of two from the initial one, at most kMaxRunDraws. */
		std::uint32_t CapacityFor(std::size_t a_draws)
		{
			std::uint32_t capacity = InitialRunDraws();
			while (capacity < a_draws && capacity < kMaxRunDraws)
				capacity *= 2;
			return (std::min)(capacity, kMaxRunDraws);
		}

		/**
		 * @brief Render thread. A frame had a_draws: raises the client's capacity so the next revision holds them. Past kMaxRunDraws
		 * the rest stays the engine's (guest) or undrawn (native), logged once.
		 */
		void RequestCapacity(Client& a_client, std::size_t a_draws)
		{
			const std::uint32_t wanted = CapacityFor(a_draws);
			if (wanted > a_client.requested) {
				logger::info("[DCLF] precipitation: a frame had {} draws; the client's capacity grows from {} to {} with the next revision", a_draws,
					a_client.requested, wanted);
				a_client.requested = wanted;
				a_client.capacity->Observe(wanted);
			}
			if (a_draws > kMaxRunDraws && !std::exchange(a_client.overLimitLogged, true))
				logger::error("[DCLF] precipitation: a frame had {} draws, more than the {} a registration holds; the rest are not drawn by the graph", a_draws,
					kMaxRunDraws);
		}

		/** @brief The registration of a_client for a_key. Its targets were imported at setup. */
		bool MakeDesc(const std::shared_ptr<Client>& a_client, const ClientKey& a_key, FrameAnchors::ClientDesc& a_desc)
		{
			auto storage = std::make_shared<Storage>();
			storage->capacity = a_key.capacity;
			storage->latch = std::make_shared<org::LatchBlock>(std::string(kClientId) + ".latch", a_key.capacity * kDrawStride);
			storage->gate = ::RenderGraph::RunGate::Create(std::string(kClientId) + ".gate", a_key.capacity);
			a_desc.id = kClientId;
			a_desc.sharedConstants = true;
			a_desc.gates = { storage->gate };
			a_desc.passes.push_back({ .name = std::string(kClientId) + ".draws",
				.anchor = FrameAnchors::Anchor::EngineDraws,
				.order = 3,
				.kind = FrameAnchors::PassKind::Render,
				.make = [client = a_client, storage]() -> std::shared_ptr<org::RenderPass> {
					return std::make_shared<PrecipitationPass>(client, storage, FrameAnchors::RecordsAtExecution(FrameAnchors::Anchor::EngineDraws));
				},
				.atExecution = true });
			a_desc.commit = [client = a_client, storage](const FrameAnchors::Point&) {
				const auto run = client->Current();
				auto* host = RenderGraphRuntime::Get().Host();
				if (!host)
					return;
				const org::RunRef latchRun = host->CurrentRun();
				// Each draw is a run, so a later draw this frame follows the ones committed before, and the pass records them all.
				const auto frame = ::RenderGraph::Frame::Driver::Current().frame;
				const std::uint32_t capacity = storage->capacity;
				std::uint32_t first = 0;
				std::uint32_t count = run ? static_cast<std::uint32_t>(run->draws.size()) : 0u;
				if (run && FrameAnchors::TapInstance() > 0 && client->committedFrame == frame && client->committed) {
					const auto& earlier = *client->committed;
					if (earlier.headerIndices != run->headerIndices) {
						logger::error("[DCLF] precipitation: a draw in one stage run reads other headers than the frame's earlier ones; it draws nothing");
						return;
					}
					// Every draw the frame had counts toward the next capacity, those that do not fit too.
					client->frameDraws += run->draws.size();
					RequestCapacity(*client, client->frameDraws);
					// The draws that fit this registration draw now; the rest wait for the revision that holds them.
					first = static_cast<std::uint32_t>(earlier.draws.size());
					count = (std::min)(count, capacity > first ? capacity - first : 0u);
					if (count == 0)
						return;
					auto merged = std::make_shared<Run>();
					merged->headerIndices = run->headerIndices;
					merged->revision = run->revision;
					merged->draws.reserve(first + count);
					merged->draws.assign(earlier.draws.begin(), earlier.draws.end());
					merged->draws.insert(merged->draws.end(), run->draws.begin(), run->draws.begin() + count);
					client->committed = merged;
				} else {
					client->frameDraws = count;
					// Native submits the frame's effect particles as one run, which can hold more than the registration.
					if (count > capacity) {
						RequestCapacity(*client, count);
						auto fitted = std::make_shared<Run>();
						fitted->headerIndices = run->headerIndices;
						fitted->revision = run->revision;
						fitted->draws.assign(run->draws.begin(), run->draws.begin() + capacity);
						count = capacity;
						client->committed = fitted;
					} else {
						client->committed = run;
					}
				}
				client->committedFrame = frame;
				client->committedCapacity = capacity;
				client->runs.Store(latchRun, client->committed);
				if (!run)
					return;
				for (std::uint32_t i = 0; i < count; ++i) {
					const auto& draw = run->draws[i];
					storage->latch->WriteValue(latchRun, (first + i) * kDrawStride, *draw.latch);
					if (draw.program)
						storage->gate->OpenDraw(first + i, draw.indexCount, 1);
				}
			};
			a_desc.repeats = true;
			a_desc.segmentOnly = FrameAnchors::NamedByStage(a_desc.id);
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

	bool Available()
	{
		return GetState().clients.Available();
	}

	bool Setup()
	{
		auto& state = GetState();
		if (const auto result = state.clients.BeginSetup())
			return *result;
		Family::StartStagePrecompile();
		state.programs.Prebuild();
		if (!::RenderGraph::Engine::GraphMode()) {
			logger::warn("[DCLF] precipitation: needs graph mode; the precipitation stays the engine's");
			return true;
		}
		auto client = std::make_shared<Client>();
		client->id = kClientId;
		client->capacity = std::make_unique<::RenderGraph::Frame::Observed<std::uint32_t>>(std::string("DCLF.") + kClientId + ".capacity");
		client->requested = InitialRunDraws();
		client->capacity->Observe(client->requested);
		for (std::size_t i = 0; i < kTargets.size(); ++i) {
			client->colours[i] = FrameAnchors::EngineTexture(FrameAnchors::Colour(static_cast<std::uint32_t>(kTargets[i])));
			if (!client->colours[i] && i == 0) {
				logger::warn("[DCLF] precipitation: kMAIN cannot be imported; the precipitation stays the engine's");
				return true;
			}
		}
		client->depth = FrameAnchors::EngineTexture(FrameAnchors::Depth(static_cast<std::uint32_t>(RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN)));
		if (!client->depth) {
			logger::warn("[DCLF] precipitation: the main depth cannot be imported; the precipitation stays the engine's");
			return true;
		}
		ListInputs(client->inputs);
		namespace RF = ::RenderGraph::Frame;
		// The targets are the engine's, made once with its other targets, and imported above. Only the capacity registers it again.
		state.clients.Declare<ClientKey>(
			0, client, RF::DependsOn(client->capacity->Var()),
			[client](const RF::Inputs& a_in) -> std::optional<ClientKey> {
				const auto* capacity = client->capacity->Get(a_in);
				return ClientKey{ capacity ? *capacity : InitialRunDraws() };
			},
			[client](const ClientKey& a_key, FrameAnchors::ClientDesc& a_desc) { return MakeDesc(client, a_key, a_desc); }, "the precipitation stays the engine's");
		return true;
	}

	bool CanTake()
	{
		// Until a revision registers the client, the engine draws the batch.
		auto& state = GetState();
		if (!state.clients.CanTake(0, static_cast<std::uint32_t>(::RenderGraph::Frame::SegmentId::Sun)))
			return false;
		// A frame whose run is full leaves the rest to the engine, and counts them toward the next registration's capacity.
		auto& client = *state.clients.At(0);
		if (client.committed && client.committedFrame == ::RenderGraph::Frame::Driver::Current().frame &&
			client.committed->draws.size() >= client.committedCapacity) {
			++client.frameDraws;
			++client.refusedFull;
			RequestCapacity(client, client.frameDraws);
			return false;
		}
		return true;
	}

	Family::InputResult ReadPublished(std::string_view a_id, std::uint32_t& a_index)
	{
		const auto& client = GetState().clients.At(0);
		return client ? client->inputs.Resolve(a_id, a_index) : Family::InputResult::NotListed;
	}

	std::shared_ptr<const void> Program(const Family::ProgramKey& a_key, const RE::BSShader& a_shader)
	{
		return GetState().programs.Get(a_key, a_shader);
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
		if (!Enabled())
			return "off (not graph mode)";
		const auto& client = state.clients.At(0);
		return fmt::format("{} runs ({} drawn), {} draws, {} programs, capacity {}, {} left to the engine by a full run", state.clients.Runs(), state.clients.Executed(),
			state.clients.Draws(), state.programs.Built(), client ? client->requested : 0u, client ? client->refusedFull : 0u);
	}
}

namespace DCLF::Features::Precipitation
{
	std::uint64_t Run::Hash() const
	{
		Util::Fnv1a hash;
		hash.Mix(draws.size());
		for (const auto index : headerIndices)
			hash.Mix(index);
		for (const auto& draw : draws) {
			hash.Mix(draw.program.get());
			hash.Mix((std::uint64_t(draw.colourCount) << 16) | (std::uint64_t(draw.colours[0]) << 8) | draw.colours[1]);
			hash.Mix(draw.stencilRef);
			for (const auto v : draw.viewport.rect)
				hash.Mix(v);
			std::uint32_t range[2];
			std::memcpy(range, draw.viewport.depthRange.data(), sizeof(range));
			hash.Mix((std::uint64_t(range[0]) << 32) | range[1]);
		}
		return hash.Value();
	}
}
