#include "Features/DrawcallLimitFix/Features/Grass/GrassMirror.h"
#include "EnginePorts/Textures/TextureFeedbackWord.h"
#include "Snapshot/Holders.h"

#include "Features/GrassOptimizations.h"
#include "SceneRenderer/Gpu/GpuResources.h"
#include "SceneRenderer/Render/Dropped.h"

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "RenderGraph/Frame/TapErrors.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>

#include <ORGModuleServices/Buffers/RangeAllocator.h>

namespace DCLF::Features::Grass
{
	namespace
	{
		using GrassInstances::BucketRow;
		using GrassInstances::kNoMesh;
		using GrassInstances::kTiers;

		std::uint64_t Mix(std::uint64_t a_hash, std::uint64_t a_value)
		{
			return ankerl::unordered_dense::hash<std::uint64_t>{}((a_hash * 0x9E3779B97F4A7C15ull) ^ a_value);
		}

		// -0 equals 0, so both must hash alike.
		std::uint32_t FloatBits(float a_value)
		{
			return a_value == 0.0f ? 0u : std::bit_cast<std::uint32_t>(a_value);
		}

		// The commit fills the mesh slots, visible bases, count and bindings.
		void FillBucketRow(BucketRow& a_row, const BucketKey& a_key, const BucketSource& a_source)
		{
			a_row.flags = (a_key.pbr ? GrassInstances::kBucketTruePbr : 0u) | (a_key.sphereNormal ? GrassInstances::kBucketSphereNormal : 0u) |
			              (a_key.windClass == GrassWindClass::kStill ? GrassInstances::kBucketWindStill : 0u) |
			              (a_key.windClass == GrassWindClass::kUnderwater ? GrassInstances::kBucketUnderwater : 0u);
			a_row.alphaRef = a_key.alphaRef;
			std::copy_n(a_source.boundCenter, 3, a_row.boundCenter);
			a_row.modelRadius = a_source.modelRadius;
			a_row.wavePeriod = a_source.wavePeriod;
			// Grass Optimizations' mesh cost: heavier meshes draw over a shorter distance and need a larger screen size.
			const float weight = std::sqrt(std::max(1.0f, static_cast<float>(a_source.triangleCount) / 8.0f));
			a_row.distScale = 1.0f / weight;
			a_row.minPixelScale = weight;
			a_row.pbrFlags = a_source.pbr.flags;
			std::copy_n(a_key.windDirection.data(), 2, a_row.windDirection);
			// As BSGrassShader::SetupGeometry sets ScaleMask: height only without kUniformScale.
			const float uniform = a_key.uniformScale ? 1.0f : 0.0f;
			a_row.scaleMask[0] = uniform;
			a_row.scaleMask[1] = uniform;
			a_row.scaleMask[2] = 1.0f;
			std::copy_n(a_source.pbr.params1, 3, a_row.pbrParams1);
			std::copy_n(a_source.pbr.params2, 4, a_row.pbrParams2);
			std::copy_n(a_source.pbr.params3, 4, a_row.pbrParams3);
			std::copy_n(a_source.pbr.params4, 4, a_row.pbrParams4);
			a_row.fuzzRoughness = a_source.pbr.params5[0];
			std::fill_n(a_row.canopyHeight, kTiers, a_source.canopyHeight);
		}

		TierTextures SourceTextures(const BucketSource& a_source)
		{
			return { .diffuse = a_source.diffuse.get(),
				.normal = a_source.normal.get(),
				.rmaos = a_source.rmaos.get(),
				.features0 = a_source.features0.get(),
				.features1 = a_source.features1.get(),
				.emissive = a_source.emissive.get(),
				.displacement = a_source.displacement.get() };
		}

