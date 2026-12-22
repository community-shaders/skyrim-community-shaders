// The choice of the deformed objects a run poses (RayPoses.h).

// Main/Resources.h first, because volk must precede every Vulkan header.
#include "SceneRenderer/Render/Main/Resources.h"

#include "Features/DrawcallLimitFix/Features/RayScene/RayPoses.h"

#include "Features/DrawcallLimitFix/Features/TreeWind/TreeWindScene.h"
#include "SceneRenderer/Gpu/DrawnChanges.h"
#include "SceneRenderer/Shading/LightingConstants.h"
#include "Utils/Zones.h"

#include <Resources/RangePool.h>

#include <algorithm>
#include <cmath>

namespace DCLF::Features::RayScene
{
	// A name of its own, because a unity build puts other files' anonymous namespaces beside this one.
	namespace PoseChoice
	{
		constexpr std::uint32_t kPositionBytes = 12;
		// Bones are blended around the eye. A vertex whose weights do not sum to one is pulled toward it or pushed away, by the error's share of the
		// distance, as in the raster. So its pose is another one once the eye moved. It may be off by this share of the distance, which is a tenth of a pixel.
		constexpr float kMostOff = 1.0e-4f;

		float Distance(const std::array<float, 3>& a_left, const float* a_right)
		{
			const float x = a_left[0] - a_right[0], y = a_left[1] - a_right[1], z = a_left[2] - a_right[2];
			return std::sqrt(x * x + y * y + z * z);
		}

		bool Same(const PoseKey& a_left, const PoseKey& a_right)
		{
			return a_left.stream == a_right.stream && a_left.wind == a_right.wind && a_left.listing == a_right.listing && a_left.flags == a_right.flags &&
			       a_left.lowered == a_right.lowered && (a_left.skin == a_right.skin || *a_left.skin == *a_right.skin);
		}

		/**
		 * @brief Whether the wind's fade leaves nothing of it for the tree of a_body. The fade is measured from the tree's node, and what is known
		 * here is its object, which has the node's place. A node somewhat nearer would have that small a part of the wind.
		 */
		bool PastWind(const DrawnChanges& a_changes, const PoseRun& a_poses, const PoseCandidate& a_body)
		{
			const auto* placement = a_changes.Placement(a_body.key.skin->slot);
			if (!placement || !(placement->bound[3] >= 0.0f && placement->bound[3] < FLT_MAX))
				return false;
			const float origin[3] = { placement->world[3], placement->world[7], placement->world[11] };
			// The rows' distance comes from an approximate root.
			const float reach = a_poses.windReach * 1.01f;
			return Distance(a_poses.windEye, origin) > reach && Distance(a_poses.windEye, placement->bound) - placement->bound[3] > reach;
		}

		/** @brief Whether the wind's fade takes nothing from it for the tree of a_body. */
		bool InFullWind(const DrawnChanges& a_changes, const PoseRun& a_poses, const PoseCandidate& a_body)
		{
			const auto* placement = a_changes.Placement(a_body.key.skin->slot);
			if (!placement || !(placement->bound[3] >= 0.0f && placement->bound[3] < FLT_MAX))
				return false;
			const float origin[3] = { placement->world[3], placement->world[7], placement->world[11] };
			const float full = a_poses.windFadeStart * 0.99f;
			return Distance(a_poses.windEye, origin) < full && Distance(a_poses.windEye, placement->bound) + placement->bound[3] < full;
		}

		/** @brief Whether nothing advances the clock of the job's tree. Trees that are not tree forms have the wind's shading too, and it holds them bent. */
		bool ClockStands(const std::vector<std::uint32_t>& a_still, const DeformJob& a_job)
		{
			// The entry is the tree's slot plus one.
			const std::size_t row = 2 * (std::size_t(a_job.tree) - 1);
			return a_job.tree && row + 1 < a_still.size() && (a_still[row] == a_job.generation || a_still[row + 1] == a_job.generation);
		}

		/** @brief How far the nearest part of a_body can be from the eye. 0 while it is not known. */
		float NearestOf(const DrawnChanges& a_changes, const PoseRun& a_poses, const PoseCandidate& a_body)
		{
			const auto* placement = a_changes.Placement(a_body.key.skin->slot);
			if (!placement || !(placement->bound[3] >= 0.0f && placement->bound[3] < FLT_MAX))
				return 0.0f;
			return std::max(0.0f, Distance(a_poses.eye, placement->bound) - placement->bound[3]);
		}

		/** @brief Whether a_body's bones have to be blended around the eye where it is now. */
		bool EyeLeft(const DrawnChanges& a_changes, const PoseRun& a_poses, const PoseCandidate& a_body)
		{
			const float moved = Distance(a_body.pose->eye, a_poses.eye.data());
			const float error = a_body.pose->weightError.load(std::memory_order_relaxed);
			if (moved == 0.0f || error == 0.0f)
				return false;
			return error < 0.0f || moved * error > NearestOf(a_changes, a_poses, a_body) * kMostOff;
		}

