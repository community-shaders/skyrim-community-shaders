// The CPU pipeline's incremental scene lists. Each set is a shared sorted base minus tombstoned lanes, plus a delta of added or
// changed inputs and volatile lanes rebuilt every set. Persistent sequences live in an append-only store.

#include "Features/DrawcallLimitFix/Core/Render/Direct/IndexContents.h"
#include "Features/DrawcallLimitFix/Core/Render/Snapshot/ViewBatchesInternal.h"
#include "Utils/Hash.h"
#include "Features/DrawcallLimitFix/Diagnostics/Zones.h"

#include "Features/DrawcallLimitFix/Core/Settings/Toggles.h"

#include "Features/DrawcallLimitFix/Core/Runtime/SceneScheduler.h"

#include <Tracy/Tracy.hpp>

#include <chrono>
#include <compare>
#include <tuple>
#include <cstring>
#include <iterator>

namespace DCLF::Draws::detail
{
	namespace
	{
		using Clock = std::chrono::steady_clock;

		/** @brief The persistent sequences' bytes, in fixed chunks like ArgsChunks. */
		struct SequenceChunks
		{
			static constexpr std::uint32_t kShift = Direct::ArgsChunks::kShift, kChunk = Direct::ArgsChunks::kChunk, kChunks = Direct::ArgsChunks::kChunks;
			std::unique_ptr<std::unique_ptr<DrawSequence[]>[]> chunks = std::make_unique<std::unique_ptr<DrawSequence[]>[]>(kChunks);
			const DrawSequence& At(std::uint32_t a_sequence) const { return chunks[a_sequence >> kShift][a_sequence & (kChunk - 1)]; }
		};

		/** @brief A compaction's batches, shared by every set made on it. Immutable except for the movers' live columns. */
		struct BaseLists
		{
			std::shared_ptr<std::byte[]> storage;
			std::uint32_t lanes = 0;  // per batch
			std::array<std::vector<Direct::ViewBatch>, Direct::kViewTypes> lists;
			std::array<Direct::ViewBuckets, Direct::kViewTypes> buckets;
			std::array<ankerl::unordered_dense::map<std::uint32_t, std::uint32_t>, Direct::kViewTypes> bucketOf;
			std::array<std::size_t, Direct::kViewTypes> deadFirst{};  // a view's first batch's word in a set's dead bits
			std::size_t deadWords = 0, laneCount = 0;
			std::vector<Direct::LaneRef> movers;
			// Pipeline slot per view and lane, indexed by batch * lanes + lane.
			std::array<std::vector<std::uint32_t>, Direct::kViewTypes> laneSlot;
			std::array<bool, Direct::kViewTypes> slotted{};  // true for the main family's views
			std::uint32_t WordsPerBatch() const { return (lanes + 63) / 64; }
		};

		/** @brief What a set keeps alive of the lists. */
		struct SharedParts
		{
			std::shared_ptr<const BaseLists> base;
			std::shared_ptr<const Direct::ArgsChunks> args;
			std::shared_ptr<const SequenceChunks> sequences;
		};

		/** @brief Where one of an object's lanes is, in a base batch or in the view's delta. */
		struct LaneAt
		{
			std::uint8_t view = 0;
			bool base = false;
			std::uint16_t lane = 0;
			std::uint32_t at = 0;  // base: the batch; delta: the index
		};

		/** @brief A persistent object's lanes and what they were made from. */
		struct Owned
		{
			bool present = false, inBase = false;
			bool mover = false;  // as laid out in the base
			std::array<float, 4> sphere{};
			DrawInput input{};
			InputRuns runs;
			std::vector<LaneAt> lanes;
			std::vector<std::uint32_t> slots;  // the geometry slots its sequences read
		};

		/** @brief An input rebuilt every set. Stream rows move with the slots, and decals depend on list order. */
		bool Volatile(const DrawInput& a_input)
		{
			return a_input.streamIndex != ~0u || ObjectDecalGroup(a_input.flags) != 0;
		}

		std::uint32_t RunCount(const InputRuns& a_runs)
		{
			std::uint32_t count = a_runs.main.count + a_runs.caster.count;
			for (const auto& run : a_runs.occlusion)
				count += run.count;
			return count;
		}

		void Append(SequenceChunks& a_sequences, Direct::ArgsChunks& a_args, std::uint32_t a_at, const std::vector<DrawSequence>& a_new,
			const std::vector<Direct::DrawArgs>& a_newArgs)
		{
			for (std::size_t i = 0; i < a_new.size(); ++i) {
				const std::uint32_t at = a_at + static_cast<std::uint32_t>(i);
				auto& chunk = a_sequences.chunks[at >> SequenceChunks::kShift];
				auto& argChunk = a_args.chunks[at >> SequenceChunks::kShift];
				if (!chunk) {
					chunk = std::make_unique_for_overwrite<DrawSequence[]>(SequenceChunks::kChunk);
					argChunk = std::make_unique_for_overwrite<Direct::DrawArgs[]>(SequenceChunks::kChunk);
				}
				chunk[at & (SequenceChunks::kChunk - 1)] = a_new[i];
				argChunk[at & (SequenceChunks::kChunk - 1)] = a_newArgs[i];
			}
		}

