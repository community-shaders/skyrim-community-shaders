#pragma once

// The checks behind the capture's mesh/ folder: which meshes a frame drew, their bytes read back from the GPU, and what is wrong with
// them. MeshCapture.cpp says when, MeshFiles.cpp writes the result.

#include "SceneRenderer/Render/Resources/IndexPool.h"
#include "SceneRenderer/Scene/Model/Tables.h"
#include "Features/DrawcallLimitFix/Diagnostics/MeshCapture/ObjectPicture.h"

#include "EnginePorts/Buffers/GeometryHistory.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

#include <ankerl/unordered_dense.h>

#include <Resources/RangePool.h>

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace DCLF::Diagnostics::MeshCapture
{
	inline constexpr std::uint32_t kGpuTimeoutMs = 10000;

	enum class Check : std::uint8_t
	{
		None,  // not checked
		Good,
		Bad
	};

	struct Mesh
	{
		std::uint32_t slot = 0;  // the geometry slot
		std::vector<std::uint32_t> objects;
		std::uint64_t pixels = 0;
		bool lod = false;
		std::uint64_t vertexContents = 0;
		std::shared_ptr<const org::Range> vertexRange, indexRange;
		std::optional<::RenderGraph::Engine::Buffers::GeometryHistory::Record> vertexRecord, indexRecord;
		Draws::IndexRanges::Range pool;

		Check vertices = Check::None, indices = Check::None, poolIndices = Check::None, draw = Check::None, inRange = Check::None;
		// The engine's CPU copy against the GPU's bytes: "same", "differs", "-" without one.
		const char* engineVertices = "-";
		const char* engineIndices = "-";
		float farRadii = -1.0f, longestEdge = -1.0f;  // in the bound's radii, -1 when not measured
		bool leavesBound = false;
		std::string step, detail;  // of the failed checks, the first one's step

		bool Failed() const { return vertices == Check::Bad || indices == Check::Bad || poolIndices == Check::Bad || draw == Check::Bad || inRange == Check::Bad; }
		void Blame(const char* a_step, const std::string& a_detail)
		{
			if (step.empty())
				step = a_step;
			detail += (detail.empty() ? "" : "; ") + a_detail;
		}
	};

	struct DrawnMeshes
	{
		std::vector<Mesh> meshes;
		std::vector<std::uint32_t> drawMesh;  // per draw of the picture its geometry slot, ObjectPicture::kNone without one
		std::uint32_t unmatched = 0;          // draws whose object the tables do not have

		Mesh& Of(std::uint32_t a_geometry);
		void Add(std::uint32_t a_geometry, std::uint32_t a_object, std::uint32_t a_pixels);

	private:
		ankerl::unordered_dense::map<std::uint32_t, std::uint32_t> byGeometry;
	};

	struct File
	{
		std::string name;  // in mesh/
		std::vector<std::byte> bytes;
	};

	struct Totals
	{
		std::uint64_t bytes = 0, keptBytes = 0, lodBytes = 0;
		std::uint32_t failed = 0, leftOut = 0;
		double copyMs = 0.0, checkMs = 0.0;
	};

	/** @brief Render thread. Submits the graph's pending work and waits until the GPU has done it. Throws when it does not. */
	void WaitForGpu(const char* a_why);

	/** @brief Render thread, with the GPU idle. a_bytes of a_buffer from a_offset, copied to the host. Throws when the copy fails. */
	std::vector<std::byte> ReadBuffer(const std::shared_ptr<org::Buffer>& a_buffer, std::uint64_t a_offset, std::uint64_t a_bytes);

	/** @brief Object LOD: a BSSubIndexTriShape, of which the drawn segments change. */
	bool IsObjectLod(const RE::BSGeometry* a_geometry);

	/** @brief The index pool every plain indexed draw reads, for the main view and the shadow views. Null before it is made. */
	const Draws::IndexPool* Pool();

	/** @brief The meshes of the picture's draws, each draw matched to its object's geometry by the arguments the GPU drew with. */
	DrawnMeshes MeshesOf(const SceneTables& a_tables, const Draws::IndexPool* a_pool, const ObjectPicture::Picture& a_picture);
	/** @brief Without a picture: the meshes of every object in a draw set. */
	DrawnMeshes MeshesInSets(const SceneTables& a_tables, const Draws::IndexPool* a_pool);

	/**
	 * @brief Render thread, with the GPU idle and the geometry pool still. Reads every mesh's bytes back and checks them. Adds the bytes
	 * worth keeping to a_files. Throws when the GPU copies fail.
	 */
	Totals CheckMeshes(const SceneTables& a_tables, const Draws::IndexPool* a_pool, std::vector<Mesh>& a_meshes, std::vector<File>& a_files);

	/**
	 * @brief CS_DCLF_MESH_DAMAGE, for tests of the capture: shuffles the drawn indices ("index") or the vertices ("vertex") of the object
	 * LOD mesh with the most pixels. Render thread, with the GPU idle. Returns what it did.
	 */
	std::string Damage(const SceneTables& a_tables, const Draws::IndexPool* a_pool, const DrawnMeshes& a_drawn, const std::string& a_what);

	/** @brief The files that list the objects, meshes, draws, histories and pools. Render thread. a_picture may be null. */
	void WriteTables(const SceneTables& a_tables, const Draws::IndexPool* a_pool, const DrawnMeshes& a_drawn, const ObjectPicture::Picture* a_picture,
		std::vector<File>& a_files);
	void AddText(std::vector<File>& a_files, std::string a_name, const std::string& a_text);
}
