#pragma once

// Which deformed objects a run poses: those whose pose differs from their positions. That is known only once the frame's values are
// (FrameValues::AfterValues), so the depth commit lists the objects and the choice comes later. The passes that pose and refit are
// recorded after it.

#include "Features/DrawcallLimitFix/Features/RayScene/RayScene.h"
#include "Features/DrawcallLimitFix/Features/RayScene/RayStructures.h"

#include <ORGModuleServices/Async/OnceGate.h>
#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <vector>

namespace SceneRenderer
{
	class DrawnChanges;
}

namespace DCLF::Features::RayScene
{
	/** @brief What an object's positions are made from, besides the rows DrawnChanges follows. */
	struct PoseKey
	{
		/** @brief Values of wind that are not a count of its changes. */
		static constexpr std::uint64_t kUnknown = 0, kRest = 1, kConstant = 2, kShadingRow = 3, kCounts = 4, kFades = 1ull << 63;

		std::shared_ptr<const Skin> skin;
		std::uint64_t stream = 0;        // the generation of its rows in the second vertex stream
		std::uint64_t wind = kRest;      // kUnknown: another one each time
		std::uint32_t listing = 0;       // of its tree
		std::uint32_t flags = 0;         // the jobs'
		std::array<float, 4> lowered{};  // LOD land's
	};

	/** @brief The pose an object's positions have. Only the choices touch it, one after the other. New positions have none. */
	struct BodyPose
	{
		// What a run found out about the object's vertices (PoseRun::weighings). Below 0 until then.
		std::atomic<float> weightError{ -1.0f };  // how far any vertex's bone weights are from summing to one
		std::atomic<float> swayWeight{ -1.0f };   // the most of the wind any vertex takes

		PoseKey key;
		std::uint64_t values = 0;            // the upload whose rows it was made from
		std::array<float, 3> eye{};          // the bones were blended around
		std::shared_ptr<const Run> run;      // the run that makes it, until that was recorded. A run that is let go makes none.
		bool held = false;                   // the positions have it, once run was recorded
		std::uint32_t posed = 0, built = 0;  // the last runs that made it, and that built the structure anew
		bool refit = false;                  // the structure was refit since
	};

	struct PoseCandidate
	{
		std::shared_ptr<BodyPose> pose;
		PoseKey key;
		DeformJob job;  // but for what differs by vertex buffer
		rhi::AccelerationStructureHandle structure;
		RenderGraph::BufferRef positions;
		rhi::ResourceHandle positionsBuffer;
		std::uint64_t positionsOffset = 0;
		std::uint64_t buildScratch = 0, updateScratch = 0;
		bool proven = false;  // the GPU finished a build of the structure. Else this run builds it, whatever the pose is.
	};

	struct PoseRun
	{
		std::vector<PoseCandidate> candidates;  // those whose structure has to be built come first
		std::array<float, 3> eye{};
		std::array<float, 3> windEye{};  // that the wind of the trees fades around, up to windReach
		float windReach = 0.0f, windFadeStart = 0.0f;
		std::uint64_t windFades = 0;  // the count for trees whose clocks stand
		std::uint32_t stamp = 0;

		// The objects whose vertices' weights this run looks at, which needs no choice. ~0: no region of the readback, and none.
		std::uint32_t weightsRegion = ~0u;
		std::vector<DeformJob> weighings;
		// kWeightValues results each, in this order. Weak: a pose names the run that makes it, which can be this one.
		std::vector<std::weak_ptr<BodyPose>> weighed;

		org::async::OnceGate chosen;  // what follows is there
		std::vector<DeformJob> deforms;
		std::vector<BodyBuild> builds;  // by wave
		std::vector<rhi::RayTracingGeometryDesc> geometries;
	};

	/** @brief One job per vertex buffer. */
	void AppendJobs(std::vector<DeformJob>& a_out, const PoseCandidate& a_body);
	/** @brief a_run is the one a_poses is of. */
	void ChoosePoses(const DrawnChanges& a_changes, const std::shared_ptr<const Run>& a_run, PoseRun& a_poses);

	inline constexpr std::uint32_t kWeightObjects = 1024, kWeightValues = 2, kWeightRows = kWeightObjects * kWeightValues;  // weighed in a run
	inline constexpr std::uint32_t kWeightRegions = 8;                                                                      // runs that weigh objects, out at a time
}