		// A LOD mesh's own when it has a diffuse, since its UVs are made for that, else the full mesh's.
		void SetLodTextures(Bucket& a_bucket, std::uint32_t a_tier, const ::GrassMeshLibrary::LODMaterial& a_material)
		{
			auto& tier = a_bucket.tiers[a_tier];
			tier = {};
			tier.textures = a_bucket.tiers[0].textures;
			const auto* diffuse = a_material.diffuse.get();
			if (!diffuse || diffuse == tier.textures.diffuse || !diffuse->rendererTexture || !diffuse->rendererTexture->resourceView)
				return;
			tier.textures = { .diffuse = diffuse };
			if (!a_bucket.key.pbr)
				return;
			// The constants stay the full mesh's, so its flags say which maps are read.
			if (!a_material.HasMaps(a_bucket.source.pbr.flags)) {
				a_bucket.row.flags |= GrassInstances::kBucketNoMaps << a_tier;
				return;
			}
			tier.textures.normal = a_material.normal.get();
			tier.textures.rmaos = a_material.rmaos.get();
			tier.textures.features0 = a_material.features0.get();
			tier.textures.features1 = a_material.features1.get();
			tier.textures.emissive = a_material.emissive.get();
			tier.textures.displacement = a_material.displacement.get();
		}
	}

	std::uint64_t BucketKeyHash::operator()(const BucketKey& a_key) const noexcept
	{
		std::uint64_t hash = reinterpret_cast<std::uintptr_t>(a_key.mesh);
		hash = Mix(hash, reinterpret_cast<std::uintptr_t>(a_key.material));
		hash = Mix(hash, reinterpret_cast<std::uintptr_t>(a_key.diffuse));
		hash = Mix(hash, a_key.vertexDesc);
		const std::uint64_t bits = (std::uint64_t(a_key.clampMode) << 3) | (a_key.pbr ? 1u : 0u) | (a_key.sphereNormal ? 2u : 0u) | (a_key.uniformScale ? 4u : 0u) | (std::uint64_t(a_key.windClass) << 24) | (a_key.pinBase ? 1u << 26 : 0u);
		hash = Mix(hash, bits | (std::uint64_t(FloatBits(a_key.alphaRef)) << 32));
		return Mix(hash, std::uint64_t(FloatBits(a_key.windDirection[0])) | (std::uint64_t(FloatBits(a_key.windDirection[1])) << 32));
	}

	Mirror& RenderMirror()
	{
		// Never destroyed: nothing may release engine objects while the process is torn down.
		static auto& mirror = *new Mirror;
		return mirror;
	}

	void Mirror::Drain(float a_fadeClock)
	{
		fadeClock = a_fadeClock;
		events.Drain([&](Event&& a_event) { Apply(std::move(a_event)); });
		ResolveLods();
		hasBuckets.store(!buckets.empty(), std::memory_order_release);
	}

	void Mirror::Apply(Event&& a_event)
	{
		if (a_event.kind == Event::Kind::Remove) {
			RemoveShape(a_event.shape);
			return;
		}
		if (a_event.kind == Event::Kind::RemoveGroup) {
			if (const auto it = shapes.find(a_event.shape); it != shapes.end() && it->second.contains(a_event.group)) {
				++stats.groupRemoves;
				RemoveGroup(it->second, a_event.group);
				if (it->second.empty())
					shapes.erase(it);
			}
			return;
		}
		const Group* replaced = FindGroup(a_event.shape, a_event.group);
		const bool freesBucket = replaced && buckets[replaced->bucket].shapes == 1;
		if (!bucketSlots.HasFree() && !freesBucket && buckets.size() >= GrassInstances::kMaxBuckets && !bucketIndex.contains(a_event.key)) {
			::RenderGraph::Frame::Driver::NoteTapError(::RenderGraph::Frame::Driver::TapError::DrawInputs, ::RenderGraph::Frame::SegmentId::Count,
				fmt::format("a grass group needs a kind of grass past DCLF's {}; it is left out", GrassInstances::kMaxBuckets));
			return;
		}
		auto& shape = shapes[a_event.shape];
		// A group handed on again is on screen already, so it does not fade in again.
		const float spawnStart = replaced ? replaced->row.spawnStart : fadeClock;
		if (replaced)
			RemoveGroup(shape, a_event.group);
		++stats.adds;
		const std::uint32_t slot = shapeSlots.Acquire();
		groups.resize(shapeSlots.Size());
		auto& group = groups[slot];
		const auto count = static_cast<std::uint32_t>(a_event.instances.size());
		shape[a_event.group] = slot;
		group.first = AllocateRange(count);
		group.bucket = AddBucketUser(a_event).slot;
		group.instances = std::move(a_event.instances);
		instanceCount += count;
		auto& row = group.row;
		std::copy_n(a_event.origin.data(), 3, row.origin);
		row.bucket = group.bucket;
		row.firstInstance = group.first;
		row.count = count;
		row.spawnStart = spawnStart;
		row.flags = 0;
		shapeSlots.Mark(slot);
	}

