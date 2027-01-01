#include "SceneRenderer/EngineAccess/SkinMesh.h"

#include "EnginePorts/Buffers/EngineBuffers.h"
#include "SceneRenderer/EngineAccess/Capture/SkinPartitionWatch.h"

#include <ankerl/unordered_dense.h>

#include <mutex>

namespace SceneRenderer
{
	namespace
	{
		/** @brief The game can map it, so the graph can't read it in place. */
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
			if (a_mesh.parts.size() != a_partition.numPartitions || (copy && !a_mesh.copyTried && !a_mesh.joined))
				return false;
			for (std::uint32_t i = 0; i < a_partition.numPartitions; ++i) {
				const auto* data = a_partition.partitions[i].buffData;
				if (a_mesh.parts[i].vertexBuffer.get() != (data ? reinterpret_cast<ID3D11Buffer*>(data->vertexBuffer) : nullptr) ||
					a_mesh.parts[i].rawVertices != (data ? data->rawVertexData : nullptr))
					return false;
			}
			return true;
		};
		auto& meshes = Meshes::Get();
		{
			std::scoped_lock guard(meshes.lock);
			// A set with a copy was a morphed one, so its untagged overlays take the copy too.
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
		mesh->copyTried = a_morphed;
		mesh->parts.resize(count);
		if (!count)
			mesh->refusal = "it has no partitions";
		bool layouts = false, several = false;
		for (std::uint32_t i = 0; i < count; ++i) {
			const auto& from = a_partition.partitions[i];
			auto& part = mesh->parts[i];
			part.lodByte = static_cast<std::uint8_t>(from.lodCategory);
			part.count = from.triangles * 3u;
			const auto* shape = from.buffData;
			if (shape) {
				part.vertexBuffer.copy_from(reinterpret_cast<ID3D11Buffer*>(shape->vertexBuffer));
				part.rawVertices = shape->rawVertexData;
			}
			if (!shape || !shape->vertexBuffer || !shape->indexBuffer) {
				mesh->refusal = "a partition has no buffers";
				continue;
			}
			part.rendererData = shape;
			part.indexBuffer.copy_from(reinterpret_cast<ID3D11Buffer*>(shape->indexBuffer));
			const auto desc = std::bit_cast<std::uint64_t>(shape->vertexDesc);
			if (i == 0)
				mesh->vertexDesc = desc;
			several |= part.vertexBuffer != mesh->parts.front().vertexBuffer;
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
		if (several && !mesh->refusal)
			mesh->refusal = layouts ? "its partitions have different vertex buffers and layouts" : mesh->JoinVertices(a_morphed);
		if (several || !count)
			return mesh;
		if (layouts)
			logger::warn("[DCLF] {}: its skin partitions name different vertex layouts for one buffer; the first one's is used", a_geometry.name.c_str());
		mesh->vertexBuffer = mesh->parts.front().vertexBuffer;
		if (a_morphed && !mesh->refusal) {
			D3D11_BUFFER_DESC desc{};
			mesh->vertexBuffer->GetDesc(&desc);
			const std::uint64_t bytes = std::uint64_t(mesh->vertexCount) * (mesh->vertexDesc & 0xFu) * 4u;
			if (bytes && bytes <= desc.ByteWidth) {
				std::vector<std::uint8_t> data(desc.ByteWidth, 0);
				std::memcpy(data.data(), mesh->parts.front().rawVertices, bytes);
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

	const char* SkinMesh::JoinVertices(bool a_morphed)
	{
		const std::uint64_t stride = (vertexDesc & 0xFu) * 4u;
		std::vector<std::uint8_t> data;
		std::vector<std::uint32_t> starts(parts.size());
		for (std::size_t i = 0; i < parts.size(); ++i) {
			const auto same = [&](const Partition& a_other) { return a_other.vertexBuffer == parts[i].vertexBuffer; };
			const auto first = std::ranges::find_if(parts, same);
			if (const auto at = static_cast<std::size_t>(first - parts.begin()); at != i) {
				starts[i] = starts[at];
				continue;
			}
			D3D11_BUFFER_DESC desc{};
			if (!parts[i].rawVertices || !stride)
				return "a partition has no CPU vertices";
			if (Mappable(parts[i].vertexBuffer.get(), desc) && !a_morphed)
				return "a partition's vertex buffer of its own can be mapped";
			// As many vertices as the lists on this buffer reach: a set's vertex count says nothing about one of its buffers.
			std::uint64_t used = 0;
			for (const auto& part : parts)
				if (same(part))
					for (std::uint32_t k = 0; k < part.count; ++k)
						used = std::max<std::uint64_t>(used, indices[part.first + k] + 1u);
			if (used * stride > desc.ByteWidth)
				return "a partition's indices reach past its vertices";
			starts[i] = static_cast<std::uint32_t>(data.size() / stride);
			const auto* bytes = static_cast<const std::uint8_t*>(parts[i].rawVertices);
			data.insert(data.end(), bytes, bytes + used * stride);
		}
		if (data.empty())
			return "its partitions draw nothing";
		if (data.size() / stride > 0x10000u)
			return "its partitions' vertex buffers together pass 16-bit indices";
		for (std::size_t i = 0; i < parts.size(); ++i)
			for (std::uint32_t k = 0; k < parts[i].count; ++k)
				indices[parts[i].first + k] = static_cast<std::uint16_t>(indices[parts[i].first + k] + starts[i]);
		vertexCount = static_cast<std::uint32_t>(data.size() / stride);
		vertexBuffer = ::RenderGraph::Engine::Buffers::CreateOwnGeometry(false, data.data(), static_cast<std::uint32_t>(data.size()));
		joined = true;
		return vertexBuffer ? nullptr : "its joined vertex buffer could not be made";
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

	SkinIndices::LevelEnds SkinMesh::EndsOf(std::span<const std::uint8_t> a_shown) const
	{
		return SkinIndices::EndsOf(parts.size(), [this](std::size_t a_part) -> const Partition& { return parts[a_part]; }, a_shown);
	}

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
		// One partition's list is the engine's own buffer, unless its vertices moved.
		if (drawn > 1 || joined) {
			const auto one = PartOf()(some).indices;
			const auto merged = drawn > 1 ? SkinIndices::Merge(parts.size(), PartOf(), shown) : std::vector(one.begin(), one.end());
			made->indexBuffer = ::RenderGraph::Engine::Buffers::CreateOwnGeometry(true, merged.data(), static_cast<std::uint32_t>(merged.size() * sizeof(std::uint16_t)));
			if (!made->indexBuffer)
				return nullptr;
		} else {
			made->indexBuffer = parts[some].indexBuffer;
		}
		if (!drawn) {
			// Its ends are the partition's own, as in the list that draws it: both have the same geometry slot.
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
