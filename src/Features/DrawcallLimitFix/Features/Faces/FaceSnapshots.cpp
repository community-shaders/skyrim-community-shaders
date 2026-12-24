// Face snapshot hooks in the engine's morph job and stage join, and the head records the scene walk keeps.
// Writers and the walk share an open-addressed table keyed by head.

#include "Features/DrawcallLimitFix/Features/Faces/FaceSnapshots.h"
#include "Snapshot/Holders.h"

#include "SceneRenderer/EngineAccess/EngineAccess.h"
#include "SceneRenderer/EngineAccess/Capture/SceneWriter.h"
#include "SceneRenderer/EngineAccess/Walkers.h"
#include "SceneRenderer/EngineAccess/HookSites.h"
#include "SceneRenderer/Settings/Switches.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include <ORGModuleServices/Async/LeasedArraySlots.h>

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cstring>
#include <optional>
#include <utility>
#include <vector>

namespace DCLF::Features::Faces
{
	namespace
	{
		// The first table's entries. A power of two.
		constexpr std::uint32_t kFirstEntries = 1024;
		// latest holds the slot index in bits 0-1, plus a flag for a snapshot the reader has not taken.
		constexpr std::uint32_t kSlotMask = 3;
		constexpr std::uint32_t kFresh = 4;
		// Probing continues past a tombstone, and an insert may reuse it.
		const RE::NiNode* const kTombstone = reinterpret_cast<const RE::NiNode*>(std::uintptr_t{ 1 });
		constexpr std::uint32_t kStatsInterval = 600;

		bool hooksInstalled = false;

		/**
		 * @brief The vertices in a shape's dynamic data, one float4 each. RaceMenu's overlays have the data of the shape they cover but
		 * leave vertexCount at 0.
		 */
		std::uint32_t DataVertices(RE::BSDynamicTriShape& a_shape)
		{
			const std::uint32_t count = a_shape.GetTrishapeRuntimeData().vertexCount;
			return count ? count : a_shape.GetDynamicTrishapeRuntimeData().dataSize / 16u;
		}