		/** @brief Lay out a_lanes into a_list's batches, and record the movers. */
		void LayOutLanes(const std::vector<Lane>& a_lanes, std::uint32_t a_view, std::uint32_t a_laneCount, std::byte* a_storage, std::uint32_t a_first,
			std::vector<Direct::ViewBatch>& a_list, const SceneTables& a_tables, const Direct::SnapshotSpheres* a_spheres, std::vector<Direct::LaneRef>& a_movers)
		{
			const std::size_t batchBytes = std::size_t(a_laneCount) * kLaneBytes;
			const std::size_t batches = (a_lanes.size() + a_laneCount - 1) / a_laneCount;
			for (std::size_t b = 0; b < batches; ++b) {
				auto& batch = a_list.emplace_back();
				batch.index = a_first + static_cast<std::uint32_t>(b);
				batch.count = static_cast<std::uint32_t>(std::min<std::size_t>(a_laneCount, a_lanes.size() - b * a_laneCount));
				LayOut(batch, a_storage + b * batchBytes, a_laneCount);
				for (std::uint32_t l = 0; l < batch.count; ++l) {
					const auto& lane = a_lanes[b * a_laneCount + l];
					batch.object[l] = lane.object;
					batch.sequence[l] = lane.sequence;
					batch.sequenceCount[l] = lane.sequenceCount;
					batch.pipelineBucket[l] = lane.bucketKey;
					batch.fadeRoot[l] = lane.fadeRoot;
					batch.fadeDistance[l] = lane.fadeDistance;
					batch.partitions[l] = lane.partitions;
					batch.lodPartitions[l] = lane.lodPartitions;
					std::array<float, 4> sphere{ 0.0f, 0.0f, 0.0f, -1.0f };
					std::uint32_t flags = lane.flags;
					if (!SnapshotSphere(a_tables, a_spheres, lane.object, sphere)) {
						flags |= Direct::kLaneMover;
						a_movers.push_back({ static_cast<std::uint16_t>(a_view), batch.index, static_cast<std::uint16_t>(l) });
					}
					batch.flags[l] = flags;
					batch.cx[l] = sphere[0];
					batch.cy[l] = sphere[1];
					batch.cz[l] = sphere[2];
					batch.r[l] = sphere[3];
					for (const auto& live : batch.liveSpheres) {
						live.cx[l] = sphere[0];
						live.cy[l] = sphere[1];
						live.cz[l] = sphere[2];
						live.r[l] = sphere[3];
					}
				}
			}
		}

		const KeptView<DrawInput>& RegionOf(const ViewBatchInputs& a_in) { return a_in.main ? a_in.main->resident : a_in.shadow->regionInputs; }
		const GeometryDrawsOut& GeometriesOf(const ViewBatchInputs& a_in) { return a_in.main ? a_in.main->body->geometryDraws : a_in.shadow->geometries; }

		/** @brief Visit every volatile input in ForEachInput's order. */
		template <class F>
		void ForEachVolatile(const ViewBatchInputs& a_in, F&& a_visit)
		{
			const auto& region = RegionOf(a_in);
			for (std::size_t i = 0, n = region.Count(); i < n; ++i)
				if (const DrawInput* input = region.At(i); Volatile(*input))
					a_visit(*input);
			if (a_in.main)
				for (const auto& input : a_in.main->body->inputList)
					a_visit(input);
			if (a_in.shadow)
				for (const auto& input : a_in.shadow->inputList)
					a_visit(input);
		}

		RowBases RowsOf(const ViewBatchInputs& a_in)
		{
			RowBases rows;
			rows.pipelineRows = RowBases::AddressOf(*a_in.payload, PayloadPart::PipelineRows);
			rows.materialRows = RowBases::AddressOf(*a_in.payload, PayloadPart::MaterialRows);
			rows.shadowRows = RowBases::AddressOf(*a_in.payload, PayloadPart::ShadowRows);
			rows.pipelineRowsRef = RowBases::RefOf(*a_in.payload, PayloadPart::PipelineRows);
			rows.materialRowsRef = RowBases::RefOf(*a_in.payload, PayloadPart::MaterialRows);
			rows.shadowRowsRef = RowBases::RefOf(*a_in.payload, PayloadPart::ShadowRows);
			rows.slotKeys = a_in.lookups ? &a_in.lookups->shadowSlotKeys : nullptr;
			return rows;
		}
	}

