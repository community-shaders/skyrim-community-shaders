#include "SkinPartitionMergeFix.h"

#include "Globals.h"
#include "Utils/D3D.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <shared_mutex>
#include <unordered_map>
#include <vector>

namespace
{
	// Skyrim SE's vertex shader constant buffers (Bones[240] / PreviousBones[240]) hold 80 float3x4 bones.
	constexpr std::uint16_t kMaxVanillaBones = 80;
	constexpr std::uint32_t kMaxSupportedPartitions = 64;

	struct SourcePartStamp
	{
		std::uint8_t partIndex = 0;
		const RE::BSGraphics::TriShape* buffData = nullptr;
		const REX::W32::ID3D11Buffer* indexBuffer = nullptr;
		std::uint16_t triangles = 0;
	};

	struct MergedGroup
	{
		std::uint64_t memberMask = 0;
		std::uint32_t triggerIndex = 0;

		REX::W32::ID3D11Buffer* sourceVB = nullptr;
		std::vector<SourcePartStamp> sourceParts;
		std::vector<std::uint16_t> mergedBones;
		std::vector<std::uint16_t> mergedIndices;

		winrt::com_ptr<ID3D11Buffer> mergedIB;
		RE::BSGraphics::TriShape triShape{};
		RE::NiSkinPartition::Partition partition{};
		alignas(RE::NiSkinPartition) std::byte synthStorage[sizeof(RE::NiSkinPartition)]{};

		MergedGroup() = default;
		MergedGroup(const MergedGroup&) = delete;
		MergedGroup& operator=(const MergedGroup&) = delete;

		~MergedGroup()
		{
			if (sourceVB) {
				REX::W32::AsReal(sourceVB)->Release();
				sourceVB = nullptr;
			}
		}

		[[nodiscard]] RE::NiSkinPartition* GetSyntheticSkinPartition() noexcept
		{
			return reinterpret_cast<RE::NiSkinPartition*>(synthStorage);
		}
	};

	struct MergedPlan
	{
		std::uint64_t visibleMask = 0;
		std::uint64_t mergedMemberMask = 0;
		std::uint64_t triggerMask = 0;
		// Maps each partition index [0..63] to its owning group index in `groups`, or 0xFF if unmerged.
		std::array<std::uint8_t, kMaxSupportedPartitions> partToGroup{};
		std::vector<std::unique_ptr<MergedGroup>> groups;

		MergedPlan() { partToGroup.fill(0xFF); }

		[[nodiscard]] bool Validate(const RE::NiSkinPartition* a_skinPart) const noexcept
		{
			const auto* parts = a_skinPart->partitions.data();
			if (!parts)
				return false;
			for (const auto& group : groups) {
				for (const auto& stamp : group->sourceParts) {
					if (stamp.partIndex >= a_skinPart->numPartitions)
						return false;
					const auto& src = parts[stamp.partIndex];
					if (src.buffData != stamp.buffData || !src.buffData ||
						src.buffData->vertexBuffer != group->sourceVB ||
						src.buffData->indexBuffer != stamp.indexBuffer ||
						src.triangles != stamp.triangles) {
						return false;
					}
				}
			}
			return true;
		}
	};

	struct SkinCacheEntry
	{
		// Most shapes use only 1–2 distinct visibility masks over their lifetime.
		std::vector<std::shared_ptr<MergedPlan>> plans;
	};

	std::atomic_bool g_enabled{ true };
	std::shared_mutex g_cacheMutex;
	std::unordered_map<const RE::NiSkinPartition*, SkinCacheEntry> g_cache;

	[[nodiscard]] std::uint64_t ComputeVisibleMask(const RE::NiSkinPartition* a_skinPart, const RE::BSGeometry* a_geometry) noexcept
	{
		const std::uint32_t numParts = a_skinPart->numPartitions;
		const std::uint64_t fullMask = (numParts >= 64) ? ~0ULL : ((1ULL << numParts) - 1ULL);

		auto* skinInst = a_geometry->GetGeometryRuntimeData().skinInstance.get();
		if (!skinInst)
			return 0;

		if (auto* dismem = netimmerse_cast<RE::BSDismemberSkinInstance*>(skinInst)) {
			const auto& rd = dismem->GetRuntimeData();
			if (rd.partitions && rd.numPartitions > 0) {
				std::uint64_t mask = 0;
				const std::uint32_t limit = std::min<std::uint32_t>(numParts, static_cast<std::uint32_t>(rd.numPartitions));
				for (std::uint32_t i = 0; i < limit; ++i) {
					if (rd.partitions[i].visible)
						mask |= (1ULL << i);
				}
				return mask;
			}
		}

		return fullMask;
	}

