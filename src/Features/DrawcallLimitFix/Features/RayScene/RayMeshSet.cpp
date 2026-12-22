// The structures of the meshes that no object slot has.

// Main/Resources.h first, because volk must precede every Vulkan header.
#include "SceneRenderer/Render/Main/Resources.h"

#include "Features/DrawcallLimitFix/Features/RayScene/RayMeshSet.h"

#include "Features/DrawcallLimitFix/Features/RayScene/RayStructures.h"
#include "RenderGraph/Fatal.h"
#include "SceneRenderer/Extensions/Commits.h"
#include "SceneRenderer/Gpu/GpuResources.h"
#include "SceneRenderer/Render/Payload/Uploads.h"

#include <Resources/RangePool.h>

#include <algorithm>
#include <utility>

namespace DCLF::Features::RayScene
{
	namespace MeshSets
	{
		constexpr std::uint64_t kPage = 1ull << 20, kMostBytes = 64ull << 20;
	}

	MeshSet::MeshSet(const char* a_name, std::uint32_t a_mostMeshes) :
		name(a_name), mostMeshes(a_mostMeshes), arena(MeshSets::kPage, MeshSets::kMostBytes, PagesOf(a_name, true)) {}

	void MeshSet::Plan(const Planning& a_planning, const std::vector<std::optional<Source>>& a_sources, const std::shared_ptr<org::Buffer>& a_rows)
	{
		const auto& run = a_planning.run;
		if (meshes.size() < std::min<std::size_t>(a_sources.size(), mostMeshes))
			meshes.resize(std::min<std::size_t>(a_sources.size(), mostMeshes));
		std::vector<MeshSetRow> rows(mostMeshes);
		std::uint32_t wave = run->meshes.empty() ? 0 : run->meshes.back().wave + 1;
		std::uint64_t scratch = 0;
		bool building = false;
		for (std::uint32_t slot = 0; slot < meshes.size(); ++slot) {
			auto& mesh = meshes[slot];
			const auto* source = slot < a_sources.size() && a_sources[slot] ? &*a_sources[slot] : nullptr;
			const bool same = source && !mesh.source.owner_before(*source->vertices) && !source->vertices->owner_before(mesh.source);
			if (mesh.held && !same) {
				if (mesh.structure.place)
					a_planning.released.push_back(std::move(mesh.structure));
				mesh = {};
			}
			if (!source)
				continue;
			mesh.held = true;
			mesh.source = *source->vertices;
			mesh.triangles = source->indexCount / 3;
			if (mesh.evidence) {
				if (mesh.evidence->recorded.load(std::memory_order_acquire) && a_planning.completed >= mesh.evidence->stamp) {
					mesh.proven = true;
					mesh.evidence.reset();
				} else if (mesh.evidence->dropped.load(std::memory_order_acquire))
					mesh.evidence.reset();
			}
			if (mesh.refused)
				continue;
			// Until a run that built it is done, every run builds it: any of them may be let go before it executes.
			if (!mesh.proven) {
				const auto inputs = std::make_shared<const GeometryInputs>(GpuResources::RangeOf(*source->vertices), GpuResources::RangeOf(*source->indices));
				GeometryKey key{};
				key.vertexStride = source->vertexStride;
				key.indexCount = source->indexCount;
				if (inputs->vertices && inputs->indices && key.vertexStride >= 12 && key.vertexStride % 4 == 0)
					key.vertexCount = static_cast<std::uint32_t>(inputs->vertices->Size() / key.vertexStride);
				rhi::AccelerationStructurePrebuildInfo sizes{};
				const auto first = static_cast<std::uint32_t>(run->meshGeometries.size());
				if (key.vertexCount && key.indexCount >= 3) {
					AppendTriangles(run->meshGeometries, key, { IndexRange{ 0, key.indexCount } }, *inputs);
					auto device = a_planning.resources.device;
					if (!rhi::IsOk(device.GetAccelerationStructurePrebuildInfo(BodyInputs({ run->meshGeometries.data() + first, 1 }), sizes)))
						sizes = {};
				}
				const std::uint64_t alignment = a_planning.resources.scratchAlignment;
				const std::uint64_t bytes = (sizes.scratchDataSizeInBytes + alignment - 1) & ~(alignment - 1);
				if (sizes.resultDataMaxSizeInBytes && bytes <= kScratchBytes && !mesh.structure.place) {
					mesh.structure.place = arena.Allocate(sizes.resultDataMaxSizeInBytes);
					if (mesh.structure.place && !MakeStructure(a_planning.resources.device, mesh.structure, sizes.resultDataMaxSizeInBytes, BodyInputs({}).flags, name))
						::RenderGraph::Fatal("DCLF ray scene", "a structure of a mesh set could not be made");
				}
				if (!mesh.structure.place) {
					logger::error("[RayScene] refused build in {}: a mesh of {} vertices of {} bytes and {} indices", name, key.vertexCount, key.vertexStride, key.indexCount);
					run->meshGeometries.resize(first);
					mesh.refused = true;
					continue;
				}
				if (scratch + bytes > kScratchBytes) {
					++wave;
					scratch = 0;
				}
				run->meshes.push_back({ mesh.structure.structure->GetHandle(), first, 1, scratch, bytes, wave, false });
				scratch += bytes;
				a_planning.inputs.push_back(inputs);
				if (!mesh.evidence)
					mesh.evidence = run;
				building = true;
			}
			rows[slot] = { mesh.structure.address, VertexLayoutOf(source->vertexDesc, source->vertexStride) };
		}
		if (building || sent.empty() || !std::ranges::equal(sent, rows, [](const MeshSetRow& a_left, const MeshSetRow& a_right) { return a_left.address == a_right.address && a_left.layout == a_right.layout; })) {
			a_planning.commit.uploads(a_rows, rows.data(), rows.size() * sizeof(MeshSetRow), 0);
			sent = std::move(rows);
		}
	}

	MeshSetCensus MeshSet::TakeCensus() const
	{
		MeshSetCensus census{ .bytes = arena.Used(), .pageBytes = arena.Bytes() };
		for (const auto& mesh : meshes) {
			if (!mesh.held)
				continue;
			++census.meshes;
			census.proven += mesh.proven ? 1 : 0;
			census.refused += mesh.refused ? 1 : 0;
			census.triangles += mesh.triangles;
		}
		return census;
	}
}
