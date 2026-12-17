// volk must precede every Vulkan header in this translation unit.
#include <rhi_interop_vulkan.h>

#include "ORGGrassCollision.h"

#include <algorithm>
#include <cstring>
#include <vector>

#include "Features/GrassCollision.h"
#include "Globals.h"
#include "GrassShared/GrassFrame.h"
#include "RenderGraph/ComputeProgram.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/Frame/Declare.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/GraphResources.h"
#include "RenderGraph/ProgramService.h"
#include "RenderGraph/PublishedResources.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "RenderGraph/RunGate.h"
#include "RenderGraph/ShaderBindings.h"

#include <OpenRenderGraph/Host/HostAccess.h>
#include <Render/PassBuilders.h>
#include <Render/LatchBlock.h>
#include <RenderPasses/Base/TypedRenderGraphPass.h>

namespace
{
	constexpr const char* kClientId = "cs.grass-collision";
	constexpr const char* kShader = "GrassCollision/CollisionUpdateCS.hlsl";
	// The copy, then the update.
	constexpr std::int32_t kOrder = 200;
	constexpr std::uint32_t kGroupSize = 8;

	// In COLLISION_UPDATE_RESOURCES order.
	struct CollisionUpdateBlock
	{
		ShaderBindings::Handle boundingBoxes, instances, collision;
		ShaderBindings::Latch perFrame;
	};

	constexpr std::uint32_t AlignRegion(std::uint32_t a_bytes) { return (a_bytes + 255u) & ~255u; }

	// Per slot: per-frame values, bounding boxes, collision spheres.
	struct Layout
	{
		std::uint32_t boxesOffset = 0;
		std::uint32_t boxesBytes = 0;
		std::uint32_t instancesOffset = 0;
		std::uint32_t instancesBytes = 0;
		std::uint32_t slotBytes = 0;
	};

	struct Resources
	{
		RenderGraph::Programs::Fixed<ComputeProgram> program;
		std::shared_ptr<org::LatchBlock> latch;
		std::shared_ptr<RenderGraph::RunGate> gate;
		Layout layout;
		std::uint32_t width = 0;
		std::uint32_t height = 0;
		std::unique_ptr<GraphResources::StructuredBuffer> boxes;
		std::unique_ptr<GraphResources::StructuredBuffer> instances;
		std::unique_ptr<GraphResources::Texture2D> collision;
	};

	// Copies whole capacities so the recording is kept, and the latched counts bound the reads.
	struct CopyBindings
	{
		org::ResourceBindingToken boxes, instances;
	};

	struct CopyFrame
	{
		std::shared_ptr<const org::LatchBlock> latch;
		Layout layout;
		std::shared_ptr<const RenderGraph::RunGate> gate;  // the update's entry, which the copy follows
	};

	class CopyCollidersPass final : public org::TypedRenderGraphPass<CopyCollidersPass, CopyFrame, CopyBindings>
	{
	public:
		explicit CopyCollidersPass(const Resources& a_resources) :
			latch(a_resources.latch), gate(a_resources.gate), layout(a_resources.layout), boxes(a_resources.boxes->Graph()),
			instances(a_resources.instances->Graph()) {}

		CopyBindings Declare(org::PassBuilder& a_builder)
		{
			a_builder.PreferQueue(org::QueueKind::Graphics);
			return { a_builder.CopyDestination(boxes), a_builder.CopyDestination(instances) };
		}

		void Revision(std::vector<std::uint64_t>& a_out) const
		{
			FrameAnchors::RevisionOf(a_out, latch.get(), boxes.get(), instances.get());
		}

		CopyFrame Prepare(const CopyBindings&, const org::PassPrepareContext&) const { return { latch, layout, gate }; }

		// A kept late batch keeps its list while SkipsAtExecution's answer holds.
		static constexpr bool kRecordKeyedBySkip = true;
		// A late recording worker may record it: Record reads only its run, bindings and frame data.
		static bool RecordOnWorker() { return ::RenderGraph::AnchorPassesRecordOnWorker(); }

