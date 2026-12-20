#include "Snapshot/Retire.h"

#include "Snapshot/FrameSnapshot.h"
#include "Snapshot/Holders.h"
#include "Snapshot/SharedCount.h"
#include "Snapshot/UiCommandStream.h"

#include "RenderGraph/Async/EventQueue.h"
#include "RenderGraph/Async/Lanes.h"
#include "EnginePorts/Engine.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/FrameClock.h"
#include "StallProbe.h"
#include "Utils/AtomicStats.h"

#include <ORGModuleServices/Async/SingleConsumerInbox.h>

#include <algorithm>
#include <array>
#include <deque>
#include <atomic>
#include <unordered_map>
#include <vector>

namespace Snapshot
{
	namespace
	{
		struct Entry
		{
			std::shared_ptr<const void> object;
			std::uint64_t afterFrame = 0;
			const std::type_info* kind = nullptr;
			std::uint64_t doneSince = 0;  // the drain that first found its GPU work done
		};

		// The engine lane's time per game update. What is left waits for the next update (the main thread: engine destructors
		// touch Havok and renderer state unlocked, so they cannot move to a worker). A load screen's updates drain everything.
		constexpr std::int64_t kEngineBudgetUs = 2000;
		// A done entry waits at most this many drains for the budget; then it is let go whatever the time.
		constexpr std::uint64_t kMostCarries = 240;
		// Each drain lets go of at least this share of what waits, so a backlog shrinks geometrically whatever the budget.
		constexpr std::size_t kLeastShare = 64;

		/** @brief The stall probe's release times in one drain, by type. Main thread. */
		struct ReleaseTimes
		{
			struct Row
			{
				std::uint32_t count = 0;
				std::int64_t ticks = 0;
			};
			std::unordered_map<const std::type_info*, Row> entries, engine;

			/** @brief The rows of 0.5 ms or more, longest first, into the update's record. */
			static void Note(const char* a_what, std::unordered_map<const std::type_info*, Row>& a_rows, bool a_raw)
			{
				std::vector<std::pair<const std::type_info*, Row>> rows(a_rows.begin(), a_rows.end());
				a_rows.clear();
				std::sort(rows.begin(), rows.end(), [](const auto& a, const auto& b) { return a.second.ticks > b.second.ticks; });
				LARGE_INTEGER frequency{};
				::QueryPerformanceFrequency(&frequency);
				std::string text;
				for (std::size_t i = 0; i < rows.size() && i < 6; ++i) {
					const double ms = static_cast<double>(rows[i].second.ticks) * 1000.0 / static_cast<double>(frequency.QuadPart);
					if (ms < 0.5)
						break;
					// A local type's name spells its function out; the part after the last scope is enough.
					std::string_view name = a_raw ? rows[i].first->raw_name() : rows[i].first->name();
					if (const auto scope = name.rfind("::"); scope != std::string_view::npos)
						name.remove_prefix(scope + 2);
					text += fmt::format(" {} x{} {:.1f}", name, rows[i].second.count, ms);
				}
				if (!text.empty())
					StallProbe::NoteSlow(fmt::format("{}:{}", a_what, text));
			}
		};

		ReleaseTimes& Times()
		{
			static auto* times = new ReleaseTimes;
			return *times;
		}

		/** @brief One lane: any thread pushes; its one drainer keeps what the GPU still uses. */
		struct LaneState
		{
			RenderGraph::Frame::EventQueue<Entry> queue;
			std::deque<Entry> waiting;  // the drainer's, in push order
			std::uint64_t drains = 0;   // the drainer's
			std::atomic<std::uint64_t> pushed{ 0 }, retired{ 0 }, mostWaiting{ 0 }, mostLeft{ 0 };
		};

		constexpr std::size_t kLanes = 3;

		// Never destroyed: nothing may release engine objects while the process is torn down.
		std::array<LaneState, kLanes>& Lanes()
		{
			static auto* lanes = new std::array<LaneState, kLanes>;
			return *lanes;
		}

		LaneState& LaneOf(Retire::Lane a_lane) { return Lanes()[static_cast<std::size_t>(a_lane)]; }

		std::atomic<std::int64_t> g_snapshots{ 0 };
		std::atomic<std::int64_t> g_engineRefs{ 0 };

		/** @brief A lane's census: what waits for the GPU after its last drain, and the render frame its oldest entry waits for. */
		::Snapshot::Holders::Count LaneCount(Retire::Lane a_lane)
		{
			const auto& lane = LaneOf(a_lane);
			return { .items = lane.waiting.size(), .oldest = lane.waiting.empty() ? 0 : lane.waiting.front().afterFrame };
		}