	const Group* Mirror::FindGroup(const void* a_shape, std::uint32_t a_group) const
	{
		const auto shape = shapes.find(a_shape);
		if (shape == shapes.end())
			return nullptr;
		const auto group = shape->second.find(a_group);
		return group != shape->second.end() ? &groups[group->second] : nullptr;
	}

	void Mirror::RemoveShape(const void* a_shape)
	{
		const auto it = shapes.find(a_shape);
		if (it == shapes.end())
			return;
		++stats.removes;
		while (!it->second.empty())
			RemoveGroup(it->second, it->second.begin()->first);
		shapes.erase(it);
	}

	void Mirror::RemoveGroup(Shape& a_shape, std::uint32_t a_group)
	{
		const auto it = a_shape.find(a_group);
		if (it == a_shape.end())
			return;
		const std::uint32_t slot = it->second;
		a_shape.erase(it);
		ReleaseGroup(groups[slot]);
		shapeSlots.Release(slot);  // sends the row with count 0
	}

	void Mirror::ReleaseGroup(Group& a_group)
	{
		const auto count = static_cast<std::uint32_t>(a_group.instances.size());
		FreeRange(a_group.first, count);
		RemoveBucketUser(a_group.bucket, count);
		instanceCount -= count;
		a_group = Group{};
	}

	std::uint32_t Mirror::AllocateRange(std::uint32_t a_count)
	{
		if (!a_count)
			return 0;
		return org::buffers::AllocateRange(freeRanges, instanceSlots, a_count);
	}

	void Mirror::FreeRange(std::uint32_t a_first, std::uint32_t a_count)
	{
		if (!a_count)
			return;
		org::buffers::ReturnRange(freeRanges, instanceSlots, a_first, a_count);
	}

	Bucket& Mirror::AddBucketUser(Event& a_event)
	{
		std::uint32_t slot;
		if (const auto it = bucketIndex.find(a_event.key); it != bucketIndex.end()) {
			slot = it->second;
		} else {
			slot = bucketSlots.Acquire();
			buckets.resize(bucketSlots.Size());
			bucketGenerations.resize(bucketSlots.Size(), 0);
			bucketIndex.emplace(a_event.key, slot);
			auto& bucket = buckets[slot];
			bucket = Bucket{ .key = a_event.key, .source = std::move(a_event.source), .slot = slot, .live = true };
			FillBucketRow(bucket.row, bucket.key, bucket.source);
			bucket.row.flags |= TextureFeedback::TenancyOf(bucketGenerations[slot]) << GrassInstances::kBucketTenancyShift;
			bucket.tiers[0].textures = SourceTextures(bucket.source);
			bucket.meshes[0] = AddMeshUser(std::move(a_event.mesh));
		}
		auto& bucket = buckets[slot];
		if (!bucket.lodMesh && a_event.lodMesh) {
			bucket.lodMesh = a_event.lodMesh;
			bucket.lodPending = true;
			++lodPending;
		}
		++bucket.shapes;
		bucket.total += static_cast<std::uint32_t>(a_event.instances.size());
		layoutStale = true;
		MarkBucket(slot);
		return bucket;
	}

	void Mirror::RemoveBucketUser(std::uint32_t a_slot, std::uint32_t a_instances)
	{
		auto& bucket = buckets[a_slot];
		bucket.total -= a_instances;
		layoutStale = true;
		MarkBucket(a_slot);
		if (--bucket.shapes)
			return;
		for (const void* mesh : bucket.meshes)
			RemoveMeshUser(mesh);
		if (bucket.lodPending)
			--lodPending;
		bucketIndex.erase(bucket.key);
		bucket = Bucket{ .slot = a_slot };
		++bucketGenerations[a_slot];
		bucketSlots.Release(a_slot);
	}

