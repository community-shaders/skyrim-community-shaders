// The index pool that every plain indexed draw binds. It is a copy of the scene's index buffers in one buffer.
// Covers creation, the update at each commit, and the capacity the producer requires.

#include "Features/DrawcallLimitFix/Core/Gpu/SetupPrograms.h"
#include "Features/DrawcallLimitFix/Core/Render/Internal.h"
#include "Features/DrawcallLimitFix/Diagnostics/Draws/Events.h"
#include "Features/DrawcallLimitFix/Diagnostics/MeshCapture/MeshHistory.h"
#include "RenderGraph/Fatal.h"

namespace DCLF
{
	namespace Draws
	{
		namespace
		{
			const SetupPrograms::Compute kIndexPoolProgram{ "DCLF index pool", [] { return ComputeProgram::Desc{ .source = kIndexPoolShader, .constantWords = kIndexPoolConstantWords }; } };
		}

		std::shared_ptr<IndexPool> EnsureIndexPool(SceneBuffers& a_scene, rhi::Device a_device, bool a_small)
		{
			if (a_scene.pool)
				return a_scene.pool;
			auto pool = std::make_shared<IndexPool>();
			pool->program = kIndexPoolProgram.Get();
			pool->dispatchSignature = CreateDispatchSignature(a_device, pool->program->layout->GetHandle());
			if (!pool->dispatchSignature) {
				logger::warn("[DCLF] The index pool's copy program could not be created");
				return nullptr;
			}
			// Units are 16-bit indices. The pool is DCLF's largest table, so it grows by a quarter rather than to a power of two.
			pool->indices = MakeVersioned(CreateWords((a_small ? 4096u : kInitialPoolIndices) / 2, true, "cs.dclf.index-pool"),
				{ .extent = { 0, sizeof(std::uint16_t), 4 }, .policy = org::services::GrowthPolicy::Headroom(25, 2) });
			pool->firsts = MakeVersioned(CreateWords(a_small ? 64u : kInitialGeometries, false, "cs.dclf.pool-firsts"), { .extent = { 0, 4, 4 } });
			auto copies = org::Buffer::CreateUnmaterializedStructuredBuffer(rhi::ContentLifetime::Persistent, a_small ? 16u : 1024u, 4 * sizeof(std::uint32_t), false);
			copies->SetName("cs.dclf.pool-copies");
			copies->Materialize();
			pool->copies = MakeVersioned(std::move(copies), { .extent = { 0, 4 * sizeof(std::uint32_t), 4 * sizeof(std::uint32_t) } });
			a_scene.pool = pool;
			return pool;
		}

		/** @brief A geometry slot's index count in the pool, rounded up to whole words. 0 means none. */
		std::uint32_t PoolIndicesOf(const SceneTables& a_tables, std::uint32_t a_slot)
		{
			const auto& geometry = a_tables.geometries[a_slot];
			if (!geometry.indexAddress || !geometry.indexRef || !geometry.indexBytes)
				return 0;
			return static_cast<std::uint32_t>(std::min<std::uint64_t>((geometry.indexBytes + 3) / 4 * 2, UINT32_MAX & ~1u));
		}

		namespace
		{
			// A version not filled yet gets every first index. Otherwise only the changed slots are uploaded.
			void UploadFirsts(IndexPool& a_pool, const IndexRanges::Update& a_update, const org::services::NamedEntry& a_firsts, std::uint32_t a_count,
				CommitUploads& a_uploads)
			{
				const auto& changed = a_update.changed;
				const bool all = a_update.allFirsts || !a_pool.firstsFilled.Holds(a_firsts);
				a_pool.firstsFilled.Filled(a_firsts);
				const auto held = static_cast<std::uint32_t>(std::min<std::uint64_t>(a_count, a_firsts.units));
				if (all) {
					if (held)
						a_uploads(a_pool.firsts, a_pool.slotFirst.data(), std::size_t(held) * sizeof(std::uint32_t), 0);
					return;
				}
				for (std::size_t i = 0; i < changed.size() && changed[i] < held;) {
					std::size_t j = i + 1;
					while (j < changed.size() && changed[j] == changed[j - 1] + 1 && changed[j] < held)
						++j;
					a_uploads(a_pool.firsts, &a_pool.slotFirst[changed[i]], (j - i) * sizeof(std::uint32_t), std::uint64_t(changed[i]) * sizeof(std::uint32_t));
					i = j;
				}
			}