		/** @brief Whether this run's pose of a_body may be another one than its positions have. */
		bool Changed(const DrawnChanges& a_changes, const PoseRun& a_poses, const PoseCandidate& a_body)
		{
			const auto& pose = *a_body.pose;
			const auto& skin = *a_body.key.skin;
			if (!pose.held)
				return true;
			if (a_poses.keepAll)
				return false;
			if (a_poses.poseAll || !Same(pose.key, a_body.key) || a_body.key.wind == PoseKey::kUnknown || (skin.streamCount && !a_body.key.stream))
				return true;
			if (a_body.key.wind == PoseKey::kShadingRow && a_changes.ShadingSince(skin.slot, pose.values))
				return true;
			if ((skin.boneRows || skin.lowers) && a_changes.PlacementSince(skin.slot, pose.values))
				return true;
			return skin.boneRows && (a_changes.PalettesSince(a_body.job.boneFirst, skin.boneRows, pose.values) || EyeLeft(a_changes, a_poses, a_body));
		}

		/** @brief How large a_body looks, times the runs since its pose was made. */
		float Urgency(const DrawnChanges& a_changes, const PoseRun& a_poses, const PoseCandidate& a_body)
		{
			const auto* placement = a_changes.Placement(a_body.key.skin->slot);
			const float radius = placement && placement->bound[3] >= 0.0f && placement->bound[3] < FLT_MAX ? placement->bound[3] : 0.0f;
			return (radius + 1.0f) / (NearestOf(a_changes, a_poses, a_body) + 1.0f) * static_cast<float>(a_poses.stamp - a_body.pose->posed);
		}

		/** @brief Adds the build or the refit of a_body's structure to the run, in the last wave or a new one. */
		void AppendBuild(PoseRun& a_poses, const PoseCandidate& a_body, bool a_update, std::uint64_t& a_scratch, std::uint32_t& a_wave)
		{
			const std::uint64_t bytes = a_update ? a_body.updateScratch : a_body.buildScratch;
			if (a_scratch + bytes > kScratchBytes) {
				++a_wave;
				a_scratch = 0;
			}
			const auto first = static_cast<std::uint32_t>(a_poses.geometries.size());
			AppendBodyParts(a_poses.geometries, *a_body.key.skin, a_body.positionsBuffer, a_body.positionsOffset);
			a_poses.builds.push_back({ a_body.structure, first, static_cast<std::uint32_t>(a_poses.geometries.size()) - first, a_scratch, bytes, a_wave, a_update });
			a_scratch += bytes;
			auto& pose = *a_body.pose;
			pose.refit = a_update;
			if (!a_update)
				pose.built = a_poses.stamp;
		}
	}

	void AppendJobs(std::vector<DeformJob>& a_out, const PoseCandidate& a_body)
	{
		for (const auto& vertices : a_body.key.skin->vertices) {
			auto& job = a_out.emplace_back(a_body.job);
			job.vertices = vertices.vertices;
			job.positions = a_body.positions + std::uint64_t(vertices.first) * PoseChoice::kPositionBytes;
			job.stride = vertices.stride;
			job.vertexCount = vertices.count;
			job.layout[0] = static_cast<std::uint32_t>(vertices.vertexDesc);
			job.layout[1] = static_cast<std::uint32_t>(vertices.vertexDesc >> 32);
		}
	}

	void AppendBodyParts(std::vector<rhi::RayTracingGeometryDesc>& a_out, const Skin& a_skin, rhi::ResourceHandle a_positions, std::uint64_t a_offset)
	{
		using namespace PoseChoice;
		for (const auto& part : a_skin.parts) {
			const auto& vertices = a_skin.vertices[part.vertices];
			auto& geometry = a_out.emplace_back();
			geometry.type = rhi::RayTracingGeometryType::Triangles;
			geometry.flags = rhi::RTGeometry_Opaque;
			auto& triangles = geometry.triangles;
			triangles.vertexBuffer = { a_positions, a_offset + std::uint64_t(vertices.first) * kPositionBytes, std::uint64_t(vertices.count) * kPositionBytes };
			triangles.vertexStride = kPositionBytes;
			triangles.vertexFormat = rhi::Format::R32G32B32_Float;
			triangles.vertexCount = vertices.count;
			triangles.indexBuffer = { part.range->Resource()->GetAPIResource().GetHandle(), part.range->Offset() + std::uint64_t(part.firstIndex) * 2, std::uint64_t(part.indexCount) * 2 };
			triangles.indexFormat = rhi::Format::R16_UInt;
			triangles.indexCount = part.indexCount;
		}
	}

