// A buffer's move must reach every user that keeps its place across frames, whenever it gets to look, and the index pool must never copy
// from a place nobody leases any more.
#include "Check.h"
#include "SceneRenderer/Gpu/LeasedMeshes.h"
#include "SceneRenderer/Render/Resources/IndexRanges.h"
#include "SceneRenderer/Scene/Coordinator/State/BufferSlots.h"

#include <cstdio>
#include <optional>
#include <set>
#include <unordered_map>
#include <utility>
#include <vector>

struct ID3D11Buffer
{
	std::uint32_t id = 0;
};

namespace
{
	using SceneRenderer::Draws::IndexRanges;

	struct Place
	{
		std::uint64_t size = 0, address = 0;
		RenderGraph::BufferRef ref;
	};
	struct Lease
	{
		Place buffer;
		std::uint64_t contents = 0;
		std::shared_ptr<const void> owner;
	};

	// Follows GpuResources and the geometry pool: a move gives a buffer a new place, a write gives it a new contents number, and the log names
	// both by the number the buffer had.
	struct Registry
	{
		struct Item
		{
			Place place;
			std::uint64_t contents = 0;
		};
		static constexpr std::uint64_t kKept = 64;  // frames with news that the log reaches back
		std::unordered_map<ID3D11Buffer*, Item> items;
		std::multiset<std::uint32_t> held;  // the view slots that leases name
		std::vector<std::vector<std::uint64_t>> log;
		std::uint64_t contentNumbers = 0;
		std::uint32_t views = 0;
		bool refuse = false, waits = false, track = true;  // waits: what is refused is still on its way

		Place NewPlace()
		{
			const std::uint32_t view = ++views;
			return { 1024, 0x1000ull * view, { view, 0 } };
		}
		std::optional<Lease> Acquire(ID3D11Buffer* a_buffer)
		{
			if (!a_buffer || refuse)
				return std::nullopt;
			auto [it, made] = items.try_emplace(a_buffer);
			if (made)
				it->second = { NewPlace(), ++contentNumbers };
			const auto& [place, contents] = it->second;
			if (track)
				held.insert(place.ref.viewSlot);
			std::shared_ptr<const std::uint32_t> owner(new std::uint32_t(place.ref.viewSlot), [this](const std::uint32_t* a_view) {
				if (track)
					held.erase(held.find(*a_view));
				delete a_view;
			});
			return Lease{ place, contents, std::move(owner) };
		}
		/** @brief One frame's moves and writes. */
		void Frame(std::span<ID3D11Buffer* const> a_moved = {}, std::span<ID3D11Buffer* const> a_written = {})
		{
			std::vector<std::uint64_t> news;
			for (auto* buffer : a_moved)
				if (const auto it = items.find(buffer); it != items.end()) {
					news.push_back(it->second.contents);
					it->second.place = NewPlace();
				}
			for (auto* buffer : a_written)
				if (const auto it = items.find(buffer); it != items.end())
					news.push_back(std::exchange(it->second.contents, ++contentNumbers));
			if (!news.empty())
				log.push_back(std::move(news));
		}
		struct MeshLease
		{
			Lease vertex, index;
		};
		struct Outcome
		{
			bool ready = false, waits = false;
			const char* why = "";
			bool Ready() const { return ready; }
			bool Waits() const { return waits; }
		};
		struct ResolvedLease
		{
			std::optional<Lease> vertex, index;
			bool waits = false;
			Outcome Take(MeshLease& a_out)
			{
				if (!vertex || !index)
					return { .waits = waits, .why = "refused" };
				a_out = { *std::move(vertex), *std::move(index) };
				return { .ready = true };
			}
		};
		ResolvedLease LeaseMesh(ID3D11Buffer* a_vertex, ID3D11Buffer* a_index) { return { Acquire(a_vertex), Acquire(a_index), waits }; }
		bool MovedSince(std::uint64_t& a_cursor, std::vector<std::uint64_t>& a_moved) const
		{
			a_moved.clear();
			const std::uint64_t end = log.size();
			const bool reached = end - a_cursor <= kKept;
			for (std::uint64_t at = reached ? a_cursor : end - kKept; at < end; ++at)
				a_moved.insert(a_moved.end(), log[at].begin(), log[at].end());
			a_cursor = end;
			return reached;
		}
	};

