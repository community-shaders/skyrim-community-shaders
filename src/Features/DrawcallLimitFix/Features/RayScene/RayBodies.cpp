#include "SceneRenderer/Render/Main/Resources.h"

#include "Features/DrawcallLimitFix/Features/RayScene/RayBodies.h"

#include "Features/DrawcallLimitFix/Features/RayScene/RayBudget.h"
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
	namespace BodyBuilds
	{
		constexpr std::uint32_t kPositionBytes = 12;
		constexpr std::uint32_t kStreamVertexBytes = 16;
		constexpr std::uint32_t kFirstTriangles = 4'000'000;  // of the first builds in a run
		constexpr std::uint64_t kStructurePage = 16ull << 20, kPositionPage = 8ull << 20;
		constexpr auto kFlags = static_cast<rhi::RayTracingAccelerationStructureBuildFlags>(rhi::RTASBuild_AllowUpdate | rhi::RTASBuild_PreferFastBuild);

		/** @brief Finds the wind as the draws do (DCLFObjects.hlsli, DCLFTreeWindEntry). */
		void Sway(const BodyFrame& a_frame, DeformJob& a_job, PoseKey& a_key)
		{
			const auto& wind = a_frame.wind;
			a_job.shading = FrameValues::Get().ShadingIndex();
			const std::uint32_t tree = wind.objects && a_job.slot < wind.objects->size() ? (*wind.objects)[a_job.slot] : TreeWind::kNoTree;
			if (!wind.rows || tree == TreeWind::kNoTree) {
				a_key.wind = PoseKey::kShadingRow;
				return;
			}
			const bool nodeless = tree == TreeWind::kNodelessTree;
			a_job.wind = wind.rows;
			a_job.tree = nodeless ? 0 : tree + 1;
			a_job.generation = nodeless ? TreeWind::kNodelessTree : tree < wind.listings->size() ? (*wind.listings)[tree] :
			                                                                                       0;
			a_key.listing = a_job.generation;
			// A tree without a node has no clock. One listed since the rows were written sways by its shading row until they have it.
			if (nodeless)
				a_key.wind = PoseKey::kConstant;
			else if (!a_job.generation || a_job.generation > wind.newestListing)
				a_key.wind = PoseKey::kUnknown;
			else
				a_key.wind = PoseKey::kCounts + wind.changes;  // ChoosePoses knows whether it reaches the tree
		}

		/** @brief The generation of a_skin's rows as the commit's uploads left them. 0 when they are not there. */
		std::uint64_t StreamOf(const BodyFrame& a_frame, const Skin& a_skin)
		{
			const auto& tables = a_frame.commit.tables;
			const std::uint32_t row = a_skin.slot < tables.streamRow.size() ? tables.streamRow[a_skin.slot] : ~0u;
			const auto rows = a_frame.commit.streamRows;
			return row < rows.size() && rows[row].object == a_skin.slot && rows[row].first == a_skin.streamFirst && rows[row].count >= a_skin.streamCount ? rows[row].generation : 0;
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

	void Bodies::Remove(std::uint32_t a_index, Leaving& a_leaving)
	{
		const auto at = bodies.find(a_index);
		if (at == bodies.end())
			return;
		Release(at->second, a_leaving);
		bodies.erase(at);
	}

	void Bodies::Release(Body& a_body, Leaving& a_leaving)
	{
		if (a_body.structure.place)
			a_leaving.structures.push_back(std::exchange(a_body.structure, {}));
		if (a_body.positions)
			a_leaving.positions.push_back(std::exchange(a_body.positions, {}));
		a_body.pose.reset();
		a_body.evidence.reset();
		a_body.proven = a_body.hidden = false;
	}

	void Bodies::SetDistances(const std::function<float(std::uint32_t)>& a_distanceOf)
	{
		for (auto& [index, body] : bodies)
			body.distance = a_distanceOf(index);
	}

	void Bodies::LetRest(const Scene& a_scene, float a_reach, Leaving& a_leaving, std::map<std::uint32_t, std::uint64_t>& a_addresses)
	{
		// Farther out than where it wakes, so a tree at the edge does not come and go.
		constexpr float kRestBeyond = 1.1f;
		rigidTrees = false;
		for (auto& [index, body] : bodies) {
			if (!a_scene.skins[index]->OnlySways())
				continue;
			rigidTrees = true;
			body.resting = body.distance > a_reach * (body.structure.place ? kRestBeyond : 1.0f);
			if (!body.resting || !body.structure.place)
				continue;
			Release(body, a_leaving);
			a_addresses[index] = 0;
		}
	}

	std::uint64_t Bodies::RoomFor() const
	{
		// Pages that are there stay when the limit falls. The last one of either kind may be nearly empty.
		const std::uint64_t room = std::max(limit, PageBytes());
		return room - std::min(room / 2, structures.PageSize() + positions.PageSize());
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
			// Not declared, because these pages come and go without a graph build. The passes' full barriers order every use.
			a_body.positionsRef = RenderGraph::MakeBufferRef(a_frame.device, a_body.positions.page->buffer->GetAPIResource().GetHandle(), a_body.positions.offset, std::source_location::current());
		}
		std::vector<rhi::RayTracingGeometryDesc> geometries;
		AppendBodyParts(geometries, *a_body.skin, a_body.positions.page->buffer->GetAPIResource().GetHandle(), a_body.positions.offset);
		rhi::AccelerationStructurePrebuildInfo sizes{};
		const bool sized = rhi::IsOk(a_frame.device.GetAccelerationStructurePrebuildInfo(BodyInputs({ geometries.data(), static_cast<std::uint32_t>(geometries.size()) }), sizes)) &&
		                   sizes.resultDataMaxSizeInBytes;
		const std::uint64_t alignment = a_frame.resources.scratchAlignment;
		a_body.buildScratch = (sizes.scratchDataSizeInBytes + alignment - 1) & ~(alignment - 1);
		a_body.updateScratch = (sizes.updateScratchDataSizeInBytes + alignment - 1) & ~(alignment - 1);
		a_body.bytes = sizes.resultDataMaxSizeInBytes + a_body.positions.bytes;
		const bool built = sized && std::max(a_body.buildScratch, a_body.updateScratch) <= kScratchBytes;
		// One that takes most of a small budget would send all others away.
		if (!built || a_body.bytes > most / 2) {
			a_body.refused = true;
			positions.Free(std::exchange(a_body.positions, {}));
			if (!built)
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
		a_body.pose = std::make_shared<BodyPose>();
		return true;
	}

	void Bodies::SendParts(const BodyFrame& a_frame, Body& a_body)
	{
		if (a_body.partsSkin == a_body.skin && a_body.partsPositions == a_body.positionsRef)
			return;
		a_body.partsSkin = a_body.skin;
		a_body.partsPositions = a_body.positionsRef;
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
		if (a_body.evidence) {
			if (a_body.evidence->recorded.load(std::memory_order_acquire) && a_frame.completed >= a_body.evidence->stamp) {
				a_body.proven = true;
				a_body.evidence.reset();
			} else if (a_body.evidence->dropped.load(std::memory_order_acquire))
				a_body.evidence.reset();
		}
	}

	PoseCandidate Bodies::CandidateOf(const BodyFrame& a_frame, const Body& a_body, const Run& a_run, RenderGraph::BufferRef a_stream)
	{
		using namespace BodyBuilds;
		const auto& skin = *a_body.skin;
		PoseCandidate candidate{ .pose = a_body.pose, .structure = a_body.structure.structure->GetHandle(), .positions = a_body.positionsRef, .positionsBuffer = a_body.positions.page->buffer->GetAPIResource().GetHandle(), .positionsOffset = a_body.positions.offset, .buildScratch = a_body.buildScratch, .updateScratch = a_body.updateScratch, .proven = a_body.proven };
		auto& key = candidate.key;
		auto& job = candidate.job;
		key.skin = a_body.skin;
		job.slot = skin.slot;
		if (skin.streamCount) {
			job.stream = a_stream + std::uint64_t(skin.streamFirst) * kStreamVertexBytes;
			key.stream = StreamOf(a_frame, skin);
		}
		job.palettes = FrameValues::Get().PalettesIndex();
		job.boneFirst = PaletteRowsOf(skin.boneOffset, skin.boneRows).current;
		job.boneRows = skin.boneRows;
		job.placements = a_run.placementsIndex;
		std::copy_n(a_frame.eye.data(), 3, job.eye);
		if (skin.sways)
			Sway(a_frame, job, key);
		if (skin.lowers) {
			job.flags |= kDeformLowers;
			std::copy_n(a_frame.lowered.data(), 4, job.lowered);
			key.lowered = a_frame.lowered;
		}
		key.flags = job.flags;
		return candidate;
	}

	void Bodies::Plan(const BodyFrame& a_frame, const std::shared_ptr<Run>& a_run, Leaving& a_leaving, std::map<std::uint32_t, std::uint64_t>& a_addresses)
	{
		using namespace BodyBuilds;
		waits = false;
		std::vector<std::pair<const std::uint32_t, Body>*> order;
		std::vector<Share> shares;
		const auto ShareOf = [](std::uint32_t a_index, const Body& a_body) { return Share{ a_body.distance, a_body.skin->indexCount / 3, a_body.bytes, static_cast<bool>(a_body.structure.place), a_index }; };
		for (auto& item : bodies) {
			auto& body = item.second;
			body.skin = a_frame.scene.skins[item.first];
			if (body.resting)
				continue;
			Follow(a_frame, body);
			if (body.refused) {
				waits = true;
				continue;
			}
			order.push_back(&item);
			shares.push_back(ShareOf(item.first, body));
		}
		const auto cut = CutOf(std::move(shares), RoomFor());
		std::erase_if(order, [&](auto* a_item) {
			auto& [index, body] = *a_item;
			if (cut.Keeps(ShareOf(index, body)))
				return false;
			waits = true;
			if (body.structure.place || body.positions) {
				Release(body, a_leaving);
				a_addresses[index] = 0;
			}
			return true;
		});
		// The order only says which ones get a structure first.
		if (std::ranges::any_of(order, [](const auto* a_item) { return !a_item->second.proven; }))
			std::sort(order.begin(), order.end(), [](const auto* a_left, const auto* a_right) {
				const auto& left = a_left->second;
				const auto& right = a_right->second;
				return left.proven != right.proven ? !left.proven : left.distance != right.distance ? left.distance < right.distance :
				                                                                                      a_left->first < a_right->first;
			});
		const auto& stream = a_frame.commit.scene.vertexStream;
		const std::uint64_t streamVertices = stream ? a_frame.commit.adopted.Of(stream).bytes / kStreamVertexBytes : 0;
		const auto streamRef = stream ? RenderGraph::DeclaredRefOf(a_frame.device, *a_frame.commit.adopted.Of(stream).version->buffer) : RenderGraph::BufferRef{};
		auto run = std::make_shared<PoseRun>();
		run->eye = a_frame.eye;
		run->windEye = a_frame.wind.eye;
		run->windReach = a_frame.wind.reach;
		run->windFadeStart = a_frame.wind.fadeStart;
		run->windFades = a_frame.wind.fades;
		run->stamp = a_run->stamp;
		run->candidates.reserve(order.size());
		std::uint64_t triangles = 0;  // of those that have to be built
		for (auto* item : order) {
			auto& [index, body] = *item;
			const auto& skin = *body.skin;
			// Rows past the adopted version wait for the next one, as the draws do.
			const bool noRows = skin.streamCount && std::uint64_t(skin.streamFirst) + skin.streamCount > streamVertices;
			if (noRows || (!body.proven && triangles && triangles + skin.indexCount / 3 > kFirstTriangles)) {
				waits = true;
				// The run that was to build it may have been let go after its address went out.
				if (!body.proven && body.structure.place) {
					a_addresses[index] = 0;
					body.hidden = true;
				}
				continue;
			}
			if (!Make(a_frame, body)) {
				waits = true;
				continue;
			}
			SendParts(a_frame, body);
			run->candidates.push_back(CandidateOf(a_frame, body, *a_run, streamRef));
			if (std::exchange(body.hidden, false) || !body.proven)
				a_addresses[index] = body.structure.address;
			if (!body.proven) {
				triangles += skin.indexCount / 3;
				if (!body.evidence)
					body.evidence = a_run;
			}
		}
		if (!run->candidates.empty()) {
			a_run->poses = std::move(run);
			Weigh(a_frame, a_run);
		}
	}

	void Bodies::Weigh(const BodyFrame& a_frame, const std::shared_ptr<Run>& a_run)
	{
		const auto& readback = *a_frame.resources.weightsReadback;
		while (!weighing.empty()) {
			const auto& run = *weighing.front();
			const bool dropped = run.dropped.load(std::memory_order_acquire);
			if (!dropped && !(run.recorded.load(std::memory_order_acquire) && a_frame.completed >= run.stamp))
				break;
			if (!dropped)
				readback.ReadRegion(run.poses->weightsRegion, [&](const std::byte* a_bytes) {
					for (std::size_t row = 0; row < run.poses->weighed.size(); ++row) {
						std::array<float, kWeightValues> found{};
						std::memcpy(found.data(), a_bytes + row * sizeof(found), sizeof(found));
						if (const auto pose = run.poses->weighed[row].lock()) {
							pose->weightError.store(found[0], std::memory_order_relaxed);
							pose->swayWeight.store(found[1], std::memory_order_relaxed);
						}
					}
				});
			weighing.pop_front();
		}
		std::uint32_t region = 0;
		while (std::ranges::any_of(weighing, [&](const auto& a_out) { return a_out->poses->weightsRegion == region; }))
			++region;
		if (region >= kWeightRegions)
			return;
		auto& poses = *a_run->poses;
		const std::uint32_t results = a_frame.resources.weights->GetUAVShaderVisibleInfo(0).slot.index;
		const auto isWeighed = [&](const std::shared_ptr<BodyPose>& a_pose) {
			return std::ranges::any_of(weighing, [&](const auto& a_out) {
				return std::ranges::any_of(a_out->poses->weighed, [&](const auto& a_other) { return !a_other.owner_before(a_pose) && !a_pose.owner_before(a_other); });
			});
		};
		for (const auto& body : poses.candidates) {
			if (!(body.key.skin->boneRows || body.key.skin->sways) || body.pose->weightError.load(std::memory_order_relaxed) >= 0.0f || isWeighed(body.pose))
				continue;
			const auto first = poses.weighings.size();
			AppendJobs(poses.weighings, body);
			for (auto i = first; i < poses.weighings.size(); ++i) {
				poses.weighings[i].results = results;
				poses.weighings[i].flags = kDeformWeigh | static_cast<std::uint32_t>(poses.weighed.size() * kWeightValues) << kDeformRowShift;
			}
			poses.weighed.push_back(body.pose);
			if (poses.weighed.size() == kWeightObjects)
				break;
		}
		if (poses.weighed.empty())
			return;
		poses.weightsRegion = region;
		weighing.push_back(a_run);
	}
}