	struct SceneLists::State
	{
		std::shared_ptr<BaseLists> base;
		std::shared_ptr<Direct::ArgsChunks> args;
		std::shared_ptr<SequenceChunks> sequences;
		std::uint32_t persistent = 0;      // sequences in the store
		std::uint32_t deadSequences = 0;   // ... no live lane draws
		std::vector<std::uint64_t> deadBits;
		std::size_t deadLanes = 0;
		// Lanes added since the base, per view, live or gone.
		std::array<std::vector<Lane>, Direct::kViewTypes> delta;
		std::array<std::vector<std::uint8_t>, Direct::kViewTypes> deltaLive;
		std::size_t deltaLanes = 0;  // live
		// By object slot.
		std::vector<Owned> owned;
		ankerl::unordered_dense::map<std::uint32_t, std::vector<std::uint32_t>> slotObjects;
		// What the last set was made from.
		KeptView<DrawInput> region;
		bool regionMain = false;
		std::uint64_t geometryEpoch = 0;
		std::vector<std::uint32_t> zGroups;
		std::vector<ShadowPipelineKey> slotKeys;
		std::uint32_t lanes = 0;
		// The last GPU-ready version, and what each version since wrote.
		std::shared_ptr<const org::services::PublishedBufferVersion> posted;
		std::uint32_t postedPersistent = 0;
		struct Written
		{
			std::uint64_t write = 0;
			std::uint32_t persistent = 0, total = 0;
		};
		std::vector<Written> written;
		// Scratch, kept warm.
		std::array<std::vector<Lane>, Direct::kViewTypes> lanesScratch, volatileScratch;
		std::vector<DrawSequence> newSequences, volatileSequences;
		std::vector<Direct::DrawArgs> newArgs;
		std::vector<std::uint32_t> walked, touched, dirty;
		std::vector<std::uint8_t> touchedMark, dirtyMark;
		ankerl::unordered_dense::map<std::uint32_t, const DrawInput*> entryOf;
		// The report window's.
		struct Window
		{
			std::uint32_t sets = 0, compactions = 0, asyncCompactions = 0, reemitted = 0, resphered = 0;
			double setMs = 0.0, compactMs = 0.0, asyncMs = 0.0;
			std::uint64_t uploaded = 0;
		} window;

		bool Stale(const ViewBatchInputs& a_in, const ListBuilder& a_builder) const;
		void Compact(const ViewBatchInputs& a_in, const Direct::SnapshotSpheres* a_spheres, ListBuilder& a_builder, SequenceSink& a_sink);
		bool Update(const ViewBatchInputs& a_in, const Direct::SnapshotSpheres* a_spheres, ListBuilder& a_builder, SequenceSink& a_sink);
		void Kill(std::uint32_t a_object, bool a_keepSequences);
		void Emit(std::uint32_t a_object, const DrawInput& a_input, const InputRuns* a_reuse, ListBuilder& a_builder);
		std::shared_ptr<Direct::ViewBatchSet> Assemble(const ViewBatchInputs& a_in, const Direct::SnapshotSpheres* a_spheres, ListBuilder& a_builder,
			SequenceSink& a_volatileSink);
		Owned& OwnedOf(std::uint32_t a_object)
		{
			if (owned.size() <= a_object)
				owned.resize(std::size_t(a_object) + 1);
			return owned[a_object];
		}
		bool Touch(std::uint32_t a_object)
		{
			if (touchedMark.size() <= a_object)
				touchedMark.resize(std::size_t(a_object) + 1, 0);
			if (touchedMark[a_object])
				return false;
			touchedMark[a_object] = 1;
			touched.push_back(a_object);
			return true;
		}
	};

	struct SceneLists::Compaction
	{
		ViewBatchInputs in;  // kept alive by in.keep
		std::shared_ptr<const Direct::SnapshotSpheres> spheres;
		std::unique_ptr<State> state;  // set before done
		std::atomic<bool> done{ false };
	};

	SceneLists::SceneLists() : state(std::make_unique<State>()) {}
	SceneLists::~SceneLists() = default;

	void SceneLists::Reset()
	{
		auto window = state->window;
		state = std::make_unique<State>();
		state->window = window;
		compaction.reset();  // one in flight still finishes into its own object
	}

	bool SceneLists::State::Stale(const ViewBatchInputs& a_in, const ListBuilder& a_builder) const
	{
		if (!base || lanes != BatchLanes() || regionMain != (a_in.main != nullptr) || zGroups != a_builder.ZGroups())
			return true;
		// A changed key slot entry invalidates the base's shadow sequences. Appended slots are new keys that no lane uses yet.
		const auto* keys = a_in.lookups ? &a_in.lookups->shadowSlotKeys : nullptr;
		const std::size_t now = keys ? keys->size() : 0;
		if (now < slotKeys.size())
			return true;
		for (std::size_t k = 0; k < slotKeys.size(); ++k)
			if (!((*keys)[k] == slotKeys[k]))
				return true;
		return std::size_t(persistent) + RegionOf(a_in).Count() * 8 > std::size_t(Direct::ArgsChunks::kChunk) * Direct::ArgsChunks::kChunks;
	}