		// A run that staged nothing copies nothing.
		static bool SkipsAtExecution(const CopyBindings&, const CopyFrame& a_frame, const org::PassRecordContext& a_recording)
		{
			return a_frame.gate && !a_frame.gate->IsOpen(a_recording.Run(), 0);
		}

		static void Record(const CopyBindings& a_bindings, const CopyFrame& a_frame, org::PassRecordContext& a_recording)
		{
			if (!a_frame.latch)
				return;
			auto& commands = a_recording.Commands();
			const auto region = a_frame.latch->At(a_recording.Run());
			const auto source = region.buffer->GetAPIResource().GetHandle();
			const auto base = region.offset;
			commands.CopyBufferRegion(a_recording.Resolve(a_bindings.boxes).GetHandle(), 0, source, base + a_frame.layout.boxesOffset, a_frame.layout.boxesBytes);
			commands.CopyBufferRegion(a_recording.Resolve(a_bindings.instances).GetHandle(), 0, source, base + a_frame.layout.instancesOffset,
				a_frame.layout.instancesBytes);
		}

	private:
		std::shared_ptr<const org::LatchBlock> latch;
		std::shared_ptr<const RenderGraph::RunGate> gate;
		Layout layout;
		std::shared_ptr<org::Resource> boxes;
		std::shared_ptr<org::Resource> instances;
	};

	// Over the whole texture, reading last frame's and writing in place. Dispatches only on runs that staged a frame.
	struct UpdateBindings
	{
		org::DeclaredViewToken boxes, instances, collision;
	};

	struct UpdateFrame
	{
		std::shared_ptr<const ComputeProgram> program;
		std::shared_ptr<const org::LatchBlock> latch;
		std::shared_ptr<const RenderGraph::RunGate> gate;
	};

	class UpdateCollisionPass final : public org::TypedRenderGraphPass<UpdateCollisionPass, UpdateFrame, UpdateBindings>
	{
	public:
		explicit UpdateCollisionPass(const Resources& a_resources) :
			program(a_resources.program.Get()), latch(a_resources.latch), gate(a_resources.gate), boxes(a_resources.boxes->Graph()),
			instances(a_resources.instances->Graph()), collision(a_resources.collision->Graph()) {}

		UpdateBindings Declare(org::PassBuilder& a_builder)
		{
			a_builder.PreferQueue(org::QueueKind::Graphics);
			return { a_builder.ShaderResource(boxes).View(), a_builder.ShaderResource(instances).View(), a_builder.UnorderedAccess(collision).View() };
		}

		void Revision(std::vector<std::uint64_t>& a_out) const
		{
			FrameAnchors::RevisionOf(a_out, program.get(), latch.get(), gate.get(), collision.get());
		}

		UpdateFrame Prepare(const UpdateBindings&, const org::PassPrepareContext&) const { return { program, latch, gate }; }

		static void Record(const UpdateBindings& a_bindings, const UpdateFrame& a_frame, org::PassRecordContext& a_recording)
		{
			if (!a_frame.program)
				return;
			const CollisionUpdateBlock block{ a_recording.Index(a_bindings.boxes), a_recording.Index(a_bindings.instances),
				a_recording.Index(a_bindings.collision), ShaderBindings::LatchOf(*a_frame.latch, a_recording.Run()) };
			a_frame.gate->Dispatch(a_recording, *a_frame.program, ShaderBindings::Data(block), 0);
		}

	private:
		std::shared_ptr<const ComputeProgram> program;
		std::shared_ptr<const org::LatchBlock> latch;
		std::shared_ptr<const RenderGraph::RunGate> gate;
		std::shared_ptr<org::Resource> boxes;
		std::shared_ptr<org::Resource> instances;
		std::shared_ptr<org::Resource> collision;
	};

	D3D11_BUFFER_DESC StructuredDesc(std::uint32_t a_count, std::uint32_t a_stride)
	{
		D3D11_BUFFER_DESC desc{};
		desc.ByteWidth = a_count * a_stride;
		desc.Usage = D3D11_USAGE_DEFAULT;
		desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
		desc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
		desc.StructureByteStride = a_stride;
		return desc;
	}
}