	[[nodiscard]] std::uint32_t ComputeMaxVertsInVB(const RE::BSGraphics::TriShape* a_bd) noexcept
	{
		if (!a_bd || !a_bd->vertexBuffer)
			return 0;
		const std::uint32_t stride = static_cast<std::uint32_t>(std::bit_cast<std::uint64_t>(a_bd->vertexDesc) & 0xFu) * 4u;
		if (stride == 0)
			return 0;
		D3D11_BUFFER_DESC vbDesc{};
		REX::W32::AsReal(a_bd->vertexBuffer)->GetDesc(&vbDesc);
		return vbDesc.ByteWidth / stride;
	}

	[[nodiscard]] bool IsPartitionMergeEligible(const RE::NiSkinPartition::Partition& a_part, std::uint32_t a_maxVertsInVB) noexcept
	{
		if (a_part.triangles == 0 || a_part.vertices == 0 || a_part.strips != 0 || a_part.bonesPerVertex != 4)
			return false;
		if (a_part.numBones == 0 || !a_part.bones)
			return false;
		const auto* bd = a_part.buffData;
		if (!bd || !bd->vertexBuffer || !bd->indexBuffer || !bd->rawIndexData)
			return false;
		if (std::bit_cast<std::uint64_t>(a_part.vertexDesc) != std::bit_cast<std::uint64_t>(bd->vertexDesc))
			return false;
		for (std::uint16_t b = 0; b < a_part.numBones; ++b) {
			if (a_part.bones[b] >= kMaxVanillaBones)
				return false;
		}

		D3D11_BUFFER_DESC ibDesc{};
		REX::W32::AsReal(bd->indexBuffer)->GetDesc(&ibDesc);
		const std::size_t neededBytes = static_cast<std::size_t>(a_part.triangles) * 3u * sizeof(std::uint16_t);
		if (ibDesc.ByteWidth < neededBytes)
			return false;

		if (a_maxVertsInVB > 0) {
			const auto* idx = bd->rawIndexData;
			const std::size_t indexCount = static_cast<std::size_t>(a_part.triangles) * 3u;
			for (std::size_t k = 0; k < indexCount; ++k) {
				if (idx[k] >= a_maxVertsInVB)
					return false;
			}
		}
		return true;
	}