		// The engine and frame lanes are counted where the main thread drains them, the render lane where the render side does.
		[[maybe_unused]] const bool g_laneHolders = [] {
			namespace H = ::Snapshot::Holders;
			H::Register({ .name = "Retire.EngineLane", .bound = H::Bound::Frame, .side = H::Side::Game, .count = [] { return LaneCount(Retire::Lane::Engine); },
				.watch = true, .holds = "an engine reference or owner waiting for its frame's GPU work and the main thread" });
			H::Register({ .name = "Retire.FrameLane", .bound = H::Bound::Frame, .side = H::Side::Game, .count = [] { return LaneCount(Retire::Lane::Frame); },
				.watch = true, .holds = "a frame's holder (snapshot, ticket, publication) waiting for its frame's GPU work" });
			H::Register({ .name = "Retire.RenderLane", .bound = H::Bound::Frame, .side = H::Side::Render, .count = [] { return LaneCount(Retire::Lane::Render); },
				.watch = true, .holds = "render-side state (UI streams, upload textures) waiting for its frame's GPU work" });
			H::Register({ .name = "Retire.Snapshots", .bound = H::Bound::Frame, .side = H::Side::Any,
				.count = [] { return H::Count{ .items = static_cast<std::uint64_t>(std::max<std::int64_t>(0, g_snapshots.load(std::memory_order_relaxed))) }; },
				.holds = "a live frame snapshot" });
			H::Register({ .name = "Retire.EngineRefs", .bound = H::Bound::Frame, .side = H::Side::Any,
				.count = [] { return H::Count{ .items = static_cast<std::uint64_t>(std::max<std::int64_t>(0, g_engineRefs.load(std::memory_order_relaxed))) }; },
				.holds = "an engine reference a snapshot block holds (EngineRef)" });
			return true;
		}();

		/** @brief Whether the GPU finished render frame a_frame. Outside graph mode D3D11 keeps what its own work reads, so nothing waits. */
		bool GpuDone(std::uint64_t a_frame)
		{
			static const bool graph = RenderGraph::Engine::GraphMode();
			return a_frame == 0 || !graph || RenderGraph::FrameClock::GpuCompleted() >= a_frame;
		}

		/**
		* @brief Lets go of the entries whose GPU work is done, in push order. With a budget (QPC ticks, 0: none) it stops at the first
		* done entry past the budget, and what is left waits for the next drain. Every drain lets go of at least a 1/kLeastShare share of
		* what waits, and of every done entry that already waited kMostCarries drains, so the lane never grows without bound. a_timed:
		* the stall probe times each release.
		*/
		void Drain(LaneState& a_lane, std::int64_t a_budget, bool a_timed)
		{
			auto& waiting = a_lane.waiting;
			a_lane.queue.Drain([&](Entry&& a_entry) { waiting.push_back(std::move(a_entry)); });
			const std::uint64_t drain = ++a_lane.drains;
			const auto start = StallProbe::Now();
			const std::size_t least = std::max<std::size_t>(1, waiting.size() / kLeastShare);
			auto& times = Times();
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
				if (a_budget && released >= least && !overdue && StallProbe::Now() - start >= a_budget)
					break;
				auto object = std::move(entry.object);
				const auto* kind = entry.kind;
				waiting.pop_front();
				++released;
				if (!a_timed) {
					object.reset();
					continue;
				}
				const auto at = StallProbe::Now();
				object.reset();
				auto& row = times.entries[kind];
				++row.count;
				row.ticks += StallProbe::Now() - at;
			}
			const std::size_t left = waiting.size();
			for (auto it = gpuBusy.rbegin(); it != gpuBusy.rend(); ++it)
				waiting.push_front(std::move(*it));
			a_lane.retired.fetch_add(released, std::memory_order_relaxed);
			if (a_timed) {
				ReleaseTimes::Note("retire entries", times.entries, false);
				ReleaseTimes::Note("retire engine last refs", times.engine, true);
				if (left)
					StallProbe::NoteSlow(fmt::format("retire left {} for later", left));
			}
			Util::AtomicMax(a_lane.mostWaiting, gpuBusy.size());
			Util::AtomicMax(a_lane.mostLeft, left);
		}

