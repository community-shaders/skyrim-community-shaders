#pragma once

// The CPU-driven pipeline's cull: BuildDrawsCS's per-input decisions over a ViewBatch's lanes. A CullFrame holds the frame's CPU state
// they read. There is no HZB, so CPU mode has no occlusion. The frustum test is a sphere against world planes, which rejects at least
// what the shader's test of the sphere's AABB corners does, so the CPU never draws what the GPU would not.

#include "SceneRenderer/Render/Direct/Direct.h"
#include "SceneRenderer/Scene/Model/HeldVersion.h"
#include "SceneRenderer/Scene/Model/Records.h"
#include "SceneRenderer/Shading/LodFade.h"

#include <ORGModuleServices/RecordingPools.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>

namespace SceneRenderer
{
	struct BindlessPlacement;
	struct EntryRoots;
	struct SceneTables;
}

namespace SceneRenderer::Draws
{
	struct BuildDrawsLatch;
	struct SceneBuffers;
}

namespace SceneRenderer::Direct
{
	/** @brief A cull job's output memory for one frame slot, until Reset at the slot's retirement. One thread at a time. */
	using CullArena = org::services::BumpArena;

	/** @brief The portal-strict point lights' gates on the CPU. hold keeps the gate words alive. */
	struct StrictGates
	{
		std::span<const std::uint32_t> gates, objectGates;
		bool (*rejects)(const StrictGates& a_gates, std::uint32_t a_context, std::uint32_t a_object, const float a_centre[3], float a_radius) = nullptr;
		std::shared_ptr<const void> hold;
	};

	/** @brief Registered once at install. rejects is null when no portal-strict context is published. */
	using StrictGatesSource = StrictGates (*)(const Draws::SceneBuffers& a_scene, std::uint32_t a_frame);
	void SetStrictGatesSource(StrictGatesSource a_source);
	/** @brief Render thread. The caller holds them for its culls. */
	std::shared_ptr<const StrictGates> FrameStrictGates(const Draws::SceneBuffers& a_scene, std::uint32_t a_frame);

	/**
	 * @brief PortalPrograms.hlsli's PortalTest on the CPU, over many bounds of one program. a_rejected[a_lanes[k]] is set to 0 where the bound
	 * is in view, else 1.
	 */
	using PortalTestBatchFn = void (*)(std::span<const std::uint32_t> a_programs, std::uint32_t a_program, const float* a_x, const float* a_y, const float* a_z,
		const float* a_r, const std::uint16_t* a_lanes, std::uint32_t a_count, std::uint8_t* a_rejected);

	/** @brief A root slot's verdicts from the CPU fade stage. */
	enum RootWord : std::uint32_t
	{
		kRootListed = 1u << 0,               // a listed root of a seeded generation
		kRootFading = 1u << 1,               // not fully faded in, so shadow views drop its casters
		kRootFadedOutOfOcclusion = 1u << 2,  // the occlusion maps' kCullFadeOnVisible
		kRootServiced = 1u << 3,             // OnVisible decided on it: this frame's, or its seed's
		kRootDrawn = 1u << 4,                // ... and went on into the children
		kRootInView = 1u << 5,               // the root's own cull test passed
		kRootUpdated = 1u << 6,              // a verdict exists this frame
		kRootLodCopy = 1u << 7,              // crossing levels with int(blend * 31) > 0, so main views draw row L+1 less row L as the copy
		kRootLodShift = 8,                   // bits 8-9: the LOD level, min(+0x152 & 0xF, 3), 0 without state
	};

	inline constexpr std::uint32_t kNoPreviousStamp = ~0u;
	/**
	 * @brief Render owner, once per render whose main camera stamps, on either path. Records a_stamp and returns the stamp of the last
	 * render before it, which StampFrustum reads as "in view last frame", or kNoPreviousStamp. The game half shares the step counter, so
	 * that is often not a_stamp - 1. A path's words never hold the other path's stamps, so after a switch nothing was in view. The same stamp
	 * again gives the same answer.
	 */
	std::uint32_t MainStampBefore(std::uint32_t a_stamp);

