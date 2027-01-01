// The scene walk publishes the heads' records, and the writers look a head up in the newest publication. Addresses are AE 1.6.1170's.

#include "Features/DrawcallLimitFix/Features/Faces/FaceSnapshots.h"
#include "Snapshot/Holders.h"

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "SceneRenderer/EngineAccess/Capture/SceneWriter.h"
#include "SceneRenderer/EngineAccess/EngineAccess.h"
#include "SceneRenderer/EngineAccess/HookSites.h"
#include "SceneRenderer/EngineAccess/Walkers.h"
#include "SceneRenderer/Shading/LightingDescriptors.h"
#include <ORGModuleServices/Async/LeasedArraySlots.h>
#include <ORGModuleServices/Async/PublishedValue.h>
#include <ORGModuleServices/Async/TripleSlots.h>
#include <ankerl/unordered_dense.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <optional>
#include <utility>
#include <vector>

namespace DCLF::Features::Faces
{
	namespace
	{
		/** @brief One float4 a vertex. BSDynamicLines has BSDynamicTriShape's fields in another order (AE 108150 and AE 108151; the same on SE). */
		struct DynamicData
		{
			const void* data = nullptr;
			std::uint32_t size = 0;
		};

		/** @brief Held by a writer that changes or replaces a shape's dynamic data. */
		RE::BSSpinLock& LockOf(RE::BSGeometry& a_shape)
		{
			if (a_shape.GetType() == RE::BSGeometry::Type::kDynamicLines)
				return *reinterpret_cast<RE::BSSpinLock*>(reinterpret_cast<std::byte*>(&a_shape) + 0x164);  // lifetime-ok: in a_shape
			return static_cast<RE::BSDynamicTriShape&>(a_shape).GetDynamicTrishapeRuntimeData().lock;
		}

		DynamicData DynamicDataOf(RE::BSGeometry& a_shape)
		{
			if (a_shape.GetType() == RE::BSGeometry::Type::kDynamicLines) {
				constexpr std::size_t kSize = 0x160, kData = 0x170;
				auto* const bytes = reinterpret_cast<std::byte*>(&a_shape);
				return { *reinterpret_cast<void**>(bytes + kData), *reinterpret_cast<std::uint32_t*>(bytes + kSize) };  // lifetime-ok: in a_shape
			}
			auto& dynamic = static_cast<RE::BSDynamicTriShape&>(a_shape).GetDynamicTrishapeRuntimeData();
			return { dynamic.dynamicData, dynamic.dataSize };
		}

		/** @brief RaceMenu's overlays have the data of the shape they cover but leave vertexCount at 0. */
		std::uint32_t DataVertices(RE::BSGeometry& a_shape)
		{
			// The same place in a line list.
			const std::uint32_t count = static_cast<RE::BSTriShape&>(a_shape).GetTrishapeRuntimeData().vertexCount;
			return count ? count : DynamicDataOf(a_shape).size / 16u;
		}

		/** @brief 0 while the shape has no data for all of them. */
		std::uint32_t FilledVertices(RE::BSGeometry& a_shape)
		{
			const auto dynamic = DynamicDataOf(a_shape);
			const std::uint32_t count = DataVertices(a_shape);
			return dynamic.data && dynamic.size >= count * 16u ? count : 0u;
		}
	}

	struct FaceSnapshots::Impl
	{
		struct Record
		{
			struct Shape
			{
				RE::NiPointer<RE::BSGeometry> shape;
				std::uint32_t offset = 0;       // in floats
				std::uint32_t vertexCount = 0;  // 0: it had no data when the record was made
			};

			RE::NiPointer<RE::NiNode> head;
			bool morphed = false;       // a face node: its morph job captures it
			std::vector<Shape> shapes;  // immutable once the record is published
			std::uint32_t floats = 0;   // per slot
			org::async::LeasedArraySlots<float, 3> storage;
			// Set before the slot is published, read after it is taken.
			std::array<std::uint64_t, 3> slotGeneration{};
			org::async::TripleSlots handover;  // one writer at a time, a job then the stage join
			// The writer's: the slot published last, and each shape's data it copied.
			std::uint32_t publishedSlot = 0;
			std::vector<const void*> publishedData;
			// Whoever raises it from 0 is the triple buffer's writer until it is 0 again, and also takes the captures asked for meanwhile. So no
			// writer waits, and the last data is always published.
			std::atomic<std::uint32_t> captures{ 0 };
			// A morph job of the head began after the record was published, so its end captures the record.
			std::atomic<bool> morphBegan{ false };
			// A capture saw a changed shape, so the walk rebuilds the record.
			std::atomic<bool> stale{ false };
			std::uint32_t seenWalk = 0;
			bool staleReported = false;
		};

