#include "GrassCollisionPasses.h"

#include "Buffer.h"
#include "Globals.h"
#include "RenderGraph/AnchorPasses.h"
#include "RenderGraph/ComputeProgram.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/Frame/Declare.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/GraphResources.h"
#include "RenderGraph/ProgramService.h"
#include "RenderGraph/PublishedResources.h"
#include "RenderGraph/RunGate.h"
#include "RenderGraph/ShaderBindings.h"
#include "Snapshot/FrameCamera.h"
#include "Snapshot/Publication.h"

#include <Render/LatchBlock.h>

#include <cmath>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace
{
	constexpr const char* kClientId = "cs.grass-collision";
	constexpr std::int32_t kOrder = 200;
	constexpr std::uint32_t kGroupSize = 8;
	// CollisionUpdateCS.hlsl has the size and the 4096 units it covers.
	constexpr std::uint32_t kTextureSize = 512;
	constexpr float kCellSize = 4096.0f / kTextureSize;

	using Box = GrassCollision::BoundingBoxPacked;

	constexpr std::uint32_t kBoxesOffset = 256;
	static_assert(sizeof(GrassCollision::PerFrame) <= kBoxesOffset);
}

struct GrassCollisionPasses::Impl
{
	RenderGraph::Programs::Fixed<ComputeProgram> program;
	std::shared_ptr<org::LatchBlock> latch;
	std::shared_ptr<RenderGraph::RunGate> gate;
	std::uint32_t shapesOffset = 0;
	std::unique_ptr<GraphResources::StructuredBuffer> boxes, shapes;
	std::unique_ptr<GraphResources::Texture2D> collision;
	std::unique_ptr<GraphResources::Texture2D> tileMask;  // a texel per thread group
	RenderGraph::Frame::DeclaredClient client;

	struct Update
	{
		float2 cell{};
		float eyeZ = 0.0f;
		bool cleared = false;  // it left no displacement
	};
	Update pending;  // of the last commit, whose stage may be dropped
	std::optional<Update> submitted;
	float unspentTime = 0.0f;              // the game time since the submitted update
	Snapshot::UpdateTick steppedSnapshot;  // a snapshot drawn again does not step the decay

	static bool On() { return globals::features::grassCollision.settings.EnableGrassCollision.Adopted(); }

	void MakeClient(FrameAnchors::ClientDesc& a_client)
	{
		using namespace RenderGraph::AnchorPasses;
		Builder builder(FrameAnchors::Anchor::EarlyPrepass, kClientId, kOrder, latch, gate);
		// Copies whole capacities so the recording is kept.
		builder.Add(
			"copy-colliders", FrameAnchors::PassKind::Copy,
			[this] {
				return MakeLatchCopy({ { boxes->Graph(), kBoxesOffset, boxes->Count() * boxes->Stride() }, { shapes->Graph(), shapesOffset, shapes->Count() * shapes->Stride() } },
					latch, gate);
			},
			true);
		builder.Add(Dispatch{ .name = "update",
			.program = program.Get(),
			.bindings = { Bind::Srv(*boxes), Bind::Srv(*shapes), Bind::Uav(*collision), Bind::Uav(*tileMask), Bind::Latch(0) },
			.gate = 0 });
		a_client.id = kClientId;
		a_client.passes = builder.TakeOrFatal(kName);
		a_client.registerResources = [this](org::RenderGraph& a_graph) {
			boxes->Register(a_graph);
			shapes->Register(a_graph);
			collision->Register(a_graph);
			tileMask->Register(a_graph);
		};
		a_client.commit = [this](const FrameAnchors::Point&) { Commit(); };
		a_client.executed = [this](const FrameAnchors::Point&) {
			submitted = pending;
			unspentTime = 0.0f;
		};
		// A cleared texture reads the same wherever the eye is.
		a_client.active = [this] { return Snapshot::Current() && Snapshot::FrameCamera::View().valid && (On() || !submitted || !submitted->cleared); };
	}