	void SceneLists::State::Compact(const ViewBatchInputs& a_in, const Direct::SnapshotSpheres* a_spheres, ListBuilder& a_builder, SequenceSink& a_sink)
	{
		DCLF_ZONE("CS.DCLF.SceneLists.Compact");
		const auto start = Clock::now();
		base = std::make_shared<BaseLists>();
		args = std::make_shared<Direct::ArgsChunks>();
		sequences = std::make_shared<SequenceChunks>();
		persistent = 0;
		deadSequences = 0;
		deadLanes = 0;
		deltaLanes = 0;
		for (std::size_t v = 0; v < Direct::kViewTypes; ++v) {
			delta[v].clear();
			deltaLive[v].clear();
		}
		owned.clear();
		slotObjects.clear();
		posted.reset();
		postedPersistent = 0;
		written.clear();
		// Every persistent input's lanes and sequences.
		for (auto& list : lanesScratch)
			list.clear();
		newSequences.clear();
		newArgs.clear();
		a_sink.base = 0;
		a_sink.walked = &walked;
		a_builder.Target(lanesScratch, a_sink);
		const auto& view = RegionOf(a_in);
		for (std::size_t i = 0, n = view.Count(); i < n; ++i) {
			const DrawInput& input = *view.At(i);
			if (Volatile(input))
				continue;
			const std::uint32_t object = input.objectIndex & kObjectIndexMask;
			auto& own = OwnedOf(object);
			if (own.present)
				continue;  // the region holds one entry per object, so skip a second
			walked.clear();
			own.runs = a_builder.Add(input);
			own.present = own.inBase = true;
			own.input = input;
			own.slots = walked;
			for (const std::uint32_t slot : own.slots)
				slotObjects[slot].push_back(object);
		}
		Append(*sequences, *args, 0, newSequences, newArgs);
		persistent = static_cast<std::uint32_t>(newSequences.size());
		// Note where each object's lanes landed.
		auto& b = *base;
		b.lanes = BatchLanes();
		std::size_t batches = 0;
		for (std::size_t v = 0; v < Direct::kViewTypes; ++v) {
			SortList(lanesScratch[v], b.buckets[v], b.bucketOf[v]);
			batches += (lanesScratch[v].size() + b.lanes - 1) / b.lanes;
			b.laneCount += lanesScratch[v].size();
		}
		const std::size_t batchBytes = std::size_t(b.lanes) * kLaneBytes;
		b.storage = StoragePool::Get().Take(std::max<std::size_t>(batches, 1) * batchBytes);
		std::size_t next = 0;
		for (std::size_t v = 0; v < Direct::kViewTypes; ++v) {
			b.slotted[v] = std::any_of(b.buckets[v].pipelineSlot.begin(), b.buckets[v].pipelineSlot.end(), [](std::uint32_t a_slot) { return a_slot != ~0u; });
			if (b.slotted[v]) {
				b.laneSlot[v].resize(lanesScratch[v].size());
				for (std::size_t k = 0; k < lanesScratch[v].size(); ++k)
					b.laneSlot[v][k] = lanesScratch[v][k].pipelineSlot;
			}
			b.deadFirst[v] = next * b.WordsPerBatch();
			LayOutLanes(lanesScratch[v], static_cast<std::uint32_t>(v), b.lanes, b.storage.get() + next * batchBytes, 0, b.lists[v], *a_in.tables, a_spheres, b.movers);
			next += b.lists[v].size();
			for (const auto& batch : b.lists[v])
				for (std::uint32_t l = 0; l < batch.count; ++l)
					owned[batch.object[l]].lanes.push_back({ static_cast<std::uint8_t>(v), true, static_cast<std::uint16_t>(l), batch.index });
		}
		b.deadWords = next * b.WordsPerBatch();
		deadBits.assign(b.deadWords, 0);
		// Each object's sphere as its base lanes have it.
		for (std::uint32_t o = 0; o < owned.size(); ++o)
			if (auto& own = owned[o]; own.present) {
				std::array<float, 4> sphere{};
				own.mover = !SnapshotSphere(*a_in.tables, a_spheres, o, sphere);
				own.sphere = own.mover ? std::array<float, 4>{} : sphere;
			}
		region = view;
		regionMain = a_in.main != nullptr;
		geometryEpoch = GeometriesOf(a_in).ContentEpoch();
		zGroups = a_builder.ZGroups();
		slotKeys = a_in.lookups ? a_in.lookups->shadowSlotKeys : std::vector<ShadowPipelineKey>{};
		lanes = b.lanes;
		++window.compactions;
		window.compactMs += std::chrono::duration<double, std::milli>(Clock::now() - start).count();
	}

	void SceneLists::State::Kill(std::uint32_t a_object, bool a_keepSequences)
	{
		auto& own = owned[a_object];
		for (const auto& at : own.lanes) {
			if (at.base) {
				const std::size_t bit = (base->deadFirst[at.view] + std::size_t(at.at) * base->WordsPerBatch()) * 64 + at.lane;
				deadBits[bit >> 6] |= std::uint64_t{ 1 } << (bit & 63);
				++deadLanes;
			} else if (deltaLive[at.view][at.at]) {
				deltaLive[at.view][at.at] = 0;
				--deltaLanes;
			}
		}
		own.lanes.clear();
		own.inBase = false;
		if (a_keepSequences)
			return;
		deadSequences += RunCount(own.runs);
		for (const std::uint32_t slot : own.slots)
			if (const auto it = slotObjects.find(slot); it != slotObjects.end())
				std::erase(it->second, a_object);
		own.slots.clear();
		own.present = false;
	}