	[[nodiscard]] std::shared_ptr<MergedPlan> BuildMergedPlan(const RE::NiSkinPartition* a_skinPart, std::uint64_t a_visibleMask)
	{
		auto plan = std::make_shared<MergedPlan>();
		plan->visibleMask = a_visibleMask;

		auto* device = globals::d3d::device;
		const auto* parts = a_skinPart->partitions.data();
		if (!device || !parts)
			return plan;

		struct Bucket
		{
			REX::W32::ID3D11Buffer* vb = nullptr;
			std::uint64_t vdesc = 0;
			std::uint8_t lodCategory = 0;
			std::uint32_t maxVertsInVB = 0;
			std::uint32_t totalTriangles = 0;
			std::uint64_t memberMask = 0;
			std::vector<std::uint8_t> members;
			std::array<bool, kMaxVanillaBones> boneUsed{};
			std::uint32_t boneCount = 0;
		};

		std::vector<Bucket> buckets;

		const REX::W32::ID3D11Buffer* lastVB = nullptr;
		std::uint32_t lastMaxVerts = 0;

		for (std::uint32_t p = 0; p < a_skinPart->numPartitions; ++p) {
			if ((a_visibleMask & (1ULL << p)) == 0)
				continue;

			const auto& part = parts[p];
			if (!part.buffData || !part.buffData->vertexBuffer)
				continue;

			std::uint32_t maxVerts = lastMaxVerts;
			if (part.buffData->vertexBuffer != lastVB) {
				lastVB = part.buffData->vertexBuffer;
				lastMaxVerts = ComputeMaxVertsInVB(part.buffData);
				maxVerts = lastMaxVerts;
			}

			if (!IsPartitionMergeEligible(part, maxVerts))
				continue;

			const auto vdescBits = std::bit_cast<std::uint64_t>(part.vertexDesc);
			Bucket* target = nullptr;
			for (auto& b : buckets) {
				if (b.vb == part.buffData->vertexBuffer &&
					b.vdesc == vdescBits &&
					b.lodCategory == part.lodCategory &&
					b.totalTriangles + part.triangles <= std::numeric_limits<std::uint16_t>::max()) {
					// All bone indices are validated < kMaxVanillaBones, so the union size is always <= 80.
					target = &b;
					break;
				}
			}

			if (!target) {
				auto& created = buckets.emplace_back();
				created.vb = part.buffData->vertexBuffer;
				created.vdesc = vdescBits;
				created.lodCategory = part.lodCategory;
				created.maxVertsInVB = maxVerts;
				target = &created;
			}

			target->totalTriangles += part.triangles;
			target->memberMask |= (1ULL << p);
			target->members.push_back(static_cast<std::uint8_t>(p));
			for (std::uint16_t bi = 0; bi < part.numBones; ++bi) {
				const std::uint16_t bone = part.bones[bi];
				if (!target->boneUsed[bone]) {
					target->boneUsed[bone] = true;
					++target->boneCount;
				}
			}
		}

		for (const auto& b : buckets) {
			if (b.members.size() < 2 || b.boneCount == 0 || b.boneCount > kMaxVanillaBones)
				continue;

			auto group = std::make_unique<MergedGroup>();
			group->memberMask = b.memberMask;
			group->triggerIndex = static_cast<std::uint32_t>(std::countr_zero(b.memberMask));
			group->mergedBones.reserve(b.boneCount);
			for (std::uint16_t bone = 0; bone < kMaxVanillaBones; ++bone) {
				if (b.boneUsed[bone])
					group->mergedBones.push_back(bone);
			}

			group->mergedIndices.reserve(static_cast<std::size_t>(b.totalTriangles) * 3u);
			group->sourceParts.reserve(b.members.size());
			for (const std::uint8_t p : b.members) {
				const auto& src = parts[p];
				const auto* idxPtr = src.buffData->rawIndexData;
				group->mergedIndices.insert(group->mergedIndices.end(), idxPtr, idxPtr + static_cast<std::size_t>(src.triangles) * 3u);
				group->sourceParts.push_back({ p, src.buffData, src.buffData->indexBuffer, src.triangles });
			}

			D3D11_BUFFER_DESC ibDesc{};
			ibDesc.ByteWidth = static_cast<UINT>(group->mergedIndices.size() * sizeof(std::uint16_t));
			ibDesc.Usage = D3D11_USAGE_IMMUTABLE;
			ibDesc.BindFlags = D3D11_BIND_INDEX_BUFFER;
			D3D11_SUBRESOURCE_DATA ibInit{ group->mergedIndices.data(), 0, 0 };

			if (FAILED(device->CreateBuffer(&ibDesc, &ibInit, group->mergedIB.put()))) {
				logger::warn("[SkinPartitionMergeFix] CreateBuffer failed for merged IB ({} bytes); falling back to vanilla partitions", ibDesc.ByteWidth);
				continue;
			}
			Util::SetResourceName(group->mergedIB.get(), "SkinPartitionMergeFix::MergedIndexBuffer");

			const auto& firstPart = parts[b.members.front()];
			REX::W32::AsReal(b.vb)->AddRef();
			group->sourceVB = b.vb;

			group->triShape.vertexBuffer = b.vb;
			group->triShape.indexBuffer = reinterpret_cast<REX::W32::ID3D11Buffer*>(group->mergedIB.get());
			group->triShape.vertexDesc = firstPart.buffData->vertexDesc;
			group->triShape.refCount = 1;
			group->triShape.pad1C = 0;
			group->triShape.rawVertexData = firstPart.buffData->rawVertexData;
			group->triShape.rawIndexData = group->mergedIndices.data();

			const std::uint32_t vertCount = a_skinPart->vertexCount > 0 ? a_skinPart->vertexCount : b.maxVertsInVB;
			group->partition = firstPart;
			group->partition.bones = group->mergedBones.data();
			group->partition.weights = nullptr;
			group->partition.vertexMap = nullptr;
			group->partition.bonePalette = nullptr;
			group->partition.triList = group->mergedIndices.data();
			group->partition.stripLengths = nullptr;
			group->partition.vertices = static_cast<std::uint16_t>(std::min<std::uint32_t>(vertCount, std::numeric_limits<std::uint16_t>::max()));
			group->partition.triangles = static_cast<std::uint16_t>(b.totalTriangles);
			group->partition.numBones = static_cast<std::uint16_t>(group->mergedBones.size());
			group->partition.strips = 0;
			group->partition.bonesPerVertex = 4;
			group->partition.lodCategory = b.lodCategory;
			group->partition.buffData = &group->triShape;

			std::memcpy(group->synthStorage, a_skinPart, sizeof(RE::NiSkinPartition));
			auto* synth = group->GetSyntheticSkinPartition();
			synth->numPartitions = 1;
			*reinterpret_cast<RE::NiSkinPartition::Partition**>(group->synthStorage + offsetof(RE::NiSkinPartition, partitions)) = &group->partition;

			const auto groupIdx = static_cast<std::uint8_t>(plan->groups.size());
			plan->mergedMemberMask |= group->memberMask;
			plan->triggerMask |= (1ULL << group->triggerIndex);
			for (const std::uint8_t p : b.members) {
				plan->partToGroup[p] = groupIdx;
			}
			plan->groups.push_back(std::move(group));
		}

		return plan;
	}

