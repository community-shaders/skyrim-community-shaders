// The render graph side of decal occlusion: one client at the DecalQueries anchor draws each test's latched shapes
// into kDECAL_OCCLUSION and counts them with occlusion queries.
// A frame runs any number of tests, one tap each. A tap adds its test to the frame's, behind the draws of the earlier ones, and one pass
// draws them all in order.
// The client is declared once. A new readback chunk of its query ring registers it again with the
// next frame revision.

// volk must precede every Vulkan header in this translation unit.
#include <rhi_interop_vulkan.h>

#include "Features/DrawcallLimitFix/Features/DecalOcclusion/DecalOcclusion.h"

#include "Features/DrawcallLimitFix/Core/Engine/Family/FamilyClient.h"

#include "RenderGraph/Engine/Queries/OcclusionQueries.h"
#include "RenderGraph/Engine/Targets/EngineTargetSet.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/Frame/Declare.h"
#include "RenderGraph/Frame/FrameDriver.h"
#include "RenderGraph/Frame/Observed.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/FrameStaging.h"
#include "RenderGraph/ProgramService.h"
#include "RenderGraph/RasterProgram.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "RenderGraph/RunGate.h"
#include "RenderGraph/ShaderBindings.h"
#include "Utils/Hash.h"
#include "Utils/Logging.h"

#include <OpenRenderGraph/Host/HostAccess.h>
#include <OpenRenderGraph/Host/HostOptions.h>
#include <Render/PassBuilders.h>
#include <Render/LatchBlock.h>
#include <RenderPasses/Base/TypedRenderGraphPass.h>
#include <Resources/ExternalTextureResource.h>

#include <rhi_helpers.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <format>
#include <optional>
#include <vector>

namespace DCLF::Features::DecalOcclusion::DecalDraws
{
	namespace
	{
		namespace Queries = ::RenderGraph::Engine::OcclusionQueries;
		namespace Targets = ::RenderGraph::Engine::Targets;

		constexpr const char* kShader = "RenderGraph/DecalOcclusion.hlsl";
		constexpr const char* kClientId = "cs.decals.occlusion";
		constexpr auto kAnchor = FrameAnchors::Anchor::DecalQueries;
		constexpr auto kDepthTarget = RE::RENDER_TARGETS_DEPTHSTENCIL::kDECAL_OCCLUSION;
		constexpr std::uint32_t kDrawStride = static_cast<std::uint32_t>(sizeof(DrawConstants));
		static_assert(kMaxDraws <= 32, "the queries a test began are one bit each");

		// DecalOcclusion.hlsl's push block (DECAL_OCCLUSION_RESOURCES).
		struct DrawBlock
		{
			ShaderBindings::Latch draw;
		};

		/** @brief The tests one frame has committed, in order. Never changed once stored: a tap stores a new one. */
		struct FrameTests
		{
			struct Test
			{
				std::shared_ptr<const Run> run;
				std::uint32_t first = 0;  // its first latch region, gate entry and query
			};
			std::uint64_t frame = 0;
			std::uint32_t draws = 0;
			std::vector<Test> tests;
		};

		struct Client : Family::ClientState<Run>
		{
			// Queued at setup. Passes read it after the revision start that collected it.
			::RenderGraph::Programs::Fixed<RasterProgram> program;
			std::shared_ptr<org::LatchBlock> latch;
			// Opened by the commit for its own run only.
			std::shared_ptr<::RenderGraph::RunGate> gate;
			FrameAnchors::Texture depth;  // kDECAL_OCCLUSION
			std::shared_ptr<Queries::QueryRing> queries;
			// The ring's readback count, observed at setup and when a commit adds a chunk. The client's key reads it.
			::RenderGraph::Frame::Observed<std::size_t> readbacks{ "DCLF.DecalOcclusion.Readbacks" };
			// The base's run is the test the next tap commits. Render thread.
			std::shared_ptr<const FrameTests> committed;
			::RenderGraph::RunSlots<FrameTests> runs;
		};

		struct Bindings
		{
			org::DeclaredViewToken depth{};
			std::size_t readbacks = 0;
		};

		struct Frame
		{
			std::shared_ptr<const Client> client;
		};

		// Each draw gets its own render pass and query. The queries are reset first and resolved after their test.
		class OcclusionPass final : public org::TypedRenderGraphPass<OcclusionPass, Frame, Bindings>
		{
		public:
			explicit OcclusionPass(std::shared_ptr<Client> a_client) :
				client(std::move(a_client)) {}