		using Records = ankerl::unordered_dense::map<const RE::NiNode*, std::shared_ptr<Record>>;

		/** @brief A node with listed shapes. The walk's. */
		struct Head
		{
			std::vector<RE::BSGeometry*> shapes;
			std::shared_ptr<Record> record;  // null before its shapes are first written
			bool rewrite = false;            // a shape left, so its siblings' next write rebuilds the record without it
		};

		// The walk's. A record goes with the last map that names it, which is always on the walk's thread, so these come before the maps.
		std::vector<RE::NiPointer<RE::NiRefObject>> released;
		ankerl::unordered_dense::map<const RE::NiNode*, Head> heads;
		ankerl::unordered_dense::map<const RE::BSGeometry*, const RE::NiNode*> headOf;
		bool removed = false;  // a record, since the last publication
		std::uint32_t walk = 0;
		// A writer reads it for as long as it uses a record.
		org::async::PublishedValue<const Records> published{ std::make_shared<const Records>() };

		std::atomic<std::uint64_t> generation{ 0 };

		/** @brief The head whose morph job a thread runs. One for each thread that ever ran one, and never freed. */
		struct RunningMorph
		{
			std::atomic<const RE::NiNode*> head{ nullptr };
			RunningMorph* next = nullptr;
		};
		std::atomic<RunningMorph*> runningMorphs{ nullptr };

		RunningMorph& OwnRunningMorph()
		{
			thread_local RunningMorph* own = nullptr;
			if (!own) {
				own = new RunningMorph();
				own->next = runningMorphs.load(std::memory_order_relaxed);
				while (!runningMorphs.compare_exchange_weak(own->next, own, std::memory_order_seq_cst, std::memory_order_relaxed)) {}
			}
			return *own;
		}

		bool Morphs(const RE::NiNode* a_head) const
		{
			for (const auto* morph = runningMorphs.load(std::memory_order_seq_cst); morph; morph = morph->next)
				if (morph->head.load(std::memory_order_acquire) == a_head)
					return true;
			return false;
		}

		std::shared_ptr<Record> MakeRecord()
		{
			return { new Record(), [this](Record* a_record) {
						released.emplace_back(std::move(a_record->head));
						for (auto& shape : a_record->shapes)
							released.emplace_back(std::move(shape.shape));
						delete a_record;
					} };
		}

		void Publish()
		{
			auto records = std::make_shared<Records>();
			for (const auto& [node, head] : heads)
				if (head.record)
					records->emplace(node, head.record);
			published.Publish(std::move(records));
			removed = false;
			// Pairs with MorphHook's two: a morph that did not find the new record when it began is either seen to run after this (Morphs), or
			// its data is whole. One that is seen to run finds the record at its end.
			std::atomic_thread_fence(std::memory_order_seq_cst);
		}

		/**
		 * @brief Copies the head's shapes into the next slot. a_locked holds each shape's own lock, as the engine's renderer does: for the walk,
		 * which runs outside the morph stage's order, and for a shape that is not a head's, whose writer nothing orders against the stage.
		 */
		void Capture(Record& a_record, bool a_locked = false, bool a_changedOnly = false, bool a_first = false)
		{
			if (a_record.captures.fetch_add(1, std::memory_order_acq_rel))
				return;
			for (std::uint32_t asked = 1, taken = 0; asked; taken = asked, asked = a_record.captures.fetch_sub(taken, std::memory_order_acq_rel) - taken)
				if (!a_changedOnly || Changed(a_record, a_locked))
					// What was asked for meanwhile comes from a job that ended.
					CaptureOwned(a_record, a_locked, a_first && !taken);
		}

