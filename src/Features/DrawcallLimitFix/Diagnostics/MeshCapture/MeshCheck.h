#pragma once

// The checks behind the capture's mesh/ folder: which meshes the anchor frame drew, their bytes read back from the GPU, and what is wrong
// with them. MeshCapture.cpp says when, MeshFiles.cpp writes the result. A worker checks the bytes, and reads nothing of the engine.

#include "SceneRenderer/Render/Resources/IndexPool.h"
#include "SceneRenderer/Scene/Model/Tables.h"
#include "Features/DrawcallLimitFix/Diagnostics/MeshCapture/ObjectPicture.h"

#include "EnginePorts/Buffers/GeometryHistory.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "RenderGraph/HostCopy.h"

#include <ankerl/unordered_dense.h>

#include <Resources/RangePool.h>

#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace DCLF::Diagnostics::MeshCapture
{
	enum class Check : std::uint8_t
	{
		None,  // not checked
		Good,
		Bad
	};

	/** @brief What the files say of an object that only the engine's shape has. */
	struct ObjectFacts
	{
		bool lod = false, skinned = false;
		std::uint32_t type = 0;
		std::string chain;     // its name and its parents'
		std::string material;  // its shader and diffuse texture
		RE::NiTransform world;
		RE::NiPoint3 centre;
		float radius = 0.0f;
		std::string ownMesh = "-";  // "same" when the shape has the buffers it is drawn with, else what it has. "-" when not compared
	};

	/** @brief The index pool every plain indexed draw reads, as the frame left it. */
	struct PoolRanges
	{
		std::vector<Draws::IndexRanges::Range> slots;
		std::vector<std::uint32_t> slotFirst;
		std::shared_ptr<org::Buffer> indices;
	};

	/** @brief The scene the frame drew. */
	struct FrameScene
	{
		std::shared_ptr<const SceneTables> tables;  // immutable
		std::optional<PoolRanges> pool;
		std::map<std::uint32_t, ObjectFacts> objects;  // of the drawn ones
		std::map<std::uint32_t, ObjectFacts> stale;    // of every object whose shape has another mesh than its own, drawn in the frame or not
		std::uint32_t compared = 0;                    // objects whose mesh was compared with their shape's

		const ObjectFacts* FactsOf(std::uint32_t a_object) const
		{
			const auto found = objects.find(a_object);
			return found == objects.end() ? nullptr : &found->second;
		}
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
		// The engine's CPU copy against the GPU's bytes, for a mesh with something to explain: "same", "differs", "-" without one or not compared.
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

	/** @brief Render thread, at the Present that ends the frame. No tables: DCLF has no scene. */
	FrameScene TakeScene();

	/** @brief Object LOD: a BSSubIndexTriShape, of which the drawn segments change. */
	bool IsObjectLod(const RE::BSGeometry* a_geometry);

	/** @brief Render thread. The meshes of the picture's draws, each draw matched to its object's geometry by the arguments the GPU drew with. */
	DrawnMeshes MeshesOf(FrameScene& a_scene, const ObjectPicture::Picture& a_picture);
	/** @brief Render thread. Without a picture: the meshes of every object in a draw set. */
	DrawnMeshes MeshesInSets(FrameScene& a_scene);

	/** @brief Some of the meshes' bytes on their way to the host. */
	struct Batch
	{
		static constexpr std::uint64_t kNowhere = ~0ull;
		struct Place
		{
			std::uint64_t vertices = kNowhere, indices = kNowhere, pool = kNowhere;  // parts of copy
		};
		std::size_t begin = 0, end = 0;  // of the meshes
		std::vector<Place> places;
		std::shared_ptr<::RenderGraph::HostCopy> copy;  // null: none of them has bytes
	};

	/** @brief Render thread, with the geometry pool still. Submits the copies of the meshes from a_begin on, up to a size. Throws when it cannot. */
	Batch ReadMeshes(const FrameScene& a_scene, const std::vector<Mesh>& a_meshes, std::size_t a_begin);

	/** @brief The bytes of a mesh that failed or leaves its bound, for CompareWithEngine. */
	struct Suspect
	{
		std::size_t mesh = 0;
		std::vector<std::byte> vertices, indices;
	};

	/** @brief A worker's, once the batch's copy is done. Checks its meshes and adds the bytes worth keeping to a_files. */
	void CheckMeshes(const FrameScene& a_scene, std::vector<Mesh>& a_meshes, const Batch& a_batch, Totals& a_totals, std::vector<File>& a_files, std::vector<Suspect>& a_suspects);

	/** @brief Render thread. The suspects' bytes against the engine's own copies, of the shapes it still has. Adds the copies that differ to a_files. */
	void CompareWithEngine(const FrameScene& a_scene, std::vector<Mesh>& a_meshes, const std::vector<Suspect>& a_suspects, Totals& a_totals, std::vector<File>& a_files);

	/**
	 * @brief CS_DCLF_MESH_DAMAGE, for tests of the capture: shuffles the drawn indices ("index") or the vertices ("vertex") of the object
	 * LOD mesh with the most pixels, or of one that only other views draw. Render thread.
	 */
	struct Damage
	{
		std::string what;  // what it does or did
		std::shared_ptr<::RenderGraph::HostCopy> read, write;

		/** @brief Picks the mesh and submits the copy of its bytes. Without one, read is null. */
		void Start(const FrameScene& a_scene, const DrawnMeshes& a_drawn, const std::string& a_what);
		/** @brief Once read is done: submits the shuffled bytes. The copies submitted after it have them. */
		void Shuffle();

	private:
		std::shared_ptr<org::Buffer> buffer;
		std::uint64_t offset = 0, first = 0, count = 0, stride = 0;
	};

	/** @brief The pools' counters, for pools.txt. Render thread. */
	std::string PoolsText();
	/** @brief The files that list the objects, meshes, draws and histories. A worker's. a_picture may be null. */
	void WriteTables(const FrameScene& a_scene, const DrawnMeshes& a_drawn, const ObjectPicture::Picture* a_picture, std::vector<File>& a_files);
	void AddText(std::vector<File>& a_files, std::string a_name, const std::string& a_text);
}