			Bindings Declare(org::PassBuilder& a_builder)
			{
				Bindings bindings{};
				bindings.depth = a_builder.DepthReadWrite(client->depth).View();
				// Declared as copy destinations so the graph orders and tracks the resolve.
				if (client->queries)
					for (const auto& readback : client->queries->Readbacks()) {
						a_builder.CopyDestination(readback);
						++bindings.readbacks;
					}
				return bindings;
			}

			// The draws are read at execution, so the recording depends on nothing here.
			void Revision(std::vector<std::uint64_t>&) const {}

			Frame Prepare(const Bindings&, const org::PassPrepareContext&) const { return { client }; }

			// A frame with no test records only the barriers and touches no query.
			static bool SkipsAtExecution(const Bindings&, const Frame& a_frame, const org::PassRecordContext& a_recording)
			{
				const auto tests = a_frame.client ? a_frame.client->runs.Find(a_recording.Run()) : nullptr;
				return !tests || !tests->draws;
			}

			static void Record(const Bindings& a_bindings, const Frame& a_frame, org::PassRecordContext& a_recording)
			{
				if (!a_frame.client || !a_frame.client->program || !a_frame.client->queries)
					return;
				const auto& c = *a_frame.client;
				const auto tests = c.runs.Find(a_recording.Run());
				if (!tests)
					return;
				const auto& queries = *c.queries;
				const org::RunRef latchRun = a_recording.Run();
				auto& commands = a_recording.Commands();
				queries.Reset(commands, latchRun, 0, tests->draws);
				for (const auto& test : tests->tests)
					RecordTest(a_bindings, c, *test.run, test.first, a_recording);
			}

		private:
			static void RecordTest(const Bindings& a_bindings, const Client& c, const Run& run, std::uint32_t a_first, org::PassRecordContext& a_recording)
			{
				const auto& queries = *c.queries;
				const org::RunRef latchRun = a_recording.Run();
				auto& commands = a_recording.Commands();
				const auto count = static_cast<std::uint32_t>(run.draws.size());
				std::uint32_t begun = 0;
				for (std::uint32_t i = 0; i < count; ++i) {
					const auto& latched = run.draws[i];
					const std::uint32_t entry = a_first + i;
					// A test may clear the depth the one before wrote, and a later draw tests against it.
					if (entry) {
						const rhi::GlobalBarrier written{ rhi::ResourceSyncState::DepthStencil, rhi::ResourceSyncState::DepthStencil,
							rhi::ResourceAccessType::DepthReadWrite, rhi::ResourceAccessType::DepthReadWrite };
						commands.Barriers(rhi::BarrierBatch{ {}, {}, { &written, 1 } });
					}
					DrawBlock block{};
					block.draw = ShaderBindings::LatchOf(*c.latch, latchRun, entry * kDrawStride);
					RasterProgram::Depth depth{};
					depth.view = &a_bindings.depth;
					depth.readOnly = false;
					depth.load = i == 0 && run.clear ? rhi::LoadOp::Clear : rhi::LoadOp::Load;
					depth.clear = 1.0f;
					RasterProgram::DrawDesc draw{};
					draw.depth = &depth;
					draw.viewport = { .x = 0,
						.y = 0,
						.width = run.width,
						.height = run.height,
						.minDepth = latched.depthRange[0],
						.maxDepth = latched.depthRange[1] };
					draw.constants = ShaderBindings::Data(block);
					draw.debugName = "DecalOcclusion";
					draw.indirect = &c.gate->Latch();
					draw.indirectOffset = c.gate->Offset(entry);
					draw.occlusionPool = queries.Pool(latchRun);
					draw.occlusionIndex = queries.Index(latchRun, entry);
					if (c.program->Draw(a_recording, draw))
						begun |= 1u << i;
				}
				queries.Resolve(commands, latchRun, begun, a_bindings.readbacks, a_first, count);
			}

			std::shared_ptr<Client> client;
		};

		// Render thread.
		struct DrawsState
		{
			Family::Client<Run, Client> clients{ "decal occlusion" };
		};

		DrawsState& GetState()
		{
			static DrawsState state;
			return state;
		}

