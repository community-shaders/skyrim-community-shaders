#pragma once

#include "SceneRenderer/EngineAccess/SkinIndices.h"

#include <atomic>
#include <memory>
#include <span>
#include <vector>
#include <winrt/base.h>

struct ID3D11Buffer;

namespace RE
{
	class BSGeometry;
	class NiSkinInstance;
	class NiSkinPartition;
}

namespace SceneRenderer
{
	/**
	 * @brief A skin partition set as one mesh: the vertex buffer its partitions share, or one of ours that joins theirs, and an index
	 * list per set of shown partitions.
	 * Shared by every geometry on the set. Any thread may read it: only the lists grow, each published whole.
	 */
	class SkinMesh
	{
	public:
		/** @brief For one set of shown partitions. It lives as long as its mesh. */
		struct List
		{
			std::vector<std::uint8_t> shown;  // a flag per partition
			winrt::com_ptr<ID3D11Buffer> indexBuffer;
			SkinIndices::LevelEnds ends{};
			const List* next = nullptr;
		};

		SkinMesh() = default;
		SkinMesh(const SkinMesh&) = delete;
		SkinMesh& operator=(const SkinMesh&) = delete;
		~SkinMesh();

		/** @brief Why the mesh can't be drawn, null when it can. */
		const char* Refusal() const { return refusal; }
		/** @brief The set's first renderer data, a geometry slot's key. */
		const void* Key() const { return parts.empty() ? nullptr : parts.front().rendererData; }
		ID3D11Buffer* VertexBuffer() const { return vertexBuffer.get(); }
		std::uint64_t VertexDesc() const { return vertexDesc; }
		std::uint32_t VertexCount() const { return vertexCount; }
		std::size_t Partitions() const { return parts.size(); }

		SkinIndices::LevelEnds EndsOf(std::span<const std::uint8_t> a_shown) const;
		/**
		 * @brief The list that draws the partitions a_shown shows, made at its first use. With none shown it holds some partition's, so
		 * the shape keeps a mesh; EndsOf tells that nothing is drawn. Null while the graph can't make its buffer, or for a refused mesh.
		 */
		const List* ListOf(std::span<const std::uint8_t> a_shown) const;

		/**
		 * @brief The mesh of a_partition, which a_geometry draws. Reads engine memory: a capture or a write hook only. A set whose vertex
		 * buffer the engine replaced (body weight) gives a new mesh.
		 */
		static std::shared_ptr<const SkinMesh> Capture(const RE::BSGeometry& a_geometry, const RE::NiSkinPartition& a_partition);
		/** @brief A dismember skin's visible flags, one per partition, empty for another skin. Reads engine memory, as Capture. */
		static std::vector<std::uint8_t> ShownOf(const RE::NiSkinInstance& a_skin);
		/** @brief Any thread, at the end of a partition set, before its memory is freed: a new one at its address gets its own mesh. */
		static void Forget(const void* a_partition);

	private:
		struct Partition
		{
			const void* rendererData = nullptr;
			winrt::com_ptr<ID3D11Buffer> vertexBuffer;  // the engine's
			const void* rawVertices = nullptr;
			winrt::com_ptr<ID3D11Buffer> indexBuffer;
			std::uint32_t first = 0, count = 0;  // in indices. first only when the set has several partitions
			std::uint8_t lodByte = 0;
			std::uint32_t Count() const { return count; }
		};
		struct Meshes;

		/** @brief For a set of several partitions: the indices of one alone are not kept. */
		auto PartOf() const
		{
			return [this](std::size_t a_part) { return SkinIndices::Part{ { indices.data() + parts[a_part].first, parts[a_part].count }, parts[a_part].lodByte }; };
		}
		static std::shared_ptr<const SkinMesh> Make(const RE::BSGeometry& a_geometry, const RE::NiSkinPartition& a_partition, bool a_morphed);

		/** @brief Why the partitions' vertex buffers can't be joined into one, null when they are: the indices then count from its start. */
		const char* JoinVertices(bool a_morphed);

		winrt::com_ptr<ID3D11Buffer> vertexBuffer;  // the partitions' own, or ours for a morphed set or one with several
		bool copyTried = false;                     // made as a morphed set: a refused copy is refused each time
		bool joined = false;                        // it joins several, so no engine index buffer fits it
		std::uint64_t vertexDesc = 0;
		std::uint32_t vertexCount = 0;
		const char* refusal = nullptr;
		std::vector<Partition> parts;        // as the set numbers them
		std::vector<std::uint16_t> indices;  // every partition's, for a set of several
		mutable std::atomic<const List*> lists{ nullptr };
	};
}
