#pragma once

// The ray scene on the render thread: the memory of its acceleration structures, what each depth commit builds, and what the passes of
// that commit's run record. Nothing here waits: a run's results are read once the GPU is done with the run.

#include "Features/DrawcallLimitFix/Features/RayScene/RayGrass.h"
#include "Features/DrawcallLimitFix/Features/RayScene/RayRegistry.h"
#include "Features/DrawcallLimitFix/Features/RayScene/RayTreeLod.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "RenderGraph/BufferRef.h"
#include "SceneRenderer/Api/SceneResources.h"
#include "SceneRenderer/Render/Payload/Versioned.h"

#include <Render/OwnedDescriptorBinding.h>
#include <Render/RunReadback.h>
#include <Render/RunSlots.h>
#include <Resources/Buffers/Buffer.h>
#include <rhi.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace SceneRenderer::Api
{
	class CommitContext;
}

namespace SceneRenderer::Draws
{
	struct SceneBuffers;
}

namespace DCLF::Features::RayScene
{
	/** @brief RayScene::Frame, as the shaders read it (Common/RayScene.hlsli). RayInstancesCS.hlsl writes it with the instances. */
	struct FrameRow
	{
		float anchor[3] = {};           // the world position the instances are relative to
		std::uint32_t objectCount = 0;  // instances [0, objectCount) are object slots
		std::uint32_t stamp = 0;        // the run's
		std::uint32_t activeInstances = 0;
		std::uint32_t missingInstances = 0;  // shown, and without a structure
		std::uint32_t waitingInstances = 0;  // shown cutouts whose texture is not loaded
		std::uint32_t topIndex = 0;          // the top level structure's descriptor
		std::uint32_t objectsIndex = 0;      // the ObjectRows' descriptor
		std::uint32_t movingInstances = 0;   // placed elsewhere than a frame ago
		std::uint32_t rangesIndex = 0;       // RayScene::Ranges' descriptor
		std::uint32_t partsIndex = 0;        // RayScene::Parts'
		std::uint32_t treeLods = 0;          // of activeInstances
		std::uint32_t pad[2] = {};
		std::uint32_t surfacesActive[8] = {};  // of activeInstances and missingInstances, by Surface
		std::uint32_t surfacesMissing[8] = {};
	};
	static_assert(sizeof(FrameRow) == 128 && static_cast<std::size_t>(Surface::Count) <= 8);

	/** @brief An object slot's row for the shaders that trace: RaySceneObject in Common/RayScene.hlsli. Only the GPU writes it. */
	struct ObjectRow
	{
		RenderGraph::BufferRef vertices, indices;
		std::uint32_t layout = 0, flags = 0;
		std::uint32_t texture = 0, sampler = 0;
		float texcoord[4] = {};
		float alphaRef = 0.0f;
		std::uint32_t geometry = 0, material = 0;
		std::uint32_t ranges = 0;  // MeshRow::ranges
		float opacity = 0.0f;
		std::uint32_t normal = 0, normalSampler = 0;
		std::uint32_t shading = 0;  // SlotRow::shading
		RenderGraph::BufferRef materialRow;
		std::uint32_t emit[2] = {};  // four halves
	};
	static_assert(sizeof(ObjectRow) == 96);

	inline constexpr std::uint32_t kRegions = 8;            // batches out at a time
	inline constexpr std::uint32_t kMaxBuilds = 512;        // of one batch
	inline constexpr std::uint32_t kMaxCompactions = 1024;  // of one batch
	inline constexpr std::uint32_t kBatchTriangles = 400'000;
	inline constexpr std::uint64_t kScratchBytes = 32ull << 20;
	inline constexpr std::uint32_t kAddressBytes = 8;
	inline constexpr std::uint32_t kSizeBytes = 8;
	inline constexpr std::uint32_t kMaxBatchRanges = kMaxGeometryRanges;                              // of a batch's builds with several
	inline constexpr std::uint32_t kUploadRangesAt = (kMaxBuilds + kMaxCompactions) * kAddressBytes;  // their first indices, after the addresses
	inline constexpr std::uint32_t kUploadRegionBytes = kUploadRangesAt + kMaxBatchRanges * 4;
	inline constexpr std::uint32_t kReadbackBytes = sizeof(FrameRow) + kMaxBuilds * kSizeBytes;

	/** @brief One acceleration structure build as a pass records it. */
	struct BuildRecord
	{
		rhi::AccelerationStructureHandle structure;
		std::uint32_t firstGeometry = 0, geometryCount = 0;  // in Run::geometries: a geometry per range
		std::uint64_t scratchOffset = 0, scratchBytes = 0;
	};
	struct CompactionRecord
	{
		rhi::AccelerationStructureHandle from, to;
	};