		/** @brief The client's program, latch, gate, depth import and queries. */
		std::shared_ptr<Client> MakeClient()
		{
			auto* host = RenderGraphRuntime::Get().Host();
			if (!host)
				::RenderGraph::Fatal("decal occlusion", "its setup ran without the graph's host");
			const auto engineFormat = Targets::ViewFormat(Targets::Depth(static_cast<std::uint32_t>(kDepthTarget), Targets::View::Dsv));
			const auto format = rhi::helpers::ToRHI(engineFormat);
			if (format == rhi::Format::Unknown)
				::RenderGraph::Fatal("decal occlusion", std::format("kDECAL_OCCLUSION's depth format {} cannot be drawn into", static_cast<int>(engineFormat)));
			auto client = std::make_shared<Client>();
			client->id = kClientId;
			client->anchor = kAnchor;
			// Depth only, both faces, like the engine's silhouette pass. Only whether samples pass matters.
			RasterProgram::Desc desc{};
			desc.pixelSource = kShader;
			desc.pixelEntry = L"PSMain";
			desc.vertexSource = kShader;
			desc.vertexEntry = L"VSMain";
			desc.constantWords = ShaderBindings::Words<DrawBlock>();
			desc.depthFormat = format;
			desc.depth = { .depthEnable = true, .depthWrite = true, .depthFunc = rhi::CompareOp::LessEqual };
			desc.raster = { .cull = rhi::CullMode::None };
			desc.commonDefines = false;
			client->program = ::RenderGraph::Programs::Queue("DCLF decal occlusion", std::move(desc));
			client->latch = std::make_shared<org::LatchBlock>(std::string(kClientId) + ".latch", kFrameDraws * kDrawStride);
			client->gate = ::RenderGraph::RunGate::Create(std::string(kClientId) + ".gate", kFrameDraws);
			client->depth = FrameAnchors::EngineTexture(FrameAnchors::Depth(static_cast<std::uint32_t>(kDepthTarget)));
			client->queries = Queries::QueryRing::Create(std::string(kClientId) + ".queries", kFrameDraws);
			if (!client->program || !client->depth || !client->queries)
				::RenderGraph::Fatal("decal occlusion", std::format("the client cannot be made (program {}, kDECAL_OCCLUSION {}, query ring {})",
															client->program ? "queued" : "failed", client->depth ? "imported" : "failed", client->queries ? "made" : "failed"));
			client->readbacks.Observe(client->queries->Readbacks().size());
			return client;
		}

		/** @brief What a registration is made for: how many query readbacks its pass declares. */
		struct ClientKey
		{
			std::size_t readbacks = 0;
			bool operator==(const ClientKey&) const = default;
		};