		void RequireMainThread(const char* a_what)
		{
			if (!FrameAnchors::IsMainThread())
				RenderGraph::Fatal("snapshot lifetimes", fmt::format("{} off the main thread (thread {})", a_what, ::GetCurrentThreadId()));
		}
	}

	namespace Retire
	{
		void PushKind(Lane a_lane, std::shared_ptr<const void> a_object, std::uint64_t a_afterFrame, const std::type_info& a_kind)
		{
			if (!a_object)
				return;
			auto& lane = LaneOf(a_lane);
			lane.pushed.fetch_add(1, std::memory_order_relaxed);
			// CS_HOLDERS_STRESS: what the world's end lets go of on the frame lane goes after the scene lane's first passes out of the
			// world, as it does when a parked render thread lets go late.
			if (a_lane == Lane::Frame && Holders::WorldEnding())
				if (const auto stress = Holders::StressFrames())
					a_afterFrame = (std::max)(a_afterFrame, NewestFrame() + stress);
			lane.queue.Push(Entry{ std::move(a_object), a_afterFrame, &a_kind });
		}

		namespace
		{
			constexpr std::size_t kGatherSlice = 64;

			/** @brief Gathered objects and references, let go together by the engine lane's drain. */
			struct Gathered
			{
				std::vector<std::shared_ptr<const void>> objects;
				std::vector<RE::NiPointer<RE::NiRefObject>> references;
				~Gathered() { ReleaseOnWorker(std::move(references)); }
			};

			/** @brief References a worker found to be the last, let go by the engine lane's drain. */
			struct LastReferences
			{
				std::vector<RE::NiPointer<RE::NiRefObject>> objects;
				~LastReferences()
				{
					for (auto& object : objects)
						ReleaseEngine(object);
				}
			};

			/**
			* @brief What one drain hands the worker. Held by a bare pointer: a task the executor drops at the process's end must not let go
			* of engine objects.
			*/
			struct Handover
			{
				std::vector<std::vector<RE::NiPointer<RE::NiRefObject>>> references;
				std::vector<std::vector<std::shared_ptr<void>>> plain;
			};
			Handover* g_handover = nullptr;  // the drain's, main thread
			std::atomic<std::uint64_t> g_handed{ 0 }, g_last{ 0 };

			/** @brief On the worker. */
			void LetGoOf(Handover* a_handover)
			{
				std::shared_ptr<LastReferences> last;
				const auto push = [&] {
					if (last)
						Push(Lane::Engine, std::move(last), 0);
					last = nullptr;
				};
				std::uint64_t handed = 0, lastOnes = 0;
				for (auto& references : a_handover->references)
					for (auto& reference : references) {
						++handed;
						if (!reference || ReleaseUnlessLast(reference))
							continue;
						++lastOnes;
						if (!last)
							last = std::make_shared<LastReferences>();
						last->objects.push_back(std::move(reference));
						if (last->objects.size() >= kGatherSlice)
							push();
					}
				push();
				delete a_handover;
				g_handed.fetch_add(handed, std::memory_order_relaxed);
				g_last.fetch_add(lastOnes, std::memory_order_relaxed);
			}

			/** @brief The drain is over: the worker gets what it handed over. Main thread. */
			void SendHandover()
			{
				auto* handover = std::exchange(g_handover, nullptr);
				if (!handover)
					return;
				if (!RenderGraph::Frame::Detach(RenderGraph::Frame::Executor::Background, "CS.Snapshot.Retire references", [handover] { LetGoOf(handover); }))
					LetGoOf(handover);
			}

			/** @brief One thing that Gather or GatherKept was called with. */
			struct Loose
			{
				std::shared_ptr<const void> object;
				RE::NiPointer<RE::NiRefObject> reference;
			};

			org::async::SingleConsumerInbox<Loose>& TheLoose()
			{
				static auto* loose = new org::async::SingleConsumerInbox<Loose>();
				return *loose;
			}

			/** @brief Pushes what was gathered, in entries of at most a slice. Main thread, before the engine lane's drain. */
			void PushGathered()
			{
				std::vector<std::shared_ptr<Gathered>> slices;
				std::size_t count = 0;
				(void)TheLoose().TakeAll([&](Loose&& a_one) {
					if (count++ % kGatherSlice == 0)
						slices.push_back(std::make_shared<Gathered>());
					if (a_one.object)
						slices.back()->objects.push_back(std::move(a_one.object));
					else
						slices.back()->references.push_back(std::move(a_one.reference));
				});
				if (slices.empty())
					return;
				// Not older than the newest frame when any of them was gathered.
				const auto afterFrame = NewestFrame();
				for (auto& slice : slices)
					PushKind(Lane::Engine, std::move(slice), afterFrame, typeid(Gathered));
			}
		}

		void GatherKept(std::shared_ptr<const void> a_object)
		{
			if (a_object)
				TheLoose().Push({ .object = std::move(a_object) });
		}

		void Gather(RE::NiPointer<RE::NiRefObject>&& a_reference)
		{
			if (a_reference)
				TheLoose().Push({ .reference = std::move(a_reference) });
		}

		bool ReleaseUnlessLast(RE::NiPointer<RE::NiRefObject>& a_reference)
		{
			if (!DecrementUnlessLast(*reinterpret_cast<volatile long*>(&a_reference->_refCount)))
				return false;
			// Decremented already: the pointer is forgotten without its destructor's second decrement.
			std::construct_at(&a_reference);
			return true;
		}

		void ReleaseOnWorker(std::vector<RE::NiPointer<RE::NiRefObject>>&& a_references, std::vector<std::shared_ptr<void>>&& a_plain)
		{
			if (a_references.empty() && a_plain.empty())
				return;
			RequireMainThread("engine references handed to the worker");
			if (!g_handover)
				g_handover = new Handover;
			if (!a_references.empty())
				g_handover->references.push_back(std::move(a_references));
			if (!a_plain.empty())
				g_handover->plain.push_back(std::move(a_plain));
		}

		std::uint64_t NewestFrame()
		{
			return RenderGraph::FrameClock::BeginFrame();
		}

		void ReleaseEngine(RE::NiRefObject* a_object)
		{
			if (!a_object)
				return;
			if (a_object->GetRefCount() != 1) {
				a_object->DecRefCount();
				return;
			}
			// The last reference to a node with children would free its whole subtree at once: a detached cell's 3D is tens of ms.
			// Its children are held here and go back to the lane, so the subtree is let go a level at a time, within the budget.
			// The node's destructor clears their parent; nothing else holds them.
			if (auto* node = skyrim_cast<RE::NiNode*>(a_object); node && !node->GetChildren().empty()) {
				struct Children
				{
					std::vector<RE::NiPointer<RE::NiRefObject>> objects;
					~Children()
					{
						for (auto& object : objects)
							ReleaseEngine(object);
					}
				};
				auto children = std::make_shared<Children>();
				for (const auto& child : node->GetChildren())
					if (child)
						children->objects.emplace_back(child.get());
				Push(Lane::Engine, std::move(children), 0);
			}
			if (!StallProbe::On()) {
				a_object->DecRefCount();
				return;
			}
			const auto* kind = &typeid(*a_object);
			const auto start = StallProbe::Now();
			a_object->DecRefCount();
			auto& row = Times().engine[kind];
			++row.count;
			row.ticks += StallProbe::Now() - start;
		}

		void ReleaseEngine(RE::NiPointer<RE::NiRefObject>& a_reference)
		{
			auto* object = a_reference.get();
			std::construct_at(&a_reference);  // forgotten: its count is the one dropped here
			ReleaseEngine(object);
		}

		void RenderedSnapshot(std::shared_ptr<const FrameSnapshot>&& a_snapshot, std::uint64_t a_lastFrame)
		{
			if (!a_snapshot)
				return;
			// The render side never renders a snapshot again once it adopted a newer one, so its stream can go now.
			if (a_snapshot->ui)
				Push(Lane::Render, std::shared_ptr<const void>(a_snapshot->ui->Take()), a_lastFrame);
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
			static const std::int64_t budget = [] {
				LARGE_INTEGER frequency{};
				::QueryPerformanceFrequency(&frequency);
				return frequency.QuadPart * kEngineBudgetUs / 1'000'000;
			}();
			PushGathered();
			Drain(LaneOf(Lane::Frame), 0, StallProbe::On());
			Drain(LaneOf(Lane::Engine), loading ? 0 : budget, StallProbe::On());
			SendHandover();
			Holders::Service(Holders::Side::Game);
		}

		void DrainRender()
		{
			Drain(LaneOf(Lane::Render), 0, false);
			Holders::Service(Holders::Side::Render);
		}

		std::string TakeStatsLine()
		{
			const auto lane = [](Lane a_lane) {
				auto& state = LaneOf(a_lane);
				return fmt::format("{} retired, {} queued, at most {} waiting for the GPU, at most {} left for later drains", state.retired.exchange(0),
					state.pushed.exchange(0), state.mostWaiting.exchange(0), state.mostLeft.exchange(0));
			};
			const auto handed = g_handed.exchange(0), last = g_last.exchange(0);
			return fmt::format("[Snapshot] lifetimes: {} snapshots alive, {} engine references held; a worker let go of {}, {} more were the last; engine lane {}; frame lane {}; render lane {}",
				g_snapshots.load(), g_engineRefs.load(), handed - last, last, lane(Lane::Engine), lane(Lane::Frame), lane(Lane::Render));
		}

		LiveCount::LiveCount()
		{
			g_snapshots.fetch_add(1, std::memory_order_relaxed);
		}

		LiveCount::LiveCount(const LiveCount&)
		{
			g_snapshots.fetch_add(1, std::memory_order_relaxed);
		}

		LiveCount::~LiveCount()
		{
			g_snapshots.fetch_sub(1, std::memory_order_relaxed);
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
			object = a_other.object;
			a_other.object = nullptr;
		}
		return *this;
	}

	EngineRef::~EngineRef()
	{
		Let();
	}

	void EngineRef::Let()
	{
		if (!object)
			return;
		RequireMainThread("an engine reference let go");
		g_engineRefs.fetch_sub(1, std::memory_order_relaxed);
		Retire::ReleaseEngine(std::exchange(object, nullptr));
	}
}
