#pragma once

// Which deformed objects a run poses (RayPoses.cpp), and the check of it (RayPoseCheck.cpp).
//
// A run poses an object whose pose is another one than its positions have, and only then refits its structure. What makes a pose is known
// once the frame's values are (FrameValues::AfterValues). At the depth epoch's commit their job may still run. So the commit makes the
// structures and lists the objects, and the choice comes later: on the values' job, or at the commit when that is done. The passes that
// pose and refit are recorded after it.

#include "Features/DrawcallLimitFix/Features/RayScene/RayStructures.h"
#include "SceneRenderer/Runtime/OnceGate.h"

#include <array>
#include <atomic>
#include <cfloat>
#include <cstdint>
#include <memory>
#include <vector>

namespace SceneRenderer
{
	class DrawnChanges;
}

namespace DCLF::Features::RayScene
{
	/** @brief The most triangles of the structures one run refits or builds. */
	inline constexpr std::uint32_t kBodyTriangles = 4'000'000;

	/** @brief What an object's positions are made from, but for the rows that DrawnChanges follows. Equal keys and unchanged rows give the same positions. */
	struct PoseKey
	{
		/** @brief Values of wind that are not a count of its changes (TreeWind::Wind::changes, or with kFades that of its fades). */
		static constexpr std::uint64_t kUnknown = 0, kRest = 1, kConstant = 2, kShadingRow = 3, kCounts = 4, kFades = 1ull << 63;

		std::shared_ptr<const Skin> skin;
		std::uint64_t stream = 0;        // the generation of its rows in the second vertex stream
		std::uint64_t wind = kRest;      // kUnknown: another one each time
		std::uint32_t listing = 0;       // of its tree
		std::uint32_t flags = 0;         // the jobs'
		std::array<float, 4> lowered{};  // LOD land's
	};

	/**
	 * @brief The pose an object's positions have. Only the choices read and write it, one after the other. It goes with the structure and
	 * the positions, so new ones have none.
	 */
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
		bool written = false;                // the positions were written at all
		std::uint32_t posed = 0, built = 0;  // the last runs that made it, and that built the structure anew
		bool refit = false;                  // the structure was refit since
	};

	/** @brief An object of a run, with all that its pose and its structure need. */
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
		float distance = FLT_MAX;
		bool proven = false;  // the GPU finished a build of the structure. Else this run builds it, whatever the pose is.
	};

	/** @brief An object's row of the check: what became of it in the run. */
	struct PoseVerdict
	{
		enum class What : std::uint8_t
		{
			New,  // its first pose, or a run that may not have happened made the last
			Posed,
			Still,
			Late  // it changed, and the run's limit was reached
		};
		What what = What::New;
		bool compared = false;  // the GPU compared what the positions had with this run's pose
		std::uint32_t slot = 0, triangles = 0;
		std::uint32_t age = 0;  // runs since its pose was made
		std::uint32_t bones = 0;
		bool sways = false, lowers = false, face = false;
		float distance = 0.0f;
	};

	/** @brief One run's poses: the candidates from the commit to the choice, and then the work. */
	struct PoseRun
	{
		std::vector<PoseCandidate> candidates;  // those whose structure has to be built, then the nearest
		std::array<float, 3> eye{};
		std::array<float, 3> windEye{};  // that the wind of the trees fades around, up to windReach
		float windReach = 0.0f, windFadeStart = 0.0f;
		std::uint64_t windFades = 0;  // the count for trees whose clocks stand
		std::uint32_t stamp = 0;
		bool poseAll = false, keepAll = false;  // tests': every object counts as changed, or as unchanged once it has a pose

		// The objects whose vertices' weights this run looks at, which needs no choice. ~0: no region of the readback, and none.
		std::uint32_t weightsRegion = ~0u;
		std::vector<DeformJob> weighings;
		std::vector<std::shared_ptr<BodyPose>> weighed;  // kWeightValues results each, in this order

		OnceGate chosen;                     // what follows is there
		std::vector<DeformJob> comparisons;  // of the check
		std::vector<DeformJob> deforms;
		std::vector<BodyBuild> builds;  // by wave
		std::vector<rhi::RayTracingGeometryDesc> geometries;
		BodyCensus census;

		// The check's. ~0: this run has none.
		std::uint32_t checkRegion = ~0u, checkIndex = 0;
		std::vector<PoseVerdict> verdicts;  // by the row of the results
	};

	/** @brief Appends a_body's jobs, one per vertex buffer. */
	void AppendJobs(std::vector<DeformJob>& a_out, const PoseCandidate& a_body);
	/** @brief The choice. a_run is the one a_poses is of. */
	void ChoosePoses(const DrawnChanges& a_changes, const std::shared_ptr<const Run>& a_run, PoseRun& a_poses);

	inline constexpr std::uint32_t kWeightObjects = 1024, kWeightValues = 2, kWeightRows = kWeightObjects * kWeightValues;  // weighed in a run
	inline constexpr std::uint32_t kWeightRegions = 8;                                                                      // runs that weigh objects, out at a time
	inline constexpr std::uint32_t kPoseCheckRows = 8192;                                                                   // objects compared in a run
	inline constexpr std::uint32_t kPoseCheckRegions = 64;                                                                  // checked runs out at a time
	/** @brief Render thread, in the commit, before the choice. Gives the run a place for the check's results when one was asked for. */
	void PreparePoseCheck(const Resources& a_resources, const std::shared_ptr<const Run>& a_run);
	/** @brief Render thread, likewise after the structures' commit found what the GPU is done with. Takes the results and judges them. */
	void FollowPoseCheck(const Resources& a_resources, std::uint32_t a_completed);
	/** @brief Render thread. Asks for a check of a_frames runs in which at most a_mostIdle percent of the posed triangles had not moved. */
	void AskPoseCheck(double a_mostIdle, std::uint32_t a_frames);
	bool PoseCheckAnswered();
	/** @brief The world's end. */
	void DropPoseCheck();
}