		/** @brief The registration of a_client. Its pass declares every readback chunk the ring has now. */
		bool MakeDesc(const std::shared_ptr<Client>& a_client, FrameAnchors::ClientDesc& a_desc)
		{
			a_desc.id = kClientId;
			a_desc.gates = { a_client->gate };
			a_desc.passes.push_back({ .name = std::string(kClientId) + ".draws",
				.anchor = kAnchor,
				.order = 0,
				.kind = FrameAnchors::PassKind::Render,
				.make = [client = a_client]() -> std::shared_ptr<org::RenderPass> { return std::make_shared<OcclusionPass>(client); },
				// The draws are only known after the commit.
				.atExecution = true });
			a_desc.repeats = true;
			a_desc.commit = [client = a_client](const FrameAnchors::Point&) {
				const auto run = client->Current();
				auto* host = RenderGraphRuntime::Get().Host();
				if (!host)
					return;
				const org::RunRef latchRun = org::host::CurrentRun(*host);
				const auto frame = ::RenderGraph::Frame::Driver::Current().frame;
				auto tests = std::make_shared<FrameTests>();
				if (client->committed && client->committed->frame == frame)
					*tests = *client->committed;
				tests->frame = frame;
				const std::uint32_t first = tests->draws;
				if (run) {
					tests->tests.push_back({ run, first });
					tests->draws += static_cast<std::uint32_t>(run->draws.size());
				}
				client->committed = tests;
				client->runs.Store(latchRun, tests);
				if (!run)
					return;
				std::vector<std::int32_t> slots;
				for (std::uint32_t i = 0; i < run->draws.size(); ++i) {
					const auto& draw = run->draws[i];
					const std::uint32_t entry = first + i;
					client->latch->WriteValue(latchRun, entry * kDrawStride, draw.constants);
					client->gate->OpenDraw(entry, draw.indexCount, 1);
					slots.push_back(run->query);
				}
				// Every draw counts into the test's ring slot, which answers the sum. A new readback chunk changes the key, so the
				// next revision registers the client again with it.
				if (client->queries->Commit(latchRun, slots, first))
					client->readbacks.Observe(client->queries->Readbacks().size());
			};
			a_desc.executed = [client = a_client](const FrameAnchors::Point&) {
				client->queries->Executed();
				if (client->CountExecuted())
					logger::info("[DCLF] decal occlusion: the first {} run drawn by the graph", kClientId);
			};
			a_desc.active = [client = a_client] { return client->pending; };
			logger::info("[DCLF] decal occlusion: the {} client is made (kDECAL_OCCLUSION, {} draws a test, {} a frame, {} readback chunks)", kClientId,
				kMaxDraws, kFrameDraws, a_client->queries->Readbacks().size());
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
		if (!Queries::Active())
			::RenderGraph::Fatal("decal occlusion", "the occlusion query detours are not installed");
		// The engine makes the target only when it starts with bDecalOcclusionQuery on, and tests decals only with it on.
		if (!Targets::Slot(Targets::Depth(static_cast<std::uint32_t>(kDepthTarget)))) {
			logger::info("[DCLF] decal occlusion: the engine made no kDECAL_OCCLUSION (bDecalOcclusionQuery:Decals is off), so it tests no decal");
			return true;
		}
		auto client = MakeClient();
		namespace RF = ::RenderGraph::Frame;
		// kDECAL_OCCLUSION is made once with the engine's targets. The key is the ring's readback count, so a chunk the ring makes
		// later (more than its setup's lease indices) registers the client again with the next revision.
		const bool declared = state.clients.Declare<ClientKey>(
			0, client, RF::DependsOn(client->readbacks.Var()),
			[client](const RF::Inputs& a_in) -> std::optional<ClientKey> {
				// MakeClient observed the setup count, so a revision always carries one.
				const auto* readbacks = client->readbacks.Get(a_in);
				return ClientKey{ readbacks ? *readbacks : 0 };
			},
			[client](const ClientKey&, FrameAnchors::ClientDesc& a_desc) { return MakeDesc(client, a_desc); },
			"no decal test can be drawn");
		if (!declared)
			::RenderGraph::Fatal("decal occlusion", "its client could not be declared");
		return true;
	}

	bool HasClient()
	{
		return GetState().clients.At(0) != nullptr;
	}

	bool CanTake()
	{
		// Until a revision registers the client, a test is skipped.
		return GetState().clients.CanTake(0, static_cast<std::uint32_t>(::RenderGraph::Frame::SegmentId::Start));
	}

	void Keep(Family::Owners&& a_owners)
	{
		GetState().clients.Keep(std::move(a_owners));
	}

	bool Submit(std::shared_ptr<Run> a_run)
	{
		auto& state = GetState();
		// The draws the frame's earlier tests hold.
		const auto& client = state.clients.At(0);
		const auto frame = ::RenderGraph::Frame::Driver::Current().frame;
		const std::uint32_t held = client && client->committed && client->committed->frame == frame ? client->committed->draws : 0;
		if (held + a_run->draws.size() > kFrameDraws) {
			static Family::RefusalLog s_full("[DCLF] decal occlusion: a test is not drawn");
			s_full.Report("the frame's tests have more draws than its queries");
			Keep(std::move(a_run->owners));
			return false;
		}
		const auto desc = Targets::Desc(Targets::Depth(static_cast<std::uint32_t>(kDepthTarget)));
		a_run->width = desc.Width;
		a_run->height = desc.Height;
		return state.clients.Submit(0, std::move(a_run));
	}

	std::string Status()
	{
		const auto& state = GetState();
		if (!Enabled())
			return "off (not graph mode)";
		if (!state.clients.At(0))
			return state.clients.SetUp() ? "no test (bDecalOcclusionQuery:Decals is off)" : "not set up yet";
		return std::format("{} tests ({} drawn), {} draws; occlusion queries: {}", state.clients.Runs(), state.clients.Executed(), state.clients.Draws(),
			Queries::Status());
	}
}

namespace DCLF::Features::DecalOcclusion
{
	std::uint64_t Run::Hash() const
	{
		Util::Fnv1a hash;
		hash.Mix(clear);
		hash.Mix(width);
		hash.Mix(height);
		hash.Mix(draws.size());
		for (const auto& draw : draws) {
			std::uint32_t range[2];
			std::memcpy(range, draw.depthRange.data(), sizeof(range));
			hash.Mix((std::uint64_t(range[0]) << 32) | range[1]);
		}
		return hash.Value();
	}
}
