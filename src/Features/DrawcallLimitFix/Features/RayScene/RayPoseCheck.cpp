// The pose check: in every run it was asked for, the GPU makes the pose of every deformed object that had one, and compares it with the
// positions the object has, before the run poses any. An object the run leaves alone must have that pose already. An object the run poses
// must not have had it.

// Main/Resources.h first, because volk must precede every Vulkan header.
#include "SceneRenderer/Render/Main/Resources.h"

#include "Features/DrawcallLimitFix/Features/RayScene/RayPoses.h"

#include <Render/RunReadback.h>
#include <Resources/Buffers/Buffer.h>

#include <algorithm>
#include <array>
#include <bit>
#include <deque>
#include <optional>
#include <string>

namespace DCLF::Features::RayScene
{
	// A name of its own, because a unity build puts other files' anonymous namespaces beside this one.
	namespace PoseCheck
	{
		// How far a vertex of an object that is left alone may be from its pose: the rounding of world coordinates, and as much of the
		// distance as the choice lets the eye's way make (RayPoses.cpp).
		constexpr float kMostOff = 0.05f, kMostOffByDistance = 1.2e-4f;

		float Allowed(const PoseVerdict& a_row) { return kMostOff + kMostOffByDistance * a_row.distance; }
		// An object or two that were posed in the run before the game stopped are no share of nothing.
		constexpr double kIdleTriangles = 1000.0;

		enum Kind : std::uint32_t
		{
			kSkin,
			kFace,
			kTree,
			kSkinnedTree,
			kLand,
			kKinds
		};
		constexpr std::array<const char*, kKinds> kKindNames{ "skins", "faces", "rigid trees", "skinned trees", "LOD land" };
		Kind KindOf(const PoseVerdict& a_row) { return a_row.lowers ? kLand : a_row.sways ? (a_row.bones ? kSkinnedTree : kTree) :
		                                                                  a_row.face      ? kFace :
		                                                                                    kSkin; }

		struct Sum
		{
			std::uint64_t objects = 0, triangles = 0;
			float most = 0.0f;  // the farthest any vertex was from the pose, for what it may be
			std::uint32_t slot = 0, run = 0, age = 0;
			float distance = 0.0f;
			void Add(const PoseVerdict& a_row, float a_off, std::uint32_t a_run)
			{
				++objects;
				triangles += a_row.triangles;
				if (a_off * Allowed({ .distance = distance }) > most * Allowed(a_row)) {
					most = a_off;
					slot = a_row.slot;
					run = a_run;
					age = a_row.age;
					distance = a_row.distance;
				}
			}
		};

		// Render thread.
		struct Ask
		{
			double mostIdle = 0.0;
			std::uint32_t frames = 0, left = 0;  // left: runs that still get one
			std::deque<std::shared_ptr<const Run>> out;
			std::uint32_t judged = 0, dropped = 0;
			std::array<Sum, kKinds> still, moved, idle, late;  // idle: posed, and not moved
			std::uint64_t off = 0;                             // objects left alone that had another pose, summed over the runs
			std::uint64_t first = 0;                           // that had no pose to compare
			std::uint32_t mostLate = 0, oldest = 0;
		};
		std::optional<Ask> ask;

		void Take(const Resources& a_resources, const Run& a_run)
		{
			const auto& poses = *a_run.poses;
			std::vector<float> off(kPoseCheckRows);
			a_resources.poseCheckReadback->ReadRegion(poses.checkRegion, [&](const std::byte* a_bytes) { std::memcpy(off.data(), a_bytes, off.size() * sizeof(float)); });
			++ask->judged;
			ask->mostLate = std::max(ask->mostLate, poses.census.late);
			ask->oldest = std::max(ask->oldest, poses.census.oldest);
			for (std::size_t i = 0; i < poses.verdicts.size(); ++i) {
				const auto& row = poses.verdicts[i];
				if (!row.compared) {
					++ask->first;
					continue;
				}
				const auto kind = KindOf(row);
				switch (row.what) {
				case PoseVerdict::What::Still:
					ask->still[kind].Add(row, off[i], a_run.stamp);
					ask->off += off[i] > Allowed(row) ? 1 : 0;
					break;
				case PoseVerdict::What::Late:
					ask->late[kind].Add(row, off[i], a_run.stamp);
					break;
				default:
					(off[i] == 0.0f ? ask->idle : ask->moved)[kind].Add(row, off[i], a_run.stamp);
				}
			}
		}

