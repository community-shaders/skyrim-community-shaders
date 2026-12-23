// A buffer's move must reach every user that keeps its place across frames: each by a cursor of its own, whatever the others read and
// whenever it gets to look, and the index pool must never copy from a place nobody leases any more.

#include "SceneRenderer/Gpu/MovedBuffers.h"
#include "SceneRenderer/Render/Resources/IndexRanges.h"
#include "SceneRenderer/Scene/Coordinator/State/BufferSlots.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <optional>
#include <set>
#include <unordered_map>

struct ID3D11Buffer
{
	std::uint32_t id = 0;
};

namespace
{
	using SceneRenderer::MovedBuffers;
	using SceneRenderer::Draws::IndexRanges;

	void Require(bool a_holds, const char* a_what)
	{
		if (a_holds)
			return;
		std::fprintf(stderr, "MovedBuffersTests: %s\n", a_what);
		std::abort();
	}

	struct Place
	{
		std::uint64_t size = 0, address = 0;
		RenderGraph::BufferRef ref;
	};
	struct Lease
	{
		Place buffer;
		std::uint64_t generation = 0;
		std::uint64_t contents = 0;
		std::shared_ptr<const void> owner;
	};

	// Follows GpuResources: an entry lives while a lease does, and a move drops it, so the next lease names the new place.
	struct Registry
	{
		struct Entry
		{
			Place place;
			std::uint64_t generation = 0;
			std::weak_ptr<const std::uint32_t> owner;
		};
		std::unordered_map<ID3D11Buffer*, Entry> entries;
		std::unordered_map<ID3D11Buffer*, std::uint64_t> contents;  // kept over a move, erased by a test that writes the buffer
		std::set<std::uint32_t> held;  // the view slots some lease names
		MovedBuffers moves;
		std::uint64_t generations = 0, contentNumbers = 0;
		std::uint32_t views = 0;
		bool refuse = false, track = true;

		std::optional<Lease> Acquire(ID3D11Buffer* a_buffer)
		{
			if (!a_buffer || refuse)
				return std::nullopt;
			auto& number = contents[a_buffer];
			if (!number)
				number = ++contentNumbers;
			if (const auto it = entries.find(a_buffer); it != entries.end())
				if (auto owner = it->second.owner.lock())
					return Lease{ it->second.place, it->second.generation, number, std::move(owner) };
			const std::uint32_t view = ++views;
			if (track)
				held.insert(view);
			std::shared_ptr<const std::uint32_t> owner(new std::uint32_t(view), [this](const std::uint32_t* a_view) {
				if (track)
					held.erase(*a_view);
				delete a_view;
			});
			Entry entry{ { 1024, 0x1000ull * view, { view, 0 } }, ++generations, owner };
			entries.insert_or_assign(a_buffer, entry);
			return Lease{ entry.place, entry.generation, number, std::move(owner) };
		}
		void BeginFrame(std::span<ID3D11Buffer* const> a_moved = {})
		{
			moves.Trim();
			for (auto* buffer : a_moved)
				if (entries.erase(buffer))
					moves.Note(buffer);
		}
		bool MovedSince(MovedBuffers::Cursor& a_cursor, std::vector<ID3D11Buffer*>& a_moved) const { return moves.Read(a_cursor, a_moved); }
	};

	// As the mirrors keep their meshes.
	struct Mesh
	{
		std::uint32_t slot = 0;
		bool resolved = false;
		struct Source
		{
			struct Reference
			{
				ID3D11Buffer* buffer = nullptr;
				ID3D11Buffer* get() const { return buffer; }
			} vertexBuffer, indexBuffer;
		} source;
		struct Row
		{
			RenderGraph::BufferRef vertexRef, indexRef;
		} row;
		std::shared_ptr<const void> vertexOwner, indexOwner;
	};
	struct Mirror
	{
		std::unordered_map<std::uint32_t, Mesh> meshes;
		std::vector<std::uint32_t> changed;
		std::vector<std::shared_ptr<const void>> retired;
		MovedBuffers::Cursor cursor;