	void ChoosePoses(const DrawnChanges& a_changes, const std::shared_ptr<const Run>& a_run, PoseRun& a_poses)
	{
		DCLF_ZONE("CS.DCLF.RayScene.ChoosePoses");
		using namespace PoseChoice;
		auto& census = a_poses.census;
		// A refit keeps the tree of the pose it was built in, which serves another pose worse. So each run builds one anew, in turn, until
		// none was refit since it was built.
		const PoseCandidate* oldest = nullptr;
		const auto still = TreeWind::StillListings();
		for (auto& body : a_poses.candidates) {
			auto& pose = *body.pose;
			// Dead trees have the wind's shading too, and no vertex that takes any of it.
			if (body.key.skin->sways && (pose.swayWeight.load(std::memory_order_relaxed) == 0.0f || (body.key.wind >= PoseKey::kCounts && PastWind(a_changes, a_poses, body)))) {
				body.key.wind = PoseKey::kRest;
				body.key.listing = 0;
			} else if (body.key.wind >= PoseKey::kCounts && still && ClockStands(*still, body.job))
				body.key.wind = InFullWind(a_changes, a_poses, body) ? PoseKey::kConstant : PoseKey::kFades | a_poses.windFades;
			// A run that is not recorded by now may still be let go. Posing the object again costs less than waiting to know.
			if (pose.run) {
				pose.held = pose.held && pose.run->recorded.load(std::memory_order_acquire);
				pose.run.reset();
			}
			if (body.proven && pose.refit && (!oldest || pose.built < oldest->pose->built))
				oldest = &body;
		}
		// Those with a pose wait when there are more than the run takes: the ones that look smallest and waited least. What waits grows more
		// urgent with every run, so none waits forever.
		std::vector<std::pair<float, std::uint32_t>> due;
		std::vector<std::uint8_t> late(a_poses.candidates.size()), changed(a_poses.candidates.size());
		std::uint64_t wanted = 0;
		for (std::uint32_t i = 0; i < a_poses.candidates.size(); ++i) {
			const auto& body = a_poses.candidates[i];
			changed[i] = !body.proven || Changed(a_changes, a_poses, body);
			if (!changed[i])
				continue;
			wanted += body.key.skin->indexCount / 3;
			due.emplace_back(FLT_MAX, i);
		}
		if (wanted > a_poses.mostTriangles) {
			for (auto& [urgency, i] : due)
				if (a_poses.candidates[i].proven)
					urgency = Urgency(a_changes, a_poses, a_poses.candidates[i]);
			std::sort(due.begin(), due.end(), [](const auto& a_left, const auto& a_right) { return a_left.first != a_right.first ? a_left.first > a_right.first : a_left.second < a_right.second; });
			std::uint64_t taken = 0;
			for (const auto& [urgency, i] : due) {
				taken += a_poses.candidates[i].key.skin->indexCount / 3;
				late[i] = a_poses.candidates[i].proven && taken > a_poses.mostTriangles && &due.front().second != &i;
			}
		}
		std::uint64_t scratch = 0;
		std::uint32_t wave = 0;
		for (std::uint32_t i = 0; i < a_poses.candidates.size(); ++i) {
			const auto& body = a_poses.candidates[i];
			auto& pose = *body.pose;
			const auto& skin = *body.key.skin;
			const std::uint32_t triangles = skin.indexCount / 3;
			const bool had = pose.held;
			const std::uint32_t age = a_poses.stamp - pose.posed;
			auto what = PoseVerdict::What::Still;
			if (changed[i])
				what = late[i] ? PoseVerdict::What::Late : had ? PoseVerdict::What::Posed :
				                                                 PoseVerdict::What::New;
			if (a_poses.checkRegion != ~0u && a_poses.verdicts.size() < kPoseCheckRows) {
				const auto row = static_cast<std::uint32_t>(a_poses.verdicts.size());
				a_poses.verdicts.push_back({ .what = what, .compared = pose.written && had, .slot = skin.slot, .triangles = triangles, .age = age, .bones = skin.boneRows, .sways = skin.sways, .lowers = skin.lowers, .face = skin.streamCount != 0, .distance = NearestOf(a_changes, a_poses, body) });
				if (pose.written && had) {
					const auto first = a_poses.comparisons.size();
					AppendJobs(a_poses.comparisons, body);
					for (auto i = first; i < a_poses.comparisons.size(); ++i) {
						a_poses.comparisons[i].results = a_poses.checkIndex;
						a_poses.comparisons[i].flags |= row << kDeformRowShift;
					}
				}
			}
			if (what == PoseVerdict::What::Late) {
				++census.late;
				census.oldest = std::max(census.oldest, age);
				continue;
			}
			if (what == PoseVerdict::What::Still) {
				++census.still;
				census.stillTriangles += triangles;
				if (&body == oldest) {
					AppendBuild(a_poses, body, false, scratch, wave);
					++census.rebuilt;
				}
				continue;
			}
			AppendJobs(a_poses.deforms, body);
			AppendBuild(a_poses, body, body.proven && &body != oldest, scratch, wave);
			pose.key = body.key;
			pose.values = a_changes.Upload();
			pose.eye = a_poses.eye;
			pose.run = a_run;
			pose.held = pose.written = true;
			pose.posed = a_poses.stamp;
			++census.posed;
			census.vertices += skin.vertexCount;
			census.triangles += triangles;
		}
		// The poses name the runs that make them, and a run must not name them in turn.
		a_poses.candidates.clear();
		a_poses.chosen.Open();
	}
}