	void Mirror::ResolveLods()
	{
		// LOD meshes load off the render thread.
		if (!lodPending)
			return;
		if (const auto settings = globals::features::grassOptimizations.published.Read(); !settings || !settings->EnableMeshLOD)
			return;
		using Tier = ::GrassMeshLibrary::LODTier;
		for (auto& bucket : buckets) {
			if (!bucket.live || !bucket.lodPending)
				continue;
			if (!bucket.lods)
				bucket.lods = ::GrassMeshLibrary::Get().Load(*bucket.lodMesh);
			if (bucket.lods && !bucket.lods->ready.load(std::memory_order_acquire))
				continue;
			for (std::uint32_t tier = 1; tier < kTiers; ++tier) {
				const auto* lod = bucket.lods ? bucket.lods->Of(tier == 1 ? Tier::kMiddle : Tier::kFar) : nullptr;
				if (!lod)
					continue;
				MeshSource source{ .key = lod,
					.vertexDesc = lod->vertexDesc,
					.indexCount = lod->indexCount,
					.vertexCount = lod->vertexCount,
					.canopyHeight = lod->canopyHeight,
					.occlusionRadius = lod->occlusionRadius,
					.pinBase = lod->pinBase };
				source.vertexBuffer.copy_from(lod->vertexBuffer);
				source.indexBuffer.copy_from(lod->indexBuffer);
				bucket.meshes[tier] = AddMeshUser(std::move(source));
				// A mesh that another bucket leased before settles nothing, and only the layout gives this bucket its slot.
				layoutStale = true;
				SetLodTextures(bucket, tier, lod->material);
			}
			bucket.lodPending = false;
			--lodPending;
			MarkBucket(bucket.slot);
		}
	}

	const void* Mirror::AddMeshUser(MeshSource&& a_source)
	{
		return meshes.Add(std::move(a_source), [&](Mesh& a_mesh) {
			a_mesh.arenaIndices = GrassInstances::MeshArenaIndices(a_mesh.source.indexCount, a_mesh.source.vertexCount);
			a_mesh.arenaFirst = org::buffers::AllocateRange(freeIndices, indexEnd, a_mesh.arenaIndices);
		});
	}

	void Mirror::RemoveMeshUser(const void* a_key)
	{
		if (const auto removed = meshes.Remove(a_key))
			org::buffers::ReturnRange(freeIndices, indexEnd, removed->arenaFirst, removed->arenaIndices);
	}

	void Mirror::LayOutVisible()
	{
		// One range for tier 0 and one shared by tiers 1 and 2, each as long as the instance count: an instance is in one tier per frame.
		std::uint32_t base = 0;
		for (auto& bucket : buckets) {
			if (!bucket.live)
				continue;
			auto& row = bucket.row;
			row.flags &= ~(GrassInstances::kBucketTierOne | GrassInstances::kBucketTierTwo | GrassInstances::kBucketPinBaseMask);
			// As Grass Optimizations: about the canopy's middle, grown to cover every LOD mesh drawn.
			const auto& center = row.boundCenter;
			row.occlusionRadius = row.modelRadius + std::hypot(center[0], center[1], center[2] - 0.5f * std::abs(row.canopyHeight[0]));
			bool lodRange = false;
			for (std::uint32_t tier = 0; tier < kTiers; ++tier) {
				const auto* mesh = meshes.Find(bucket.meshes[tier]);
				const bool drawn = mesh && mesh->resolved;
				row.mesh[tier] = drawn ? mesh->slot : kNoMesh;
				row.visibleBase[tier] = 0;
				if (drawn) {
					if (tier == 0) {
						row.visibleBase[0] = base;
						base += bucket.total;
					} else {
						if (!lodRange) {
							lodRange = true;
							base += bucket.total;
						}
						row.visibleBase[tier] = tier == 1 ? base - bucket.total : base;
					}
					row.flags |= tier == 1 ? GrassInstances::kBucketTierOne : tier == 2 ? GrassInstances::kBucketTierTwo :
					                                                                      0u;
				}
				if (tier > 0 && drawn ? mesh->source.pinBase : bucket.key.pinBase)
					row.flags |= GrassInstances::kBucketPinBase << tier;
				// sqrt(triangles / 8), or tier 0's cost without a mesh.
				if (tier > 0) {
					row.lodMeshCost[tier - 1] = drawn ? std::sqrt(std::max(1.0f, static_cast<float>(mesh->source.indexCount) / 24.0f)) : row.minPixelScale;
					row.canopyHeight[tier] = drawn ? mesh->source.canopyHeight : row.canopyHeight[0];
					if (drawn)
						row.occlusionRadius = std::max(row.occlusionRadius, mesh->source.occlusionRadius);
				}
			}
			row.instanceCount = row.mesh[0] != kNoMesh ? bucket.total : 0;
			MarkBucket(bucket.slot);
		}
	}