		std::size_t HashOf(const void* a_pointer)
		{
			auto value = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(a_pointer));
			value ^= value >> 33;
			value *= 0xff51afd7ed558ccdull;
			value ^= value >> 33;
			return static_cast<std::size_t>(value);
		}
	}

	struct FaceSnapshots::Impl
	{
		struct Record
		{
			struct Shape
			{
				RE::NiPointer<RE::BSDynamicTriShape> shape;
				std::uint32_t offset = 0;  // in floats
				std::uint32_t vertexCount = 0;
			};

			RE::NiPointer<RE::NiNode> head;
			bool morphed = false;  // a face node: its morph job captures it
			std::uint64_t recordId = 0;
			std::vector<Shape> shapes;  // immutable once the record is in the table
			std::uint32_t floats = 0;   // per slot, four per vertex of every shape
			org::async::LeasedArraySlots<float, 3> storage;
			// The writer sets this before publishing the slot. The reader reads it after taking the slot.
			std::array<std::uint64_t, 3> slotGeneration{};
			std::atomic<std::uint32_t> latest{ 1 };
			std::uint32_t writeSlot = 0;  // one writer at a time, a job then the stage join
			// The writer's: the slot published last, unchanged until a later publication gives it back, and each shape's data it copied.
			std::uint32_t publishedSlot = 0;
			std::vector<const void*> publishedData;
			std::uint32_t readSlot = 2;
			// The captures asked for and not taken yet. Whoever raises it from 0 is the triple buffer's writer until it is 0 again, and
			// takes the captures asked for meanwhile too, so no writer waits and the last data is always published.
			std::atomic<std::uint32_t> captures{ 0 };
			// Set when a capture sees a changed shape. The walk then rebuilds the record.
			std::atomic<bool> stale{ false };
			std::uint32_t seenWalk = 0;
			bool staleReported = false;
			std::uint64_t retiredAtStage = 0;
		};

		struct Entry
		{
			std::atomic<const RE::NiNode*> key{ nullptr };
			std::atomic<Record*> record{ nullptr };
		};

		/**
		 * @brief Only the scene walk changes a table. It makes a new one before half the entries are used, so a probe always ends at an
		 * unused one, and frees the old one like a retired record, since a morph job may still be in it.
		 */
		struct Table
		{
			explicit Table(std::size_t a_entries) :
				entries(a_entries) {}
			std::vector<Entry> entries;
			std::size_t used = 0;  // entries with a key or a tombstone
			std::uint64_t retiredAtStage = 0;
		};
		std::unique_ptr<Table> table = std::make_unique<Table>(kFirstEntries);
		std::atomic<Table*> current{ table.get() };
		std::vector<std::unique_ptr<Table>> retiredTables;

		std::atomic<std::uint64_t> generation{ 0 };
		std::uint64_t nextRecordId = 1; // scene-walk thread only
		std::atomic<std::uint64_t> stagesCompleted{ 0 };
		// Retakes in progress. They run outside the morph stage, so nothing they may have looked up is freed meanwhile.
		std::atomic<std::uint32_t> retaking{ 0 };
		std::atomic<std::uint32_t> jobCaptures{ 0 }, stageCaptures{ 0 }, mismatches{ 0 }, stages{ 0 }, compared{ 0 };
		std::atomic<std::uint64_t> compareNs{ 0 };

		std::vector<Record*> live;
		std::vector<Record*> retired;
		std::uint32_t walk = 0;
		Stats stats;

		Entry* Find(const RE::NiNode* a_head)
		{
			auto& entries = current.load(std::memory_order_acquire)->entries;
			for (std::size_t h = HashOf(a_head) & (entries.size() - 1);; h = (h + 1) & (entries.size() - 1)) {
				const auto* key = entries[h].key.load(std::memory_order_acquire);
				if (!key)
					return nullptr;
				if (key == a_head)
					return &entries[h];
			}
		}

		Record* Lookup(const RE::NiNode* a_head)
		{
			auto* entry = Find(a_head);
			return entry ? entry->record.load(std::memory_order_acquire) : nullptr;
		}

		// The record goes in before the key, so a writer that finds the key also finds the record. a_head has no entry.
		static void Insert(Table& a_table, const RE::NiNode* a_head, Record* a_record)
		{
			auto& entries = a_table.entries;
			std::size_t h = HashOf(a_head) & (entries.size() - 1);
			for (;; h = (h + 1) & (entries.size() - 1)) {
				const auto* key = entries[h].key.load(std::memory_order_relaxed);
				if (key && key != kTombstone)
					continue;
				a_table.used += key ? 0 : 1;
				break;
			}
			entries[h].record.store(a_record, std::memory_order_release);
			entries[h].key.store(a_head, std::memory_order_release);
		}

		/** @brief Adds a record to the live ones and to the table. */
		void Add(Record* a_record)
		{
			if ((table->used + 1) * 2 > table->entries.size()) {
				auto larger = std::make_unique<Table>(std::bit_ceil((std::max)((live.size() + 1) * 4, std::size_t{ kFirstEntries })));
				for (auto* record : live)
					Insert(*larger, record->head.get(), record);
				current.store(larger.get(), std::memory_order_release);
				table->retiredAtStage = stagesCompleted.load(std::memory_order_acquire);
				retiredTables.push_back(std::exchange(table, std::move(larger)));
			}
			Insert(*table, a_record->head.get(), a_record);
			live.push_back(a_record);
		}

		void Remove(const RE::NiNode* a_head)
		{
			if (auto* entry = Find(a_head)) {
				entry->record.store(nullptr, std::memory_order_release);
				entry->key.store(kTombstone, std::memory_order_release);
			}
		}

		/**
		 * @brief Copies the head's shapes into the next slot. Called by the thread that just morphed the head, after the stage join, or
		 * by the walk for a head's first snapshot. a_locked reads each shape's dynamic data under the shape's own lock, as the engine's
		 * renderer does: for the walk, which runs outside the morph stage's order, and for a shape that is not a head's, whose writer
		 * nothing orders against the stage.
		 */
		bool Capture(Record& a_record, bool a_locked = false, bool a_changedOnly = false)
		{
			if (a_record.captures.fetch_add(1, std::memory_order_acq_rel))
				return false;
			bool captured = false;
			for (std::uint32_t asked = 1, taken = 0; asked; taken = asked, asked = a_record.captures.fetch_sub(taken, std::memory_order_acq_rel) - taken)
				captured = ((!a_changedOnly || Changed(a_record, a_locked)) && CaptureOwned(a_record, a_locked)) || captured;
			return captured;
		}

		/** @brief Whether a shape's data is not what the last publication copied. The record's writer only. */
		bool Changed(const Record& a_record, bool a_locked) const
		{
			if (a_record.publishedData.size() != a_record.shapes.size())
				return true;
			const auto held = a_record.storage.Acquire(a_record.publishedSlot);
			for (std::size_t i = 0; i < a_record.shapes.size(); ++i) {
				const auto& shape = a_record.shapes[i];
				auto& dynamic = shape.shape->GetDynamicTrishapeRuntimeData();
				std::optional<RE::BSSpinLockGuard> guard;
				if (a_locked)
					guard.emplace(dynamic.lock);
				if (dynamic.dynamicData != a_record.publishedData[i] || DataVertices(*shape.shape) != shape.vertexCount)
					return true;
				// Overlays of one head share its data: compared once.
				const auto first = a_record.publishedData.begin();
				if (std::find(first, first + static_cast<std::ptrdiff_t>(i), dynamic.dynamicData) != first + static_cast<std::ptrdiff_t>(i))
					continue;
				if (dynamic.dynamicData && std::memcmp(held->data() + shape.offset, dynamic.dynamicData, std::size_t(shape.vertexCount) * 16) != 0)
					return true;
			}
			return false;
		}

		bool CaptureOwned(Record& a_record, bool a_locked)
		{
			float* out = a_record.storage.PrepareWrite(a_record.writeSlot, a_record.floats).data();
			auto& data = a_record.publishedData;
			data.clear();
			for (const auto& shape : a_record.shapes) {
				auto* geometry = shape.shape.get();
				auto& dynamic = geometry->GetDynamicTrishapeRuntimeData();
				std::optional<RE::BSSpinLockGuard> guard;
				if (a_locked)
					guard.emplace(dynamic.lock);
				const std::uint32_t count = DataVertices(*geometry);
				if (!dynamic.dynamicData || count != shape.vertexCount || dynamic.dataSize < count * 16u) {
					mismatches.fetch_add(1, std::memory_order_relaxed);
					a_record.stale.store(true, std::memory_order_relaxed);
					return false;
				}
				std::memcpy(out + shape.offset, dynamic.dynamicData, std::size_t(count) * 16);
				data.push_back(dynamic.dynamicData);
			}
			a_record.publishedSlot = a_record.writeSlot;
			a_record.slotGeneration[a_record.writeSlot] = generation.fetch_add(1, std::memory_order_relaxed) + 1;
			const auto previous = a_record.latest.exchange(a_record.writeSlot | kFresh, std::memory_order_acq_rel);
			a_record.writeSlot = previous & kSlotMask;
			return true;
		}

		bool Matches(const Record& a_record, const std::vector<Record::Shape>& a_shapes) const
		{
			if (a_record.stale.load(std::memory_order_relaxed) || a_record.shapes.size() != a_shapes.size())
				return false;
			for (std::size_t i = 0; i < a_shapes.size(); ++i)
				if (a_record.shapes[i].shape != a_shapes[i].shape || a_record.shapes[i].vertexCount != a_shapes[i].vertexCount)
					return false;
			return true;
		}

		void Retire(Record* a_record)
		{
			Remove(a_record->head.get());
			a_record->retiredAtStage = stagesCompleted.load(std::memory_order_acquire);
			retired.push_back(a_record);
			++stats.retired;
		}

		// Freed only after a later morph stage completes. Any job that could have found the record has joined by then.
		void Free(Record* a_record)
		{
			released.emplace_back(std::move(a_record->head));
			for (auto& shape : a_record->shapes)
				released.emplace_back(std::move(shape.shape));
			delete a_record;
		}

		void FreeRetired()
		{
			// Pairs with Retake's fence. Either this sees the retake, or the retake's lookup misses what was removed before.
			std::atomic_thread_fence(std::memory_order_seq_cst);
			if (retaking.load(std::memory_order_relaxed))
				return;
			const auto completed = stagesCompleted.load(std::memory_order_acquire);
			std::erase_if(retired, [&](Record* a_record) {
				if (a_record->retiredAtStage >= completed)
					return false;
				Free(a_record);
				++stats.freed;
				return true;
			});
			std::erase_if(retiredTables, [&](const std::unique_ptr<Table>& a_table) { return a_table->retiredAtStage < completed; });
		}

		std::vector<Record::Shape> scratch;
		std::vector<ShapeInput> inputs;
		std::vector<RE::NiPointer<RE::NiRefObject>> released;
	};

	FaceSnapshots::FaceSnapshots() :
		impl(std::make_unique<Impl>())
	{}

	FaceSnapshots::~FaceSnapshots() = default;

	FaceSnapshots& FaceSnapshots::Get()
	{
		static FaceSnapshots instance;
		return instance;
	}

	bool FaceSnapshots::Enabled()
	{
		return hooksInstalled;
	}

	/**
	 * @brief The whole morph job of one head (FUN_1404334e0), on the job's thread. A detour of the job, not of the morph call in it: other
	 * plugins hook that call and write the head's positions after the engine's morph, and one of them can always hook it after us. Around
	 * the job, the copy sees what all of them wrote. The job drops its reference to the head, so afterwards the head is only a key.
	 */
	struct FaceSnapshots::MorphHook
	{
		static void thunk(RE::BSFaceGenNiNode* a_head)
		{
			func(a_head);
			auto& impl = *Get().impl;
			// Pairs with the walk's fence before a head's first copy (Shape). The morph resets the positions without the shape's lock,
			// so the engine orders nothing here. Either this lookup finds the record, or the walk's copy reads this morph's data.
			std::atomic_thread_fence(std::memory_order_seq_cst);
			if (auto* record = impl.Lookup(a_head); record && impl.Capture(*record))
				impl.jobCaptures.fetch_add(1, std::memory_order_relaxed);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	/** @brief Runs after the morph stage's JobList::Finish. No morph job runs until the next stage. */
	struct FaceSnapshots::StageJoinHook
	{
		static void thunk(void* a_jobList)
		{
			func(a_jobList);
			auto& impl = *Get().impl;
			for (auto& entry : impl.current.load(std::memory_order_acquire)->entries) {
				auto* record = entry.record.load(std::memory_order_acquire);
				if (!record || record->morphed)
					continue;
				const auto start = std::chrono::steady_clock::now();
				// An overlay shares its head's data, which only the joined jobs write. Another shape's writer may be on any thread.
				if (impl.Capture(*record, true, true))
					impl.stageCaptures.fetch_add(1, std::memory_order_relaxed);
				impl.compared.fetch_add(1, std::memory_order_relaxed);
				impl.compareNs.fetch_add(static_cast<std::uint64_t>((std::chrono::steady_clock::now() - start).count()), std::memory_order_relaxed);
			}
			impl.stages.fetch_add(1, std::memory_order_relaxed);
			impl.stagesCompleted.fetch_add(1, std::memory_order_release);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	namespace
	{
		// The job of one head, FUN_1404334e0. Job_Face_morphing calls JobList::Finish at +0x4D, the same offset on SE.
		constexpr Engine::Offset kMorphJob{ { 26999 }, { 26418 } };
		constexpr Engine::Offset kJoinCallSite{ { 39096, 0x4d }, { 38139, 0x4d } };
	}

	void FaceSnapshots::Preflight()
	{
		HookSites::RequireCall("the face morphing's stage join", REL::Offset(kJoinCallSite).address());
	}

	void FaceSnapshots::Install()
	{
		if (hooksInstalled)
			return;
		stl::detour_thunk<MorphHook>(REL::Offset(kMorphJob).address());
		HookSites::NoteDetour("the face morphing's per-head job", MorphHook::func.address());
		// Chains onto whatever the call holds. Preflight requires a CALL.
		const auto joinCall = REL::Offset(kJoinCallSite).address();
		stl::write_thunk_call<StageJoinHook>(joinCall);
		SceneWriter::Follow(SWF_EVENT_WRITTEN, [](const SWF_EventHeader* a_event, std::uintptr_t*, void*) {
			const auto& written = *reinterpret_cast<const SWF_WrittenEvent*>(a_event);
			if (!(written.fields & SWF_FIELD_SKIN) || !written.object)
				return;
			auto* const object = netimmerse_cast<RE::NiAVObject*>(static_cast<RE::NiObject*>(written.object));
			if (const auto* geometry = object ? object->AsGeometry() : nullptr)
				Get().Retake(*geometry);
		});
		hooksInstalled = true;
		logger::info("[DCLF] face snapshots installed on the face morphing stage");
	}

	void FaceSnapshots::Retake(const RE::BSGeometry& a_shape)
	{
		if (!const_cast<RE::BSGeometry&>(a_shape).AsDynamicTriShape() || !a_shape.parent)
			return;
		auto& d = *impl;
		d.retaking.fetch_add(1, std::memory_order_relaxed);
		std::atomic_thread_fence(std::memory_order_seq_cst);
		if (auto* record = d.Lookup(a_shape.parent))
			d.Capture(*record, true);
		d.retaking.fetch_sub(1, std::memory_order_release);
	}

	void FaceSnapshots::BeginWalk(std::vector<const RE::NiNode*>& a_published, std::vector<const RE::NiNode*>& a_stale)
	{
		auto& d = *impl;
		++d.walk;
		d.FreeRetired();
		for (auto* record : d.live) {
			if (record->latest.load(std::memory_order_relaxed) & kFresh) {
				const auto previous = record->latest.exchange(record->readSlot, std::memory_order_acq_rel);
				record->readSlot = previous & kSlotMask;
				++d.stats.acquired;
				a_published.push_back(record->head.get());
			}
			if (!record->staleReported && record->stale.load(std::memory_order_relaxed)) {
				record->staleReported = true;
				a_stale.push_back(record->head.get());
			}
		}
		d.stats.heads = static_cast<std::uint32_t>(d.live.size());
	}

	FaceSnapshots::ShapeView FaceSnapshots::View(const RE::BSGeometry* a_shape, const RE::NiNode* a_head)
	{
		auto& d = *impl;
		auto* record = d.Lookup(a_head);
		if (!record)
			return {};
		const auto generation = record->slotGeneration[record->readSlot];
		if (generation == 0)
			return {};
		for (const auto& shape : record->shapes) {
			if (shape.shape.get() != a_shape)
				continue;
			auto owner = record->storage.Acquire(record->readSlot);
			const float* positions = owner->data() + shape.offset;
			return { false, positions, shape.vertexCount, generation, std::move(owner) };
		}
		return {};
	}

	void FaceSnapshots::Release(const RE::NiNode* a_head)
	{
		auto& d = *impl;
		if (auto* record = d.Lookup(a_head)) {
			std::erase(d.live, record);
			d.Retire(record);
		}
	}

	FaceSnapshots::ShapeView FaceSnapshots::Shape(const RE::BSGeometry* a_shape, RE::NiNode* a_head, const std::function<void(std::vector<ShapeInput>&)>& a_shapes)
	{
		auto& d = *impl;
		if (!a_head)
			return {};
		auto* record = d.Lookup(a_head);
		if (!record || record->seenWalk != d.walk) {
			// On the head's first shape this walk, check the record against the head's current shapes.
			d.inputs.clear();
			a_shapes(d.inputs);
			d.scratch.clear();
			std::uint32_t offset = 0;
			for (const auto& input : d.inputs) {
				const std::uint32_t vertices = input.vertexCount ? input.vertexCount : DataVertices(*input.shape);
				if (!vertices)
					continue;
				d.scratch.push_back({ RE::NiPointer<RE::BSDynamicTriShape>(input.shape), offset, vertices });
				offset += vertices * 4;
			}
			d.inputs.clear();
			if (!record || !d.Matches(*record, d.scratch)) {
				// No dynamic shape under the head: nothing to capture.
				if (d.scratch.empty()) {
					if (record) {
						std::erase(d.live, record);
						d.Retire(record);
					}
					return {};
				}
				auto* rebuilt = new Impl::Record();
				rebuilt->recordId = d.nextRecordId++;
				rebuilt->head.reset(a_head);
				rebuilt->morphed = netimmerse_cast<RE::BSFaceGenNiNode*>(a_head) != nullptr;
				rebuilt->shapes = d.scratch;
				for (const auto& shape : rebuilt->shapes)
					rebuilt->floats += shape.vertexCount * 4;
				// Allocate the triple buffer here, not in the engine's morph job. A writer reallocates only if an old payload pins its slot.
				for (std::size_t slot = 0; slot < 3; ++slot)
					(void)rebuilt->storage.PrepareWrite(slot, rebuilt->floats);
				if (record) {
					std::erase(d.live, record);
					d.Retire(record);
					++d.stats.rebuilt;
				}
				d.Add(rebuilt);
				record = rebuilt;
			}
			d.scratch.clear();  // the record now holds these references
			record->seenWalk = d.walk;
			// The first snapshot, after the record is in the table: a morph job that missed the record had already written the data.
			// The fence keeps the copy's reads behind the table's stores (MorphHook has the other one).
			if (record->slotGeneration[record->readSlot] == 0) {
				std::atomic_thread_fence(std::memory_order_seq_cst);
				d.stats.walkCaptured += d.Capture(*record, true);
				if (record->latest.load(std::memory_order_relaxed) & kFresh) {
					const auto previous = record->latest.exchange(record->readSlot, std::memory_order_acq_rel);
					record->readSlot = previous & kSlotMask;
					++d.stats.acquired;
				}
			}
			if (record->slotGeneration[record->readSlot] == 0)
				++d.stats.withoutSnapshot;
		}
		const auto generation = record->slotGeneration[record->readSlot];
		for (const auto& shape : record->shapes) {
			if (shape.shape.get() != a_shape)
				continue;
			// The record holds the shape, so a capture will come: the morph job holding the head publishes, and a failed capture marks
			// the record stale, which the walk rebuilds and captures again.
			if (generation == 0)
				return { .waiting = true };
			auto owner = record->storage.Acquire(record->readSlot);
			const float* positions = owner->data() + shape.offset;
			return { false, positions, shape.vertexCount, generation, std::move(owner) };
		}
		// The shape is not one of the head's dynamic shapes: no capture names it.
		return {};
	}

	void FaceSnapshots::TakeReleased(std::vector<RE::NiRefObject*>& a_out)
	{
		auto& d = *impl;
		for (auto& reference : d.released)
			if (auto* object = reference.get()) {
				object->IncRefCount();  // the caller now owns one count. The reference drop is never the last.
				reference.reset();
				a_out.push_back(object);
			}
		d.released.clear();
	}

	FaceSnapshots::HeadView FaceSnapshots::HeadSnapshot(const RE::NiNode& a_head)
	{
		auto& d = *impl;
		const auto* record = d.Lookup(&a_head);
		if (!record || !record->recordId)
			return {};
		const auto generation = record->slotGeneration[record->readSlot];
		if (!generation)
			return {};
		auto owner = record->storage.Acquire(record->readSlot);
		if (!owner || owner->size() != record->floats)
			return {};
		HeadView captured;
		captured.recordId = record->recordId;
		captured.generation = generation;
		captured.owner = std::move(owner);
		captured.shapes.reserve(record->shapes.size());
		for (std::uint32_t i = 0; i < record->shapes.size(); ++i) {
			const auto& shape = record->shapes[i];
			captured.shapes.push_back({ i, shape.offset, shape.vertexCount });
		}
		return captured;
	}

	void FaceSnapshots::EndWalk()
	{
		auto& d = *impl;
		if (d.walk % kStatsInterval == 0 && (!d.live.empty() || d.stats.retired)) {
			const auto stats = TakeStats();
			const auto writer = TakeWriterStats();
			logger::info(
				"[DCLF] face snapshots: {} heads, {} taken fresh, {} seen without one, {} rebuilt, {} retired, {} freed; "
				"captured by jobs {}, at the join {}, by the walk {}, {} mismatches, over {} stages; {} compared at the join, {:.1f} us a stage",
				stats.heads, stats.acquired, stats.withoutSnapshot, stats.rebuilt, stats.retired, stats.freed, writer.jobCaptures, writer.stageCaptures,
				stats.walkCaptured, writer.mismatches, writer.stages, writer.compared, writer.compareUs / std::max(writer.stages, 1u));
		}
	}

	FaceSnapshots::Stats FaceSnapshots::TakeStats()
	{
		auto& d = *impl;
		auto stats = d.stats;
		stats.heads = static_cast<std::uint32_t>(d.live.size());
		d.stats = {};
		return stats;
	}

	FaceSnapshots::WriterStats FaceSnapshots::TakeWriterStats()
	{
		auto& d = *impl;
		return { d.jobCaptures.exchange(0), d.stageCaptures.exchange(0), d.mismatches.exchange(0), d.stages.exchange(0), d.compared.exchange(0),
			static_cast<double>(d.compareNs.exchange(0)) / 1000.0 };
	}

	bool FaceSnapshots::RegisterHolders()
	{
		// Both lists are the scene walk's: the scene lane's.
		Snapshot::Holders::Register({ .name = "DCLF.Faces.Records", .bound = Snapshot::Holders::Bound::Record, .side = Snapshot::Holders::Side::SceneLane,
			.count = [] { return Snapshot::Holders::Count{ .items = Get().impl->live.size() }; }, .holds = "a face record: its head node and shape references" });
		Snapshot::Holders::Register({ .name = "DCLF.Faces.Retired", .bound = Snapshot::Holders::Bound::Frame, .side = Snapshot::Holders::Side::SceneLane,
			.count = [] {
				const auto& impl = *Get().impl;
				return Snapshot::Holders::Count{ .items = impl.retired.size() + impl.retiredTables.size() };
			},
			.holds = "a retired face record or table, freed once the engine's face-morph stage completes after it" });
		return true;
	}

	namespace
	{
		[[maybe_unused]] const bool g_faceHolders = FaceSnapshots::RegisterHolders();
	}
}