struct ORGGrassCollision::Impl
{
	std::shared_ptr<Resources> resources;
	// Registered at the next revision start, which waits for the stage builds that hold it.
	RenderGraph::Frame::DeclaredClient client;
	Limits limits;
	// Laid out as a latch slot. The commit writes the regions in use.
	std::vector<std::byte> staged;
	std::uint32_t perFrameBytes = 0;
	std::uint32_t boxesBytes = 0;
	std::uint32_t instancesBytes = 0;
	bool stagedFrame = false;  // Stage ran since the last commit
};

ORGGrassCollision::ORGGrassCollision() = default;
ORGGrassCollision::~ORGGrassCollision() = default;

bool ORGGrassCollision::Setup(const Limits& a_limits)
{
	impl.reset();
	if (!On())
		return false;
	SetupHost();
	auto resources = std::make_shared<Resources>();
	auto& layout = resources->layout;
	layout.boxesOffset = AlignRegion(a_limits.perFrameBytes);
	layout.boxesBytes = a_limits.maxBoxes * a_limits.boxStride;
	layout.instancesOffset = layout.boxesOffset + AlignRegion(layout.boxesBytes);
	layout.instancesBytes = a_limits.maxInstances * a_limits.instanceStride;
	layout.slotBytes = layout.instancesOffset + layout.instancesBytes;
	resources->width = a_limits.texture.Width;
	resources->height = a_limits.texture.Height;
	resources->program = RenderGraph::Programs::Queue("GrassCollision", ComputeProgram::Desc{ .source = kShader, .constantWords = ShaderBindings::Words<CollisionUpdateBlock>() });
	resources->latch = RenderGraph::MakeLatch("GrassCollision::Latch", layout.slotBytes);
	resources->gate = RenderGraph::RunGate::Create("GrassCollision::Gate");
	// Written by the copy before the update reads them every frame, so transient.
	resources->boxes = std::make_unique<GraphResources::StructuredBuffer>(StructuredDesc(a_limits.maxBoxes, a_limits.boxStride), a_limits.maxBoxes,
		"GrassCollision::BoundingBoxes", GraphResources::Options{ .lifetime = GraphResources::Lifetime::Transient });
	resources->instances = std::make_unique<GraphResources::StructuredBuffer>(StructuredDesc(a_limits.maxInstances, a_limits.instanceStride),
		a_limits.maxInstances, "GrassCollision::Instances", GraphResources::Options{ .lifetime = GraphResources::Lifetime::Transient });
	// Read by the next frame's update and by the engine's grass through D3D11. DCLF's grass draws read it by name.
	resources->collision = std::make_unique<GraphResources::Texture2D>(a_limits.texture, std::string(GrassShared::kCollisionGraphId),
		GraphResources::Options{ .lifetime = GraphResources::Lifetime::History, .d3d11 = GraphResources::Export::SRV });
	if (!resources->latch || !*resources->boxes || !*resources->instances || !resources->collision->SRV())
		Fatal("its latch block or graph resources could not be made");

	auto state = std::make_unique<Impl>();
	state->resources = resources;
	state->limits = a_limits;
	state->staged.resize(layout.slotBytes);

	auto* self = this;
	FrameAnchors::ClientDesc client{};
	client.id = kClientId;
	client.passes.push_back({ .name = "cs.grass-collision.copy-colliders",
		.anchor = FrameAnchors::Anchor::EarlyPrepass,
		.order = kOrder,
		.kind = FrameAnchors::PassKind::Copy,
		.make = [resources]() -> std::shared_ptr<org::RenderPass> { return std::make_shared<CopyCollidersPass>(*resources); },
		// Skips a run that left the update's entry closed.
		.atExecution = true });
	client.passes.push_back({ .name = "cs.grass-collision.update",
		.anchor = FrameAnchors::Anchor::EarlyPrepass,
		.order = kOrder + 1,
		.kind = FrameAnchors::PassKind::Compute,
		.make = [resources]() -> std::shared_ptr<org::RenderPass> { return std::make_shared<UpdateCollisionPass>(*resources); } });
	client.gates = { resources->gate };
	client.registerResources = [resources](org::RenderGraph& a_graph) {
		resources->boxes->Register(a_graph);
		resources->instances->Register(a_graph);
		resources->collision->Register(a_graph);
	};
	// Writes only the regions in use. A frame that staged nothing updates nothing, as on D3D11.
	client.commit = [self](const FrameAnchors::Point&) {
		const auto& current = self->impl;
		auto* graphHost = RenderGraphRuntime::Get().Host();
		if (!current || !graphHost || !std::exchange(current->stagedFrame, false))
			return;
		const auto& latch = *current->resources->latch;
		const auto& slotLayout = current->resources->layout;
		const org::RunRef run = org::host::CurrentRun(*graphHost);
		const std::span<const std::byte> staged(current->staged);
		latch.Write(run, 0, staged.subspan(0, current->perFrameBytes));
		if (current->boxesBytes)
			latch.Write(run, slotLayout.boxesOffset, staged.subspan(slotLayout.boxesOffset, current->boxesBytes));
		if (current->instancesBytes)
			latch.Write(run, slotLayout.instancesOffset, staged.subspan(slotLayout.instancesOffset, current->instancesBytes));
		const auto& resources = *current->resources;
		resources.gate->OpenDispatch(0, resources.width / kGroupSize, resources.height / kGroupSize, 1);
	};
	// When another client runs the anchor without a staged frame, the update stays closed.
	client.active = [self] { return self->impl && self->impl->stagedFrame; };
	impl = std::move(state);
	// The client never changes, so its key is constant.
	impl->client = RenderGraph::Frame::DeclareClient<bool>(
		std::string(kClientId), {}, [](const RenderGraph::Frame::Inputs&) -> std::optional<bool> { return true; },
		[client = std::move(client)](const bool&, FrameAnchors::ClientDesc& a_out) {
			a_out = client;
			return true;
		});
	// DCLF's grass draws read it by name, ordered after the update.
	PublishedResources::Publish(*resources->collision);
	logger::info("[ORG] Grass Collision: the collision update runs on the render graph (EarlyPrepass anchor, {}x{}, {} latch bytes a run)",
		resources->width, resources->height, layout.slotBytes);
	return true;
}