		/**
		 * @brief The walk's first copy of a published record, for heads that no morph job may come to. A job writes without the shapes' locks and
		 * starts from the unmorphed face, so nothing is copied beside one: it captures the record at its end, and the shapes wait for that.
		 */
		void CaptureFirst(Record& a_record)
		{
			if (!Morphs(a_record.head.get()))
				Capture(a_record, true, false, true);
		}

		/** @brief Against the last publication's copy. The record's writer only. */
		bool Changed(const Record& a_record, bool a_locked) const
		{
			if (a_record.publishedData.size() != a_record.shapes.size())
				return true;
			const auto held = a_record.storage.Acquire(a_record.publishedSlot);
			for (std::size_t i = 0; i < a_record.shapes.size(); ++i) {
				const auto& shape = a_record.shapes[i];
				std::optional<RE::BSSpinLockGuard> guard;
				if (a_locked)
					guard.emplace(LockOf(*shape.shape));
				if (FilledVertices(*shape.shape) != shape.vertexCount)
					return true;
				if (!shape.vertexCount)
					continue;
				const auto dynamic = DynamicDataOf(*shape.shape);
				if (dynamic.data != a_record.publishedData[i])
					return true;
				// Overlays of one head share its data.
				const auto first = a_record.publishedData.begin();
				if (std::find(first, first + static_cast<std::ptrdiff_t>(i), dynamic.data) != first + static_cast<std::ptrdiff_t>(i))
					continue;
				if (std::memcmp(held->data() + shape.offset, dynamic.data, std::size_t(shape.vertexCount) * 16) != 0)
					return true;
			}
			return false;
		}

		void CaptureOwned(Record& a_record, bool a_locked, bool a_first)
		{
			float* out = a_record.storage.PrepareWrite(a_record.handover.WriteSlot(), a_record.floats).data();
			auto& data = a_record.publishedData;
			data.clear();
			for (const auto& shape : a_record.shapes) {
				auto* geometry = shape.shape.get();
				std::optional<RE::BSSpinLockGuard> guard;
				if (a_locked)
					guard.emplace(LockOf(*geometry));
				const std::uint32_t count = FilledVertices(*geometry);
				if (count != shape.vertexCount) {
					a_record.stale.store(true, std::memory_order_relaxed);
					return;
				}
				const void* const source = count ? DynamicDataOf(*geometry).data : nullptr;
				if (count)
					std::memcpy(out + shape.offset, source, std::size_t(count) * 16);
				data.push_back(source);
			}
			if (a_first) {
				// Pairs with MorphHook's: a job that wrote any of what was copied has said so.
				std::atomic_thread_fence(std::memory_order_seq_cst);
				if (a_record.morphBegan.load(std::memory_order_relaxed))
					return;
			}
			a_record.publishedSlot = a_record.handover.WriteSlot();
			a_record.slotGeneration[a_record.publishedSlot] = generation.fetch_add(1, std::memory_order_relaxed) + 1;
			a_record.handover.Publish();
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

		/** @brief The writers may copy into the record until the next publication. */
		void Drop(Head& a_head) { removed |= std::exchange(a_head.record, nullptr) != nullptr; }

		/** @brief Empty for a shape that is not one of the record's or has no data. */
		static ShapeView ViewOf(const Record& a_record, const RE::BSGeometry* a_shape)
		{
			const std::uint32_t slot = a_record.handover.ReadSlot();
			const auto shape = std::ranges::find(a_record.shapes, a_shape, [](const Record::Shape& a_entry) { return a_entry.shape.get(); });
			if (shape == a_record.shapes.end() || !shape->vertexCount)
				return {};
			// A capture will come: the morph job publishes one, and a failed one marks the record stale, which the walk rebuilds.
			const auto generation = a_record.slotGeneration[slot];
			if (generation == 0)
				return { .waiting = true };
			auto owner = a_record.storage.Acquire(slot);
			const float* positions = owner->data() + shape->offset;
			return { false, positions, shape->vertexCount, generation, std::move(owner) };
		}

		std::vector<Record::Shape> scratch;
		std::vector<ShapeInput> inputs;
	};

	FaceSnapshots::FaceSnapshots() :
		impl(std::make_unique<Impl>())
	{}

	FaceSnapshots::~FaceSnapshots() = default;