	// As the mirrors keep their meshes.
	struct Source
	{
		const void* key = nullptr;
		struct Reference
		{
			ID3D11Buffer* buffer = nullptr;
			ID3D11Buffer* get() const { return buffer; }
		} vertexBuffer, indexBuffer;
	};
	struct Row
	{
		RenderGraph::BufferRef vertexRef, indexRef;
	};
	using Mesh = SceneRenderer::LeasedMesh<Source, Row>;
	struct Mirror
	{
		SceneRenderer::LeasedMeshes<Mesh> meshes;
		std::size_t refused = 0;

		const void* Add(ID3D11Buffer& a_vertices, ID3D11Buffer& a_indices) { return meshes.Add(Source{ &a_vertices, { &a_vertices }, { &a_indices } }); }
		std::vector<std::uint32_t> Settle(Registry& a_registry)
		{
			std::vector<std::uint32_t> changed;
			meshes.Settle(a_registry, changed, [](Mesh&) { return true; }, [&](const Mesh&, const char*) { ++refused; });
			return changed;
		}
		std::size_t Follow(Registry& a_registry) { return meshes.FollowMoves(a_registry); }
		bool Current(Registry& a_registry) const
		{
			for (const auto& [key, mesh] : meshes.All())
				if (mesh.row.vertexRef != a_registry.Acquire(mesh.source.vertexBuffer.get())->buffer.ref ||
					mesh.row.indexRef != a_registry.Acquire(mesh.source.indexBuffer.get())->buffer.ref)
					return false;
			return true;
		}
	};

	// As the scene tables keep their geometry.
	struct Record
	{
		ID3D11Buffer* vertexBuffer = nullptr;
		ID3D11Buffer* indexBuffer = nullptr;
		std::uint64_t vertexAddress = 0, indexAddress = 0;
		RenderGraph::BufferRef vertexRef, indexRef;
		std::uint64_t vertexBytes = 0, indexBytes = 0, indexContents = 0;
		std::uint32_t indexCount = 0;
	};
	struct Import
	{
		std::uint64_t vertexContents = 0;
		std::shared_ptr<const void> vertexOwner, indexOwner;
	};
	struct Tables
	{
		Registry& registry;
		std::vector<Record> records;
		std::vector<Import> imports;
		SceneRenderer::Scene::BufferSlots slots;
		std::uint64_t cursor = 0;
		std::vector<std::uint64_t> moved;
		std::vector<std::uint32_t> named, log;
		std::vector<std::shared_ptr<const void>> retired;

		explicit Tables(Registry& a_registry) :
			registry(a_registry) {}

		void Set(std::uint32_t a_slot, ID3D11Buffer& a_vertices, ID3D11Buffer& a_indices, std::uint32_t a_indexCount)
		{
			if (records.size() <= a_slot) {
				records.resize(a_slot + 1);
				imports.resize(a_slot + 1);
			}
			Free(a_slot);
			auto vertex = registry.Acquire(&a_vertices);
			auto index = registry.Acquire(&a_indices);
			records[a_slot] = { &a_vertices, &a_indices, vertex->buffer.address, index->buffer.address, vertex->buffer.ref, index->buffer.ref, vertex->buffer.size,
				std::uint64_t(a_indexCount) * 2, index->contents, a_indexCount };
			imports[a_slot] = { vertex->contents, vertex->owner, index->owner };
			slots.Add(a_slot, vertex->contents, index->contents);
			log.push_back(a_slot);
		}
		void Free(std::uint32_t a_slot)
		{
			slots.Remove(a_slot, imports[a_slot].vertexContents, records[a_slot].indexContents);
			retired.push_back(std::move(imports[a_slot].vertexOwner));
			retired.push_back(std::move(imports[a_slot].indexOwner));
			records[a_slot] = {};
			imports[a_slot] = {};
			log.push_back(a_slot);
		}
		std::size_t Follow()
		{
			const bool reached = registry.MovedSince(cursor, moved);
			if (reached && moved.empty())
				return 0;
			if (reached) {
				slots.Under(moved, named);
			} else {
				named.clear();
				for (std::uint32_t g = 0; g < records.size(); ++g)
					if (records[g].vertexBuffer)
						named.push_back(g);
			}
			std::size_t count = 0;
			SceneRenderer::Scene::FollowMovedSlots(registry, std::span<const std::uint32_t>(named), slots, records, imports, [&](std::shared_ptr<const void> a_owner) { retired.push_back(std::move(a_owner)); }, [&](std::uint32_t a_slot) {
					log.push_back(a_slot);
					++count; });
			return count;
		}
		IndexRanges::Source SourceOf(std::uint32_t a_slot) const
		{
			const auto& record = records[a_slot];
			return { (record.indexCount + 1) & ~1u, record.indexContents, record.indexBytes, record.indexRef };
		}
	};