	void SceneLists::State::Emit(std::uint32_t a_object, const DrawInput& a_input, const InputRuns* a_reuse, ListBuilder& a_builder)
	{
		auto& own = OwnedOf(a_object);
		std::array<std::size_t, Direct::kViewTypes> before{};
		for (std::size_t v = 0; v < Direct::kViewTypes; ++v)
			before[v] = delta[v].size();
		walked.clear();
		const InputRuns runs = a_builder.Add(a_input, a_reuse);
		for (std::size_t v = 0; v < Direct::kViewTypes; ++v)
			for (std::size_t k = before[v]; k < delta[v].size(); ++k) {
				own.lanes.push_back({ static_cast<std::uint8_t>(v), false, 0, static_cast<std::uint32_t>(k) });
				deltaLive[v].push_back(1);
				++deltaLanes;
			}
		own.present = true;
		own.inBase = false;
		own.input = a_input;
		if (!a_reuse) {
			own.runs = runs;
			own.slots = walked;
			for (const std::uint32_t slot : own.slots)
				slotObjects[slot].push_back(a_object);
		}
	}

	bool SceneLists::State::Update(const ViewBatchInputs& a_in, const Direct::SnapshotSpheres* a_spheres, ListBuilder& a_builder, SequenceSink& a_sink)
	{
		DCLF_ZONE("CS.DCLF.SceneLists.Update");
		const auto& view = RegionOf(a_in);
		const std::size_t oldCount = region.Count(), newCount = view.Count();
		// A changed index had the old entry and now has the new one. Entries past the new count are gone.
		entryOf.clear();
		touched.clear();
		std::vector<std::uint32_t> candidates;
		const std::uint64_t changed = view.changes.ForEachRun(region.ContentEpoch(), newCount, [&](std::uint64_t a_first, std::uint64_t a_count) {
			for (std::uint64_t i = a_first; i < a_first + a_count; ++i) {
				if (i < oldCount)
					candidates.push_back(region.At(i)->objectIndex & kObjectIndexMask);
				const DrawInput* input = view.At(i);
				const std::uint32_t object = input->objectIndex & kObjectIndexMask;
				entryOf[object] = input;
				candidates.push_back(object);
			}
		});
		if (newCount && changed * 2 > newCount)
			return false;  // most of it changed, so compact
		for (std::size_t i = newCount; i < oldCount; ++i)
			candidates.push_back(region.At(i)->objectIndex & kObjectIndexMask);
		// Objects reading a rewritten geometry slot need their sequences again.
		const auto& geometries = GeometriesOf(a_in);
		std::vector<std::uint32_t> slots;
		const std::uint64_t slotsChanged = geometries.slots.changes.ForEachRun(geometryEpoch, geometries.SlotCount(), [&](std::uint64_t a_first, std::uint64_t a_count) {
			for (std::uint64_t s = a_first; s < a_first + a_count; ++s)
				slots.push_back(static_cast<std::uint32_t>(s));
		});
		if (geometries.SlotCount() && slotsChanged * 2 > geometries.SlotCount())
			return false;
		// Persistent sequences emitted from here are appended to the store at its count.
		newSequences.clear();
		newArgs.clear();
		a_sink.base = persistent;
		a_sink.walked = &walked;
		a_builder.Target(delta, a_sink);
		// Objects that read a rewritten slot are always redone, whatever happened to their region entry.
		dirty.clear();
		for (const std::uint32_t slot : slots)
			if (const auto it = slotObjects.find(slot); it != slotObjects.end())
				for (const std::uint32_t object : it->second) {
					if (dirtyMark.size() <= object)
						dirtyMark.resize(std::size_t(object) + 1, 0);
					if (!std::exchange(dirtyMark[object], std::uint8_t{ 1 }))
						dirty.push_back(object);
				}
		for (const std::uint32_t object : candidates) {
			if (!Touch(object))
				continue;
			const auto found = entryOf.find(object);
			const DrawInput* input = found != entryOf.end() ? found->second : nullptr;
			const bool owns = object < owned.size() && owned[object].present;
			const bool rewritten = object < dirtyMark.size() && dirtyMark[object];
			if (input && owns && !rewritten && !Volatile(*input) && std::memcmp(&owned[object].input, input, sizeof(DrawInput)) == 0)
				continue;  // moved within the region, unchanged
			if (owns)
				Kill(object, false);
			if (input && !Volatile(*input)) {
				Emit(object, *input, nullptr, a_builder);
				++window.reemitted;
			}
		}
		// Redo the rewritten slots' objects that the region left alone.
		for (const std::uint32_t object : dirty) {
			dirtyMark[object] = 0;
			if (!Touch(object) || !owned[object].present)
				continue;
			const DrawInput input = owned[object].input;
			Kill(object, false);
			Emit(object, input, nullptr, a_builder);
			++window.reemitted;
		}
		// A base lane's sphere is frozen in the base. An object whose sphere or mover state changed is laid out again with its
		// sequences kept.
		for (std::uint32_t o = 0; o < owned.size(); ++o) {
			auto& own = owned[o];
			if (!own.present || !own.inBase)
				continue;
			std::array<float, 4> sphere{};
			const bool mover = !SnapshotSphere(*a_in.tables, a_spheres, o, sphere);
			if (mover == own.mover && (mover || std::memcmp(sphere.data(), own.sphere.data(), sizeof(sphere)) == 0))
				continue;
			const InputRuns runs = own.runs;
			const DrawInput input = own.input;
			Kill(o, true);
			Emit(o, input, &runs, a_builder);
			++window.resphered;
		}
		for (const std::uint32_t object : touched)
			touchedMark[object] = 0;
		Append(*sequences, *args, persistent, newSequences, newArgs);
		persistent += static_cast<std::uint32_t>(newSequences.size());
		region = view;
		geometryEpoch = geometries.ContentEpoch();
		if (a_in.lookups)
			slotKeys = a_in.lookups->shadowSlotKeys;
		return true;
	}

