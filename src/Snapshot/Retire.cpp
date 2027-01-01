#include "Snapshot/Retire.h"

#include "Snapshot/FrameSnapshot.h"
#include "Snapshot/Holders.h"
#include "Snapshot/SharedCount.h"
#include "Snapshot/UiCommandStream.h"

#include "RenderGraph/Async/EventQueue.h"
#include "RenderGraph/Async/Lanes.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/FrameClock.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "Utils/Clocks.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <deque>
#include <vector>

namespace Snapshot
{
	namespace
	{
		struct Entry
		{
			std::shared_ptr<const void> object;
			std::uint64_t afterFrame = 0;
			std::uint64_t doneSince = 0;  // the drain that first found its GPU work done
			std::uint64_t pushed = 0;     // the newest render frame begun then
		};

		// Per game update. The limits only spread the work: an entry goes after its GPU work for any value of them.
		constexpr double kEngineBudgetMs = 2.0;
		constexpr std::uint64_t kMostCarries = 240;
		// Each drain lets go of at least this share of what waits, so a backlog shrinks.
		constexpr std::size_t kLeastShare = 64;

		struct LaneState
		{
			RenderGraph::Frame::EventQueue<Entry> queue;
			std::deque<Entry> waiting;  // the drainer's, in push order
			std::uint64_t drains = 0;   // the drainer's
		};

		constexpr std::size_t kLanes = 2;

		// Never destroyed: nothing may release engine objects while the process is torn down.
		std::array<LaneState, kLanes>& Lanes()
		{
			static auto* lanes = new std::array<LaneState, kLanes>;
			return *lanes;
		}

		LaneState& LaneOf(Retire::Lane a_lane) { return Lanes()[static_cast<std::size_t>(a_lane)]; }

		std::atomic<std::uint64_t> g_engineRefs{ 0 };
		std::atomic<std::uint64_t> g_inJobs{ 0 };  // references the background jobs still hold

		::Snapshot::Holders::Count LaneCount(Retire::Lane a_lane)
		{
			const auto& lane = LaneOf(a_lane);
			const std::uint64_t inJobs = a_lane == Retire::Lane::Engine ? g_inJobs.load(std::memory_order_acquire) : 0;
			return { .items = inJobs + lane.queue.Count() + lane.waiting.size(), .oldest = lane.waiting.empty() ? 0 : lane.waiting.front().pushed };
		}

		[[maybe_unused]] const bool g_laneHolders = [] {
			namespace H = ::Snapshot::Holders;
			H::Register({ .name = "Retire.EngineLane", .bound = H::Bound::Frame, .side = H::Side::Game, .count = [] { return LaneCount(Retire::Lane::Engine); }, .watch = true, .holds = "an engine object's last reference, or an owner of engine references, waiting for the main thread" });
			H::Register({ .name = "Retire.FrameLane", .bound = H::Bound::Frame, .side = H::Side::Game, .count = [] { return LaneCount(Retire::Lane::Frame); }, .watch = true, .holds = "a frame's holder (snapshot, ticket, publication) waiting for its frame's GPU work" });
			H::Register({ .name = "Retire.Snapshots", .bound = H::Bound::Frame, .side = H::Side::Any, .count = [] { return H::Count{ .items = H::Live<FrameSnapshot>::Alive() }; }, .holds = "a live frame snapshot" });
			H::Register({ .name = "Retire.EngineRefs", .bound = H::Bound::Frame, .side = H::Side::Any, .count = [] { return H::Count{ .items = g_engineRefs.load(std::memory_order_relaxed) }; }, .holds = "an engine reference a snapshot block holds (EngineRef)" });
			return true;
		}();

		bool GpuDone(std::uint64_t a_frame) { return a_frame == 0 || RenderGraph::FrameClock::GpuCompleted() >= a_frame; }

		/** @brief In push order. Past the budget (0: none) what is left waits for the next drain. */
		void Drain(LaneState& a_lane, double a_budgetMs)
		{
			auto& waiting = a_lane.waiting;
			a_lane.queue.Drain([&](Entry&& a_entry) { waiting.push_back(std::move(a_entry)); });
			const std::uint64_t drain = ++a_lane.drains;
			const auto start = Util::ClockTicks();
			const std::size_t least = std::max<std::size_t>(1, waiting.size() / kLeastShare);
			std::vector<Entry> gpuBusy;  // in order, put back in front
			std::size_t released = 0;
			while (!waiting.empty()) {
				auto& entry = waiting.front();
				if (!GpuDone(entry.afterFrame)) {
					gpuBusy.push_back(std::move(entry));
					waiting.pop_front();
					continue;
				}
				if (!entry.doneSince)
					entry.doneSince = drain;
				const bool overdue = drain - entry.doneSince >= kMostCarries;
				if (a_budgetMs && released >= least && !overdue && Util::TicksToMs(Util::ClockTicks() - start) >= a_budgetMs)
					break;
				const auto object = std::move(entry.object);
				waiting.pop_front();
				++released;
			}
			for (auto it = gpuBusy.rbegin(); it != gpuBusy.rend(); ++it)
				waiting.push_front(std::move(*it));
		}

		void RequireMainThread(const char* a_what)
		{
			if (!FrameAnchors::IsMainThread())
				RenderGraph::Fatal("snapshot lifetimes", fmt::format("{} off the main thread (thread {})", a_what, ::GetCurrentThreadId()));
		}
	}

	namespace Retire
	{
		void Push(Lane a_lane, std::shared_ptr<const void> a_object, std::uint64_t a_afterFrame)
		{
			if (!a_object)
				return;
			LaneOf(a_lane).queue.Push(Entry{ .object = std::move(a_object), .afterFrame = a_afterFrame, .pushed = NewestFrame() });
		}