	/** @brief What changed since the submitted update. */
	GrassCollision::PerFrame NextPerFrame(bool a_on, const RE::NiPoint3& a_eye, std::size_t a_boxes)
	{
		const float2 eye{ a_eye.x, a_eye.y };
		const float2 cell{ std::round(eye.x / kCellSize), std::round(eye.y / kCellSize) };
		pending = { cell, a_eye.z, !a_on };

		GrassCollision::PerFrame perFrame{};
		perFrame.PosOffset = cell * kCellSize - eye;
		perFrame.ArrayOrigin = { (static_cast<int>(cell.x) - kTextureSize / 2) % kTextureSize, (static_cast<int>(cell.y) - kTextureSize / 2) % kTextureSize };
		// With every cell new, none has a past to move with the camera: after a clear, and after a move of the whole texture or more.
		constexpr int dims = static_cast<int>(kTextureSize);
		perFrame.ValidMargin = { dims, dims };
		if (a_on && submitted && !submitted->cleared) {
			const float2 moved = submitted->cell - cell;
			if (std::abs(moved.x) < dims && std::abs(moved.y) < dims)
				perFrame.ValidMargin = { static_cast<int>(moved.x), static_cast<int>(moved.y) };
			perFrame.CameraHeightDelta = submitted->eyeZ - a_eye.z;
		}
		// The grass springs back in game time, stepped once per new snapshot.
		unspentTime += Snapshot::StepOnce(steppedSnapshot);
		perFrame.TimeDelta = unspentTime;
		perFrame.BoundingBoxCount = static_cast<std::uint32_t>(a_boxes);
		return perFrame;
	}

	void Commit()
	{
		const auto& colliders = GrassCollision::DrawnColliders();
		const auto perFrame = NextPerFrame(On(), Snapshot::FrameCamera::DrawnEye(), colliders.boxes.size());
		globals::features::grassCollision.drawn = perFrame;
		const auto run = RenderGraph::RunGate::Current();
		latch->WriteValue(run, 0, perFrame);
		if (!colliders.boxes.empty())
			latch->Write(run, kBoxesOffset, std::as_bytes(std::span(colliders.boxes)));
		if (!colliders.spheres.empty())
			latch->Write(run, shapesOffset, std::as_bytes(std::span(colliders.spheres)));
		gate->OpenDispatch(0, kTextureSize / kGroupSize, kTextureSize / kGroupSize);
	}
};

GrassCollisionPasses::GrassCollisionPasses() = default;
GrassCollisionPasses::~GrassCollisionPasses() = default;

void GrassCollisionPasses::Setup(std::uint32_t a_maxBoxes, std::uint32_t a_maxShapes)
{
	if (!BeginSetup())
		return;
	auto state = std::make_unique<Impl>();
	state->program = RenderGraph::Programs::Queue("GrassCollision", ComputeProgram::Desc{ .source = "GrassCollision/CollisionUpdateCS.hlsl", .constantWords = 4 + 2 });
	const auto boxBytes = static_cast<std::uint32_t>(a_maxBoxes * sizeof(Box));
	state->shapesOffset = kBoxesOffset + ((boxBytes + 255u) & ~255u);
	const auto latchBytes = static_cast<std::uint32_t>(state->shapesOffset + a_maxShapes * sizeof(float4));
	state->latch = RenderGraph::MakeLatch("GrassCollision::Latch", latchBytes);
	state->gate = RenderGraph::RunGate::Create("GrassCollision::Gate");
	const GraphResources::Options transient{ .lifetime = GraphResources::Lifetime::Transient };
	state->boxes = std::make_unique<GraphResources::StructuredBuffer>(StructuredBufferDesc<Box>(a_maxBoxes, false), a_maxBoxes, "GrassCollision::BoundingBoxes", transient);
	state->shapes = std::make_unique<GraphResources::StructuredBuffer>(StructuredBufferDesc<float4>(a_maxShapes, false), a_maxShapes, "GrassCollision::Instances", transient);
	const auto makeTexture = [](std::uint32_t a_size, DXGI_FORMAT a_format, std::string_view a_name) {
		const D3D11_TEXTURE2D_DESC desc{ .Width = a_size, .Height = a_size, .MipLevels = 1, .ArraySize = 1, .Format = a_format, .SampleDesc = { .Count = 1 }, .Usage = D3D11_USAGE_DEFAULT, .BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS };
		return std::make_unique<GraphResources::Texture2D>(desc, std::string(a_name), GraphResources::Options{ .lifetime = GraphResources::Lifetime::History });
	};
	state->collision = makeTexture(kTextureSize, DXGI_FORMAT_R32G32B32A32_FLOAT, GrassShared::kCollisionGraphId);
	state->tileMask = makeTexture(kTextureSize / kGroupSize, DXGI_FORMAT_R8_UNORM, GrassShared::kCollisionTileMaskGraphId);
	PublishedResources::Publish(*state->collision);
	PublishedResources::Publish(*state->tileMask);
	impl = std::move(state);
	impl->client = RenderGraph::Frame::DeclareClient(std::string(kClientId), [made = impl.get()](FrameAnchors::ClientDesc& a_client) {
		made->MakeClient(a_client);
		return true;
	});
	logger::info("[ORG] Grass Collision: the collision update runs on the render graph (EarlyPrepass anchor, {}x{}, {} latch bytes a run)",
		kTextureSize, kTextureSize, latchBytes);
}