	std::shared_ptr<Direct::ViewBatchSet> SceneLists::State::Assemble(const ViewBatchInputs& a_in, const Direct::SnapshotSpheres* a_spheres, ListBuilder& a_builder,
		SequenceSink& a_volatileSink)
	{
		DCLF_ZONE("CS.DCLF.SceneLists.Assemble");
		const auto& b = *base;
		auto set = std::make_shared<Direct::ViewBatchSet>();
		set->lanes = b.lanes;
		set->keep = a_in.keep;
		set->indexContents = Direct::IndexContentsOf(a_in.tables->geometries);  // the tables the payloads were built from
		static Direct::IndexContentsSerials s_contentsSerials;
		set->geometrySerial = s_contentsSerials.Of(set->indexContents);
		const RowBases rows = RowsOf(a_in);
		set->pipelineRowsBase = rows.pipelineRows;
		set->materialRowsBase = rows.materialRows;
		set->shadowRowsBase = rows.shadowRows;
		set->pipelineRowsRef = rows.pipelineRowsRef;
		set->materialRowsRef = rows.materialRowsRef;
		set->shadowRowsRef = rows.shadowRowsRef;
		FillAnimatedRows(*set, a_in);
		// Volatile sequences go after the store's.
		for (auto& list : volatileScratch)
			list.clear();
		volatileSequences.clear();
		set->sequenceArgs.clear();
		a_volatileSink.base = persistent;
		a_volatileSink.walked = nullptr;
		a_builder.Target(volatileScratch, a_volatileSink);
		ForEachVolatile(a_in, [&](const DrawInput& a_input) { a_builder.Add(a_input); });
		set->persistentArgs = args;
		set->persistentSequences = persistent;
		set->sequenceCount = persistent + static_cast<std::uint32_t>(volatileSequences.size());
		std::size_t freshBatches = 0;
		for (std::size_t v = 0; v < Direct::kViewTypes; ++v) {
			auto& fresh = lanesScratch[v];
			fresh.clear();
			for (std::size_t k = 0; k < delta[v].size(); ++k)
				if (deltaLive[v][k])
					fresh.push_back(delta[v][k]);
			fresh.insert(fresh.end(), volatileScratch[v].begin(), volatileScratch[v].end());
			freshBatches += (fresh.size() + b.lanes - 1) / b.lanes;
		}
		const std::size_t batchBytes = std::size_t(b.lanes) * kLaneBytes;
		set->storage = StoragePool::Get().Take(std::max<std::size_t>(freshBatches, 1) * batchBytes);
		set->deadBits = deadBits;
		std::size_t next = 0;
		ankerl::unordered_dense::map<std::uint32_t, std::uint32_t> bucketOf;
		for (std::size_t v = 0; v < Direct::kViewTypes; ++v) {
			auto& list = set->lists[v];
			list = b.lists[v];
			for (std::size_t k = 0; k < list.size(); ++k)
				list[k].dead = set->deadBits.data() + b.deadFirst[v] + k * b.WordsPerBatch();
			set->buckets[v] = b.buckets[v];
			bucketOf = b.bucketOf[v];
			SortList(lanesScratch[v], set->buckets[v], bucketOf, true);
			const std::size_t before = list.size();
			LayOutLanes(lanesScratch[v], static_cast<std::uint32_t>(v), b.lanes, set->storage.get() + next * batchBytes, static_cast<std::uint32_t>(before), list,
				*a_in.tables, a_spheres, set->moverLanes);
			next += list.size() - before;
			// Take each bucket's pipeline slot from its lowest live object, as a full build would. The base's own may be gone.
			auto& buckets = set->buckets[v];
			if (before && b.slotted[v]) {
				std::vector<std::uint32_t> best(buckets.pipeline.size(), ~0u);
				const auto take = [&](std::uint32_t a_bucket, std::uint32_t a_object, std::uint32_t a_flags, std::uint32_t a_slot) {
					if ((a_flags & Direct::kLaneCullOnly) || a_bucket >= best.size() || a_object >= best[a_bucket])
						return;
					best[a_bucket] = a_object;
					buckets.pipelineSlot[a_bucket] = a_slot;
				};
				for (std::size_t k = 0; k < before; ++k) {
					const auto& batch = list[k];
					for (std::uint32_t l = 0; l < batch.count; ++l)
						if (!((batch.dead[l >> 6] >> (l & 63)) & 1u))
							take(batch.pipelineBucket[l], batch.object[l], batch.flags[l], b.laneSlot[v][k * b.lanes + l]);
				}
				for (const auto& lane : lanesScratch[v])
					take(lane.bucketKey, lane.object, lane.flags, lane.pipelineSlot);
			}
		}
		for (const auto& ref : b.movers) {
			const std::size_t bit = (b.deadFirst[ref.view] + std::size_t(ref.batch) * b.WordsPerBatch()) * 64 + ref.lane;
			if (!((deadBits[bit >> 6] >> (bit & 63)) & 1u))
				set->moverLanes.push_back(ref);
		}
		// Decal group g uses main range slot g - 1.
		const auto& decals = lanesScratch[View(ViewType::Decal)];
		if (!decals.empty()) {
			auto& groupFirst = set->decalGroupFirst;
			groupFirst.assign(Extensions::kMainRangeSlots + 1, 0u);
			for (const auto& lane : decals)
				if (lane.decalGroup >= 1 && lane.decalGroup <= kDecalGroups)
					++groupFirst[lane.decalGroup];
			for (std::size_t g = 1; g < groupFirst.size(); ++g)
				groupFirst[g] += groupFirst[g - 1];
		}
		auto parts = std::make_shared<SharedParts>();
		parts->base = base;
		parts->args = args;
		parts->sequences = sequences;
		set->shared = std::move(parts);
		return set;
	}

