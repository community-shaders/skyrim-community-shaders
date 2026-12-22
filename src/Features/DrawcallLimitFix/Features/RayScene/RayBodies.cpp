// Main/Resources.h first, because volk must precede every Vulkan header.
#include "SceneRenderer/Render/Main/Resources.h"

#include "Features/DrawcallLimitFix/Features/RayScene/RayBodies.h"

#include "RenderGraph/BufferRefs.h"
#include "RenderGraph/Fatal.h"
#include "SceneRenderer/Extensions/Commits.h"
#include "SceneRenderer/Gpu/FrameValues.h"
#include "SceneRenderer/Render/Payload/Uploads.h"
#include "SceneRenderer/Render/Resources/SceneBuffers.h"
#include "SceneRenderer/Shading/LightingConstants.h"

#include <Resources/RangePool.h>

#include <algorithm>
#include <utility>

namespace DCLF::Features::RayScene
{
	// A name of its own, because a unity build puts other files' anonymous namespaces beside this one.
	namespace BodyBuilds
	{
		constexpr std::uint32_t kPositionBytes = 12;
		constexpr std::uint32_t kStreamVertexBytes = 16;
		constexpr std::uint64_t kStructurePage = 16ull << 20, kPositionPage = 8ull << 20;
		constexpr auto kFlags = static_cast<rhi::RayTracingAccelerationStructureBuildFlags>(rhi::RTASBuild_AllowUpdate | rhi::RTASBuild_PreferFastBuild);

		/** @brief Appends a geometry per partition of a_skin, over the positions at a_positions. */
		void AppendParts(std::vector<rhi::RayTracingGeometryDesc>& a_out, const Skin& a_skin, const Arena::Range& a_positions)
		{
			for (const auto& part : a_skin.parts) {
				const auto& vertices = a_skin.vertices[part.vertices];
				auto& geometry = a_out.emplace_back();
				geometry.type = rhi::RayTracingGeometryType::Triangles;
				geometry.flags = rhi::RTGeometry_Opaque;
				auto& triangles = geometry.triangles;
				triangles.vertexBuffer = { a_positions.page->buffer->GetAPIResource().GetHandle(), a_positions.offset + std::uint64_t(vertices.first) * kPositionBytes,
					std::uint64_t(vertices.count) * kPositionBytes };
				triangles.vertexStride = kPositionBytes;
				triangles.vertexFormat = rhi::Format::R32G32B32_Float;
				triangles.vertexCount = vertices.count;
				triangles.indexBuffer = { part.range->Resource()->GetAPIResource().GetHandle(), part.range->Offset() + std::uint64_t(part.firstIndex) * 2, std::uint64_t(part.indexCount) * 2 };
				triangles.indexFormat = rhi::Format::R16_UInt;
				triangles.indexCount = part.indexCount;
			}
		}
	}

	namespace BodyBuilds
	{
		/** @brief The wind that moves a_job's object, as the draws find it (DCLFObjects.hlsli, DCLFTreeWindEntry). */
		void Sway(const BodyFrame& a_frame, DeformJob& a_job)
		{
			const auto& wind = a_frame.wind;
			a_job.shading = FrameValues::Get().ShadingIndex();
			a_job.flags |= a_frame.otherWind ? kDeformOtherWind : 0;
			const std::uint32_t tree = wind.objects && a_job.slot < wind.objects->size() ? (*wind.objects)[a_job.slot] : TreeWind::kNoTree;
			if (!wind.rows || tree == TreeWind::kNoTree)
				return;
			const bool nodeless = tree == TreeWind::kNodelessTree;
			a_job.wind = wind.rows;
			a_job.tree = nodeless ? 0 : tree + 1;
			a_job.generation = nodeless ? TreeWind::kNodelessTree : tree < wind.listings->size() ? (*wind.listings)[tree] :
			                                                                                       0;
		}
	}

	rhi::AccelerationStructureBuildInputs BodyInputs(rhi::Span<rhi::RayTracingGeometryDesc> a_geometries)
	{
		auto inputs = BottomInputs(a_geometries);
		inputs.flags = BodyBuilds::kFlags;
		return inputs;
	}

	Bodies::Bodies(std::uint64_t a_most) :
		most(a_most), limit(a_most), structures(std::min(BodyBuilds::kStructurePage, a_most / 4), a_most, PagesOf("RayScene::BodyArena", true)),
		positions(std::min(BodyBuilds::kPositionPage, a_most / 8), a_most, PagesOf("RayScene::Deformed", false))
	{}

