// Occlusion queries the render graph counts. See OcclusionQueries.h.

#include "RenderGraph/Engine/Queries/OcclusionQueries.h"
#include "RenderGraph/Engine/Engine.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/FrameClock.h"

#include "Utils/Logging.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <format>
#include <mutex>
#include <utility>

#include "RenderGraph/FrameStaging.h"
#include "RenderGraph/RenderGraphRuntime.h"

#include <OpenRenderGraph/Host/GpuPoint.h>
#include <OpenRenderGraph/Host/GraphHostClass.h>
#include <Render/RunRef.h>
#include <Resources/Buffers/Buffer.h>

#include <memory>
#include <string>
#include <vector>

namespace RenderGraph::Engine::OcclusionQueries
{
	namespace
	{
		// The first answers are logged one by one, then a summary per slot every kSummaryReads answers.
		constexpr std::uint32_t kLoggedAnswers = 12;
		constexpr std::uint32_t kSummaryReads = 100;

		using Ring = QueryRing::State;

		struct Slot
		{
			bool begun = false;   // a Bracket began it
			bool ready = false;
			bool taken = false;   // its answer was taken (Take)
			std::uint64_t tag = 0;
			std::uint32_t value = 0;
			std::uint32_t last = 0;
			std::shared_ptr<Ring> ring;
			std::uint32_t range = 0;
			std::uint64_t generation = 0;
			std::uint32_t query = 0;
			std::uint32_t reads = 0, notReady = 0, minimum = UINT32_MAX, maximum = 0;
			std::uint64_t sum = 0;
		};

		struct Counters
		{
			std::atomic<std::uint64_t> answers{ 0 }, notReady{ 0 }, skipped{ 0 };
		};

		struct Globals
		{
			std::mutex mutex;
			std::array<Slot, kSlots> slots;
			Counters counters;
			std::uint32_t logged = 0;
			bool active = false;
		};

		Globals& Get()
		{
			static Globals globals;
			return globals;
		}

		Util::ReasonLog& Skips()
		{
			static Util::ReasonLog log("[ORG] occlusion queries: a query answers its last count", spdlog::level::warn);
			return log;
		}

		/** @brief Mutex held. */
		void Deliver(Slot& a_slot, std::uint32_t a_value)
		{
			a_slot.value = a_value;
			a_slot.last = a_value;
			a_slot.ready = true;
			a_slot.ring.reset();
		}

		/** @brief Mutex held. */
		void NoteAnswer(Globals& a_globals, std::int32_t a_index, Slot& a_slot)
		{
			++a_slot.reads;
			a_slot.sum += a_slot.value;
			a_slot.minimum = (std::min)(a_slot.minimum, a_slot.value);
			a_slot.maximum = (std::max)(a_slot.maximum, a_slot.value);
			if (a_globals.logged < kLoggedAnswers) {
				++a_globals.logged;
				logger::info("[ORG] occlusion queries: slot {} read {} samples", a_index, a_slot.value);
			}
			if (a_slot.reads >= kSummaryReads) {
				logger::info("[ORG] occlusion queries: slot {}: {} reads, samples last {}, min {}, max {}, mean {:.1f}; {} not-ready polls", a_index, a_slot.reads,
					a_slot.value, a_slot.minimum, a_slot.maximum, static_cast<double>(a_slot.sum) / a_slot.reads, a_slot.notReady);
				a_slot.reads = a_slot.notReady = 0;
				a_slot.sum = 0;
				a_slot.minimum = UINT32_MAX;
				a_slot.maximum = 0;
			}
		}

		/** @brief Mutex held. */
		void SkipSlot(Globals& a_globals, Slot& a_slot, std::string_view a_why)
		{
			Deliver(a_slot, a_slot.last);
			a_globals.counters.skipped.fetch_add(1, std::memory_order_relaxed);
			Skips().Report(a_why);
		}

		/** @brief Mutex held. Reads a range's counts once its work is done, either at the lease's next commit or when its GPU point is reached. */
		bool Harvest(Globals& a_globals, Ring& a_ring, std::uint32_t a_range, bool a_retired);
	}

	struct QueryRing::State
	{
		struct Run
		{
			org::RunRef ref;                  // a stage's staging run until the stage's commit moves it
			std::vector<std::int32_t> slots;  // kNoSlot for none
			std::uint64_t generation = 0;
			std::uint64_t frame = 0;  // the render frame of its last commit
			bool committed = false, submitted = false, harvested = false;
			bool unresolved = false;         // its pass had not declared the readback, so nothing was resolved into it
			org::GpuPoint point;
			std::uint64_t seals = 0;
			bool sealed = false;  // point is a seal's, taken after the run was submitted (Harvest)
		};