	void Mirror::MarkAllChanged()
	{
		shapeSlots.MarkAll();
		bucketSlots.MarkAll();
		meshes.MarkAll();
	}

	void Mirror::FollowMoves()
	{
		if (GpuResources::Enabled())
			meshes.FollowMoves(GpuResources{});
	}

	void Mirror::TakeChanges(Changes& a_changes)
	{
		const auto refused = [](const Mesh& a_mesh, const char* a_why) {
			NoteDropped("grass", a_why, fmt::format("mesh of {} indices, vertex desc {:#x}", a_mesh.source.indexCount, a_mesh.source.vertexDesc));
		};
		const auto fill = [&](Mesh& a_mesh) {
			const char* why = FillMesh(a_mesh);
			a_mesh.failed = why != nullptr;
			if (why)
				refused(a_mesh, why);
			return !why;
		};
		const bool settled = meshes.Settle(GpuResources{}, a_changes.meshes, fill, refused);
		if (settled || layoutStale) {
			LayOutVisible();
			layoutStale = false;
		}
		shapeSlots.Take(a_changes.shapes);
		bucketSlots.Take(a_changes.buckets);
	}

	const char* Mirror::FillMesh(Mesh& a_mesh)
	{
		const auto& source = a_mesh.source;
		const std::uint32_t triangles = source.indexCount / 3;
		if (!triangles || !source.vertexCount)
			return "it has no triangles or no vertices";
		if (triangles + source.vertexCount > GrassInstances::kMaxMeshLeads)
			return "it has more vertices and triangles than R16 indices can tell apart";
		a_mesh.row = { .vertexDesc = source.vertexDesc, .indexCount = source.indexCount, .vertexStride = static_cast<std::uint32_t>(source.vertexDesc & 0xF) * 4, .firstIndex = a_mesh.arenaFirst, .vertexCount = source.vertexCount };
		return nullptr;
	}

	const GrassInstances::MeshRow& Mirror::MeshSlotRow(std::uint32_t a_slot) const
	{
		static const GrassInstances::MeshRow kNone{};
		const auto* mesh = MeshIn(a_slot);
		return mesh ? mesh->row : kNone;
	}

	Bucket* Mirror::SlotBucket(std::uint32_t a_slot)
	{
		return a_slot < buckets.size() && buckets[a_slot].live ? &buckets[a_slot] : nullptr;
	}

	Mirror::Readiness Mirror::ReadinessOf() const
	{
		Readiness readiness;
		for (const auto& [key, mesh] : meshes.All())
			++(mesh.resolved ? readiness.meshesResolved : mesh.failed ? readiness.meshesFailed :
																		readiness.meshesPending);
		for (const auto& bucket : buckets)
			readiness.bucketsDrawable += bucket.live && bucket.row.instanceCount ? 1u : 0u;
		return readiness;
	}

	namespace
	{
		[[maybe_unused]] const bool g_grassMirrorHolders = Snapshot::Holders::Register({ .name = "DCLF.Grass.Mirror", .bound = Snapshot::Holders::Bound::Record, .side = Snapshot::Holders::Side::Render, .count = [] { return Snapshot::Holders::Count{ .items = RenderMirror().Size() + RenderMirror().MeshCount() }; }, .holds = "a mirrored grass shape or a leased grass mesh" });
		[[maybe_unused]] const bool g_grassRetiredHolders = Snapshot::Holders::Register({ .name = "DCLF.Grass.Retired", .bound = Snapshot::Holders::Bound::Frame, .side = Snapshot::Holders::Side::Render, .count = [] { return Snapshot::Holders::Count{ .items = RenderMirror().RetiredCount() }; }, .holds = "a mesh lease no table names, waiting for the next grass commit" });
	}
}
