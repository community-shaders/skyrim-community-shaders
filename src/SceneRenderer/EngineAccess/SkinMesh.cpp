#include "SceneRenderer/EngineAccess/SkinMesh.h"

#include "EnginePorts/Buffers/EngineBuffers.h"
#include "SceneRenderer/EngineAccess/Capture/SkinPartitionWatch.h"

#include <ankerl/unordered_dense.h>

#include <mutex>

namespace SceneRenderer
{
	namespace
	{
		/** @brief Whether the game can map a_buffer, so the graph can't read it in place. */
		bool Mappable(ID3D11Buffer* a_buffer, D3D11_BUFFER_DESC& a_desc)
		{
			a_buffer->GetDesc(&a_desc);
			return a_desc.Usage == D3D11_USAGE_DYNAMIC || a_desc.CPUAccessFlags;
		}

		/**
		 * @brief Whether RaceMenu's body morphs made a_partition. Each morph writes a new set with its vertices in CPU data, stores it
		 * once and tags the shape with "SHAPEDATA", so the vertices are fixed and can be copied. Its overlays share the set untagged.
		 * The capture reads only its own geometry and set, never the rest of the actor's 3D, which other threads may be changing.
		 */
		bool Morphed(const RE::BSGeometry& a_geometry, const RE::NiSkinPartition& a_partition)
		{
			static const RE::BSFixedString marker{ "SHAPEDATA" };
			return SkinPartitionWatch::IsCopy(&a_partition) || const_cast<RE::BSGeometry&>(a_geometry).GetExtraData(marker);
		}
	}

	/** @brief The live sets' meshes. An entry is good only while its set lives: Forget takes it out at the end. */
	struct SkinMesh::Meshes
	{
		std::mutex lock;
		ankerl::unordered_dense::map<const void*, std::shared_ptr<const SkinMesh>> bySet;

		static Meshes& Get()
		{
			static auto* made = new Meshes;  // never destroyed: sets go during the exit too
			return *made;
		}
	};

	SkinMesh::~SkinMesh()
	{
		for (const auto* list = lists.load(std::memory_order_acquire); list;)
			delete std::exchange(list, list->next);
	}

	std::shared_ptr<const SkinMesh> SkinMesh::Capture(const RE::BSGeometry& a_geometry, const RE::NiSkinPartition& a_partition)
	{
		const auto* shape = a_partition.numPartitions ? a_partition.partitions[0].buffData : nullptr;
		auto* const engine = shape ? reinterpret_cast<ID3D11Buffer*>(shape->vertexBuffer) : nullptr;
		D3D11_BUFFER_DESC desc{};
		const bool copy = engine && shape->rawVertexData && Mappable(engine, desc) && Morphed(a_geometry, a_partition);
		const auto stands = [&](const SkinMesh& a_mesh) {
			return a_mesh.engineBuffer.get() == engine && a_mesh.rawVertices == (shape ? shape->rawVertexData : nullptr) && a_mesh.parts.size() == a_partition.numPartitions &&
			       (!copy || a_mesh.vertexBuffer != a_mesh.engineBuffer);
		};
		auto& meshes = Meshes::Get();
		{
			std::scoped_lock guard(meshes.lock);
			// A set already copied was a morphed one, so its untagged overlays take the copy too.
			if (const auto it = meshes.bySet.find(&a_partition); it != meshes.bySet.end() && stands(*it->second))
				return it->second;
		}
		auto made = Make(a_geometry, a_partition, copy);
		std::shared_ptr<const SkinMesh> replaced;  // released without the lock
		std::scoped_lock guard(meshes.lock);
		auto& kept = meshes.bySet[&a_partition];
		if (kept && stands(*kept))
			return kept;  // another capture made it meanwhile
		replaced = std::exchange(kept, made);
		return made;
	}

