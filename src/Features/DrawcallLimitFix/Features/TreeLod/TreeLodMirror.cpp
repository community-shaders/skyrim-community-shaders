// Tree LOD: the hooks' push, the refill's packing rule, and the render thread's Mirror the depth commit uploads from.

#include "Features/DrawcallLimitFix/Features/TreeLod/TreeLodMirror.h"
#include "Snapshot/Holders.h"

#include "SceneRenderer/Runtime/KeptState.h"
#include "SceneRenderer/Settings/Switches.h"
#include "SceneRenderer/Gpu/GpuResources.h"
#include "SceneRenderer/EngineAccess/EngineAccess.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

#include <cstring>

namespace DCLF::Features::TreeLod
{
	namespace
	{
		// SE's two are jmp thunks to the conversions, as its refill calls them.
		constexpr Engine::Offset kHalfToFloat{ { 76218 }, { 74492 } }, kFloatToHalf{ { 76217 }, { 74491 } };
		constexpr Engine::Offset kCos{ { 109720 }, { 102264 } }, kSin{ { 109721 }, { 102265 } };  // the CRT's, as the refill calls them

		// The render thread's id, from its first drain, so pushes from other threads can be counted.
		std::atomic<std::uint32_t> drainThread{ 0 };
		std::atomic<std::uint64_t> offThread{ 0 };

		void CountThread()
		{
			if (const auto drain = drainThread.load(std::memory_order_relaxed); drain && drain != GetCurrentThreadId())
				offThread.fetch_add(1, std::memory_order_relaxed);
		}

		/** @brief The group's records by the refill's rule (FUN_140504a40), with the engine's own conversions. */
		void Pack(bool a_allVisible, const RE::BGSDistantTreeBlock::TreeGroup& a_group, std::vector<TreeInstances::Instance>& a_out)
		{
			using HalfToFloat = float (*)(std::uint16_t);
			using FloatToHalf = std::uint16_t (*)(float);
			using Trig = float (*)(float);
			static const auto toFloat = reinterpret_cast<HalfToFloat>(REL::Offset(kHalfToFloat).address());
			static const auto toHalf = reinterpret_cast<FloatToHalf>(REL::Offset(kFloatToHalf).address());
			static const auto cosine = reinterpret_cast<Trig>(REL::Offset(kCos).address());
			static const auto sine = reinterpret_cast<Trig>(REL::Offset(kSin).address());
			const std::uint32_t count = std::min<std::uint32_t>(a_group.instances.size(), TreeInstances::kMaxGroupInstances);
			const std::uint16_t one = toHalf(Engine::Global<float>(Engine::Address::kFadeSpecialB));
			a_out.assign(count, {});
			for (std::uint32_t i = 0; i < count; ++i) {
				const auto& data = a_group.instances[i];
				// The hidden byte's bit 0 (dclf-architecture.md, "Tree instance hiding"); the block's allVisible ignores it.
				const bool hidden = !a_allVisible && (reinterpret_cast<const std::uint8_t&>(data.hidden) & 1);
				auto& s = a_out[i].shorts;
				s[0] = data.x;
				s[1] = data.y;
				s[2] = data.z;
				s[3] = hidden ? 0 : data.scale;
				s[4] = toHalf(cosine(toFloat(data.rotZ)));
				s[5] = toHalf(sine(toFloat(data.rotZ)));
				// The alpha is what the full tree's fade-in left. With allVisible there is no full tree, and nothing has set it back.
				s[6] = a_allVisible ? one : data.alpha;
				s[7] = one;
			}
		}
	}

	void Push(Event&& a_event)
	{
		CountThread();
		events.Push(std::move(a_event));
	}

	std::uint64_t TakeOffThread()
	{
		return offThread.exchange(0, std::memory_order_relaxed);
	}

	void PackGroup(bool a_allVisible, const RE::BGSDistantTreeBlock::TreeGroup& a_group, std::vector<TreeInstances::Instance>& a_out)
	{
		Pack(a_allVisible, a_group, a_out);
	}

	Mirror& RenderMirror()
	{
		static Mirror mirror;
		return mirror;
	}