	void Bodies::Add(std::uint32_t a_index, std::shared_ptr<const Geometry> a_geometry) { bodies[a_index] = { .geometry = std::move(a_geometry) }; }

	void Bodies::Remove(std::uint32_t a_index, std::vector<Structure>& a_structures, std::vector<Arena::Range>& a_positions)
	{
		const auto at = bodies.find(a_index);
		if (at == bodies.end())
			return;
		if (at->second.structure.place)
			a_structures.push_back(std::move(at->second.structure));
		if (at->second.positions)
			a_positions.push_back(std::move(at->second.positions));
		bodies.erase(at);
	}

	void Bodies::SetDistances(const std::function<float(std::uint32_t)>& a_distanceOf)
	{
		for (auto& [index, body] : bodies)
			body.distance = a_distanceOf(index);
	}

	bool Bodies::LetRest(const Scene& a_scene, float a_reach, std::vector<Structure>& a_structures, std::vector<Arena::Range>& a_positions, std::map<std::uint32_t, std::uint64_t>& a_addresses)
	{
		// Farther out than where it wakes, so a tree at the edge does not come and go.
		constexpr float kRestBeyond = 1.1f;
		bool any = false;
		rigidTrees = false;
		for (auto& [index, body] : bodies) {
			if (!a_scene.skins[index]->OnlySways())
				continue;
			rigidTrees = true;
			body.resting = body.distance > a_reach * (body.structure.place ? kRestBeyond : 1.0f);
			if (!body.resting || !body.structure.place)
				continue;
			a_structures.push_back(std::exchange(body.structure, {}));
			a_positions.push_back(std::exchange(body.positions, {}));
			body.evidence.reset();
			body.proven = false;
			a_addresses[index] = 0;
			any = true;
		}
		return any;
	}

	bool Bodies::MakeRoom(std::vector<Structure>& a_structures, std::vector<Arena::Range>& a_positions, std::map<std::uint32_t, std::uint64_t>& a_addresses)
	{
		if (!waiting)
			return false;
		std::vector<std::pair<const std::uint32_t, Body>*> farther;
		for (auto& item : bodies)
			if (item.second.structure.place && item.second.distance > waiting->distance)
				farther.push_back(&item);
		std::sort(farther.begin(), farther.end(), [](const auto* a_left, const auto* a_right) { return a_left->second.distance > a_right->second.distance; });
		// The driver's sizes go with the triangles.
		std::uint64_t indices = 0;
		for (auto* item : farther) {
			if (indices >= waiting->skin->indexCount)
				break;
			auto& body = item->second;
			indices += body.skin->indexCount;
			a_structures.push_back(std::exchange(body.structure, {}));
			a_positions.push_back(std::exchange(body.positions, {}));
			body.evidence.reset();
			body.proven = false;
			a_addresses[item->first] = 0;
		}
		return indices != 0;
	}

	bool Bodies::Make(const BodyFrame& a_frame, Body& a_body)
	{
		using namespace BodyBuilds;
		if (a_body.structure.place)
			return true;
		if (!a_body.positions) {
			positions.SetLimit(limit - std::min(limit, structures.Bytes()));
			a_body.positions = positions.Allocate(std::uint64_t(a_body.skin->vertexCount) * kPositionBytes);
			if (!a_body.positions)
				return false;
			// Not declared: the passes' full barriers order every use of these pages, which come and go without a graph build.
			a_body.positionsRef = RenderGraph::MakeBufferRef(a_frame.device, a_body.positions.page->buffer->GetAPIResource().GetHandle(), a_body.positions.offset, std::source_location::current());
		}
		std::vector<rhi::RayTracingGeometryDesc> geometries;
		AppendParts(geometries, *a_body.skin, a_body.positions);
		rhi::AccelerationStructurePrebuildInfo sizes{};
		const bool sized = rhi::IsOk(a_frame.device.GetAccelerationStructurePrebuildInfo(BodyInputs({ geometries.data(), static_cast<std::uint32_t>(geometries.size()) }), sizes)) &&
		                   sizes.resultDataMaxSizeInBytes;
		const std::uint64_t alignment = a_frame.resources.scratchAlignment;
		a_body.buildScratch = (sizes.scratchDataSizeInBytes + alignment - 1) & ~(alignment - 1);
		a_body.updateScratch = (sizes.updateScratchDataSizeInBytes + alignment - 1) & ~(alignment - 1);
		const bool built = sized && std::max(a_body.buildScratch, a_body.updateScratch) <= kScratchBytes;
		// One that takes most of a small budget would send all others away.
		if (!built || sizes.resultDataMaxSizeInBytes + a_body.positions.bytes > most / 2) {
			a_body.refused = true;
			positions.Free(std::exchange(a_body.positions, {}));
			if (built)
				return false;
			logger::error("[RayScene] refused build: a deformed object of {} vertices and {} indices, {}", a_body.skin->vertexCount, a_body.skin->indexCount,
				sized ? "larger than the scratch memory" : "for which the driver gives no size");
			return false;
		}
		structures.SetLimit(limit - std::min(limit, positions.Bytes()));
		a_body.structure.place = structures.Allocate(sizes.resultDataMaxSizeInBytes);
		if (!a_body.structure.place)
			return false;
		if (!MakeStructure(a_frame.device, a_body.structure, sizes.resultDataMaxSizeInBytes, kFlags, "RayScene::Blas (deformed)"))
			::RenderGraph::Fatal("DCLF ray scene", "a deformed object's structure could not be made");
		return true;
	}