		void Add(Registry& a_registry, std::uint32_t a_slot, ID3D11Buffer& a_vertices, ID3D11Buffer& a_indices)
		{
			auto vertex = a_registry.Acquire(&a_vertices);
			auto index = a_registry.Acquire(&a_indices);
			Mesh mesh{ a_slot, true, { { &a_vertices }, { &a_indices } }, { vertex->buffer.ref, index->buffer.ref }, vertex->owner, index->owner };
			meshes.emplace(a_slot, std::move(mesh));
		}
		std::size_t Follow(Registry& a_registry) { return SceneRenderer::FollowMovedMeshes(a_registry, cursor, meshes, changed, retired); }
		bool Current(Registry& a_registry) const
		{
			for (const auto& [slot, mesh] : meshes)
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
		std::uint64_t vertexGeneration = 0, indexGeneration = 0;
		std::shared_ptr<const void> vertexOwner, indexOwner;
	};
	struct Tables
	{
		Registry& registry;
		std::vector<Record> records;
		std::vector<Import> imports;
		SceneRenderer::Scene::BufferSlots slots;
		MovedBuffers::Cursor cursor;
		std::vector<ID3D11Buffer*> moved;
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
			imports[a_slot] = { vertex->generation, index->generation, vertex->owner, index->owner };
			slots.Add(a_slot, &a_vertices, &a_indices);
			log.push_back(a_slot);
		}
		void Free(std::uint32_t a_slot)
		{
			slots.Remove(a_slot, records[a_slot].vertexBuffer, records[a_slot].indexBuffer);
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
			SceneRenderer::Scene::FollowMovedSlots(registry, std::span<const std::uint32_t>(named), records, imports,
				[&](std::shared_ptr<const void> a_owner) { retired.push_back(std::move(a_owner)); },
				[&](std::uint32_t a_slot) {
					log.push_back(a_slot);
					++count;
				});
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
			first.Add(registry, i, buffers[i * 2], buffers[i * 2 + 1]);
			second.Add(registry, i, buffers[i * 2], buffers[i * 2 + 1]);
		}
		registry.BeginFrame();
		Require(first.Follow(registry) == 0 && second.Follow(registry) == 0, "a first read checks everything and changes nothing");
		ID3D11Buffer* moved[] = { &buffers[0], &buffers[0], &buffers[3] };
		registry.BeginFrame(moved);
		Require(first.Follow(registry) == 2 && first.Current(registry), "the first user follows");
		registry.BeginFrame();  // begun again before the second user looks
		Require(first.Follow(registry) == 0, "a move is followed once");
		Require(second.Follow(registry) == 2 && second.Current(registry), "the second user still sees the move");
		Require(second.retired.size() == 4 && second.changed.size() == 2, "its old leases and changed rows are handed on");

		// The second user falls behind the log.
		for (std::uint32_t frame = 0; frame < 5000; ++frame) {
			ID3D11Buffer* many[] = { &buffers[0], &buffers[2], &buffers[5], &buffers[6] };
			registry.BeginFrame(many);
			(void)first.Follow(registry);
			first.retired.clear();
		}
		std::vector<ID3D11Buffer*> none;
		auto behind = second.cursor;
		Require(!registry.MovedSince(behind, none), "the log forgot the second user's place");
		Require(second.Follow(registry) == 4 && second.Current(registry), "a user behind the log checks every mesh");
		Require(second.Follow(registry) == 0, "and reads on from there");
		registry.moves.Invalidate();
		Require(!registry.MovedSince(second.cursor, none), "a cleared registry makes everybody check");

		// A buffer that cannot be leased again keeps its old place and lease.
		ID3D11Buffer* one[] = { &buffers[0] };
		registry.BeginFrame(one);
		registry.refuse = true;
		Require(first.Follow(registry) == 0, "no new place without a lease");
		Require(registry.held.contains(first.meshes.at(0).row.vertexRef.viewSlot), "the old lease is kept");
	}

	// The tables keep the rows of the last commit that fit. Until the next one their old places must stay leased.
	void MoveWhileNotFitting()
	{
		Registry registry;
		std::vector<ID3D11Buffer> buffers(2);
		Mirror mirror;
		mirror.Add(registry, 0, buffers[0], buffers[1]);
		registry.BeginFrame();
		(void)mirror.Follow(registry);
		auto sent = mirror.meshes.at(0).row;
		for (std::uint32_t commit = 0; commit < 3; ++commit) {
			ID3D11Buffer* moved[] = { &buffers[0], &buffers[1] };
			registry.BeginFrame(moved);
			(void)mirror.Follow(registry);  // does not fit: neither the rows nor the old leases go
			Require(registry.held.contains(sent.vertexRef.viewSlot) && registry.held.contains(sent.indexRef.viewSlot), "the rows last sent stay leased");
		}
		Require(!mirror.changed.empty() && mirror.Current(registry), "the new rows wait for the commit that fits");
		mirror.retired.clear();
		Require(registry.held.size() == 2, "only the current places are held afterwards");
	}

