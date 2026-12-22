// volk must precede every Vulkan header in this translation unit.
#include <rhi_interop_vulkan.h>

#include "Testing/RayProbe.h"

#include "Testing/Testing.h"

#include "Features/DrawcallLimitFix.h"
#include "Globals.h"
#include "RenderGraph/AnchorPasses.h"
#include "RenderGraph/ComputeProgram.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/Frame/Declare.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/GraphResources.h"
#include "RenderGraph/ProgramService.h"
#include "RenderGraph/RunGate.h"
#include "RenderGraph/ShaderBindings.h"
#include "Snapshot/FrameCamera.h"
#include "Utils/Game.h"
#include "Utils/Switches.h"

#include "Buffer.h"

#include <Render/LatchBlock.h>
#include <Render/RunReadback.h>

namespace Testing::RayProbe
{
	namespace
	{
		constexpr const char* kName = "Ray probe";
		// Also named at the DeferredPasses step in RenderGraph/Frame/RecipeTable.h.
		constexpr const char* kClientId = "cs.test.ray-probe";
		constexpr const char* kShader = "Testing/RayProbeCS.hlsl";
		constexpr double kMostDifference = 2.0;  // percent of the agreement check's hits

		// RayProbeCS.hlsl's push block.
		struct ProbeBlock
		{
			ShaderBindings::Handle frame, results;
			ShaderBindings::Latch values;
		};

		// ProbeValues in RayProbeCS.hlsl.
		struct ProbeValues
		{
			std::array<float, 16> clipToEye{};  // by rows
			std::array<float, 3> eye{};         // in the world
			std::uint32_t skipAnchor = 0;       // the test switch: rays are given in the world's coordinates
			std::uint32_t size[2] = {};
			std::uint32_t pad[2] = {};
		};
		static_assert(sizeof(ProbeValues) == 96);

		// Words of the results. Must match RayProbeCS.hlsl.
		enum Word : std::uint32_t
		{
			kSceneStamp,
			kRays,
			kHits,
			kWords = 4
		};

		enum GateEntry : std::uint32_t
		{
			kBeginGate,
			kTraceGate,
			kGates
		};
		constexpr std::uint32_t kStampOffset = sizeof(ProbeValues);

		// Render thread.
		struct State
		{
			RenderGraph::Programs::Fixed<ComputeProgram> begin, trace;
			std::unique_ptr<GraphResources::StructuredBuffer> results;
			std::shared_ptr<org::LatchBlock> latch;
			std::shared_ptr<RenderGraph::RunGate> gate;
			std::shared_ptr<org::RunReadback> readback;
			RenderGraph::Frame::DeclaredClient client;
			bool asked = false;       // the next frame with a ray scene traces
			std::uint32_t stamp = 0;  // of the run that traced, until its results are back
		};
		// Never destroyed: the device is gone before static objects are.
		State& g = *new State;

		void Judge(const std::vector<std::byte>& a_bytes)
		{
			std::array<std::uint32_t, kWords> words{};
			std::memcpy(words.data(), a_bytes.data(), std::min(a_bytes.size(), sizeof(words)));
			const auto access = DrawcallLimitFix::GetRayScene();
			const double difference = access.verifiedHits ? 100.0 * (static_cast<double>(words[kHits]) - access.verifiedHits) / access.verifiedHits : 100.0;
			const bool pass = words[kSceneStamp] && access.verifiedRays && words[kRays] == access.verifiedRays && std::fabs(difference) <= kMostDifference;
			const auto line = fmt::format("[RayProbe] VERIFY {} probe: {} of {} rays hit, the agreement check's {} of {} ({:+.2f}%, at most {:.0f}%), in ray scene {}", pass ? "PASS" : "FAIL",
				words[kHits], words[kRays], access.verifiedHits, access.verifiedRays, difference, kMostDifference, words[kSceneStamp]);
			if (pass)
				logger::info("{}", line);
			else
				logger::error("{}", line);
		}

		/** @brief Whether the client works in this frame: a trace was asked for and can run, or a result is out. */
		bool Active() { return g.stamp || (g.asked && DrawcallLimitFix::GetRayScene().built); }