	std::shared_ptr<Direct::ViewBatchSet> SceneLists::Make(const ViewBatchInputs& a_in, const std::shared_ptr<const Direct::SnapshotSpheres>& a_spheres, std::uint64_t a_write,
		SequencesUpload& a_upload)
	{
		DCLF_ZONE("CS.DCLF.SceneLists");
		if (!a_in.tables || !a_in.payload || (!a_in.main && !a_in.shadow))
			return nullptr;
		const auto start = Clock::now();
		// Swap in a finished pool compaction. Update then catches it up from its snapshot to this one.
		if (compaction && compaction->done.load(std::memory_order_acquire)) {
			auto window = state->window;
			window.asyncCompactions += compaction->state->window.compactions;
			window.asyncMs += compaction->state->window.compactMs;
			state = std::move(compaction->state);
			state->window = window;
			compaction.reset();
		}
		auto& s = *state;
		const RowBases rows = RowsOf(a_in);
		const auto& geometries = GeometriesOf(a_in);
		SequenceSink sink{ s.newSequences, s.newArgs, geometries };
		ListBuilder builder(a_in, rows, sink, BuilderScratch());
		// Compact now when something every lane depends on changed, or the journals no longer reach the last set.
		if (s.Stale(a_in, builder) || !s.Update(a_in, a_spheres.get(), builder, sink)) {
			compaction.reset();
			s.Compact(a_in, a_spheres.get(), builder, sink);
		} else if (!compaction &&
				   (s.deltaLanes > std::max<std::size_t>(4096, s.base->laneCount / 4) || s.deadLanes > s.base->laneCount / 4 || s.deadSequences > s.persistent / 2)) {
			// The base has drifted too far. Compact on the pool while sets keep coming from these lists.
			auto job = std::make_shared<Compaction>();
			job->in = a_in;
			job->spheres = a_spheres;
			const bool dispatched = ::RenderGraph::Frame::SharedExecutor().Dispatch(SceneScheduler::Scope(), ::RenderGraph::Frame::Executor::Preparation, org::async::TaskDispatch::Cpu,
				"dclf scene lists compaction", [job](const auto&) {
					auto made = std::make_unique<State>();
					Scratch scratch;
					const RowBases jobRows = RowsOf(job->in);
					SequenceSink jobSink{ made->newSequences, made->newArgs, GeometriesOf(job->in) };
					ListBuilder jobBuilder(job->in, jobRows, jobSink, scratch);
					made->Compact(job->in, job->spheres.get(), jobBuilder, jobSink);
					job->state = std::move(made);
					job->done.store(true, std::memory_order_release);
				});
			if (dispatched)
				compaction = std::move(job);
		}
		std::vector<Direct::DrawArgs> volatileArgs;
		SequenceSink volatileSink{ s.volatileSequences, volatileArgs, geometries };
		auto set = s.Assemble(a_in, a_spheres.get(), builder, volatileSink);
		set->sequenceArgs = std::move(volatileArgs);
		// This set writes the store's appends since the last ready version, plus its volatile sequences.
		const std::uint32_t total = set->sequenceCount;
		const std::uint32_t first = s.posted ? std::min(s.postedPersistent, s.persistent) : 0u;
		auto volatileCopy = std::make_shared<const std::vector<DrawSequence>>(s.volatileSequences);
		set->ownSequences = volatileCopy;
		a_upload.previous = s.posted;
		a_upload.first = first;
		a_upload.total = total;
		auto chunks = s.sequences;
		const std::uint32_t persistent = s.persistent;
		a_upload.emit = [chunks, volatileCopy, first, persistent](const std::function<void(const void*, std::size_t, std::uint64_t)>& a_write) {
			for (std::uint32_t at = first; at < persistent;) {
				const std::uint32_t end = std::min(persistent, (at | (SequenceChunks::kChunk - 1)) + 1);
				a_write(&chunks->At(at), std::size_t(end - at) * sizeof(DrawSequence), std::uint64_t(at) * sizeof(DrawSequence));
				at = end;
			}
			if (!volatileCopy->empty())
				a_write(volatileCopy->data(), volatileCopy->size() * sizeof(DrawSequence), std::uint64_t(persistent) * sizeof(DrawSequence));
		};
		// The store is append-only, so two versions agree below the smaller persistent count. Past it, bytes may differ.
		std::optional<State::Written> previous;
		for (const auto& w : s.written)
			if (s.posted && w.write == s.posted->writeSequence)
				previous = w;
		auto written = s.written;
		a_upload.changedSince = [written, previous](std::uint64_t a_from) -> std::optional<std::vector<org::services::BufferByteRange>> {
			if (!previous)
				return std::nullopt;
			for (const auto& w : written)
				if (w.write == a_from) {
					const std::uint64_t low = std::min(w.persistent, previous->persistent), high = std::max(w.total, previous->total);
					if (high <= low)
						return std::vector<org::services::BufferByteRange>{};
					return std::vector<org::services::BufferByteRange>{ { low * sizeof(DrawSequence), (high - low) * sizeof(DrawSequence) } };
				}
			return std::nullopt;
		};
		a_upload.keep = std::make_shared<std::pair<std::shared_ptr<const SequenceChunks>, std::shared_ptr<const std::vector<DrawSequence>>>>(chunks, volatileCopy);
		s.written.push_back({ a_write, s.persistent, total });
		if (s.written.size() > 64)
			s.written.erase(s.written.begin());
		++s.window.sets;
		s.window.uploaded += std::uint64_t(total - first) * sizeof(DrawSequence);
		s.window.setMs += std::chrono::duration<double, std::milli>(Clock::now() - start).count();
		return set;
	}