	/** @brief One dispatch that writes the positions of a deformed object's vertex buffer: RayDeformCS.hlsl's constants. */
	struct DeformJob
	{
		RenderGraph::BufferRef vertices;
		RenderGraph::BufferRef stream;     // the object's rows in the second vertex stream, or null
		RenderGraph::BufferRef positions;  // where they go
		std::uint32_t layout[2] = {};      // BSGraphics::VertexDesc
		std::uint32_t stride = 0, vertexCount = 0;
		std::uint32_t palettes = 0, boneFirst = 0, boneRows = 0;
		std::uint32_t placements = 0, slot = 0;
		std::uint32_t wind = 0;     // the trees' wind rows' descriptor. 0: nothing sways it.
		float eye[3] = {};          // the drawing camera's, which the vertex stages blend bones around
		std::uint32_t shading = 0;  // the shading rows' descriptor, for a tree without wind of its own yet
		std::uint32_t tree = 0;     // its wind's entry in the rows, and the listing that must be there
		std::uint32_t generation = 0;
		std::uint32_t flags = 0;  // kDeform*
		std::uint32_t results = 0;  // the pose check's results, or those of the weighing. 0: the job writes the positions.
		float lowered[4] = {};  // LOD land: the loaded cells' centre and half extents
	};
	static_assert(sizeof(DeformJob) == 112);
	inline constexpr std::uint32_t kDeformLowers = 1u << 0;
	inline constexpr std::uint32_t kDeformOtherWind = 1u << 1;  // a test's: the wind of another moment
	inline constexpr std::uint32_t kDeformClear = 1u << 2;      // with results: sets the rows [0, vertexCount) to 0
	inline constexpr std::uint32_t kDeformWeigh = 1u << 3;      // likewise: finds what PoseRun::weighings are for
	inline constexpr std::uint32_t kDeformRowShift = 8;         // the object's row in the results
	/** @brief The build or the refit of a deformed object's structure, or the build of a mesh set's. Those of one wave share the scratch memory. */
	struct BodyBuild
	{
		rhi::AccelerationStructureHandle structure;
		std::uint32_t firstGeometry = 0, geometryCount = 0;  // in the geometries beside it
		std::uint64_t scratchOffset = 0, scratchBytes = 0;
		std::uint32_t wave = 0;
		bool update = false;
	};

	/** @brief A copy of a geometry's first indices into RayScene::Ranges, in 32-bit words. */
	struct RangeRecord
	{
		std::uint32_t from = 0, to = 0, count = 0;  // from: in the upload region's ranges
	};

	struct PoseRun;

	/** @brief What one run of the depth epoch does. Its handles stay valid until the run's execution retires. */
	struct Run
	{
		std::uint32_t stamp = 0;
		std::uint32_t objectCount = 0;
		std::uint32_t placementsIndex = 0;
		std::array<float, 3> anchor{}, instanceAnchor{};
		rhi::AccelerationStructureHandle top;
		std::uint32_t topIndex = 0;      // its descriptor
		std::uint32_t objectsIndex = 0;  // the ObjectRows' descriptor
		std::uint32_t shadingIndex = 0;  // the shading rows' descriptor
		std::uint64_t topScratchBytes = 0;
		RenderGraph::BufferRef materialRows, animatedRows;  // the installed material rows, and the frame's copy of the animated ones
		std::uint32_t animatedCount = 0;
		std::uint32_t testFlags = 0;                            // kTest*, as RayInstancesCS.hlsl has them
		std::uint32_t fadeRootsIndex = 0, fadeStatesIndex = 0, fadeSeedsIndex = 0;  // the roots' rows, their states as the last frame left them, and what decides new ones. 0: none.
		std::array<float, 4> fadeEye{};                         // the camera fades are measured from, and its LOD factor

		std::uint32_t region = ~0u;  // the batch's readback and upload region, or ~0 without a batch
		std::vector<CompactionRecord> compactions;
		std::vector<BuildRecord> builds;
		std::vector<rhi::RayTracingGeometryDesc> geometries;  // of the builds
		std::vector<RangeRecord> ranges;
		std::shared_ptr<PoseRun> poses;  // of the deformed objects. Null when there are none.
		std::vector<BodyBuild> meshes;   // of the mesh sets, by wave
		std::vector<rhi::RayTracingGeometryDesc> meshGeometries;
		GrassRun grass;
		TreeLodRun treeLod;
		std::vector<std::uint32_t> addressIndices;  // the geometry each of the upload region's addresses is for

		mutable std::atomic<bool> recorded{ false };  // the top level build was recorded, so the run's work is submitted whole
		mutable std::atomic<bool> dropped{ false };   // the run was let go without it
	};