			// The revision sized the copies buffer for every slot, so overflowing it is a defect, never something to drop.
			std::uint32_t UploadCopies(IndexPool& a_pool, const IndexRanges::Update& a_update, std::uint64_t a_capacity, const org::LatchBlock& a_latch,
				const org::RunRef& a_latchRun, std::uint32_t a_poolOffset, CommitUploads& a_uploads)
			{
				const auto& copies = a_update.copies;
				const auto copyCount = static_cast<std::uint32_t>(copies.size());
				if (copyCount > a_capacity)
					::RenderGraph::Fatal("Drawcall Limit Fix", fmt::format("the index pool's {} copies past the {} its buffer holds (the requirement missed them)", copyCount,
						a_capacity));
				if (copyCount)
					a_uploads(a_pool.copies, copies.data(), std::size_t(copyCount) * sizeof(copies[0]), 0);
				const std::uint32_t dispatch[4] = { std::min(copyCount, kIndexPoolGroupsX), (copyCount + kIndexPoolGroupsX - 1) / kIndexPoolGroupsX, 1, copyCount };
				LatchWrite(a_latch, "shadow index-pool dispatch", a_latchRun, a_poolOffset, std::as_bytes(std::span(dispatch)));
				return copyCount;
			}
		}

		/**
		 * @brief Brings the index pool up to date with the tables and writes the copy dispatch into the latch.
		 * IndexPoolPass runs the copies before the views draw. Returns the copy count.
		 */
		std::uint32_t UpdateIndexPool(const NamedVersions& a_sealed, IndexPool& a_pool, const SceneTables& a_tables, std::uint32_t a_generation, const org::LatchBlock& a_latch,
			const org::RunRef& a_latchRun, std::uint32_t a_poolOffset, CommitUploads& a_uploads)
		{
			auto& p = a_pool;
			const auto count = static_cast<std::uint32_t>(a_tables.geometries.size());
			// A range that does not fit waits. Only unclaimed geometry can, since room for the claims was required.
			const auto& indices = a_sealed.Of(p.indices);
			const auto& firsts = a_sealed.Of(p.firsts);
			const std::uint64_t copiesCapacity = a_sealed.Of(p.copies).units;
			const IndexRanges::Room room{ indices.units, firsts.units, copiesCapacity, p.indicesFilled.Holds(indices) };
			const auto sourceOf = [&](std::uint32_t a_slot) {
				const auto& geometry = a_tables.geometries[a_slot];
				return IndexRanges::Source{ PoolIndicesOf(a_tables, a_slot), geometry.indexContents, geometry.indexBytes, geometry.indexRef };
			};
			IndexRanges::Update update;
			if (!p.cursor.Continues(a_tables.geometryLog, a_generation) || p.slots.size() > count) {
				update = p.Rebuild(count, room, sourceOf);
				p.cursor.Restart(a_generation);
			} else {
				update = p.Follow(count, p.cursor.Unread(a_tables.geometryLog), room, sourceOf);
			}
			// Ask the producer for a newer version, which gets laid out again.
			if (update.fragmented)
				p.fragmentedAt.store(indices.serial, std::memory_order_relaxed);
			// Unique across pools, so a reader that kept one pool's firsts never matches another's.
			static std::uint64_t s_firstsSerials = 0;  // render thread
			if (update.firstsMoved || !p.firstsSerial)
				p.firstsSerial = ++s_firstsSerials;
			p.cursor.Advance(a_tables.geometryLog);
			p.indicesFilled.Filled(indices);
			Diagnostics::MeshHistory::NotePool(update, p);

			UploadFirsts(p, update, firsts, count, a_uploads);
			return UploadCopies(p, update, copiesCapacity, a_latch, a_latchRun, a_poolOffset, a_uploads);
		}
	}

	void IndirectDraws::Impl::RequireIndexPool(GrowthBuild& a_build, SceneBuffers& a_scene, const SceneTables& a_tables, std::uint32_t a_generation)
	{
		if (!a_scene.pool)
			return;
		auto& p = *a_scene.pool;
		// Revision code only.
		auto& b = producer.poolBound;
		const auto count = static_cast<std::uint32_t>(a_tables.geometries.size());
		auto take = [&](std::uint32_t a_slot) {
			const std::uint32_t indices = PoolIndicesOf(a_tables, a_slot);
			b.total = b.total + indices - b.indices[a_slot];
			b.indices[a_slot] = indices;
		};
		if (!b.cursor.Continues(a_tables.geometryLog, a_generation) || b.indices.size() > count) {
			b.indices.assign(count, 0u);
			b.total = 0;
			for (std::uint32_t g = 0; g < count; ++g)
				take(g);
			b.cursor.Restart(a_generation);
		} else {
			const auto first = static_cast<std::uint32_t>(b.indices.size());
			b.indices.resize(count, 0u);
			for (std::uint32_t g = first; g < count; ++g)
				take(g);
			for (const std::uint32_t g : b.cursor.Unread(a_tables.geometryLog))
				if (g < first)
					take(g);
		}
		b.cursor.Advance(a_tables.geometryLog);
		// Require the slack, and a newer version if the last one was found fragmented.
		auto& buffers = SceneBufferSet::Get();
		buffers.Require(a_build, p.indices, Draws::PoolSlack(b.total));
		buffers.RequireNewer(a_build, p.indices, p.fragmentedAt.load(std::memory_order_relaxed));
		UnitGroup{}.Add(p.firsts).Add(p.copies).Require(a_build, std::max(count, 1u));
	}
}