	void MoveAndRelayout()
	{
		Registry registry;
		std::vector<ID3D11Buffer> buffers(12);
		Tables tables(registry);
		Pool pool;
		for (std::uint32_t g = 0; g < 5; ++g)
			tables.Set(g, buffers[g * 2], buffers[g * 2 + 1], 10 + g);
		registry.BeginFrame();
		(void)tables.Follow();
		pool.capacity = 100;
		pool.Check(tables, pool.Update(tables, false));

		ID3D11Buffer* moved[] = { &buffers[3], &buffers[4] };
		registry.BeginFrame(moved);
		Require(tables.Follow() == 2, "both slots follow");
		tables.retired.clear();
		auto update = pool.Update(tables, true);
		Require(update.copies.empty() && !update.firstsMoved && update.changed.empty(), "a move alone copies nothing");
		pool.Check(tables, update);

		// The indices of one slot are written again.
		ID3D11Buffer* written[] = { &buffers[5] };
		registry.contents.erase(&buffers[5]);
		registry.BeginFrame(written);
		Require(tables.Follow() == 1, "the written slot follows");
		tables.retired.clear();
		update = pool.Update(tables, true);
		Require(update.copies.size() == 1, "a write copies its indices again");
		pool.Check(tables, update);

		// In one update: a move, the older move's source, a new version and a slot given to another mesh.
		ID3D11Buffer* again[] = { &buffers[1], &buffers[5] };
		registry.BeginFrame(again);
		(void)tables.Follow();
		tables.Set(3, buffers[10], buffers[11], 40);
		tables.retired.clear();
		pool.capacity = 200;
		update = pool.Update(tables, false);
		Require(update.copies.size() == 5, "a new version is filled whole, once a range");
		pool.Check(tables, update);

		// A slot freed while its move is pending.
		ID3D11Buffer* pending[] = { &buffers[0], &buffers[1], &buffers[2] };
		registry.BeginFrame(pending);
		tables.Free(0);
		Require(tables.Follow() == 1, "only the live slot follows");
		Require(!tables.records[0].vertexRef && !tables.imports[0].vertexOwner, "the freed slot stays empty");
		tables.retired.clear();
		update = pool.Update(tables, false);
		pool.Check(tables, update);
		Require(pool.ranges.slots[0].first == IndexRanges::kNoRange, "and its range goes");
		// The slot taken by another mesh after the move.
		tables.Set(0, buffers[6], buffers[7], 6);
		registry.BeginFrame();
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
		registry.BeginFrame();
		(void)tables.Follow();

		tables.Set(8, buffers[16], buffers[17], kLarge);
		auto update = pool.Update(tables, true);
		Require(pool.ranges.waiting.size() == 1 && !update.fragmented && update.copies.empty(), "it waits for growth");
		pool.Check(tables, update);
		ID3D11Buffer* moved[] = { &buffers[17] };
		registry.BeginFrame(moved);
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
		if (update.fragmented)
			update = pool.Update(tables, false);
		Require(pool.ranges.waiting.empty(), "a relayout makes the hole");
		pool.Check(tables, update);
	}

	template <class Run>
	double BestMs(Run&& a_run)
	{
		double best = 1e9;
		for (int i = 0; i < 20; ++i)
			best = std::min(best, a_run());
		return best;
	}

	// 512 moved buffers among five times a full load's slots.
	void Cost()
	{
		constexpr std::uint32_t kSlots = 54000;
		Registry registry;
		registry.track = false;
		registry.entries.reserve(kSlots * 2);
		std::vector<ID3D11Buffer> buffers(kSlots * 2);
		Tables tables(registry);
		for (std::uint32_t g = 0; g < kSlots; ++g)
			tables.Set(g, buffers[g * 2], buffers[g * 2 + 1], 300);
		Pool pool;
		pool.capacity = SceneRenderer::Draws::PoolSlack(std::uint64_t(kSlots) * 300);
		registry.BeginFrame();
		(void)tables.Follow();
		(void)pool.Update(tables, false);
		double poolBest = 1e9;
		std::uint32_t at = 0;
		const double follow = BestMs([&] {
			std::vector<ID3D11Buffer*> moved;
			for (std::uint32_t i = 0; i < 512; ++i)
				moved.push_back(&buffers[(at += 211) % buffers.size()]);
			registry.BeginFrame(moved);
			const auto start = std::chrono::steady_clock::now();
			Require(tables.Follow() > 0, "the moves reach their slots");
			const auto middle = std::chrono::steady_clock::now();
			(void)pool.Update(tables, true);
			poolBest = std::min(poolBest, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - middle).count());
			tables.retired.clear();
			return std::chrono::duration<double, std::milli>(middle - start).count();
		});
		const double idle = BestMs([&] {
			registry.BeginFrame();
			const auto start = std::chrono::steady_clock::now();
			Require(tables.Follow() == 0, "no move, no work");
			return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
		});
		std::printf("512 moves among %u slots: tables %.3f ms, index pool %.3f ms; without moves %.5f ms\n", kSlots, follow, poolBest, idle);
	}
}

int main()
{
	TwoUsers();
	MoveWhileNotFitting();
	MoveAndRelayout();
	LargeIndexBuffer();
	Cost();
	return 0;
}