	std::shared_ptr<const SkinMesh> SkinMesh::Make(const RE::BSGeometry& a_geometry, const RE::NiSkinPartition& a_partition, bool a_morphed)
	{
		auto mesh = std::make_shared<SkinMesh>();
		const std::uint32_t count = a_partition.numPartitions;
		mesh->vertexCount = a_partition.vertexCount;
		mesh->parts.resize(count);
		if (!count)
			mesh->refusal = "it has no partitions";
		bool layouts = false;
		for (std::uint32_t i = 0; i < count; ++i) {
			const auto& from = a_partition.partitions[i];
			auto& part = mesh->parts[i];
			part.lodByte = static_cast<std::uint8_t>(from.lodCategory);
			part.count = from.triangles * 3u;
			const auto* shape = from.buffData;
			if (!shape || !shape->vertexBuffer || !shape->indexBuffer) {
				mesh->refusal = "a partition has no buffers";
				continue;
			}
			part.rendererData = shape;
			part.indexBuffer.copy_from(reinterpret_cast<ID3D11Buffer*>(shape->indexBuffer));
			auto* const vertices = reinterpret_cast<ID3D11Buffer*>(shape->vertexBuffer);
			const auto desc = std::bit_cast<std::uint64_t>(shape->vertexDesc);
			if (i == 0) {
				mesh->engineBuffer.copy_from(vertices);
				mesh->rawVertices = shape->rawVertexData;
				mesh->vertexDesc = desc;
			} else if (vertices != mesh->engineBuffer.get()) {
				mesh->refusal = "its partitions have different vertex buffers";
			}
			layouts |= desc != mesh->vertexDesc;
			if (count == 1)
				continue;
			if (!shape->rawIndexData && part.count) {
				mesh->refusal = "a partition has no CPU indices";
				continue;
			}
			part.first = static_cast<std::uint32_t>(mesh->indices.size());
			mesh->indices.insert(mesh->indices.end(), shape->rawIndexData, shape->rawIndexData + part.count);
		}
		if (layouts)
			logger::warn("[DCLF] {}: its skin partitions name different vertex layouts for one buffer; the first one's is used", a_geometry.name.c_str());
		mesh->vertexBuffer = mesh->engineBuffer;
		if (a_morphed && !mesh->refusal) {
			D3D11_BUFFER_DESC desc{};
			mesh->engineBuffer->GetDesc(&desc);
			const std::uint64_t bytes = std::uint64_t(mesh->vertexCount) * (mesh->vertexDesc & 0xFu) * 4u;
			if (bytes && bytes <= desc.ByteWidth) {
				std::vector<std::uint8_t> data(desc.ByteWidth, 0);
				std::memcpy(data.data(), mesh->rawVertices, bytes);
				if (auto copy = ::RenderGraph::Engine::Buffers::CreateOwnGeometry(false, data.data(), desc.ByteWidth)) {
					mesh->vertexBuffer = std::move(copy);
					// A RaceMenu slider drag makes one per step, so log only the first few.
					static std::atomic<std::uint32_t> logged{ 0 };
					if (logged.fetch_add(1, std::memory_order_relaxed) < 4)
						logger::info("[DCLF] {}: a RaceMenu-morphed skin ({} bytes) draws from DCLF's copy of its vertices", a_geometry.name.c_str(), desc.ByteWidth);
				}
			}
		}
		return mesh;
	}

	std::vector<std::uint8_t> SkinMesh::ShownOf(const RE::NiSkinInstance& a_skin)
	{
		std::vector<std::uint8_t> shown;
		static const REL::Relocation<const RE::NiRTTI*> dismember{ RE::BSDismemberSkinInstance::Ni_RTTI };
		if (const_cast<RE::NiSkinInstance&>(a_skin).GetRTTI() != dismember.get())
			return shown;
		const auto& flags = static_cast<const RE::BSDismemberSkinInstance&>(a_skin).GetRuntimeData();
		if (flags.partitions)
			for (std::int32_t i = 0; i < flags.numPartitions; ++i)
				shown.push_back(flags.partitions[i].visible ? 1 : 0);
		return shown;
	}

	SkinIndices::LevelEnds SkinMesh::EndsOf(std::span<const std::uint8_t> a_shown) const { return SkinIndices::EndsOf(parts.size(), PartOf(), a_shown); }

	const SkinMesh::List* SkinMesh::ListOf(std::span<const std::uint8_t> a_shown) const
	{
		if (refusal)
			return nullptr;
		std::vector<std::uint8_t> shown(parts.size());
		for (std::size_t i = 0; i < parts.size(); ++i)
			shown[i] = SkinIndices::Shown(a_shown, i) ? 1 : 0;
		const auto find = [&](const List* a_from, const List* a_to) {
			while (a_from != a_to && a_from->shown != shown)
				a_from = a_from->next;
			return a_from != a_to ? a_from : nullptr;
		};
		const List* head = lists.load(std::memory_order_acquire);
		if (const auto* known = find(head, nullptr))
			return known;
		auto made = std::make_unique<List>();
		made->ends = EndsOf(shown);
		std::size_t drawn = 0, some = 0;
		for (std::size_t i = 0; i < parts.size(); ++i)
			if (shown[i] && parts[i].count && SkinIndices::LevelOf(parts[i].lodByte) != SkinIndices::kNeverDrawn) {
				some = i;
				++drawn;
			}
		// One partition's list is the engine's own buffer.
		if (drawn > 1) {
			const auto merged = SkinIndices::Merge(parts.size(), PartOf(), shown);
			made->indexBuffer = ::RenderGraph::Engine::Buffers::CreateOwnGeometry(true, merged.data(), static_cast<std::uint32_t>(merged.size() * sizeof(std::uint16_t)));
			if (!made->indexBuffer)
				return nullptr;
		} else {
			made->indexBuffer = parts[some].indexBuffer;
			// Its ends are the partition's own, as in the list that draws it: both have the same geometry slot.
			if (!drawn)
				for (std::uint32_t level = 0; level < made->ends.size(); ++level)
					made->ends[level] = level >= SkinIndices::LevelOf(parts[some].lodByte) || level + 1 == made->ends.size() ? parts[some].count : 0;
		}
		made->shown = shown;
		made->next = head;
		while (!lists.compare_exchange_weak(head, made.get(), std::memory_order_acq_rel, std::memory_order_acquire)) {
			if (const auto* known = find(head, made->next))
				return known;  // another thread's
			made->next = head;
		}
		return made.release();
	}

	void SkinMesh::Forget(const void* a_partition)
	{
		std::shared_ptr<const SkinMesh> gone;  // released without the lock
		auto& meshes = Meshes::Get();
		std::scoped_lock guard(meshes.lock);
		if (const auto it = meshes.bySet.find(a_partition); it != meshes.bySet.end()) {
			gone = std::move(it->second);
			meshes.bySet.erase(it);
		}
	}
}