		struct Chunk
		{
			rhi::QueryPoolPtr pool;
			std::shared_ptr<org::Buffer> readback;
		};

		std::string name;
		mutable rhi::Device device;  // ChunkOf makes pools from a const ring
		std::uint32_t perRun = 0;
		std::uint64_t stride = 8;
		// Grown at commit on the render thread and read at record time on any thread. A chunk never moves.
		mutable std::mutex chunkMutex;
		mutable std::vector<std::unique_ptr<Chunk>> chunks;
		std::vector<Run> runs;  // by lease index, guarded by the globals' mutex
		std::uint32_t lastCommitted = ~0u;
		std::uint64_t generations = 0;

		/** @brief Moves a stage's staging-run commits onto the run that submits it. */
		struct Mover final : ::RenderGraph::RunSlotsRegistry::Entry
		{
			State* state = nullptr;
			void MoveRun(const org::RunRef& a_from, const org::RunRef& a_to) const override;
			void DropRun(const org::RunRef& a_run) const override;
		};
		Mover mover;

		State()
		{
			mover.state = this;
			::RenderGraph::RunSlotsRegistry::Add(&mover);
		}
		~State() { ::RenderGraph::RunSlotsRegistry::Remove(&mover); }
		State(const State&) = delete;
		State& operator=(const State&) = delete;

		static std::uint32_t ChunkIndex(std::uint32_t a_range) { return a_range / QueryRing::kRunsPerChunk; }

		/** @brief With a_make, on the render thread at commit, makes a new chunk. Null if not made or on failure, logged once. */
		Chunk* ChunkOf(std::uint32_t a_range, bool a_make = false, bool* a_made = nullptr) const
		{
			const std::uint32_t index = ChunkIndex(a_range);
			const std::scoped_lock lock(chunkMutex);
			if (chunks.size() <= index) {
				if (!a_make)
					return nullptr;
				chunks.resize(static_cast<std::size_t>(index) + 1);
			}
			auto& chunk = chunks[index];
			if (chunk || !a_make)
				return chunk.get();
			auto made = std::make_unique<Chunk>();
			rhi::QueryPoolDesc desc{};
			desc.type = rhi::QueryType::Occlusion;
			desc.count = QueryRing::kRunsPerChunk * perRun;
			if (device.CreateQueryPool(desc, made->pool) == rhi::Result::Ok && made->pool) {
				made->pool->SetName(std::format("{}.pool{}", name, index).c_str());
				made->readback = org::Buffer::CreateShared(rhi::ContentLifetime::Transient, rhi::HeapType::Readback, stride * desc.count);
				if (made->readback)
					made->readback->SetName(std::format("{}.readback{}", name, index));
			}
			if (!made->pool || !made->readback)
				RenderGraph::Fatal("occlusion queries", std::format("{}: no query pool or readback for lease indices from {}", name, index * QueryRing::kRunsPerChunk));
			chunk = std::move(made);
			if (a_made)
				*a_made = true;
			return chunk.get();
		}
		std::uint32_t First(std::uint32_t a_range) const { return (a_range % QueryRing::kRunsPerChunk) * perRun; }
	};