	void SceneLists::Posted(std::uint64_t a_write, std::shared_ptr<const org::services::PublishedBufferVersion> a_version)
	{
		auto& s = *state;
		if (!a_version) {
			Reset();
			return;
		}
		for (const auto& w : s.written)
			if (w.write == a_write && (!s.posted || a_write > s.posted->writeSequence)) {
				s.posted = std::move(a_version);
				s.postedPersistent = w.persistent;
				return;
			}
	}

	std::string SceneLists::TakeReport()
	{
		auto& s = *state;
		const auto w = std::exchange(s.window, {});
		if (!w.sets)
			return {};
		return fmt::format("[DCLF] scene lists: {} sets ({:.2f} ms each, compactions on the builder included), {} compactions on the builder ({:.1f} ms each), {} on the "
						   "pool ({:.1f} ms each), {:.1f} objects re-emitted and {:.1f} re-laid (sphere) a set; base {} lanes ({} dead), delta {} lanes, {} persistent "
						   "sequences ({} dead); {:.1f} KB uploaded a set",
			w.sets, w.setMs / w.sets, w.compactions, w.compactions ? w.compactMs / w.compactions : 0.0, w.asyncCompactions,
			w.asyncCompactions ? w.asyncMs / w.asyncCompactions : 0.0, double(w.reemitted) / w.sets, double(w.resphered) / w.sets,
			s.base ? s.base->laneCount : 0, s.deadLanes, s.deltaLanes, s.persistent, s.deadSequences, double(w.uploaded) / w.sets / 1024.0);
	}
}

// The set's CPU copies of its sequences, the shared store first and then its own.
const DCLF::DrawSequence* DCLF::Direct::ViewBatchSet::Sequence(std::uint32_t a_sequence) const
{
	if (a_sequence < persistentSequences) {
		const auto* parts = static_cast<const DCLF::Draws::detail::SharedParts*>(shared.get());
		return parts && parts->sequences ? &parts->sequences->At(a_sequence) : nullptr;
	}
	a_sequence -= persistentSequences;
	return ownSequences && a_sequence < ownSequences->size() ? &(*ownSequences)[a_sequence] : nullptr;
}