		void Commit()
		{
			const auto run = RenderGraph::RunGate::Current();
			const org::RunReadback::Stamp stamp{ .value = g.readback->Commit(run) };
			g.latch->WriteValue(run, kStampOffset, stamp);
			std::uint32_t arrived = 0;
			const auto bytes = g.readback->Take(0, &arrived);
			if (g.stamp && !bytes.empty() && arrived >= g.stamp) {
				g.stamp = 0;
				Judge(bytes);
			}
			// Results are read when their run's slot comes round again, so the client stays active until then.
			if (!g.asked || g.stamp || !DrawcallLimitFix::GetRayScene().built)
				return;
			g.asked = false;
			g.stamp = stamp.value;
			const auto& camera = ::Snapshot::FrameCamera::Main();
			std::array<float, 16> clip{};
			std::memcpy(clip.data(), &camera.GetCameraViewProj(), sizeof(clip));
			const auto eye = ::Snapshot::FrameCamera::DrawnEye();
			const auto size = Util::RenderSize();
			static const bool skipAnchor = ::Switches::On("CS_TEST_RAY_PROBE_SKIP_ANCHOR");
			const ProbeValues values{ .clipToEye = ::Snapshot::FrameCamera::Inverse(clip), .eye = { eye.x, eye.y, eye.z }, .skipAnchor = skipAnchor ? 1u : 0u, .size = { static_cast<std::uint32_t>(size.x), static_cast<std::uint32_t>(size.y) } };
			g.latch->WriteValue(run, 0, values);
			g.gate->OpenDispatch(kBeginGate, 1);
			// A ray per 8x8 tile, eight tiles by eight to a group.
			g.gate->OpenDispatch(kTraceGate, (values.size[0] + 63) / 64, (values.size[1] + 63) / 64);
		}

		bool MakeClient(FrameAnchors::ClientDesc& a_client)
		{
			using namespace RenderGraph::AnchorPasses;
			Builder builder(FrameAnchors::Anchor::DeferredPasses, kClientId, 0, g.latch, g.gate);
			const std::vector<Bind> bindings{ Bind::Published(SceneRenderer::Api::RaySceneAccess::kFrameId), Bind::Uav(*g.results), Bind::Latch(0) };
			builder.Add(Dispatch{ .name = "begin", .program = g.begin.Get(), .bindings = bindings, .gate = kBeginGate });
			builder.Add(Dispatch{ .name = "trace", .program = g.trace.Get(), .bindings = bindings, .gate = kTraceGate });
			g.readback->Bind(g.latch, kStampOffset);
			std::string why;
			auto copy = g.readback->BufferPass(0, g.results->Graph(), why);
			if (!copy)
				RenderGraph::Fatal(kName, fmt::format("the readback cannot be made: {}", why));
			builder.Add("readback", FrameAnchors::PassKind::Copy, std::move(copy));
			a_client.id = kClientId;
			a_client.passes = builder.TakeOrFatal(kName);
			a_client.gates = { g.gate };
			a_client.registerResources = [](org::RenderGraph& a_graph) { g.results->Register(a_graph); };
			a_client.active = &Active;
			a_client.commit = [](const FrameAnchors::Point&) { Commit(); };
			a_client.executed = [](const FrameAnchors::Point&) { g.readback->Executed(); };
			return true;
		}
	}

	void Setup()
	{
		if (!::Switches::On("CS_DCLF_RAY_SCENE_VERIFY") || !DrawcallLimitFix::GetRayScene().available)
			return;
		const auto program = [](const wchar_t* a_entry) {
			return RenderGraph::Programs::Queue(kName, ComputeProgram::Desc{ .source = kShader, .entry = a_entry, .constantWords = ShaderBindings::Words<ProbeBlock>() });
		};
		g.begin = program(L"Begin");
		g.trace = program(L"Trace");
		g.results = std::make_unique<GraphResources::StructuredBuffer>(StructuredBufferDesc<std::uint32_t>(std::uint64_t{ kWords }), kWords, "RayProbe::Results",
			GraphResources::Options{ .lifetime = GraphResources::Lifetime::Persistent });
		g.latch = RenderGraph::MakeLatch("cs.test.ray-probe.latch", static_cast<std::uint32_t>(sizeof(ProbeValues) + sizeof(org::RunReadback::Stamp)));
		g.gate = RenderGraph::RunGate::Create("cs.test.ray-probe.dispatch", kGates);
		g.readback = org::RunReadback::Create("RayProbe::Readback", { kWords * 4u }, RenderGraph::FatalHandler(kName));
		if (!*g.results || !g.readback)
			RenderGraph::Fatal(kName, "its buffers could not be made");
		g.client = RenderGraph::Frame::DeclareClient<bool>(
			kClientId, {}, [](const RenderGraph::Frame::Inputs&) -> std::optional<bool> { return true; }, [](const bool&, FrameAnchors::ClientDesc& a_client) { return MakeClient(a_client); });
		RegisterFeatureCommand("rayprobe", "verify", [](const std::string&, std::string& a_error) {
			if (!DrawcallLimitFix::GetRayScene().verifiedRays) {
				a_error = "it compares with the last rayscene.verify, and there was none";
				return false;
			}
			g.asked = true;
			return true;
		});
		RegisterWait("rayprobe", [] { return !g.asked && !g.stamp; });
	}
}