	namespace
	{
		bool Harvest(Globals& a_globals, Ring& a_ring, std::uint32_t a_range, bool a_retired)
		{
			if (a_range >= a_ring.runs.size())
				return true;
			auto& run = a_ring.runs[a_range];
			if (!run.committed || run.harvested)
				return true;
			const auto bound = [&](std::int32_t a_index) -> Slot* {
				if (a_index < 0 || a_index >= static_cast<std::int32_t>(kSlots))
					return nullptr;
				auto& slot = a_globals.slots[a_index];
				return slot.ring.get() == &a_ring && slot.range == a_range && slot.generation == run.generation ? &slot : nullptr;
			};
			// A stage run not yet submitted is not ready until the stage submits it or its lease comes round.
			if (!run.submitted && !run.unresolved && !a_retired)
				return false;
			if (!run.submitted || run.unresolved) {
				// A run that failed after its commit, or a pass built before its readback existed, counted nothing.
				for (const auto index : run.slots)
					if (auto* slot = bound(index))
						SkipSlot(a_globals, *slot, run.unresolved ? "its readback was not declared yet" : "its run was committed but not submitted");
				run.harvested = true;
				return true;
			}
			// A stage's tap calls executed at its commit, before the stage submits the run, so the point Executed took names only earlier
			// work. The run is submitted by the frame's end, so the first seal after Executed covers it: its point is the run's.
			if (!a_retired && !run.sealed) {
				auto* host = RenderGraphRuntime::Get().Host();
				if (!host || host->Seals() <= run.seals)
					return false;
				run.point = host->SealedPoint();
				run.sealed = true;
			}
			// At the lease's next commit the run has retired. Its point may name later work on other queues, so do not ask it then.
			if (!a_retired && !run.point.Reached())
				return false;
			auto* chunk = a_ring.ChunkOf(a_range);
			void* mapped = nullptr;
			if (chunk)
				chunk->readback->GetAPIResource().Map(&mapped);
			const auto* counts = static_cast<const std::uint64_t*>(mapped);
			// A slot several queries count answers their sum.
			std::array<std::uint64_t, kSlots> sums{};
			std::array<bool, kSlots> named{};
			for (std::uint32_t i = 0; i < run.slots.size(); ++i) {
				const auto index = run.slots[i];
				if (!bound(index))
					continue;
				named[index] = true;
				if (counts)
					sums[index] += counts[(std::uint64_t(a_ring.First(a_range)) + i) * a_ring.stride / sizeof(std::uint64_t)];
			}
			for (std::uint32_t index = 0; index < kSlots; ++index) {
				if (!named[index])
					continue;
				auto& slot = a_globals.slots[index];
				if (counts)
					Deliver(slot, static_cast<std::uint32_t>((std::min)(sums[index], std::uint64_t{ UINT32_MAX })));
				else
					SkipSlot(a_globals, slot, "its readback could not be mapped");
			}
			if (mapped)
				chunk->readback->GetAPIResource().Unmap(0, 0);
			run.harvested = true;
			return true;
		}
	}

	std::shared_ptr<QueryRing> QueryRing::Create(std::string_view a_name, std::uint32_t a_perRun)
	{
		auto* host = RenderGraphRuntime::Get().Host();
		if (!host || !a_perRun)
			return nullptr;
		auto state = std::make_shared<State>();
		state->name = std::string(a_name);
		state->device = host->Device();
		state->perRun = a_perRun;
		// A pool that cannot be made at all fails the client's setup.
		{
			rhi::QueryPoolDesc desc{};
			desc.type = rhi::QueryType::Occlusion;
			desc.count = kRunsPerChunk * a_perRun;
			rhi::QueryPoolPtr probe;
			if (state->device.CreateQueryPool(desc, probe) != rhi::Result::Ok || !probe)
				RenderGraph::Fatal("occlusion queries", std::format("{}: no occlusion query pool of {}", state->name, desc.count));
			state->stride = (std::max)(probe->GetQueryResultInfo().elementSize, 8u);
		}
		// Make every chunk play reaches now, so the first build declares their readbacks and no commit forces a rebuild mid-play.
		for (std::uint32_t chunk = 0; chunk < kSetupChunks; ++chunk)
			if (!state->ChunkOf(chunk * kRunsPerChunk, true))
				return nullptr;
		logger::info("[ORG] occlusion queries: {}: {} queries a run, in pools of {} runs; {} lease indices made at setup", state->name, a_perRun, kRunsPerChunk,
			kSetupChunks * kRunsPerChunk);
		return std::make_shared<QueryRing>(std::move(state));
	}

	std::uint32_t QueryRing::PerRun() const { return state->perRun; }

	std::vector<std::shared_ptr<org::Resource>> QueryRing::Readbacks() const
	{
		const std::scoped_lock lock(state->chunkMutex);
		std::vector<std::shared_ptr<org::Resource>> readbacks;
		// Chunks are made in lease order, so the made ones are a prefix.
		for (const auto& chunk : state->chunks) {
			if (!chunk)
				break;
			readbacks.push_back(chunk->readback);
		}
		return readbacks;
	}

	rhi::QueryPoolHandle QueryRing::Pool(const org::RunRef& a_run) const
	{
		const auto* chunk = state->ChunkOf(a_run.lease);
		return chunk ? chunk->pool->GetHandle() : rhi::QueryPoolHandle{};
	}

	std::uint32_t QueryRing::Index(const org::RunRef& a_run, std::uint32_t a_query) const
	{
		return state->First(a_run.lease) + (std::min)(a_query, state->perRun - 1);
	}

	void QueryRing::Reset(rhi::CommandList& a_commands, const org::RunRef& a_run, std::uint32_t a_first, std::uint32_t a_count) const
	{
		if (a_first >= state->perRun)
			return;
		const auto count = (std::min)(a_count, state->perRun - a_first);
		if (const auto pool = Pool(a_run); pool.valid())
			a_commands.ResetQueries(pool, Index(a_run, a_first), count);
	}