	/** @brief The deformed objects' census. */
	struct BodyCensus
	{
		std::uint32_t objects = 0;
		std::uint32_t posed = 0;                    // that the last run posed anew
		std::uint32_t still = 0;                    // that had their pose already
		std::uint32_t late = 0;                     // that keep an older pose, because the run's limit was reached
		std::uint32_t oldest = 0;                   // the age of the oldest of those poses, in runs
		std::uint32_t rebuilt = 0;                  // still ones whose structure was built anew
		std::uint32_t noRoom = 0;                   // that have no structure
		std::uint32_t proven = 0;                   // whose first build the GPU finished
		std::uint32_t resting = 0;                  // trees the wind does not reach, which have no structure of their own
		std::uint32_t swaying = 0;                  // trees that have one because of the wind
		std::uint64_t vertices = 0, triangles = 0;  // of the posed ones
		std::uint64_t stillTriangles = 0;
		std::uint64_t structureBytes = 0, positionBytes = 0, pageBytes = 0;
	};

	/** @brief a_planned, as Bodies::TakeCensus has it at a_run's commit, with what the choice of the run's poses found, once it was made. */
	BodyCensus WithPoses(const BodyCensus& a_planned, const Run& a_run);

	/** @brief The agreement pass's work in one colour epoch, over the run of the same frame's depth epoch. */
	struct Check
	{
		std::uint32_t stamp = 0;            // the run's
		std::uint32_t region = 0;           // of the readback
		Surface surface = Surface::Solid;   // the one asked for besides
		float depthRange = 1.0f;            // the largest depth of the camera's viewport
		std::shared_ptr<const Run> run;     // whose deformed objects the check reports
		BodyCensus bodies;                  // likewise, but for what the choice of the poses adds (WithPoses)
		std::uint32_t placementsIndex = 0;  // the run's
		std::array<float, 16> clipToEye{};  // of the depth pass's camera, by rows
		std::array<float, 3> eye{};         // relative to the run's anchor
		std::array<float, 2> ratio{ 1.0f, 1.0f };
		mutable std::atomic<bool> recorded{ false };  // its readback was recorded
		mutable std::atomic<bool> ended{ false };     // the GPU is done with the epoch, or it was let go
	};

	/** @brief The GPU resources, made once with the scene's. */
	struct Resources
	{
		rhi::Device device;
		std::uint64_t scratchAlignment = 256;
		Draws::Versioned rows;                       // SlotRow per object slot
		Draws::Versioned objects;                    // ObjectRow per object slot
		Draws::Versioned instances;                  // rhi::PackedRayTracingInstanceDesc per object slot
		Draws::Versioned top;                        // the top level structure's storage, for as many instances
		Draws::Versioned topScratch;                 // its build's. AMD's D3D12 driver wants nearly as much as the structure
		std::shared_ptr<org::Buffer> addresses;      // uint2 per geometry: its structure's address, or 0
		std::shared_ptr<org::Buffer> meshes;         // MeshRow per geometry
		std::shared_ptr<org::Buffer> ranges;         // the first index of each range of the geometries that have several
		std::shared_ptr<org::Buffer> parts;          // PartRow per partition of the deformed objects
		std::shared_ptr<org::Buffer> scratch;        // the bottom level builds'
		std::shared_ptr<org::Buffer> buildPage;      // where structures are built, until they are compacted
		std::shared_ptr<org::Buffer> sizes;          // the compacted sizes a batch's builds report
		std::shared_ptr<org::Buffer> grassMeshes;    // MeshSetRow per grass mesh slot. Null without grass, like the next.
		std::shared_ptr<org::Buffer> grassRings;     // what the grass pass counts
		std::shared_ptr<org::Buffer> treeLodMeshes;  // MeshSetRow per tree LOD mesh slot
		std::shared_ptr<org::Resource> frame;        // FrameRow. The published twin's (Access)
		std::shared_ptr<org::Buffer> addressUpload;  // host memory, a region per batch
		std::shared_ptr<org::RunReadback> readback;  // a region per batch: FrameRow, then the sizes
		std::shared_ptr<org::Buffer> agreement;      // the agreement pass's results. Null without the checks.
		std::shared_ptr<org::RunReadback> agreementReadback;
		std::shared_ptr<org::Buffer> weights;        // what the runs' weighings found (PoseRun::weighings)
		std::shared_ptr<org::RunReadback> weightsReadback;
		std::shared_ptr<org::Buffer> poseCheck;      // the pose check's results, a float per object. Null without the checks.
		std::shared_ptr<org::RunReadback> poseCheckReadback;
		org::RunSlots<Run> runs;
		org::RunSlots<Check> checks;
	};

	/** @brief The rays through the 8x8 tiles' centres in the last agreement run, and how many hit. Render thread. */
	struct TileHits
	{
		std::uint32_t rays = 0, hits = 0;
	};
	TileHits LastTileHits();