		namespace
		{
			/** @brief To the engine lane. Leaves a_reference empty. */
			void PushLast(RE::NiPointer<RE::NiRefObject>& a_reference)
			{
				auto* object = a_reference.get();
				std::construct_at(&a_reference);  // without a decrement: ReleaseEngine makes it
				PushOwner(std::shared_ptr<const void>(object, [](RE::NiRefObject* a_object) { ReleaseEngine(a_object); }));
			}

			/** @brief What one background job lets go of. */
			struct Batch
			{
				std::vector<RE::NiPointer<RE::NiRefObject>> references;  // holder: Retire.EngineLane
				std::vector<std::shared_ptr<void>> plain;
			};

			void LetGoOf(Batch* a_batch)
			{
				for (auto& reference : a_batch->references)
					Release(std::move(reference));
				// Counted until the last references are in the lane.
				g_inJobs.fetch_sub(a_batch->references.size(), std::memory_order_acq_rel);
				delete a_batch;
			}
		}

		void Release(RE::NiPointer<RE::NiRefObject>&& a_reference)
		{
			if (!a_reference)
				return;
			if (DecrementUnlessLast(*reinterpret_cast<volatile long*>(&a_reference->_refCount)))
				std::construct_at(&a_reference);  // without a second decrement
			else
				PushLast(a_reference);
		}

		void ReleaseAll(std::vector<RE::NiPointer<RE::NiRefObject>>&& a_references, std::vector<std::shared_ptr<void>>&& a_plain)
		{
			// Fewer cost less than a job.
			constexpr std::size_t kFew = 64;
			if (a_plain.empty() && a_references.size() <= kFew) {
				for (auto& reference : a_references)
					Release(std::move(reference));
				a_references.clear();
				return;
			}
			// A bare pointer: a task the executor drops at the process's end must not release engine objects.
			auto* batch = new Batch{ std::move(a_references), std::move(a_plain) };
			g_inJobs.fetch_add(batch->references.size(), std::memory_order_acq_rel);
			if (!RenderGraph::Frame::Detach(RenderGraph::Frame::Executor::Background, "CS.Snapshot.Retire references", [batch] { LetGoOf(batch); }))
				LetGoOf(batch);
		}

		std::uint64_t NewestFrame() { return RenderGraph::FrameClock::BeginFrame(); }

		void ReleaseEngine(RE::NiRefObject* a_object)
		{
			if (!a_object)
				return;
			if (a_object->GetRefCount() != 1) {
				a_object->DecRefCount();
				return;
			}
			// A detached cell's subtree freed at once takes tens of ms, so the children go back to the lane, a level at a time. The node's destructor
			// clears their parent.
			if (auto* node = skyrim_cast<RE::NiNode*>(a_object); node && !node->GetChildren().empty()) {
				for (const auto& child : node->GetChildren())
					if (child) {
						RE::NiPointer<RE::NiRefObject> reference(child.get());
						PushLast(reference);
					}
			}
			a_object->DecRefCount();
		}

		void RenderedSnapshot(std::shared_ptr<const FrameSnapshot>&& a_snapshot, std::uint64_t a_lastFrame)
		{
			if (!a_snapshot)
				return;
			// Never rendered again, so its stream can go now.
			if (a_snapshot->ui)
				RenderGraphRuntime::Get().ReleaseAtFrameEnd(a_snapshot->ui->Take());
			Push(Lane::Frame, std::move(a_snapshot), a_lastFrame);
		}

		void LetGo(std::shared_ptr<const FrameSnapshot>&& a_snapshot)
		{
			// Even on the main thread: the capture runs beside the update's frame jobs, so its engine references wait for the drain.
			Push(Lane::Frame, std::move(a_snapshot), 0);
		}

		void DrainEngine()
		{
			RequireMainThread("the engine lane drained");
			// The loading screen hides a long update, and a load leaves the most to let go.
			auto* ui = RE::UI::GetSingleton();
			const bool loading = ui && ui->IsMenuOpen(RE::LoadingMenu::MENU_NAME);
			Drain(LaneOf(Lane::Frame), 0);
			Drain(LaneOf(Lane::Engine), loading ? 0 : kEngineBudgetMs);
			Holders::Service(Holders::Side::Game);
		}

		std::string StatsLine()
		{
			return fmt::format("[Snapshot] lifetimes: {} snapshots alive, {} engine references held; waiting: {} in the engine lane, {} in the frame lane",
				Holders::Live<FrameSnapshot>::Alive(), g_engineRefs.load(), LaneOf(Lane::Engine).waiting.size(), LaneOf(Lane::Frame).waiting.size());
		}
	}

	EngineRef::EngineRef(RE::NiRefObject* a_object) :
		object(a_object)
	{
		if (!object)
			return;
		RequireMainThread("an engine reference taken");
		object->IncRefCount();
		g_engineRefs.fetch_add(1, std::memory_order_relaxed);
	}

	EngineRef::EngineRef(const EngineRef& a_other) :
		EngineRef(a_other.object)
	{
	}

	EngineRef& EngineRef::operator=(const EngineRef& a_other)
	{
		if (a_other.object != object) {
			EngineRef copy(a_other);
			*this = std::move(copy);
		}
		return *this;
	}

	EngineRef& EngineRef::operator=(EngineRef&& a_other) noexcept
	{
		if (this != &a_other) {
			Let();
			object = std::exchange(a_other.object, nullptr);
		}
		return *this;
	}

	EngineRef::~EngineRef() { Let(); }

	void EngineRef::Let()
	{
		if (!object)
			return;
		RequireMainThread("an engine reference let go");
		g_engineRefs.fetch_sub(1, std::memory_order_relaxed);
		Retire::ReleaseEngine(std::exchange(object, nullptr));
	}
}