	bool QueryRing::Resolves(const org::RunRef& a_run, std::size_t a_declared) const
	{
		return state->ChunkOf(a_run.lease) && State::ChunkIndex(a_run.lease) < a_declared;
	}

	void QueryRing::Resolve(rhi::CommandList& a_commands, const org::RunRef& a_run, std::uint32_t a_begun, std::size_t a_declared, std::uint32_t a_first,
		std::uint32_t a_count) const
	{
		if (a_first >= state->perRun)
			return;
		const auto count = (std::min)(a_count, state->perRun - a_first);
		const auto* chunk = state->ChunkOf(a_run.lease);
		if (!chunk)
			return;
		if (State::ChunkIndex(a_run.lease) >= a_declared) {
			// The pass was built before the chunk existed, so its readback is not declared.
			auto& globals = Get();
			const std::scoped_lock lock(globals.mutex);
			if (a_run.lease < state->runs.size())
				state->runs[a_run.lease].unresolved = true;
			return;
		}
		const auto pool = chunk->pool->GetHandle();
		const auto first = Index(a_run, a_first);
		for (std::uint32_t i = 0; i < count; ++i) {
			if (a_begun & (1u << i))
				continue;
			a_commands.BeginQuery(pool, first + i);
			a_commands.EndQuery(pool, first + i);
		}
		a_commands.ResolveQueryData(pool, first, count, chunk->readback->GetAPIResource().GetHandle(), std::uint64_t(first) * state->stride);
	}

	bool QueryRing::Commit(const org::RunRef& a_run, std::span<const std::int32_t> a_slots, std::uint32_t a_first)
	{
		const std::uint32_t range = a_run.lease;
		// Make the chunk here, never at record time, so every readback a pass writes is one it declared.
		bool made = false;
		for (std::uint32_t chunk = 0; chunk <= State::ChunkIndex(range); ++chunk)
			state->ChunkOf(chunk * kRunsPerChunk, true, &made);
		// A stage commits into its staging run and records the run it submits: the registry moves this run there only when told the
		// ring stored at this lease index (RunSlotsRegistry::MoveAll asks only those). Before the globals' lock, which MoveRun takes
		// under the registry's.
		::RenderGraph::RunSlotsRegistry::NoteStored(&state->mover, range);
		auto& globals = Get();
		const std::scoped_lock lock(globals.mutex);
		if (state->runs.size() <= range)
			state->runs.resize(static_cast<std::size_t>(range) + 1);
		auto& run = state->runs[range];
		// Another tap of the same run adds its queries. Executed comes after each tap, so only the frame tells a stage's next tap from
		// the next use of a published copy's reference.
		const auto frame = RenderGraph::FrameClock::BeginFrame();
		const bool same = run.committed && !run.harvested && run.ref == a_run && (!run.submitted || run.frame == frame);
		if (!same) {
			// The lease's last run retired before reopening, so its counts are there.
			Harvest(globals, *state, range, true);
			run = {};
			run.generation = ++state->generations;
			run.committed = true;
			run.ref = a_run;
		}
		run.frame = frame;
		for (std::uint32_t i = 0; i < a_slots.size() && a_first + i < state->perRun; ++i) {
			const auto query = a_first + i;
			const auto index = a_slots[i];
			if (run.slots.size() <= query)
				run.slots.resize(static_cast<std::size_t>(query) + 1, kNoSlot);
			run.slots[query] = index;
			if (index < 0 || index >= static_cast<std::int32_t>(kSlots))
				continue;
			auto& slot = globals.slots[index];
			if (!slot.begun)
				continue;
			slot.ring = state;
			slot.range = range;
			slot.generation = run.generation;
			slot.query = query;
		}
		state->lastCommitted = range;
		return made;
	}