	[[nodiscard]] std::shared_ptr<MergedPlan> GetOrCreatePlan(const RE::NiSkinPartition* a_skinPart, std::uint64_t a_visibleMask)
	{
		{
			std::shared_lock lock(g_cacheMutex);
			if (const auto it = g_cache.find(a_skinPart); it != g_cache.end()) {
				for (const auto& candidate : it->second.plans) {
					if (candidate->visibleMask == a_visibleMask) {
						if (candidate->Validate(a_skinPart))
							return candidate;
						break;
					}
				}
			}
		}

		// Build outside the lock so D3D11 CreateBuffer never contends with ~NiSkinPartition on another thread.
		auto built = BuildMergedPlan(a_skinPart, a_visibleMask);

		{
			std::unique_lock lock(g_cacheMutex);
			auto& plans = g_cache[a_skinPart].plans;
			bool replaced = false;
			for (auto& existing : plans) {
				if (existing->visibleMask == a_visibleMask) {
					existing = built;
					replaced = true;
					break;
				}
			}
			if (!replaced)
				plans.push_back(built);
		}

		return built;
	}
}

bool SkinPartitionMergeFix::IsEnabled() noexcept
{
	return g_enabled.load(std::memory_order_relaxed);
}

void SkinPartitionMergeFix::SetEnabled(bool a_enabled) noexcept
{
	g_enabled.store(a_enabled, std::memory_order_relaxed);
}

void SkinPartitionMergeFix::Install()
{
	const auto skinPartVtbl = REL::Relocation<std::uintptr_t>{ RE::VTABLE_NiSkinPartition[0] }.address();
	const auto dtorAddr = reinterpret_cast<const std::uintptr_t*>(skinPartVtbl)[0x00];
	const auto drawPartAddr = reinterpret_cast<const std::uintptr_t*>(skinPartVtbl)[0x25];

	stl::detour_thunk<NiSkinPartition_Dtor>(dtorAddr);
	if (!NiSkinPartition_Dtor::func.address()) {
		logger::error("[SkinPartitionMergeFix] Failed to hook ~NiSkinPartition; skipping DrawPartition hook to avoid cache leaks");
		return;
	}
	stl::detour_thunk<NiSkinPartition_DrawPartition>(drawPartAddr);
}

void* SkinPartitionMergeFix::NiSkinPartition_Dtor::thunk(RE::NiSkinPartition* a_this, std::uint32_t a_flags)
{
	std::vector<std::shared_ptr<MergedPlan>> evicted;
	{
		std::unique_lock lock(g_cacheMutex);
		if (const auto it = g_cache.find(a_this); it != g_cache.end()) {
			evicted = std::move(it->second.plans);
			g_cache.erase(it);
		}
	}
	// Release merged IBs and borrowed VB refs outside the lock and before the engine destroys a_this.
	evicted.clear();

	return func(a_this, a_flags);
}

bool SkinPartitionMergeFix::NiSkinPartition_DrawPartition::thunk(RE::NiSkinPartition* a_this, RE::NiSkinPartition::DrawContext* a_context, std::uint32_t a_index)
{
	if (!g_enabled.load(std::memory_order_relaxed)) {
		return func(a_this, a_context, a_index);
	}

	if (!a_this || !a_context || !a_context->geometry ||
		a_this->numPartitions <= 1 || a_this->numPartitions > kMaxSupportedPartitions ||
		a_index >= a_this->numPartitions || !a_this->partitions.data()) {
		return func(a_this, a_context, a_index);
	}

	const auto geomType = a_context->geometry->GetType();
	if (geomType != RE::BSGeometry::Type::kTriShape && geomType != RE::BSGeometry::Type::kDynamicTriShape) {
		return func(a_this, a_context, a_index);
	}

	const std::uint64_t visibleMask = ComputeVisibleMask(a_this, a_context->geometry);
	if (std::popcount(visibleMask) <= 1 || (visibleMask & (1ULL << a_index)) == 0) {
		return func(a_this, a_context, a_index);
	}

	const auto plan = GetOrCreatePlan(a_this, visibleMask);
	if (!plan || (plan->mergedMemberMask & (1ULL << a_index)) == 0) {
		return func(a_this, a_context, a_index);
	}

	if ((plan->triggerMask & (1ULL << a_index)) != 0) {
		const std::uint8_t groupIdx = plan->partToGroup[a_index];
		return func(plan->groups[groupIdx]->GetSyntheticSkinPartition(), a_context, 0);
	}

	// Already drawn as part of the merged group triggered on an earlier partition index.
	return true;
}