	struct Pool
	{
		IndexRanges ranges;
		std::uint64_t capacity = 0, indicesHeld = 0;  // the version asked for and the one last filled

		IndexRanges::Update Update(Tables& a_tables, bool a_filled)
		{
			const auto count = static_cast<std::uint32_t>(a_tables.records.size());
			const IndexRanges::Room room{ capacity, count, count, a_filled };
			auto update = ranges.Follow(count, a_tables.log, room, [&](std::uint32_t a_slot) { return a_tables.SourceOf(a_slot); });
			a_tables.log.clear();
			return update;
		}
		void Check(const Tables& a_tables, const IndexRanges::Update& a_update) const
		{
			std::vector<std::pair<std::uint32_t, std::uint32_t>> taken;
			for (std::uint32_t g = 0; g < ranges.slots.size(); ++g) {
				const auto& range = ranges.slots[g];
				const auto source = a_tables.SourceOf(g);
				Require(range.first == ranges.slotFirst[g], "the first index on the GPU is the range's");
				if (range.first == IndexRanges::kNoRange)
					continue;
				Require(range.contents == source.contents && range.ref == source.ref, "every range names its slot's current buffer and place");
				taken.emplace_back(range.first, range.count);
			}
			std::sort(taken.begin(), taken.end());
			for (std::size_t i = 1; i < taken.size(); ++i)
				Require(taken[i - 1].first + taken[i - 1].second <= taken[i].first, "no two ranges overlap");
			Require(taken.empty() || taken.back().first + std::uint64_t(taken.back().second) <= capacity, "every range is inside the version");
			for (const auto& copy : a_update.copies)
				Require(a_tables.registry.held.contains(copy[0]), "a copy reads only what is leased");
		}
	};

	void TwoUsers()
	{
		Registry registry;
		std::vector<ID3D11Buffer> buffers(8);
		Mirror first, second;
		for (std::uint32_t i = 0; i < 4; ++i) {
			first.Add(buffers[i * 2], buffers[i * 2 + 1]);
			second.Add(buffers[i * 2], buffers[i * 2 + 1]);
		}
		Require(first.Settle(registry).size() == 4 && second.Settle(registry).size() == 4, "every new mesh is sent once");
		registry.Frame();
		Require(first.Follow(registry) == 0 && second.Follow(registry) == 0, "without a move nothing changes");
		ID3D11Buffer* moved[] = { &buffers[0], &buffers[0], &buffers[3] };
		registry.Frame(moved);
		Require(first.Follow(registry) == 2 && first.Current(registry), "the first user follows");
		registry.Frame();  // begun again before the second user looks
		Require(first.Follow(registry) == 0, "a move is followed once");
		Require(second.Follow(registry) == 2 && second.Current(registry), "the second user still sees the move");
		Require(second.meshes.TakeRetired().size() == 4 && second.Settle(registry).size() == 2, "its old leases and changed rows are handed on");

		// The second user falls behind the log. This cursor reads when it does.
		std::vector<std::uint64_t> none;
		std::uint64_t behind = 0;
		(void)registry.MovedSince(behind, none);
		for (std::uint32_t frame = 0; frame < 2 * Registry::kKept; ++frame) {
			ID3D11Buffer* many[] = { &buffers[0], &buffers[2], &buffers[5], &buffers[6] };
			registry.Frame(many);
			(void)first.Follow(registry);
			(void)first.meshes.TakeRetired();
		}
		Require(!registry.MovedSince(behind, none), "the log forgot the second user's place");
		Require(second.Follow(registry) == 4 && second.Current(registry), "a user behind the log checks every mesh");
		Require(second.Follow(registry) == 0, "and reads on from there");

		// A buffer that cannot be leased again keeps its old place and lease.
		ID3D11Buffer* one[] = { &buffers[0] };
		registry.Frame(one);
		registry.refuse = true;
		Require(first.Follow(registry) == 0, "no new place without a lease");
		Require(registry.held.contains(first.meshes.In(0)->row.vertexRef.viewSlot), "the old lease is kept");
	}

