#include "LightCulling.h"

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
#include "RenderGraph/SharedConstants.h"

#include <Render/LatchBlock.h>

#include <algorithm>
#include <cstddef>
#include <format>
#include <optional>
#include <span>
#include <variant>
#include <vector>

namespace
{
	namespace Frame = RenderGraph::Frame;

	// The pre-main stage's Prepass step names it (RecipeTable.h).
	constexpr const char* kClientId = "cs.llf.light-culling";

	enum CullingEntry : uint32_t
	{
		kBuildEntry,
		kCullEntry,
		kCullingEntries,
	};

	// In CLUSTER_BUILDING_RESOURCES order.
	struct BuildBlock
	{
		SharedConstants::Handles shared;
		ShaderBindings::Handle clusters, lightIndexCounter;
		ShaderBindings::Latch frame;
	};

	// In CLUSTER_CULLING_RESOURCES order.
	struct CullBlock
	{
		SharedConstants::Handles shared;
		ShaderBindings::Handle clusters, lights, lightIndexCounter, lightIndexList, lightGrid;
		ShaderBindings::Latch frame;
	};

	// One run's values in its latch region, then the lights. Must match ClusterFrame in LightLimitFix/Common.hlsli.
	struct ClusterFrame
	{
		float lightsNear;
		float lightsFar;
		uint32_t lightCount;
		uint32_t pad;
		uint32_t clusterSize[4];  // the bound buffers' grid
	};
	static_assert(sizeof(ClusterFrame) == 32);
	constexpr uint32_t kLatchLightsOffset = 256;
	static_assert(sizeof(ClusterFrame) <= kLatchLightsOffset);

	// From LightLimitFix/Common.hlsli.
	constexpr uint32_t kCullGroupX = 16, kCullGroupY = 16, kCullGroupZ = 4;

	using Grid = std::array<uint32_t, 3>;

	uint32_t ClustersOf(const Grid& a_grid)
	{
		return a_grid[0] * a_grid[1] * a_grid[2];
	}

	struct Resources
	{
		Grid setupGrid{};         // the grid Setup was given, used while the render size is zero
		Grid firstGrid{};         // the grid the first versions hold
		uint32_t lightBytes = 0;  // the light copy always moves the whole capacity
		std::unique_ptr<GraphResources::StructuredBuffer> lights;
		std::unique_ptr<GraphResources::StructuredBuffer> lightIndexCounter;
		Frame::DeclaredBuffer clusters;
		Frame::DeclaredBuffer lightIndexList;
		Frame::DeclaredBuffer lightGrid;
		RenderGraph::Programs::Fixed<ComputeProgram> build;
		RenderGraph::Programs::Fixed<ComputeProgram> cull;
		std::shared_ptr<org::LatchBlock> latch;
		std::shared_ptr<RenderGraph::RunGate> gate;
		// SetFrame's copy, which the commit writes into its run.
		ClusterFrame staged{};
		std::vector<std::byte> stagedLights;
	};

	/** @brief The grid of a render size: 64 pixels a cluster. Setup's grid while the size is zero. */
	Grid GridFor(const Grid& a_setupGrid, const Frame::Vars::Extent2D& a_render)
	{
		if (!a_render.width || !a_render.height)
			return a_setupGrid;
		return { (a_render.width + 63) / 64, (a_render.height + 63) / 64, a_setupGrid[2] };
	}

	/** @brief The grid the bound buffers hold: the adopted render size's, or before the first adoption the first versions'. Render thread. */
	Grid BoundGrid(const Resources& a_resources)
	{
		const auto& adopted = Frame::Revision::Adopted();
		const auto bound = adopted.Extent(a_resources.clusters)[0];
		auto grid = GridFor(a_resources.setupGrid, adopted.Get(Frame::Vars::RenderSize()));
		if (ClustersOf(grid) != bound)
			grid = a_resources.firstGrid;
		if (ClustersOf(grid) != bound)
			RenderGraph::Fatal(LightCulling::kName,
				std::format("its buffers hold {} clusters, which is neither the adopted render size's grid nor their first one", bound));
		return grid;
	}

