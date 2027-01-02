#pragma once

// The ray scene on the render thread. Nothing here waits: a run's results are read once the GPU is done with it.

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
	/** @brief RayScene::Frame in Common/RayScene.hlsli. RayInstancesCS.hlsl writes it. */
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
	static_assert(offsetof(FrameRow, activeInstances) == 20 && offsetof(FrameRow, missingInstances) == 24 && offsetof(FrameRow, waitingInstances) == 28 &&
				  offsetof(FrameRow, movingInstances) == 40 && offsetof(FrameRow, treeLods) == 52 && offsetof(FrameRow, surfacesActive) == 64 &&
				  offsetof(FrameRow, surfacesMissing) == 96);

	/** @brief RaySceneObject in Common/RayScene.hlsli. Only the GPU writes it. */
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
		std::uint32_t pad = 0;
	};
	static_assert(sizeof(ObjectRow) == 80);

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

	/** @brief RayDeformCS.hlsl's constants, a dispatch per vertex buffer. */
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
		std::uint32_t flags = 0;    // kDeform*
		std::uint32_t results = 0;  // the pose check's results, or those of the weighing. 0: the job writes the positions.
		float lowered[4] = {};      // LOD land: the loaded cells' centre and half extents
	};
	static_assert(sizeof(DeformJob) == 112);
	inline constexpr std::uint32_t kDeformLowers = 1u << 0;
	inline constexpr std::uint32_t kDeformClear = 1u << 1;  // with results: sets the rows [0, vertexCount) to 0
	inline constexpr std::uint32_t kDeformWeigh = 1u << 2;  // likewise: finds what PoseRun::weighings are for
	inline constexpr std::uint32_t kDeformRowShift = 8;     // the object's row in the results
	/** @brief A build or a refit. Those of one wave share the scratch memory. */
	struct BodyBuild
	{
		rhi::AccelerationStructureHandle structure;
		std::uint32_t firstGeometry = 0, geometryCount = 0;  // in the geometries beside it
		std::uint64_t scratchOffset = 0, scratchBytes = 0;
		std::uint32_t wave = 0;
		bool update = false;
	};

	/** @brief In 32-bit words. */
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
		std::array<float, 3> anchor{};
		rhi::AccelerationStructureHandle top;
		std::uint32_t topIndex = 0;      // its descriptor
		std::uint32_t objectsIndex = 0;  // the ObjectRows' descriptor
		std::uint32_t shadingIndex = 0;  // the shading rows' descriptor
		std::uint64_t topScratchBytes = 0;
		RenderGraph::BufferRef materialRows;                                        // the installed ones
		std::uint32_t materialFramesIndex = 0;                                      // the frame's material rows' descriptor
		bool mapHides = false;                                                      // the world map hides the world
		std::uint32_t fadeRootsIndex = 0, fadeStatesIndex = 0, fadeSeedsIndex = 0;  // the roots' rows, their states as the last frame left them, and what decides new ones. 0: none.
		std::array<float, 4> fadeEye{};                                             // the camera fades are measured from, and its LOD factor

		std::uint32_t region = ~0u;  // the batch's readback and upload region, or ~0 without a batch
		std::vector<CompactionRecord> compactions;
		std::vector<BuildRecord> builds;
		std::vector<rhi::RayTracingGeometryDesc> geometries;  // of the builds
		std::vector<RangeRecord> ranges;
		std::shared_ptr<PoseRun> poses;  // of the deformed objects. Null when there are none.
		GrassRun grass;
		TreeLodRun treeLod;
		std::vector<std::uint32_t> addressIndices;  // the geometry each of the upload region's addresses is for

		mutable std::atomic<bool> recorded{ false };  // the top level build was recorded, so the run's work is submitted whole
		mutable std::atomic<bool> dropped{ false };   // the run was let go without it
	};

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
		std::shared_ptr<org::Buffer> sizes;          // the compacted sizes a batch's builds report
		std::shared_ptr<org::Buffer> grassRings;     // what the grass pass counts. Null without grass.
		std::shared_ptr<org::Resource> frame;        // FrameRow. The published twin's (Access)
		std::shared_ptr<org::Buffer> addressUpload;  // host memory, a region per batch
		std::shared_ptr<org::RunReadback> readback;  // a region per batch: FrameRow, then the sizes
		std::shared_ptr<org::Buffer> weights;        // what the runs' weighings found (PoseRun::weighings)
		std::shared_ptr<org::RunReadback> weightsReadback;
		org::RunSlots<Run> runs;
	};

	/** @brief Install. */
	void RegisterStructures(Api::InstallContext& a_context);
	/** @brief Null when the ray scene is unavailable. */
	std::shared_ptr<const Resources> ResourcesOf(const Draws::SceneBuffers& a_scene);
	/** @brief Install. */
	void RegisterPasses(Api::InstallContext& a_context);

	rhi::AccelerationStructureBuildInputs BodyInputs(rhi::Span<rhi::RayTracingGeometryDesc> a_geometries);
	rhi::AccelerationStructureBuildInputs BottomInputs(rhi::Span<rhi::RayTracingGeometryDesc> a_geometries);
	void AppendTriangles(std::vector<rhi::RayTracingGeometryDesc>& a_out, const GeometryKey& a_key, const std::vector<IndexRange>& a_ranges, const GeometryInputs& a_inputs);
	rhi::AccelerationStructureBuildInputs TopInputs(rhi::RayTracingGeometryDesc& a_geometry, rhi::ResourceHandle a_instances, std::uint32_t a_count);

	/** @brief A geometry per partition of a_skin, over its positions at a_offset. */
	void AppendBodyParts(std::vector<rhi::RayTracingGeometryDesc>& a_out, const Skin& a_skin, rhi::ResourceHandle a_positions, std::uint64_t a_offset);

	struct LastRun
	{
		std::shared_ptr<const Run> run;
		std::shared_ptr<const void> owner;  // keeps what the run uses
	};
	/** @brief Render thread. The run a_frame's depth commit made, or nothing. */
	LastRun NewestRun(std::uint32_t a_frame);
}