	void Bodies::SendParts(const BodyFrame& a_frame, Body& a_body)
	{
		std::vector<PartRow> rows;
		for (const auto& part : a_body.skin->parts) {
			const auto& vertices = a_body.skin->vertices[part.vertices];
			rows.push_back({ vertices.vertices, part.indices, a_body.positionsRef + std::uint64_t(vertices.first) * BodyBuilds::kPositionBytes,
				// The bones turn a skin's normals too, and nothing keeps those.
				VertexLayoutOf(vertices.vertexDesc, vertices.stride) & (a_body.skin->boneRows ? ~kLayoutNormalMask : ~0u) });
		}
		if (rows == a_body.parts)
			return;
		a_frame.commit.uploads(a_frame.resources.parts, rows.data(), rows.size() * sizeof(PartRow), std::uint64_t(a_body.geometry->rangeTable - 1) * sizeof(PartRow));
		a_body.parts = std::move(rows);
	}

	void Bodies::Follow(const BodyFrame& a_frame, Body& a_body)
	{
		if (a_body.skin->lowers) {
			if (a_body.lowered != a_frame.lowered) {
				a_body.lowered = a_frame.lowered;
				a_body.still = false;
				a_body.stillAfter.reset();
			}
			if (a_body.stillAfter && a_body.stillAfter->recorded.load(std::memory_order_acquire) && a_frame.completed >= a_body.stillAfter->stamp)
				a_body.still = true;
			if (a_body.still || (a_body.stillAfter && a_body.stillAfter->dropped.load(std::memory_order_acquire)))
				a_body.stillAfter.reset();
		}
		if (a_body.evidence) {
			if (a_body.evidence->recorded.load(std::memory_order_acquire) && a_frame.completed >= a_body.evidence->stamp) {
				a_body.proven = true;
				a_body.evidence.reset();
			} else if (a_body.evidence->dropped.load(std::memory_order_acquire))
				a_body.evidence.reset();
		}
	}