	/** @brief First among the Prepass anchor's passes, since its readers there follow it. */
	void MakeCullingClient(const std::shared_ptr<Resources>& a_resources, FrameAnchors::ClientDesc& a_client)
	{
		using namespace RenderGraph::AnchorPasses;
		const auto& resources = *a_resources;
		a_client.id = kClientId;
		Builder builder(FrameAnchors::Anchor::Prepass, "cs.llf", -300, resources.latch, resources.gate);
		// On the graphics queue with the culling, so no other queue waits for it.
		builder.Add("latch-lights", FrameAnchors::PassKind::Copy, [a_resources] {
			return MakeLatchCopy({ { a_resources->lights->Graph(), kLatchLightsOffset, a_resources->lightBytes } }, a_resources->latch);
		});
		builder.Add(Dispatch{ .name = "build-clusters",
			.program = resources.build.Get(),
			.bindings = { Bind::Shared(), Bind::Uav(*resources.clusters), Bind::Uav(*resources.lightIndexCounter), Bind::Latch(0) },
			.gate = kBuildEntry });
		builder.Add(Dispatch{ .name = "cull-lights",
			.program = resources.cull.Get(),
			.bindings = { Bind::Shared(), Bind::Srv(*resources.clusters), Bind::Srv(*resources.lights), Bind::Uav(*resources.lightIndexCounter), Bind::Uav(*resources.lightIndexList),
				Bind::Uav(*resources.lightGrid), Bind::Latch(0) },
			.gate = kCullEntry });
		a_client.passes = builder.TakeOrFatal(LightCulling::kName);
		a_client.sharedConstants = true;
		// Registered here too, so the graph has them whatever order the clients register in.
		a_client.registerResources = [a_resources](org::RenderGraph& a_graph) {
			a_resources->lights->Register(a_graph);
			a_resources->clusters->Register(a_graph);
			a_resources->lightIndexCounter->Register(a_graph);
			a_resources->lightIndexList->Register(a_graph);
			a_resources->lightGrid->Register(a_graph);
		};
		// Every run writes the latch, since the light copy is not gated.
		a_client.commit = [a_resources](const FrameAnchors::Point&) {
			const auto& resources = *a_resources;
			const org::RunRef run = RenderGraph::RunGate::Current();
			// The bound buffers' grid now, not at the last SetFrame: after they shrank, the older grid would write past them.
			ClusterFrame latch = resources.staged;
			const Grid grid = BoundGrid(resources);
			std::copy(grid.begin(), grid.end(), latch.clusterSize);
			resources.latch->WriteValue(run, 0, latch);
			if (!resources.stagedLights.empty())
				resources.latch->Write(run, kLatchLightsOffset, resources.stagedLights);
			// Whole groups. The shaders skip clusters outside the grid.
			if (!ClustersOf(grid))
				return;
			resources.gate->OpenDispatch(kBuildEntry, (ClustersOf(grid) + 63) / 64);
			resources.gate->OpenDispatch(kCullEntry, Util::DivideRoundUp(grid[0], kCullGroupX), Util::DivideRoundUp(grid[1], kCullGroupY),
				Util::DivideRoundUp(grid[2], kCullGroupZ));
		};
	}

	D3D11_BUFFER_DESC ClusterBufferDesc(uint32_t a_elements, uint32_t a_stride, bool a_unorderedAccess)
	{
		return CD3D11_BUFFER_DESC(a_elements * a_stride, D3D11_BIND_SHADER_RESOURCE | (a_unorderedAccess ? D3D11_BIND_UNORDERED_ACCESS : 0u), D3D11_USAGE_DEFAULT, 0,
			D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, a_stride);
	}

	const GraphResources::Options kPersistentBuffer{ .lifetime = GraphResources::Lifetime::Persistent };

	std::unique_ptr<GraphResources::StructuredBuffer> MakeCullingBuffer(uint32_t a_elements, uint32_t a_stride, bool a_unorderedAccess, std::string_view a_name)
	{
		return std::make_unique<GraphResources::StructuredBuffer>(ClusterBufferDesc(a_elements, a_stride, a_unorderedAccess), a_elements, std::string(a_name),
			kPersistentBuffer);
	}