	// The tables keep the rows of the last commit that fit. Until the next one their old places must stay leased.
	void MoveWhileNotFitting()
	{
		Registry registry;
		std::vector<ID3D11Buffer> buffers(2);
		Mirror mirror;
		mirror.Add(buffers[0], buffers[1]);
		(void)mirror.Settle(registry);
		registry.Frame();
		(void)mirror.Follow(registry);
		const auto sent = mirror.meshes.In(0)->row;
		for (std::uint32_t commit = 0; commit < 3; ++commit) {
			ID3D11Buffer* moved[] = { &buffers[0], &buffers[1] };
			registry.Frame(moved);
			(void)mirror.Follow(registry);  // does not fit: neither the rows nor the old leases go
			Require(registry.held.contains(sent.vertexRef.viewSlot) && registry.held.contains(sent.indexRef.viewSlot), "the rows last sent stay leased");
		}
		Require(mirror.Settle(registry).size() == 1 && mirror.Current(registry), "the new row waits for the commit that fits");
		(void)mirror.meshes.TakeRetired();
		Require(registry.held.size() == 2, "only the current places are held afterwards");
	}

	void MeshUsers()
	{
		Registry registry;
		std::vector<ID3D11Buffer> buffers(6);
		Mirror mirror;
		registry.refuse = registry.waits = true;
		const auto* key = mirror.Add(buffers[0], buffers[1]);
		Require(mirror.Add(buffers[0], buffers[1]) == key && mirror.meshes.Slots() == 1, "two users share a mesh");
		Require(mirror.Settle(registry).size() == 1 && !mirror.meshes.In(0)->resolved, "a mesh without a lease yet sends an empty row");
		registry.refuse = registry.waits = false;
		Require(mirror.Settle(registry).size() == 1 && mirror.meshes.In(0)->resolved, "and is asked again");
		Require(mirror.Settle(registry).empty(), "nothing changed since");

		Require(!mirror.meshes.Remove(key) && mirror.meshes.In(0), "one user is left");
		Require(mirror.meshes.Remove(key) && !mirror.meshes.In(0) && mirror.meshes.RetiredCount() == 2, "the last one takes the mesh and retires its leases");
		Require(mirror.Settle(registry).size() == 1, "the free slot's row is cleared");

		registry.refuse = true;
		mirror.Add(buffers[2], buffers[3]);
		Require(mirror.meshes.Slots() == 1 && mirror.Settle(registry).size() == 1 && mirror.refused == 1, "its slot is taken again, by a mesh that can never be leased");
		mirror.meshes.MarkAll();
		Require(mirror.Settle(registry).size() == 1 && mirror.refused == 1, "which is not asked again");
	}