	void Mirror::Drain(std::uint32_t)
	{
		drainThread.store(GetCurrentThreadId(), std::memory_order_relaxed);
		events.Drain([&](Event&& a_event) {
			if (a_event.kind == Event::Kind::Remove) {
				++stats.removes;
				if (const auto it = groups.find(a_event.shape); it != groups.end()) {
					ReleaseSlot(it->second.slot);
					RemoveMeshUser(it->second.mesh);
					groups.erase(it);
				}
				return;
			}
			if (a_event.intended) {
				// After a block update, apply the rule's records where they differ from the engine's.
				const auto it = groups.find(a_event.shape);
				if (it == groups.end() || it->second.instances == a_event.instances)
					return;
				++stats.intended;
				it->second.instances = std::move(a_event.instances);
				it->second.row.count = static_cast<std::uint32_t>(it->second.instances.size());
				MarkSlot(it->second.slot);
				return;
			}
			++stats.adds;
			auto [it, inserted] = groups.try_emplace(a_event.shape);
			auto& group = it->second;
			if (inserted) {
				group.slot = AcquireSlot();
				slotGroups[group.slot] = a_event.shape;
			}
			group.block = a_event.block;
			group.group = a_event.group;
			group.instances = std::move(a_event.instances);
			if (a_event.mesh.key != group.mesh) {
				const void* previous = group.mesh;
				group.mesh = AddMeshUser(std::move(a_event.mesh));
				RemoveMeshUser(previous);
			}
			auto& row = group.row;
			std::copy_n(a_event.translate.data(), 3, row.translate);
			row.extent = a_event.extent;
			row.count = static_cast<std::uint32_t>(group.instances.size());
			const auto mesh = meshes.find(group.mesh);
			row.mesh = mesh != meshes.end() ? mesh->second.slot : ~0u;
			MarkSlot(group.slot);
		});
	}

	std::uint32_t Mirror::AcquireSlot()
	{
		if (!freeSlots.empty()) {
			const std::uint32_t slot = freeSlots.back();
			freeSlots.pop_back();
			return slot;
		}
		slotGroups.push_back(nullptr);
		slotChanged.push_back(0);
		return static_cast<std::uint32_t>(slotGroups.size() - 1);
	}

	void Mirror::ReleaseSlot(std::uint32_t a_slot)
	{
		slotGroups[a_slot] = nullptr;
		freeSlots.push_back(a_slot);
		MarkSlot(a_slot);  // its row's count 0: the cull skips it
	}

	void Mirror::MarkSlot(std::uint32_t a_slot)
	{
		if (!std::exchange(slotChanged[a_slot], std::uint8_t(1)))
			changedSlots.push_back(a_slot);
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
		for (auto* owner : { &it->second.vertexOwner, &it->second.indexOwner })
			if (*owner)
				retired.push_back(std::move(*owner));
		meshSlots[it->second.slot] = nullptr;
		freeMeshSlots.push_back(it->second.slot);
		meshes.erase(it);
	}

	void Mirror::MarkAllChanged()
	{
		for (std::uint32_t slot = 0; slot < slotGroups.size(); ++slot)
			MarkSlot(slot);
		changedMeshes.clear();
		for (std::uint32_t slot = 0; slot < meshSlots.size(); ++slot)
			changedMeshes.push_back(slot);
	}

	void Mirror::FollowMoves()
	{
		auto& gpu = GpuResources::Frame();
		gpu.BeginFrame();
		if (gpu.Enabled())
			FollowMovedMeshes(gpu, moves, meshes, changedMeshes, retired);
	}