		void Judge()
		{
			std::string failed;
			const auto need = [&](bool a_holds, std::string_view a_what) {
				if (!a_holds)
					failed += fmt::format("{}{}", failed.empty() ? "; failed: " : ", ", a_what);
			};
			std::uint64_t still = 0, moved = 0, idle = 0;
			const double runs = std::max(ask->judged, 1u);
			for (std::uint32_t kind = 0; kind < kKinds; ++kind) {
				still += ask->still[kind].triangles;
				moved += ask->moved[kind].triangles;
				idle += ask->idle[kind].triangles;
				std::string line;
				const auto add = [&](const Sum& a_sum, const char* a_what) {
					if (a_sum.objects)
						line += fmt::format("; {}: {:.0f} of {:.0f} triangles, at most {:.4f} off (slot {} at {:.0f}, run {}, a pose {} runs old)", a_what, a_sum.objects / runs, a_sum.triangles / runs, a_sum.most, a_sum.slot, a_sum.distance, a_sum.run, a_sum.age);
				};
				add(ask->still[kind], "left alone");
				add(ask->moved[kind], "posed");
				add(ask->idle[kind], "posed for nothing");
				add(ask->late[kind], "late");
				if (!line.empty())
					logger::info("[RayScene] poses: {} by run{}", kKindNames[kind], line);
			}
			const double idleShare = moved + idle ? 100.0 * static_cast<double>(idle) / static_cast<double>(moved + idle) : 0.0;
			need(ask->judged && !ask->dropped, "runs without an answer");
			need(still != 0, "nothing was left alone");
			need(!ask->off, "a changed object was left out");
			need(idleShare <= ask->mostIdle || idle / runs < kIdleTriangles, "still objects were posed");
			const auto line = fmt::format("[RayScene] VERIFY {} poses: {} runs; triangles by run: {:.0f} posed, {:.0f} left alone, {:.0f} posed for nothing ({:.2f}% of the posed, at most {:.2f}%); {} times an object that was left alone had another pose; {:.1f} first poses a run; at most {} late in a run, the oldest pose {} runs old{}",
				failed.empty() ? "PASS" : "FAIL", ask->judged, (moved + idle) / runs, still / runs, idle / runs, idleShare, ask->mostIdle, ask->off, ask->first / runs, ask->mostLate, ask->oldest, failed);
			if (failed.empty())
				logger::info("{}", line);
			else
				logger::error("{}", line);
		}
	}

	void PreparePoseCheck(const Resources& a_resources, const std::shared_ptr<const Run>& a_run)
	{
		using namespace PoseCheck;
		if (!ask || !ask->left || !a_run->poses || !a_resources.poseCheck)
			return;
		std::uint32_t region = 0;
		while (std::ranges::any_of(ask->out, [&](const auto& a_out) { return a_out->poses->checkRegion == region; }))
			++region;
		if (region >= kPoseCheckRegions)
			return;
		--ask->left;
		a_run->poses->checkRegion = region;
		a_run->poses->checkIndex = a_resources.poseCheck->GetUAVShaderVisibleInfo(0).slot.index;
		ask->out.push_back(a_run);
	}

	void FollowPoseCheck(const Resources& a_resources, std::uint32_t a_completed)
	{
		using namespace PoseCheck;
		if (!ask)
			return;
		while (!ask->out.empty()) {
			const auto& run = *ask->out.front();
			if (run.dropped.load(std::memory_order_acquire))
				++ask->dropped;
			else if (run.recorded.load(std::memory_order_acquire) && a_completed >= run.stamp)
				Take(a_resources, run);
			else
				return;
			ask->out.pop_front();
		}
		if (ask->left)
			return;
		Judge();
		ask.reset();
	}

	void AskPoseCheck(double a_mostIdle, std::uint32_t a_frames)
	{
		PoseCheck::ask.emplace();
		PoseCheck::ask->mostIdle = a_mostIdle;
		PoseCheck::ask->frames = PoseCheck::ask->left = a_frames;
	}

	bool PoseCheckAnswered() { return !PoseCheck::ask; }

	void DropPoseCheck()
	{
		if (std::exchange(PoseCheck::ask, std::nullopt))
			logger::error("[RayScene] VERIFY FAIL poses: the world ended");
	}
}