	/** @brief Install. The buffers and the commit hook. */
	void RegisterStructures(Api::InstallContext& a_context);
	/** @brief The resources of a_scene, or null when the ray scene is unavailable. */
	std::shared_ptr<const Resources> ResourcesOf(const Draws::SceneBuffers& a_scene);
	/** @brief Install. The build, instance, top level and readback passes. */
	void RegisterPasses(Api::InstallContext& a_context);

	/** @brief Likewise, of a deformed object's. */
	rhi::AccelerationStructureBuildInputs BodyInputs(rhi::Span<rhi::RayTracingGeometryDesc> a_geometries);
	/** @brief The build inputs of a bottom level structure over a_geometries. */
	rhi::AccelerationStructureBuildInputs BottomInputs(rhi::Span<rhi::RayTracingGeometryDesc> a_geometries);
	/** @brief Appends the triangles of each of a_ranges. */
	void AppendTriangles(std::vector<rhi::RayTracingGeometryDesc>& a_out, const GeometryKey& a_key, const std::vector<IndexRange>& a_ranges, const GeometryInputs& a_inputs);
	/** @brief Of the top level structure over a_count instances in a_instances. */
	rhi::AccelerationStructureBuildInputs TopInputs(rhi::RayTracingGeometryDesc& a_geometry, rhi::ResourceHandle a_instances, std::uint32_t a_count);

	/** @brief Appends a geometry per partition of a_skin, over its positions at a_offset of a_positions. */
	void AppendBodyParts(std::vector<rhi::RayTracingGeometryDesc>& a_out, const Skin& a_skin, rhi::ResourceHandle a_positions, std::uint64_t a_offset);

	/** @brief The structures' census, as the checks and the holder rows read it. Render thread. */
	struct Census
	{
		std::uint32_t geometries = 0;  // the adopted scene's
		std::uint32_t pending = 0, building = 0, built = 0, compacting = 0, ready = 0, refused = 0;
		bool overBudget = false;                           // something waits for room the budget does not have
		bool settled = false;                              // nothing is out, and nothing more can start
		std::uint64_t builtBytes = 0, compactedBytes = 0;  // of the structures that are Ready
		std::uint64_t arenaUsed = 0, arenaBytes = 0, buildUsed = 0;
		std::uint32_t releasing = 0;
		std::uint32_t objectLods = 0, severalRanges = 0;  // structures of object LOD shapes, and those of several ranges
		std::uint64_t objectLodBytes = 0;                 // compacted, of the ones that are Ready
		std::uint32_t standIns = 0;                       // objects still drawn with the ranges they had before
		std::uint32_t rangeChanges = 0;                   // Scene::rangeChanges
		std::uint64_t standInFrames = 0;                  // stand-ins since the world began, by the runs they were in
		std::uint64_t uncoveredFrames = 0;                // likewise: ranges changed, and neither mesh had a structure
		std::array<std::uint32_t, static_cast<std::size_t>(Refusal::Count)> verdicts{};
		BodyCensus bodies;
		MeshSetCensus grass, treeLod;
	};
	Census TakeCensus();

	/** @brief The words of an agreement run. */
	struct AgreementResult
	{
		std::uint32_t stamp = 0;           // the depth run's
		BodyCensus bodies;                 // as that run had them
		std::vector<std::uint32_t> words;  // empty: the frame's colour epoch did not reach the GPU, so there is no picture to compare
	};
	/**
	 * @brief Render thread. Asks the next a_frames frames for the agreement pass. False while one is out. a_surface: its rays also look for
	 * that kind. The first person's look from the first-person camera.
	 */
	bool AskAgreement(std::uint32_t a_frames, Surface a_surface);
	/**
	 * @brief Render thread. The results of the runs asked for that the GPU is done with, in order. A frame that never drew its colour
	 * has one without words. a_done: that was the last.
	 */
	std::vector<AgreementResult> TakeAgreements(const Resources& a_resources, bool& a_done);

	inline constexpr std::uint32_t kAgreementRegions = 64;  // checked frames out at a time: a whole burst, however many frames the results take
	inline constexpr std::uint32_t kAgreementCounters = 48, kAgreementSamples = 8, kAgreementSampleWords = 5;
	inline constexpr std::uint32_t kAgreementWords = kAgreementCounters + kAgreementSamples * kAgreementSampleWords;
	/** @brief Install. The agreement pass, in a schedule that has it only with the checks on. */
	void RegisterAgreement(Api::InstallContext& a_context);
	/** @brief Render thread. A test command's "static", "movers", "walk", "skins", "sway", "land", "budget" or a kind of surface, each with an optional ":<least share in percent>". */
	bool AskVerify(const std::string& a_arg, std::string& a_error);
	bool VerifyAnswered();
}