	void Mirror::TakeChanges(std::vector<std::uint32_t>& a_slots, std::vector<std::uint32_t>& a_meshes)
	{
		// The scene work leases the geometry slots' buffers from its own registry on its own thread.
		auto& gpu = GpuResources::Frame();
		// A mesh that cannot be leased has no indices.
		std::vector<std::uint32_t> pending;
		for (const std::uint32_t slot : changedMeshes) {
			const auto* key = slot < meshSlots.size() ? meshSlots[slot] : nullptr;
			const auto it = key ? meshes.find(key) : meshes.end();
			if (it == meshes.end())
				continue;
			auto& mesh = it->second;
			if (!mesh.resolved && !mesh.failed) {
				GpuResources::MeshLease lease;
				const Util::Outcome outcome = gpu.LeaseMesh(mesh.source.vertexBuffer.get(), mesh.source.indexBuffer.get()).Take(lease);
				if (outcome.Waits()) {
					pending.push_back(slot);
					continue;
				}
				if (outcome.Ready()) {
					const std::uint64_t desc = mesh.source.vertexDesc;
					mesh.row.vertexRef = lease.vertex.buffer.ref;
					mesh.row.indexRef = lease.index.buffer.ref;
					mesh.row.vertexStride = static_cast<std::uint32_t>(desc & 0xF) * 4;
					mesh.row.texcoordOffset = static_cast<std::uint32_t>((desc >> 8) & 0xF) * 4;
					mesh.row.indexCount = mesh.source.indexCount;
					mesh.vertexOwner = std::move(lease.vertex.owner);
					mesh.indexOwner = std::move(lease.index.owner);
					mesh.resolved = true;
					maxIndices = std::max(maxIndices, mesh.row.indexCount);
				} else {
					mesh.failed = true;
					logger::warn("[DCLF] tree LOD: mesh slot {} ({} indices, vertex desc {:#x}) is not drawn: {}", slot, mesh.source.indexCount, mesh.source.vertexDesc, outcome.why);
				}
			}
			a_meshes.push_back(slot);
		}
		changedMeshes = std::move(pending);
		for (const std::uint32_t slot : changedSlots) {
			slotChanged[slot] = 0;
			a_slots.push_back(slot);
		}
		changedSlots.clear();
	}

	const TreeInstances::ShapeRow& Mirror::SlotRow(std::uint32_t a_slot) const
	{
		static const TreeInstances::ShapeRow kFree{};
		const auto* shape = a_slot < slotGroups.size() ? slotGroups[a_slot] : nullptr;
		const auto it = shape ? groups.find(shape) : groups.end();
		return it != groups.end() ? it->second.row : kFree;
	}

	const std::vector<TreeInstances::Instance>* Mirror::SlotInstances(std::uint32_t a_slot) const
	{
		const auto* shape = a_slot < slotGroups.size() ? slotGroups[a_slot] : nullptr;
		const auto it = shape ? groups.find(shape) : groups.end();
		return it != groups.end() ? &it->second.instances : nullptr;
	}

	const TreeInstances::MeshRow& Mirror::MeshSlotRow(std::uint32_t a_slot) const
	{
		static const TreeInstances::MeshRow kNone{};
		const auto* mesh = MeshIn(a_slot);
		return mesh ? mesh->row : kNone;
	}

	const Mesh* Mirror::MeshIn(std::uint32_t a_slot) const
	{
		const auto* key = a_slot < meshSlots.size() ? meshSlots[a_slot] : nullptr;
		const auto it = key ? meshes.find(key) : meshes.end();
		return it != meshes.end() ? &it->second : nullptr;
	}

	std::size_t Mirror::InstanceCount() const
	{
		std::size_t count = 0;
		for (const auto& [shape, group] : groups)
			count += group.instances.size();
		return count;
	}

	namespace
	{
		[[maybe_unused]] const bool g_treeLodMirrorHolders = Snapshot::Holders::Register({ .name = "DCLF.TreeLod.Mirror", .bound = Snapshot::Holders::Bound::Record,
			.side = Snapshot::Holders::Side::Render, .count = [] { return Snapshot::Holders::Count{ .items = RenderMirror().Size() }; },
			.holds = "a mirrored tree LOD group" });
		[[maybe_unused]] const bool g_treeLodRetiredHolders = Snapshot::Holders::Register({ .name = "DCLF.TreeLod.Retired", .bound = Snapshot::Holders::Bound::Frame,
			.side = Snapshot::Holders::Side::Render, .count = [] { return Snapshot::Holders::Count{ .items = RenderMirror().RetiredCount() }; },
			.holds = "a mesh lease no table names, waiting for the next tree LOD commit" });
	}
}