void ORGGrassCollision::Stage(const Frame& a_frame)
{
	if (!impl)
		return;
	auto& state = *impl;
	const auto& layout = state.resources->layout;
	const auto copy = [&](std::span<const std::byte> a_bytes, std::uint32_t a_offset, std::uint32_t a_capacity) {
		const auto bytes = static_cast<std::uint32_t>((std::min)(a_bytes.size(), static_cast<std::size_t>(a_capacity)));
		if (bytes)
			std::memcpy(state.staged.data() + a_offset, a_bytes.data(), bytes);
		return bytes;
	};
	state.perFrameBytes = copy(a_frame.perFrame, 0, state.limits.perFrameBytes);
	// No colliders and every cell new, so the update writes zero everywhere as the D3D11 clear does.
	if (!a_frame.enabled && state.perFrameBytes == sizeof(GrassCollision::PerFrame)) {
		GrassCollision::PerFrame values;
		std::memcpy(&values, state.staged.data(), sizeof(values));
		values.BoundingBoxCount = 0;
		values.ValidMargin = { 512, 512 };
		std::memcpy(state.staged.data(), &values, sizeof(values));
	}
	state.boxesBytes = a_frame.enabled ? copy(a_frame.boxes, layout.boxesOffset, layout.boxesBytes) : 0;
	state.instancesBytes = a_frame.enabled ? copy(a_frame.instances, layout.instancesOffset, layout.instancesBytes) : 0;
	state.stagedFrame = true;
}

ID3D11ShaderResourceView* ORGGrassCollision::CollisionSRV() const
{
	return IsActive() ? impl->resources->collision->SRV() : nullptr;
}