	void Bodies::Plan(const BodyFrame& a_frame, const std::shared_ptr<Run>& a_run, std::map<std::uint32_t, std::uint64_t>& a_addresses)
	{
		using namespace BodyBuilds;
		census = {};
		waiting = nullptr;
		census.objects = static_cast<std::uint32_t>(bodies.size());
		std::vector<std::pair<const std::uint32_t, Body>*> order;
		// A refit keeps the tree of the pose it was built in, which serves another pose worse. So each run builds one anew, in turn.
		std::pair<const std::uint32_t, Body>* oldest = nullptr;
		for (auto& item : bodies) {
			auto& body = item.second;
			body.skin = a_frame.scene.skins[item.first];
			if (body.resting) {
				++census.resting;
				--census.objects;
				continue;
			}
			Follow(a_frame, body);
			if (body.refused) {
				++census.noRoom;
				continue;
			}
			order.push_back(&item);
			if (body.proven && !body.still && (!oldest || body.built < oldest->second.built))
				oldest = &item;
		}
		std::sort(order.begin(), order.end(), [](const auto* a_left, const auto* a_right) {
			const auto& left = a_left->second;
			const auto& right = a_right->second;
			return left.proven != right.proven ? !left.proven : left.distance != right.distance ? left.distance < right.distance :
			                                                                                      a_left->first < a_right->first;
		});
		const auto& stream = a_frame.commit.scene.vertexStream;
		const std::uint64_t streamVertices = stream ? a_frame.commit.adopted.Of(stream).bytes / kStreamVertexBytes : 0;
		const auto streamRef = stream ? RenderGraph::DeclaredRefOf(a_frame.device, *a_frame.commit.adopted.Of(stream).version->buffer) : RenderGraph::BufferRef{};
		std::uint64_t scratch = 0;
		std::uint32_t wave = 0;
		for (auto* item : order) {
			auto& [index, body] = *item;
			const auto& skin = *body.skin;
			if (body.still && body.proven) {
				SendParts(a_frame, body);
				++census.posed;
				continue;
			}
			// Rows past the adopted version wait for the next one, as the draws do.
			if (skin.streamCount && std::uint64_t(skin.streamFirst) + skin.streamCount > streamVertices) {
				++census.late;
				continue;
			}
			if (census.triangles && census.triangles + skin.indexCount / 3 > kBodyTriangles) {
				++census.late;
				continue;
			}
			// What is left of the room is kept for the nearest one that found too little.
			if ((waiting && !body.structure.place) || !Make(a_frame, body)) {
				if (!waiting && !body.refused)
					waiting = &body;
				++census.noRoom;
				continue;
			}
			SendParts(a_frame, body);
			for (const auto& vertices : skin.vertices) {
				DeformJob job{ .vertices = vertices.vertices, .positions = body.positionsRef + std::uint64_t(vertices.first) * kPositionBytes, .stride = vertices.stride, .vertexCount = vertices.count, .slot = skin.slot };
				if (skin.streamCount)
					job.stream = streamRef + std::uint64_t(skin.streamFirst) * kStreamVertexBytes;
				job.layout[0] = static_cast<std::uint32_t>(vertices.vertexDesc);
				job.layout[1] = static_cast<std::uint32_t>(vertices.vertexDesc >> 32);
				const auto rows = PaletteRowsOf(skin.boneOffset, skin.boneRows);
				job.palettes = FrameValues::Get().PalettesIndex();
				job.boneFirst = a_frame.latePalettes ? rows.previous : rows.current;
				job.boneRows = skin.boneRows;
				job.placements = a_run->placementsIndex;
				std::copy_n(a_frame.eye.data(), 3, job.eye);
				if (skin.sways)
					Sway(a_frame, job);
				if (skin.lowers) {
					job.flags |= kDeformLowers;
					std::copy_n(a_frame.lowered.data(), 4, job.lowered);
				}
				a_run->deforms.push_back(job);
			}
			const bool update = body.proven && item != oldest;
			const std::uint64_t bytes = update ? body.updateScratch : body.buildScratch;
			if (scratch + bytes > kScratchBytes) {
				++wave;
				scratch = 0;
			}
			const auto first = static_cast<std::uint32_t>(a_run->bodyGeometries.size());
			AppendParts(a_run->bodyGeometries, skin, body.positions);
			a_run->bodies.push_back({ body.structure.structure->GetHandle(), first, static_cast<std::uint32_t>(a_run->bodyGeometries.size()) - first, scratch, bytes, wave, update });
			scratch += bytes;
			if (!update)
				body.built = a_run->stamp;
			if (!body.proven) {
				a_addresses[index] = a_frame.dropEvery && index % a_frame.dropEvery == 0 ? 0 : body.structure.address;
				if (!body.evidence)
					body.evidence = a_run;
			}
			if (skin.lowers && !body.stillAfter)
				body.stillAfter = a_run;
			++census.posed;
			census.swaying += skin.OnlySways() ? 1 : 0;
			census.vertices += skin.vertexCount;
			census.triangles += skin.indexCount / 3;
		}
	}

	BodyCensus Bodies::TakeCensus() const
	{
		auto taken = census;
		taken.proven = static_cast<std::uint32_t>(std::ranges::count_if(bodies, [](const auto& a_item) { return a_item.second.proven; }));
		taken.structureBytes = structures.Used();
		taken.positionBytes = positions.Used();
		taken.pageBytes = PageBytes();
		return taken;
	}
}