	void QueryRing::State::Mover::MoveRun(const org::RunRef& a_from, const org::RunRef& a_to) const
	{
		auto& ring = *state;
		if (a_from.lease == a_to.lease)
			return;
		auto& globals = Get();
		{
			const std::scoped_lock lock(globals.mutex);
			if (a_from.lease >= ring.runs.size() || !ring.runs[a_from.lease].committed || !(ring.runs[a_from.lease].ref == a_from))
				return;
		}
		// Record time never makes a chunk, so make it now.
		for (std::uint32_t chunk = 0; chunk <= State::ChunkIndex(a_to.lease); ++chunk)
			ring.ChunkOf(chunk * QueryRing::kRunsPerChunk, true);
		const std::scoped_lock lock(globals.mutex);
		if (ring.runs.size() <= a_to.lease)
			ring.runs.resize(static_cast<std::size_t>(a_to.lease) + 1);
		Harvest(globals, ring, a_to.lease, true);
		auto moved = std::exchange(ring.runs[a_from.lease], Run{});
		moved.ref = a_to;
		for (auto& slot : globals.slots)
			if (slot.ring.get() == &ring && slot.range == a_from.lease && slot.generation == moved.generation)
				slot.range = a_to.lease;
		ring.runs[a_to.lease] = std::move(moved);
		if (ring.lastCommitted == a_from.lease)
			ring.lastCommitted = a_to.lease;
	}

	void QueryRing::State::Mover::DropRun(const org::RunRef& a_run) const
	{
		// A run the ring did not commit this time. The record there is an earlier run's, whose GPU work is done, since the host
		// drops it only once it may write the lease again: it is harvested now and the record cleared.
		auto& ring = *state;
		auto& globals = Get();
		const std::scoped_lock lock(globals.mutex);
		if (a_run.lease >= ring.runs.size())
			return;
		Harvest(globals, ring, a_run.lease, true);
		ring.runs[a_run.lease] = {};
		if (ring.lastCommitted == a_run.lease)
			ring.lastCommitted = ~0u;
	}

	void QueryRing::Executed()
	{
		auto* host = RenderGraphRuntime::Get().Host();
		auto& globals = Get();
		const std::scoped_lock lock(globals.mutex);
		if (state->lastCommitted >= state->runs.size() || !host)
			return;
		auto& run = state->runs[state->lastCommitted];
		run.submitted = true;
		run.point = host->SubmittedPoint();
		run.seals = host->Seals();
	}

	bool Active()
	{
		return Get().active;
	}

	void Install()
	{
		if (!Engine::GraphMode())
			return;
		Get().active = true;
		logger::info("[ORG] occlusion queries: on");
	}

	Bracket::Bracket(std::int32_t a_slot, std::uint64_t a_tag) :
		slot(a_slot)
	{
		auto& globals = Get();
		const std::scoped_lock lock(globals.mutex);
		auto& entry = globals.slots[slot];
		entry.begun = true;
		entry.ready = false;
		entry.taken = false;
		entry.tag = a_tag;
		entry.ring.reset();
	}

	Bracket::~Bracket()
	{
		auto& globals = Get();
		const std::scoped_lock lock(globals.mutex);
		auto& entry = globals.slots[slot];
		if (entry.ready)
			return;
		bool submitted = false;
		// A stage run is submitted at the stage's commit, after the bracket. Its count comes then, or the slot skips when the lease comes round.
		if (entry.ring) {
			const auto& run = entry.ring->runs[entry.range];
			submitted = run.generation == entry.generation && run.committed;
		}
		if (!submitted)
			SkipSlot(globals, entry, "its bracket's draw was not submitted");
	}

	void Bracket::Skip(std::string_view a_why)
	{
		auto& globals = Get();
		const std::scoped_lock lock(globals.mutex);
		auto& entry = globals.slots[slot];
		if (!entry.ready)
			SkipSlot(globals, entry, a_why);
	}

	bool Pending(std::int32_t a_slot)
	{
		auto& globals = Get();
		const std::scoped_lock lock(globals.mutex);
		const auto& entry = globals.slots[a_slot];
		return entry.begun && !entry.taken;
	}

	bool Take(std::int32_t a_slot, std::uint32_t& a_count, std::uint64_t& a_tag)
	{
		auto& globals = Get();
		const std::scoped_lock lock(globals.mutex);
		auto& entry = globals.slots[a_slot];
		if (!entry.begun || entry.taken)
			return false;
		if (!entry.ready && entry.ring) {
			const auto ring = entry.ring;
			Harvest(globals, *ring, entry.range, false);
		}
		if (!entry.ready) {
			++entry.notReady;
			globals.counters.notReady.fetch_add(1, std::memory_order_relaxed);
			return false;
		}
		globals.counters.answers.fetch_add(1, std::memory_order_relaxed);
		NoteAnswer(globals, a_slot, entry);
		entry.taken = true;
		a_count = entry.value;
		a_tag = entry.tag;
		return true;
	}

	std::string Status()
	{
		if (!Active())
			return "off (not graph mode)";
		const auto& c = Get().counters;
		return std::format("{} answers, {} not-ready polls, {} skipped", c.answers.load(), c.notReady.load(), c.skipped.load());
	}
}
