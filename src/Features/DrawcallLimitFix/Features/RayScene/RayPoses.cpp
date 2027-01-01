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
	namespace PoseChoice
	{
		constexpr std::uint32_t kPositionBytes = 12;
		// Bones are blended around the eye. When weights do not sum to one, the vertex shifts by the error's share of its distance, as in the raster,
		// so the pose changes as the eye moves. It may be off by this share of the distance, a tenth of a pixel.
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

		/** @brief Null when the job's listing is not the slot's newest. */
		const TreeWind::ListedTree* TreeOf(const std::vector<TreeWind::ListedTree>* a_trees, const DeformJob& a_job)
		{
			// The entry is the tree's slot plus one.
			if (!a_trees || !a_job.tree || a_job.tree > a_trees->size())
				return nullptr;
			const auto& tree = (*a_trees)[a_job.tree - 1];
			return tree.generation == a_job.generation ? &tree : nullptr;
		}

		/** @brief What the wind rows' entry of a tree changes with. */
		std::uint64_t WindKeyOf(const PoseRun& a_poses, const TreeWind::ListedTree& a_tree, std::uint64_t a_counts)
		{
			// TreeWindCS takes the distance from an approximate root, which is less than this share off.
			constexpr float kRootError = 0.002f;
			const float distance = Distance(a_poses.windEye, a_tree.position.data());
			if (distance > a_poses.windReach * (1.0f + kRootError))
				return PoseKey::kRest;
			// Trees that are not tree forms have the wind's shading too, and it holds them bent.
			if (!a_tree.clockStands)
				return a_counts;
			return distance < a_poses.windFadeStart * (1.0f - kRootError) ? PoseKey::kConstant : PoseKey::kFades | a_poses.windFades;
		}

		/** @brief The nearest a_body can be to the eye. 0 while it is not known. */
		float NearestOf(const DrawnChanges& a_changes, const PoseRun& a_poses, const PoseCandidate& a_body)
		{
			const auto* placement = a_changes.Placement(a_body.key.skin->slot);
			if (!placement || !(placement->bound[3] >= 0.0f && placement->bound[3] < FLT_MAX))
				return 0.0f;
			return std::max(0.0f, Distance(a_poses.eye, placement->bound) - placement->bound[3]);
		}

		bool EyeLeft(const DrawnChanges& a_changes, const PoseRun& a_poses, const PoseCandidate& a_body)
		{
			const float moved = Distance(a_body.pose->eye, a_poses.eye.data());
			const float error = a_body.pose->weightError.load(std::memory_order_relaxed);
			if (moved == 0.0f || error == 0.0f)
				return false;
			return error < 0.0f || moved * error > NearestOf(a_changes, a_poses, a_body) * kMostOff;
		}

		bool Changed(const DrawnChanges& a_changes, const PoseRun& a_poses, const PoseCandidate& a_body)
		{
			const auto& pose = *a_body.pose;
			const auto& skin = *a_body.key.skin;
			if (!pose.held)
				return true;
			if (!Same(pose.key, a_body.key) || a_body.key.wind == PoseKey::kUnknown || (skin.streamCount && !a_body.key.stream))
				return true;
			if (a_body.key.wind == PoseKey::kShadingRow && a_changes.ShadingSince(skin.slot, pose.values))
				return true;
			if ((skin.boneRows || skin.lowers) && a_changes.PlacementSince(skin.slot, pose.values))
				return true;
			return skin.boneRows && (a_changes.PalettesSince(a_body.job.boneFirst, skin.boneRows, pose.values) || EyeLeft(a_changes, a_poses, a_body));
		}

		/** @brief Adds the job to the last wave or a new one. */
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
		// A refit keeps the tree of the pose it was built in, which serves another pose worse. So each run builds one refitted structure anew.
		const PoseCandidate* oldest = nullptr;
		const auto trees = TreeWind::ListedTrees();
		for (auto& body : a_poses.candidates) {
			auto& pose = *body.pose;
			// Dead trees have the wind's shading, but no vertex that takes any of it.
			if (body.key.skin->sways && pose.swayWeight.load(std::memory_order_relaxed) == 0.0f)
				body.key.wind = PoseKey::kRest;
			else if (body.key.wind >= PoseKey::kCounts)
				if (const auto* tree = TreeOf(trees.get(), body.job))
					body.key.wind = WindKeyOf(a_poses, *tree, body.key.wind);
			if (body.key.wind == PoseKey::kRest)
				body.key.listing = 0;
			// A run that is not recorded by now may still be let go. Posing the object again costs less than waiting to know.
			if (pose.run) {
				pose.held = pose.held && pose.run->recorded.load(std::memory_order_acquire);
				pose.run.reset();
			}
			if (body.proven && pose.refit && (!oldest || pose.built < oldest->pose->built))
				oldest = &body;
		}
		std::uint64_t scratch = 0;
		std::uint32_t wave = 0;
		for (const auto& body : a_poses.candidates) {
			auto& pose = *body.pose;
			if (body.proven && !Changed(a_changes, a_poses, body)) {
				if (&body == oldest)
					AppendBuild(a_poses, body, false, scratch, wave);
				continue;
			}
			AppendJobs(a_poses.deforms, body);
			AppendBuild(a_poses, body, body.proven && &body != oldest, scratch, wave);
			pose.key = body.key;
			pose.values = a_changes.Upload();
			pose.eye = a_poses.eye;
			pose.run = a_run;
			pose.held = true;
			pose.posed = a_poses.stamp;
		}
		// The poses name the runs that make them, so a run must not name them.
		a_poses.candidates.clear();
		a_poses.chosen.Open();
	}
}