	void MoveAndRelayout()
	{
		Registry registry;
		std::vector<ID3D11Buffer> buffers(12);
		Tables tables(registry);
		Pool pool;
		for (std::uint32_t g = 0; g < 5; ++g)
			tables.Set(g, buffers[g * 2], buffers[g * 2 + 1], 10 + g);
		registry.Frame();
		(void)tables.Follow();
		pool.capacity = 100;
		pool.Check(tables, pool.Update(tables, false));

		ID3D11Buffer* moved[] = { &buffers[3], &buffers[4] };
		registry.Frame(moved);
		Require(tables.Follow() == 2, "both slots follow");
		tables.retired.clear();
		auto update = pool.Update(tables, true);
		Require(update.copies.empty() && !update.firstsMoved && update.changed.empty(), "a move alone copies nothing");
		pool.Check(tables, update);

		ID3D11Buffer* written[] = { &buffers[5] };
		registry.Frame({}, written);
		Require(tables.Follow() == 1, "the written slot follows");
		tables.retired.clear();
		update = pool.Update(tables, true);
		Require(update.copies.size() == 1, "a write copies its indices again");
		pool.Check(tables, update);
		registry.Frame(written);
		Require(tables.Follow() == 1, "a move after the write is followed under the new number");
		tables.retired.clear();
		pool.Check(tables, pool.Update(tables, true));

		// In one update: a move, the older move's source, a new version and a slot given to another mesh.
		ID3D11Buffer* again[] = { &buffers[1], &buffers[5] };
		registry.Frame(again);
		(void)tables.Follow();
		tables.Set(3, buffers[10], buffers[11], 40);
		tables.retired.clear();
		pool.capacity = 200;
		update = pool.Update(tables, false);
		Require(update.copies.size() == 5, "a new version is filled whole, once a range");
		pool.Check(tables, update);

		ID3D11Buffer* pending[] = { &buffers[0], &buffers[1], &buffers[2] };
		registry.Frame(pending);
		tables.Free(0);
		Require(tables.Follow() == 1, "only the live slot follows");
		Require(!tables.records[0].vertexRef && !tables.imports[0].vertexOwner, "the freed slot stays empty");
		tables.retired.clear();
		update = pool.Update(tables, false);
		pool.Check(tables, update);
		Require(pool.ranges.slots[0].first == IndexRanges::kNoRange, "and its range goes");
		tables.Set(0, buffers[6], buffers[7], 6);
		registry.Frame();
		Require(tables.Follow() == 0, "the old mesh's move does not touch the new one");
	}

	void LargeIndexBuffer()
	{
		Registry registry;
		std::vector<ID3D11Buffer> buffers(40);
		Tables tables(registry);
		Pool pool;
		constexpr std::uint32_t kLarge = 10u << 20;  // 20 MB of 16-bit indices
		for (std::uint32_t g = 0; g < 8; ++g)
			tables.Set(g, buffers[g * 2], buffers[g * 2 + 1], 3000);
		pool.capacity = SceneRenderer::Draws::PoolSlack(8 * 3000);
		pool.Check(tables, pool.Update(tables, false));
		registry.Frame();
		(void)tables.Follow();

		tables.Set(8, buffers[16], buffers[17], kLarge);
		auto update = pool.Update(tables, true);
		Require(pool.ranges.waiting.size() == 1 && !update.fragmented && update.copies.empty(), "it waits for growth");
		pool.Check(tables, update);
		ID3D11Buffer* moved[] = { &buffers[17] };
		registry.Frame(moved);
		(void)tables.Follow();
		tables.retired.clear();
		pool.capacity = SceneRenderer::Draws::PoolSlack(8 * 3000 + kLarge);
		update = pool.Update(tables, false);
		Require(update.copies.size() == 9 && pool.ranges.waiting.empty(), "growth takes it and keeps the rest");
		pool.Check(tables, update);

		// Freed and back: its range is found again. Then a hole too small for a second one asks for a new layout.
		tables.Free(8);
		pool.Check(tables, pool.Update(tables, true));
		tables.Set(8, buffers[16], buffers[17], kLarge);
		update = pool.Update(tables, true);
		Require(update.copies.size() == 1 && update.copies[0][3] == kLarge / 2, "one copy of all its words");
		pool.Check(tables, update);
		tables.Free(8);
		(void)pool.Update(tables, true);
		for (std::uint32_t g = 9; g < 11; ++g)
			tables.Set(g, buffers[g * 2], buffers[g * 2 + 1], g == 9 ? 2000000 : 3000);
		(void)pool.Update(tables, true);
		tables.Free(9);
		pool.capacity = SceneRenderer::Draws::PoolSlack(9 * 3000 + kLarge);
		tables.Set(8, buffers[16], buffers[17], kLarge);
		update = pool.Update(tables, true);
		Require(update.fragmented, "no hole takes it though there is room enough");
		update = pool.Update(tables, false);
		Require(pool.ranges.waiting.empty(), "a relayout makes the hole");
		pool.Check(tables, update);
	}
}

int main()
{
	TwoUsers();
	MoveWhileNotFitting();
	MeshUsers();
	MoveAndRelayout();
	LargeIndexBuffer();
}