	FaceSnapshots& FaceSnapshots::Get()
	{
		// Never destroyed, since its engine references must not be dropped after the game's end.
		static auto& instance = *new FaceSnapshots();
		return instance;
	}

	/**
	 * @brief The whole morph job of one head (AE 26999). Other plugins hook the morph call inside it and write positions after the engine's,
	 * so only a detour around the job sees what all of them wrote. The job drops its reference to the head, so afterwards it is only a key.
	 */
	struct FaceSnapshots::MorphHook
	{
		static void thunk(RE::BSFaceGenNiNode* a_head)
		{
			auto& impl = *Get().impl;
			auto& running = impl.OwnRunningMorph();
			running.head.store(a_head, std::memory_order_relaxed);
			// The fences pair with the walk's (Publish, CaptureOwned). A read's pin is no fence when the thread holds one already.
			std::atomic_thread_fence(std::memory_order_seq_cst);
			{
				const auto records = impl.published.Read();
				if (const auto it = records->find(a_head); it != records->end())
					it->second->morphBegan.store(true, std::memory_order_relaxed);
			}
			std::atomic_thread_fence(std::memory_order_seq_cst);
			func(a_head);
			// Before the lookup, so a walk that still sees the job has published what the lookup finds.
			running.head.store(nullptr, std::memory_order_release);
			std::atomic_thread_fence(std::memory_order_seq_cst);
			const auto records = impl.published.Read();
			if (const auto it = records->find(a_head); it != records->end())
				impl.Capture(*it->second);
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
			const auto records = impl.published.Read();
			for (const auto& [node, record] : *records)
				// An overlay shares its head's data, which only the joined jobs write. Another shape's writer may be on any thread.
				if (!record->morphed)
					impl.Capture(*record, true, true);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	namespace
	{
		// Job_Face_morphing calls JobList::Finish at +0x4D, the same offset on SE.
		constexpr Engine::Offset kMorphJob{ { 26999 }, { 26418 } };
		constexpr Engine::Offset kJoinCallSite{ { 39096, 0x4d }, { 38139, 0x4d } };
	}

	void FaceSnapshots::Preflight()
	{
		HookSites::RequireCall("the face morphing's stage join", REL::Offset(kJoinCallSite).address());
	}

	void FaceSnapshots::Install()
	{
		stl::detour_thunk<MorphHook>(REL::Offset(kMorphJob).address());
		HookSites::NoteDetour("the face morphing's per-head job", MorphHook::func.address());
		// Preflight checked that it is a CALL.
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
		logger::info("[DCLF] face snapshots installed on the face morphing stage");
	}

	void FaceSnapshots::Retake(const RE::BSGeometry& a_shape)
	{
		if (!DynamicGeometryType(static_cast<std::uint8_t>(a_shape.GetType().get())) || !a_shape.parent)
			return;
		auto& d = *impl;
		const auto records = d.published.Read();
		if (const auto it = records->find(a_shape.parent); it != records->end())
			d.Capture(*it->second, true);
	}

	void FaceSnapshots::BeginWalk()
	{
		auto& d = *impl;
		++d.walk;
		if (d.removed)
			d.Publish();
		else
			d.published.Collect();
	}

	void FaceSnapshots::List(RE::BSGeometry* a_shape, const RE::NiNode* a_head)
	{
		auto& d = *impl;
		// It may have been detached and attached again in one batch, also under another head.
		if (const auto it = d.headOf.find(a_shape); it != d.headOf.end()) {
			if (it->second == a_head)
				return;
			Unlist(a_shape);
		}
		if (!a_head)
			return;
		d.headOf.emplace(a_shape, a_head);
		d.heads[a_head].shapes.push_back(a_shape);
	}

	void FaceSnapshots::Unlist(const RE::BSGeometry* a_shape)
	{
		auto& d = *impl;
		const auto listed = d.headOf.find(a_shape);
		if (listed == d.headOf.end())
			return;
		const auto head = d.heads.find(listed->second);
		d.headOf.erase(listed);
		std::erase(head->second.shapes, a_shape);
		head->second.rewrite = true;
		if (head->second.shapes.empty()) {
			d.Drop(head->second);
			d.heads.erase(head);
		}
	}

	void FaceSnapshots::TakeChanges(const std::function<void(RE::BSGeometry*, ShapeView*)>& a_visit)
	{
		for (auto& [node, head] : impl->heads) {
			auto* record = head.record.get();
			const bool fresh = record && record->handover.Take() == org::async::TripleSlots::Taken::Newest;
			bool rewrite = std::exchange(head.rewrite, false);
			if (record && !record->staleReported && record->stale.load(std::memory_order_relaxed))
				record->staleReported = rewrite = true;
			if (!fresh && !rewrite)
				continue;
			for (auto* shape : head.shapes) {
				auto view = rewrite ? ShapeView{} : Impl::ViewOf(*record, shape);
				a_visit(shape, rewrite ? nullptr : &view);
			}
		}
	}

	FaceSnapshots::ShapeView FaceSnapshots::Shape(const RE::BSGeometry* a_shape, RE::NiNode* a_head, const std::function<void(std::vector<ShapeInput>&)>& a_shapes)
	{
		auto& d = *impl;
		auto& head = d.heads[a_head];
		auto* record = head.record.get();
		if (!record || record->seenWalk != d.walk) {
			d.inputs.clear();
			a_shapes(d.inputs);
			d.scratch.clear();
			std::uint32_t offset = 0;
			for (const auto& input : d.inputs) {
				// A shape without data stays in the record, so a capture sees its data come and has the record made again.
				std::uint32_t vertices = 0;
				{
					const RE::BSSpinLockGuard guard(LockOf(*input.shape));
					vertices = FilledVertices(*input.shape);
				}
				if (vertices && input.vertexCount)
					vertices = input.vertexCount;
				d.scratch.push_back({ RE::NiPointer<RE::BSGeometry>(input.shape), offset, vertices });
				offset += vertices * 4;
			}
			d.inputs.clear();
			if (!record || !d.Matches(*record, d.scratch)) {
				if (d.scratch.empty()) {
					d.Drop(head);
					return {};
				}
				auto rebuilt = d.MakeRecord();
				rebuilt->head.reset(a_head);
				rebuilt->morphed = netimmerse_cast<RE::BSFaceGenNiNode*>(a_head) != nullptr;
				rebuilt->shapes = d.scratch;
				for (const auto& shape : rebuilt->shapes)
					rebuilt->floats += shape.vertexCount * 4;
				// Here, not in the engine's morph job. A writer reallocates only if an old payload pins its slot.
				for (std::size_t slot = 0; slot < 3; ++slot)
					(void)rebuilt->storage.PrepareWrite(slot, rebuilt->floats);
				head.record = std::move(rebuilt);
				record = head.record.get();
				d.Publish();
			}
			d.scratch.clear();
			record->seenWalk = d.walk;
			// After the record's publication, so a morph job that runs now captures it.
			if (record->slotGeneration[record->handover.ReadSlot()] == 0) {
				d.CaptureFirst(*record);
				record->handover.Take();
			}
		}
		return Impl::ViewOf(*record, a_shape);
	}

	void FaceSnapshots::TakeReleased(std::vector<RE::NiRefObject*>& a_out)
	{
		auto& d = *impl;
		for (auto& reference : d.released)
			if (auto* object = reference.get()) {
				object->IncRefCount();  // the caller now owns one count, so no reference drop is the last
				reference.reset();
				a_out.push_back(object);
			}
		d.released.clear();
	}

	bool FaceSnapshots::RegisterHolders()
	{
		Snapshot::Holders::Register({ .name = "DCLF.Faces.Records", .bound = Snapshot::Holders::Bound::Record, .side = Snapshot::Holders::Side::SceneLane, .count = [] { return Snapshot::Holders::Count{ .items = Get().impl->heads.size() }; }, .holds = "a face record: its head node and shape references" });
		Snapshot::Holders::Register({ .name = "DCLF.Faces.Retired", .bound = Snapshot::Holders::Bound::Frame, .side = Snapshot::Holders::Side::SceneLane, .count = [] { return Snapshot::Holders::Count{ .items = Get().impl->published.Waiting() }; }, .holds = "a replaced map of face records, freed once no writer reads it" });
		return true;
	}

	namespace
	{
		[[maybe_unused]] const bool g_faceHolders = FaceSnapshots::RegisterHolders();
	}
}