	/** @brief The CPU state every cull of the frame reads. Published once a frame by the CPU fade stage, then immutable. */
	struct CullFrame
	{
		std::uint32_t sceneFrame = 0;
		std::uint32_t stamp = 0;  // sceneFrame's low 28 bits
		// The last render that stamped before this one (MainStampBefore).
		std::uint32_t previousStamp = kNoPreviousStamp;
		std::uint64_t frameValuesSeq = 0;
		std::shared_ptr<const ViewBatchSet> set;
		// The focus marks' frame for a set no frame values wrote yet: a live radius of -1 is then unknown, not a hidden row.
		bool spheresUnknown = false;
		// By object slot: the sampled sun entry sphere (row 7) and fade node (row 8).
		std::span<const std::array<float, 4>> sunEntry, fadeNode;
		// By root slot: the verdicts, the states the readers take, and each root's portal program.
		std::span<const std::uint32_t> rootWords;
		std::span<const FadeNodeState> rootStates;
		std::span<const std::uint32_t> rootGenerations;
		std::span<const std::uint32_t> rootPrograms;
		// The main camera's portal programs. Empty leaves the frustum alone.
		std::span<const std::uint32_t> programs;
		PortalTestBatchFn portalTestBatch = nullptr;  // null: no portal test
		// The main camera's, whichever view culls.
		std::array<float, 4> fadeEye{};
		std::array<float, 2> treeHeight{};
		// For the decals' distance fade (DecalLodFade).
		LodFadeFrame lodFade{};
		DecalFadeFrame decalFade{};
		// What the frame's visibility batch is judged against.
		HeldRetirement<"CPU cull frame (retirement)"> retirement;
		HeldTables<"CPU cull frame"> tables;
		std::shared_ptr<const EntryRoots> entryRoots;
		// False on an observer's frame, where the GPU's events report visibility.
		bool reportsVisibility = true;
		std::shared_ptr<const void> storage;  // owns every span above
		// Main camera batches still to cull, plus one for the publication. The last to finish diffs the verdicts.
		mutable std::atomic<std::uint32_t> pendingStamps{ 0 };
	};

	/** @brief Render thread. Arms the frame's CPU state, for which the CPU fade stage publishes the CullFrame. An observer only reads the fades. */
	void KickCpuFrameState(std::shared_ptr<const ViewBatchSet> a_set, bool a_observer = false);
	/** @brief A null set means not armed. */
	struct CpuFrameArm
	{
		std::shared_ptr<const ViewBatchSet> set;
		std::uint32_t sceneFrame = 0;
		bool observer = false;
	};
	CpuFrameArm TakeCpuFrameArm();
	/** @brief Render thread, at a world's end. The next armed frame reports every verdict again. */
	void RestartCpuVisibility();
	/** @brief Any thread. Whether the frame's root states come from the CPU stage. */
	bool CpuRootStatesFor(std::uint32_t a_sceneFrame);

	/** @brief Producer thread. Hands the frame's sampled rows to the CPU fade stage. */
	void OnFrameValuesSampled(std::uint64_t a_seq, std::span<const BindlessPlacement> a_rows);
	/** @brief The rows OnFrameValuesSampled was given for a_seq, empty for none. */
	std::span<const BindlessPlacement> SampledRows(std::uint64_t a_seq);
	/** @brief Producer thread. a_set's live spheres were written for frame values a_seq. */
	void NoteLiveSpheres(const ViewBatchSet& a_set, std::uint64_t a_seq);
	/** @brief Any thread. The frame values seq whose live spheres a_set last received, 0 if none. */
	std::uint64_t LiveSpheresSeq(const ViewBatchSet& a_set);

	/** @brief Producer thread. Publishes the frame's CullFrame and runs the continuations waiting for it. */
	void PublishCullFrame(std::shared_ptr<CullFrame> a_frame);