	/** @brief A buffer of a_perCluster elements a cluster of the render size's grid. A new render size is a new version. */
	Frame::DeclaredBuffer DeclareClusterBuffer(const Grid& a_setupGrid, uint32_t a_perCluster, uint32_t a_stride, std::string_view a_name)
	{
		return Frame::DeclareBuffer(
			std::string(a_name), Frame::DependsOn(Frame::Vars::RenderSize()),
			[a_setupGrid, a_perCluster, a_stride](const Frame::Inputs& a_values) {
				return ClusterBufferDesc(ClustersOf(GridFor(a_setupGrid, a_values.Get(Frame::Vars::RenderSize()))) * a_perCluster, a_stride, true);
			},
			kPersistentBuffer);
	}
}

struct LightCulling::Impl
{
	std::shared_ptr<Resources> resources;
	Frame::DeclaredClient client;
};

LightCulling::LightCulling() = default;
LightCulling::~LightCulling() = default;

void LightCulling::Setup(const std::array<uint32_t, 3>& a_clusterCapacity, uint32_t a_maxLights, uint32_t a_lightStride, uint32_t a_maxLightsPerCluster)
try {
	if (!BeginSetup())
		return;

	auto resources = std::make_shared<Resources>();
	const auto queue = [](const char* a_source, uint32_t a_constantWords) {
		return RenderGraph::Programs::Queue("LightLimitFix", ComputeProgram::Desc{ .source = a_source, .constantWords = a_constantWords });
	};
	resources->build = queue("LightLimitFix/ClusterBuildingCS.hlsl", ShaderBindings::Words<BuildBlock>());
	resources->cull = queue("LightLimitFix/ClusterCullingCS.hlsl", ShaderBindings::Words<CullBlock>());
	resources->gate = RenderGraph::RunGate::Create("LightLimitFix::CullingGate", kCullingEntries);
	resources->setupGrid = a_clusterCapacity;
	resources->firstGrid = GridFor(a_clusterCapacity, Frame::Inputs(nullptr).Get(Frame::Vars::RenderSize()));
	resources->lightBytes = a_maxLights * a_lightStride;
	resources->lights = MakeCullingBuffer(a_maxLights, a_lightStride, false, kLightsId);
	resources->latch = RenderGraph::MakeLatch("cs.llf.latch", kLatchLightsOffset + resources->lightBytes);
	resources->stagedLights.reserve(resources->lightBytes);
	resources->clusters = DeclareClusterBuffer(a_clusterCapacity, 1, sizeof(float) * 8, "LightLimitFix::Clusters");
	resources->lightIndexCounter = MakeCullingBuffer(1, sizeof(uint32_t), true, "LightLimitFix::LightIndexCounter");
	resources->lightIndexList = DeclareClusterBuffer(a_clusterCapacity, a_maxLightsPerCluster, sizeof(uint32_t), kLightIndexListId);
	resources->lightGrid = DeclareClusterBuffer(a_clusterCapacity, 1, sizeof(uint32_t) * 4, kLightGridId);

	auto state = std::make_unique<Impl>();
	state->resources = resources;
	state->client = Frame::DeclareClient<std::monostate>(
		kClientId, Frame::DependsOn(), [](const Frame::Inputs&) -> std::optional<std::monostate> { return std::monostate{}; },
		[resources](const std::monostate&, FrameAnchors::ClientDesc& a_client) {
			MakeCullingClient(resources, a_client);
			return true;
		});
	PublishedResources::Publish(kLightsId, *resources->lights);
	PublishedResources::Publish(kLightIndexListId, *resources->lightIndexList);
	PublishedResources::Publish(kLightGridId, *resources->lightGrid);
	impl = std::move(state);
	const auto& grid = resources->firstGrid;
	logger::info("[ORG] Light culling runs on the render graph at the Prepass anchor ({} clusters, grid at most {}x{}x{}; the buffers follow the render size)", ClustersOf(grid),
		grid[0], grid[1], grid[2]);
} catch (const std::exception& e) {
	Fatal(std::format("its setup threw ({})", e.what()));
}

void LightCulling::SetFrame(const FrameInputs& a_inputs)
{
	auto& resources = *impl->resources;
	auto& latch = resources.staged;
	latch.lightsNear = a_inputs.lightsNear;
	latch.lightsFar = a_inputs.lightsFar;
	latch.lightCount = a_inputs.lightCount;
	resources.stagedLights.assign(a_inputs.lights.begin(), a_inputs.lights.end());
}

std::array<uint32_t, 3> LightCulling::ClusterGrid() const
{
	return IsActive() ? BoundGrid(*impl->resources) : std::array<uint32_t, 3>{};
}
