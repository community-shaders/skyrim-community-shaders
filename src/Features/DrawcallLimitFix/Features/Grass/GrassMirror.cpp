// The render-thread grass mirror. See GrassMirror.h.

#include "Features/DrawcallLimitFix/Features/Grass/GrassMirror.h"
#include "Snapshot/Holders.h"

#include "SceneRenderer/Gpu/GpuResources.h"
#include "Features/GrassLighting.h"

#include "GrassShared/GrassFrame.h"
#include "GrassShared/GrassMeshLibrary.h"
#include "RenderGraph/Frame/FrameDriver.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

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

		// Only the fixed part. The commit fills mesh slots, visible bases, count and bindings.
		void FillBucketRow(BucketRow& a_row, const BucketKey& a_key, const BucketSource& a_source)
		{
			a_row.flags = (a_key.pbr ? GrassInstances::kBucketTruePbr : 0u) | (a_key.sphereNormal ? GrassInstances::kBucketSphereNormal : 0u);
			a_row.alphaRef = a_key.alphaRef;
			std::copy_n(a_source.boundCenter, 3, a_row.boundCenter);
			a_row.modelRadius = a_source.modelRadius;
			a_row.wavePeriod = a_source.wavePeriod;
			// Grass Optimizations' mesh cost. Heavier meshes draw over a shorter distance and need a larger screen size.
			const float weight = std::sqrt(std::max(1.0f, static_cast<float>(a_source.triangleCount) / 8.0f));
			a_row.distScale = 1.0f / weight;
			a_row.minPixelScale = weight;
			a_row.pbrFlags = a_source.pbrFlags;
			std::copy_n(a_key.windDirection.data(), 2, a_row.windDirection);
			// As BSGrassShader::SetupGeometry sets ScaleMask. All axes with kUniformScale, else height only.
			const float uniform = a_key.uniformScale ? 1.0f : 0.0f;
			a_row.scaleMask[0] = uniform;
			a_row.scaleMask[1] = uniform;
			a_row.scaleMask[2] = 1.0f;
			std::copy_n(a_source.pbrParams1, 3, a_row.pbrParams1);
			std::copy_n(a_source.pbrParams2, 4, a_row.pbrParams2);
			std::copy_n(a_source.pbrParams3, 4, a_row.pbrParams3);
			std::copy_n(a_source.pbrParams4, 4, a_row.pbrParams4);
			a_row.fuzzRoughness = a_source.fuzzRoughness;
			const float canopy = GrassLighting::GetCanopyHeight(a_source.boundCenter[2], a_source.modelRadius);
			std::fill_n(a_row.canopyHeight, kTiers, canopy);
		}
	}

	std::uint64_t BucketKeyHash::operator()(const BucketKey& a_key) const noexcept
	{
		std::uint64_t hash = reinterpret_cast<std::uintptr_t>(a_key.mesh);
		hash = Mix(hash, reinterpret_cast<std::uintptr_t>(a_key.material));
		hash = Mix(hash, reinterpret_cast<std::uintptr_t>(a_key.diffuse));
		hash = Mix(hash, a_key.vertexDesc);
		const std::uint64_t bits = (std::uint64_t(a_key.clampMode) << 3) | (a_key.pbr ? 1u : 0u) | (a_key.sphereNormal ? 2u : 0u) | (a_key.uniformScale ? 4u : 0u);
		hash = Mix(hash, bits | (std::uint64_t(std::bit_cast<std::uint32_t>(a_key.alphaRef)) << 32));
		return Mix(hash, std::uint64_t(std::bit_cast<std::uint32_t>(a_key.windDirection[0])) | (std::uint64_t(std::bit_cast<std::uint32_t>(a_key.windDirection[1])) << 32));
	}

	std::uint64_t GroupKeyHash::operator()(const GroupKey& a_key) const noexcept
	{
		return Mix(reinterpret_cast<std::uintptr_t>(a_key.shape), a_key.group);
	}

	Mirror& RenderMirror()
	{
		static Mirror mirror;
		return mirror;
	}

	void Mirror::Drain(std::uint32_t, float a_fadeClock)
	{
		++drains;
		fadeClock = a_fadeClock;
		events.Drain([&](Event&& a_event) {
			if (Stale(a_event)) {
				++stats.stale;
				return;
			}
			Apply(std::move(a_event));
		});
		ResolveLods();
		PruneTombstones();
	}

	bool Mirror::Stale(const Event& a_event) const
	{
		// Older than the shape's removal means it belongs to the destroyed shape, not a new one at the same address.
		if (const auto tomb = tombstones.find(a_event.shape); tomb != tombstones.end() && a_event.seq < tomb->second.first)
			return true;
		if (a_event.kind == Event::Kind::Remove)
			return false;
		if (const auto it = shapes.find(a_event.shape); it != shapes.end()) {
			if (const auto group = it->second.slots.find(a_event.group); group != it->second.slots.end() && a_event.seq < group->second.seq)
				return true;
		}
		const auto tomb = groupTombstones.find(GroupKey{ a_event.shape, a_event.group });
		return tomb != groupTombstones.end() && a_event.seq < tomb->second.first;
	}

	void Mirror::Apply(Event&& a_event)
	{
		if (a_event.kind == Event::Kind::Remove) {
			RemoveShape(a_event.shape, a_event.seq);
			tombstones[a_event.shape] = { a_event.seq, drains };
			return;
		}
		const GroupKey key{ a_event.shape, a_event.group };
		if (a_event.kind == Event::Kind::RemoveGroup) {
			if (const auto it = shapes.find(a_event.shape); it != shapes.end() && it->second.slots.contains(a_event.group)) {
				++stats.groupRemoves;
				RemoveGroup(it->second, a_event.group);
				if (it->second.slots.empty())
					shapes.erase(it);
			}
			groupTombstones[key] = { a_event.seq, drains };
			return;
		}
		groupTombstones.erase(key);
		if (freeBuckets.empty() && buckets.size() >= GrassInstances::kMaxBuckets && !bucketIndex.contains(a_event.key)) {
			::RenderGraph::Frame::Driver::NoteTapError(::RenderGraph::Frame::Driver::TapError::DrawInputs, ::RenderGraph::Frame::SegmentId::Count,
				fmt::format("a grass group needs a kind of grass past DCLF's {}; it is left out", GrassInstances::kMaxBuckets));
			return;
		}
		auto& shape = shapes[a_event.shape];
		if (shape.slots.contains(a_event.group))
			RemoveGroup(shape, a_event.group);
		++stats.adds;
		const std::uint32_t slot = AcquireSlot();
		slotShapes[slot] = a_event.shape;
		auto& group = groups[slot];
		const auto count = static_cast<std::uint32_t>(a_event.instances.size());
		shape.slots[a_event.group] = { slot, a_event.seq };
		shape.records += count;
		group.first = AllocateRange(count);
		group.bucket = AddBucketUser(a_event).slot;
		group.instances = std::move(a_event.instances);
		instanceCount += count;
		auto& row = group.row;
		std::copy_n(a_event.origin.data(), 3, row.origin);
		row.bucket = group.bucket;
		row.firstInstance = group.first;
		row.count = count;
		row.spawnStart = fadeClock;
		row.flags = 0;
		MarkSlot(slot);
	}

	void Mirror::RemoveShape(const void* a_shape, std::uint64_t a_seq)
	{
		const auto it = shapes.find(a_shape);
		if (it == shapes.end())
			return;
		// Only groups older than the removal. A later one belongs to a new shape at the same address.
		std::vector<std::uint32_t> removed;
		for (const auto& [index, group] : it->second.slots)
			if (group.seq < a_seq)
				removed.push_back(index);
		if (!removed.empty())
			++stats.removes;
		for (const std::uint32_t index : removed)
			RemoveGroup(it->second, index);
		if (it->second.slots.empty())
			shapes.erase(it);
	}

	void Mirror::RemoveGroup(Shape& a_shape, std::uint32_t a_group)
	{
		const auto it = a_shape.slots.find(a_group);
		if (it == a_shape.slots.end())
			return;
		const std::uint32_t slot = it->second.slot;
		a_shape.slots.erase(it);
		a_shape.records -= static_cast<std::uint32_t>(groups[slot].instances.size());
		ReleaseGroup(groups[slot]);
		slotShapes[slot] = nullptr;
		freeSlots.push_back(slot);
		MarkSlot(slot);  // sends the row with count 0
	}

	void Mirror::ReleaseGroup(Group& a_group)
	{
		const auto count = static_cast<std::uint32_t>(a_group.instances.size());
		FreeRange(a_group.first, count);
		RemoveBucketUser(a_group.bucket, count);
		instanceCount -= count;
		a_group = Group{};
	}

	std::uint32_t Mirror::AcquireSlot()
	{
		if (!freeSlots.empty()) {
			const std::uint32_t slot = freeSlots.back();
			freeSlots.pop_back();
			return slot;
		}
		slotShapes.push_back(nullptr);
		groups.emplace_back();
		slotChanged.push_back(0);
		return static_cast<std::uint32_t>(slotShapes.size() - 1);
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
		// The next commit sets its owners to ~0u so the cull skips it.
		freedRanges.emplace_back(a_first, a_count);
		org::buffers::ReturnRange(freeRanges, instanceSlots, a_first, a_count);
	}

	void Mirror::MarkSlot(std::uint32_t a_slot)
	{
		if (!std::exchange(slotChanged[a_slot], std::uint8_t(1)))
			changedSlots.push_back(a_slot);
	}

	void Mirror::MarkBucket(std::uint32_t a_slot)
	{
		if (a_slot < bucketChanged.size() && !std::exchange(bucketChanged[a_slot], std::uint8_t(1)))
			changedBuckets.push_back(a_slot);
	}

	Bucket& Mirror::AddBucketUser(Event& a_event)
	{
		std::uint32_t slot;
		if (const auto it = bucketIndex.find(a_event.key); it != bucketIndex.end()) {
			slot = it->second;
		} else {
			if (!freeBuckets.empty()) {
				slot = freeBuckets.back();
				freeBuckets.pop_back();
			} else {
				slot = static_cast<std::uint32_t>(buckets.size());
				buckets.emplace_back();
				bucketChanged.push_back(0);
			}
			bucketIndex.emplace(a_event.key, slot);
			auto& bucket = buckets[slot];
			bucket = Bucket{ .key = a_event.key, .source = std::move(a_event.source), .slot = slot, .live = true };
			FillBucketRow(bucket.row.Plain(), bucket.key, bucket.source);
			bucket.meshes[0] = AddMeshUser(std::move(a_event.mesh));
		}
		auto& bucket = buckets[slot];
		// A bucket made before LoadGrassType named its mesh picks it up from a later group.
		if (!bucket.lodMesh && a_event.lodMesh)
			AdoptLodMesh(bucket, a_event.lodMesh);
		++bucket.shapes;
		bucket.total += static_cast<std::uint32_t>(a_event.instances.size());
		totalsChanged = true;
		MarkBucket(slot);
		return bucket;
	}

	void Mirror::RemoveBucketUser(std::uint32_t a_slot, std::uint32_t a_instances)
	{
		auto& bucket = buckets[a_slot];
		bucket.total -= a_instances;
		totalsChanged = true;
		MarkBucket(a_slot);
		if (--bucket.shapes)
			return;
		// Sending the slot's row as zero releases its texture bindings.
		for (const void* mesh : bucket.meshes)
			RemoveMeshUser(mesh);
		if (auto* record = static_cast<::GrassMeshLibrary::RegisteredMesh*>(bucket.lodMesh))
			::GrassMeshLibrary::ReleaseMesh(*record);
		if (bucket.lodPending)
			--lodPending;
		bucketIndex.erase(bucket.key);
		bucket = Bucket{ .slot = a_slot };
		freeBuckets.push_back(a_slot);
	}

	void Mirror::AdoptLodMesh(Bucket& a_bucket, void* a_lodMesh)
	{
		// The shared library drops or evicts LOD meshes no bucket holds, so hold the record while the bucket lives.
		++static_cast<::GrassMeshLibrary::RegisteredMesh*>(a_lodMesh)->activeBuckets;
		a_bucket.lodMesh = a_lodMesh;
		a_bucket.lodPending = true;
		++lodPending;
	}

	void Mirror::ResolveLods()
	{
		// LOD meshes load off the render thread. A bucket's tiers resolve once both loads settle, and the far tier falls back to the middle mesh.
		if (!lodPending || !GrassShared::Settings().EnableMeshLOD)
			return;
		auto& library = GrassShared::MeshLibrary();
		library.CommitLoadedLODMeshes();
		using LoadState = ::GrassMeshLibrary::LoadState;
		using Tier = ::GrassMeshLibrary::LODTier;
		for (auto& bucket : buckets) {
			if (!bucket.live || !bucket.lodPending)
				continue;
			auto& record = *static_cast<::GrassMeshLibrary::RegisteredMesh*>(bucket.lodMesh);
			library.EnsureLODMeshes(record);
			const bool settled = std::ranges::all_of(record.lodMeshes, [](const ::GrassMeshLibrary::LODMesh& a_lod) {
				return a_lod.state == LoadState::kReady || a_lod.state == LoadState::kUnavailable;
			});
			if (!settled)
				continue;
			for (std::uint32_t tier = 1; tier < kTiers; ++tier) {
				const auto* lod = ::GrassMeshLibrary::GetLODMesh(record, tier == 1 ? Tier::kMiddle : Tier::kFar);
				if (!lod)
					continue;
				MeshSource source{ .key = lod,
					.vertexDesc = lod->vertexDesc,
					.indexCount = lod->indexCount,
					.vertexCount = lod->vertexCount,
					.canopyHeight = lod->canopyHeight,
					.occlusionRadius = lod->occlusionRadius };
				source.vertexBuffer.copy_from(lod->vertexBuffer);
				source.indexBuffer.copy_from(lod->indexBuffer);
				bucket.meshes[tier] = AddMeshUser(std::move(source));
			}
			bucket.lodPending = false;
			--lodPending;
			MarkBucket(bucket.slot);
		}
	}

	const void* Mirror::AddMeshUser(MeshSource&& a_source)
	{
		if (!a_source.key)
			return nullptr;
		auto [it, inserted] = meshes.try_emplace(a_source.key);
		auto& mesh = it->second;
		if (inserted) {
			if (!freeMeshSlots.empty()) {
				mesh.slot = freeMeshSlots.back();
				freeMeshSlots.pop_back();
				meshSlots[mesh.slot] = a_source.key;
			} else {
				mesh.slot = static_cast<std::uint32_t>(meshSlots.size());
				meshSlots.push_back(a_source.key);
			}
			mesh.source = std::move(a_source);
			changedMeshes.push_back(mesh.slot);
		}
		++mesh.users;
		return it->first;
	}

	void Mirror::RemoveMeshUser(const void* a_key)
	{
		const auto it = a_key ? meshes.find(a_key) : meshes.end();
		if (it == meshes.end() || --it->second.users)
			return;
		// The leases must outlive the frames in flight.
		for (auto* owner : { &it->second.vertexOwner, &it->second.indexOwner })
			if (*owner)
				retired.push_back(std::move(*owner));
		ReturnIndices(it->second);
		// GrassIndicesCS copies from every row it covers, so the freed slot's row is cleared rather than left naming the retired lease.
		meshSlots[it->second.slot] = nullptr;
		freeMeshSlots.push_back(it->second.slot);
		changedMeshes.push_back(it->second.slot);
		meshes.erase(it);
	}

	void Mirror::LayOutVisible()
	{
		// Each bucket gets one range for tier 0 and one shared by tiers 1 and 2, each as long as its instance count.
		// An instance is in only one tier per frame, so the shared range is enough.
		std::uint32_t base = 0;
		for (auto& bucket : buckets) {
			if (!bucket.live)
				continue;
			auto& row = bucket.row.Plain();
			row.flags &= ~(GrassInstances::kBucketTierOne | GrassInstances::kBucketTierTwo);
			// As Grass Optimizations: the bound about the canopy's middle, grown to cover every LOD mesh drawn.
			const auto& center = row.boundCenter;
			row.occlusionRadius = row.modelRadius + std::hypot(center[0], center[1], center[2] - 0.5f * std::abs(row.canopyHeight[0]));
			bool lodRange = false;
			for (std::uint32_t tier = 0; tier < kTiers; ++tier) {
				const auto it = bucket.meshes[tier] ? meshes.find(bucket.meshes[tier]) : meshes.end();
				const bool drawn = it != meshes.end() && it->second.resolved;
				row.mesh[tier] = drawn ? it->second.slot : kNoMesh;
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
					row.flags |= tier == 1 ? GrassInstances::kBucketTierOne : tier == 2 ? GrassInstances::kBucketTierTwo : 0u;
				}
				// sqrt(triangles / 8) as in Grass Optimizations. Falls back to tier 0's cost without a mesh.
				if (tier > 0) {
					row.lodMeshCost[tier - 1] = drawn ? std::sqrt(std::max(1.0f, static_cast<float>(it->second.source.indexCount) / 24.0f)) : row.minPixelScale;
					row.canopyHeight[tier] = drawn ? it->second.source.canopyHeight : row.canopyHeight[0];
					if (drawn)
						row.occlusionRadius = std::max(row.occlusionRadius, it->second.source.occlusionRadius);
				}
			}
			row.instanceCount = row.mesh[0] != kNoMesh ? bucket.total : 0;
			MarkBucket(bucket.slot);
		}
	}

	void Mirror::PruneTombstones()
	{
		if (drains % kTombstoneDrains)
			return;
		for (auto it = tombstones.begin(); it != tombstones.end();) {
			if (drains - it->second.second >= kTombstoneDrains)
				it = tombstones.erase(it);
			else
				++it;
		}
		for (auto it = groupTombstones.begin(); it != groupTombstones.end();) {
			if (drains - it->second.second >= kTombstoneDrains)
				it = groupTombstones.erase(it);
			else
				++it;
		}
	}

	void Mirror::MarkAllChanged()
	{
		for (std::uint32_t slot = 0; slot < slotShapes.size(); ++slot)
			MarkSlot(slot);
		for (std::uint32_t slot = 0; slot < buckets.size(); ++slot)
			MarkBucket(slot);
		changedMeshes.clear();
		arenaWaiting.clear();
		for (std::uint32_t slot = 0; slot < meshSlots.size(); ++slot)
			changedMeshes.push_back(slot);
		// A new owners backing starts empty, so free ranges must be cleared to ~0u again.
		for (const auto& [first, count] : freeRanges)
			freedRanges.emplace_back(first, count);
	}

	void Mirror::FollowMoves()
	{
		auto& gpu = GpuResources::Frame();
		gpu.BeginFrame();
		if (gpu.Enabled())
			FollowMovedMeshes(gpu, moves, meshes, changedMeshes, retired);
	}

	void Mirror::TakeChanges(Changes& a_changes)
	{
		// Leases stay pinned while the mesh lives. A mesh that cannot be leased is drawn by no tier.
		std::vector<std::uint32_t> pending;
		bool settled = false;
		for (const std::uint32_t slot : changedMeshes) {
			const auto* key = slot < meshSlots.size() ? meshSlots[slot] : nullptr;
			const auto it = key ? meshes.find(key) : meshes.end();
			if (it == meshes.end()) {
				// A free slot is sent too: its row becomes the empty one.
				a_changes.meshes.push_back(slot);
				continue;
			}
			auto& mesh = it->second;
			if (!mesh.resolved && !mesh.failed)
				settled |= ResolveMesh(slot, mesh, pending);
			// Also while it waits, since the row on the GPU can be the slot's last mesh's.
			a_changes.meshes.push_back(slot);
		}
		changedMeshes = std::move(pending);
		if (settled || totalsChanged) {
			LayOutVisible();
			totalsChanged = false;
		}
		for (const std::uint32_t slot : changedSlots) {
			slotChanged[slot] = 0;
			a_changes.shapes.push_back(slot);
		}
		changedSlots.clear();
		for (const std::uint32_t slot : changedBuckets) {
			bucketChanged[slot] = 0;
			a_changes.buckets.push_back(slot);
		}
		changedBuckets.clear();
		a_changes.freedRanges = std::exchange(freedRanges, {});
	}

	const GrassInstances::ShapeRow& Mirror::SlotRow(std::uint32_t a_slot) const
	{
		static const GrassInstances::ShapeRow kFree{};
		return a_slot < slotShapes.size() && slotShapes[a_slot] ? groups[a_slot].row : kFree;
	}

	const std::vector<GrassInstances::Instance>* Mirror::SlotInstances(std::uint32_t a_slot) const
	{
		return a_slot < slotShapes.size() && slotShapes[a_slot] ? &groups[a_slot].instances : nullptr;
	}

	bool Mirror::ResolveMesh(std::uint32_t a_slot, Mesh& a_mesh, std::vector<std::uint32_t>& a_pending)
	{
		const auto fail = [&](const char* a_why) {
			a_mesh.failed = true;
			logger::warn("[DCLF] grass: mesh slot {} ({} indices, vertex desc {:#x}) is not drawn: {}", a_slot, a_mesh.source.indexCount, a_mesh.source.vertexDesc, a_why);
			return true;
		};
		const std::uint32_t triangles = a_mesh.source.indexCount / 3;
		if (!triangles || !a_mesh.source.vertexCount)
			return fail("it has no triangles or no vertices");
		if (triangles + a_mesh.source.vertexCount > GrassInstances::kMaxMeshLeads)
			return fail("it has more vertices and triangles than R16 indices can tell apart");
		const std::uint32_t size = GrassInstances::MeshArenaIndices(a_mesh.source.indexCount, a_mesh.source.vertexCount);
		// The render thread's registry. The scene work uses its own on its own thread.
		GpuResources::MeshLease lease;
		const Util::Outcome outcome = GpuResources::Frame().LeaseMesh(a_mesh.source.vertexBuffer.get(), a_mesh.source.indexBuffer.get()).Take(lease);
		if (outcome.Waits()) {
			a_pending.push_back(a_slot);
			return false;
		}
		if (!outcome.Ready())
			return fail(outcome.why);
		const std::uint32_t first = org::buffers::AllocateRange(freeIndices, indexEnd, size, GrassInstances::kIndexArenaIndices);
		if (first == org::buffers::kNoRange) {
			if (std::ranges::find(arenaWaiting, a_slot) == arenaWaiting.end())
				arenaWaiting.push_back(a_slot);
			return false;
		}
		a_mesh.arenaIndices = size;
		a_mesh.row = { .vertexRef = lease.vertex.buffer.ref, .indexRef = lease.index.buffer.ref, .vertexDesc = a_mesh.source.vertexDesc,
			.indexCount = a_mesh.source.indexCount, .vertexStride = static_cast<std::uint32_t>(a_mesh.source.vertexDesc & 0xF) * 4,
			.firstIndex = first, .vertexCount = a_mesh.source.vertexCount };
		a_mesh.vertexOwner = std::move(lease.vertex.owner);
		a_mesh.indexOwner = std::move(lease.index.owner);
		a_mesh.resolved = true;
		return true;
	}

	void Mirror::ReturnIndices(Mesh& a_mesh)
	{
		std::erase(arenaWaiting, a_mesh.slot);
		if (!a_mesh.arenaIndices)
			return;
		org::buffers::ReturnRange(freeIndices, indexEnd, a_mesh.row.firstIndex, std::exchange(a_mesh.arenaIndices, 0u));
		// The next TakeChanges tries every waiting mesh again.
		changedMeshes.insert(changedMeshes.end(), arenaWaiting.begin(), arenaWaiting.end());
		arenaWaiting.clear();
	}

	const GrassInstances::MeshRow& Mirror::MeshSlotRow(std::uint32_t a_slot) const
	{
		static const GrassInstances::MeshRow kNone{};
		const auto* mesh = MeshIn(a_slot);
		return mesh ? mesh->row : kNone;
	}

	const Mesh* Mirror::MeshIn(std::uint32_t a_slot) const
	{
		const auto* key = a_slot < meshSlots.size() ? meshSlots[a_slot] : nullptr;
		const auto it = key ? meshes.find(key) : meshes.end();
		return it != meshes.end() ? &it->second : nullptr;
	}

	Bucket* Mirror::SlotBucket(std::uint32_t a_slot)
	{
		return a_slot < buckets.size() && buckets[a_slot].live ? &buckets[a_slot] : nullptr;
	}

	Mirror::Readiness Mirror::ReadinessOf() const
	{
		Readiness readiness;
		for (const auto& [key, mesh] : meshes)
			++(mesh.resolved ? readiness.meshesResolved : mesh.failed ? readiness.meshesFailed : readiness.meshesPending);
		for (const auto& bucket : buckets)
			readiness.bucketsDrawable += bucket.live && bucket.row.Plain().instanceCount ? 1u : 0u;
		return readiness;
	}

	namespace
	{
		[[maybe_unused]] const bool g_grassMirrorHolders = Snapshot::Holders::Register({ .name = "DCLF.Grass.Mirror", .bound = Snapshot::Holders::Bound::Record,
			.side = Snapshot::Holders::Side::Render,
			.count = [] { return Snapshot::Holders::Count{ .items = RenderMirror().Size() + RenderMirror().MeshCount() }; },
			.holds = "a mirrored grass shape or a leased grass mesh" });
		[[maybe_unused]] const bool g_grassRetiredHolders = Snapshot::Holders::Register({ .name = "DCLF.Grass.Retired", .bound = Snapshot::Holders::Bound::Frame,
			.side = Snapshot::Holders::Side::Render, .count = [] { return Snapshot::Holders::Count{ .items = RenderMirror().RetiredCount() }; },
			.holds = "a mesh lease no table names, waiting for the next grass commit" });
	}
}