	/** @brief A CullFrame the frame's upload job will publish whatever happens (SettleCullFrame), so sites can queue draws that wait for it. */
	struct CullPromise
	{
		std::uint32_t sceneFrame = 0;
		std::shared_ptr<const ViewBatchSet> set;  // null for no promise
	};
	/** @brief Render thread, from the CPU stage's kick. The upload job being made will publish a_sceneFrame's CullFrame for a_set. */
	void OfferCullFrame(std::uint32_t a_sceneFrame, std::shared_ptr<const ViewBatchSet> a_set);
	/** @brief Render thread, once the upload job is certain to be queued. The offer, for the job to keep. */
	CullPromise TakeCullPromise();
	/** @brief Render thread. Whether a queued upload job publishes a_sceneFrame's CullFrame, or already has. */
	bool CullFramePromised(std::uint32_t a_sceneFrame);
	/**
	 * @brief Producer thread, on every way out of the upload job. Publishes a plain CullFrame when the CPU stage did not publish the
	 * promised one, so nothing waits forever. It culls less, except movers with an unknown radius.
	 */
	void SettleCullFrame(const CullPromise& a_promise);
	/**
	 * @brief A CullFrame without root words, states or portal programs: a LOD skin draws its last level. Uses the newest frame values that
	 * wrote a_set's live spheres, or marks the spheres unknown.
	 */
	std::shared_ptr<CullFrame> PlainCullFrame(std::shared_ptr<const ViewBatchSet> a_set);

	/** @brief Lets go of the newest frame when no CPU frame runs, since its tables hold back the scene's retirements. */
	void DropCullFrame();
	/** @brief Any thread. Runs a_then once a_sceneFrame's CullFrame or a later one is published. */
	void AfterCullFrame(std::uint32_t a_sceneFrame, std::function<void(const std::shared_ptr<const CullFrame>&)> a_then);
	/** @brief Any thread. The newest published CullFrame, or null. */
	std::shared_ptr<const CullFrame> LatestCullFrame();

	/** @brief Any pool thread. Culls a_batch into a_arena with the live spheres of a_parity. */
	CulledBatch& CullBatch(const ViewBatch& a_batch, std::uint32_t a_parity, const CullView& a_view, const CullFrame& a_frame, CullArena& a_arena);
	/** @brief Any pool thread, once after each CullBatch. True for the frame's last batch to stamp, whose thread then calls DiffVisibility. */
	bool LastStamps(const CullView& a_view, const CullFrame& a_frame);
	/** @brief Any thread. The first diff of a_sceneFrame or a later one reports every verdict again. A frame may end without a diff. */
	void RestartVisibilityReports(std::uint32_t a_sceneFrame);
	/** @brief Posts what changed in the frame's verdicts (kAccumulated). Reads every object, so a cull job calls it after handing on its draws. */
	void DiffVisibility(const CullFrame& a_frame);

	/** @brief A copy of a depth batch without its runs, with the object words of the colour view. */
	CulledBatch& ColourObjectWords(const CulledBatch& a_depth, const CullView& a_colour, const CullFrame& a_frame, CullArena& a_arena);

	// Views from the latches the GPU path writes at the same point.

	/** @brief a_viewIndex: a shadow or occlusion slot, or a view set's face. */
	CullView CullViewOfLatch(ViewType a_type, std::uint32_t a_viewIndex, const Draws::BuildDrawsLatch& a_latch);
	/** @brief A colour segment view. The caller holds the latched cascades and shadow volumes. */
	CullView ColourCullView(ViewType a_type, const Draws::BuildDrawsLatch& a_colourLatch, std::span<const Draws::GpuCascade> a_cascades,
		std::span<const Draws::GpuShadowVolume> a_volumes);
	/** @brief A shadow view. a_sunEntry is for a sun view. */
	CullView ShadowCullView(ViewType a_type, std::uint32_t a_slot, const Draws::BuildDrawsLatch& a_latch, std::span<const Draws::SunEntryProcess> a_sunEntry);
}
