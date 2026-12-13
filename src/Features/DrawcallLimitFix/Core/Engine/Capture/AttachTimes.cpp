// The attach hooks' and the write hooks' times (AttachTimes.h).

#include "Features/DrawcallLimitFix/Core/Engine/Capture/AttachTimes.h"

#include "Features/DrawcallLimitFix/Core/Engine/Capture/SceneWriter.h"
#include "Features/DrawcallLimitFix/Core/Engine/Lifetime.h"
#include "Features/DrawcallLimitFix/Core/Engine/SceneClock.h"
#include "Features/DrawcallLimitFix/Core/Scene/FrameView/FrameView.h"
#include "RenderGraph/FrameAnchors.h"
#include "Testing/Testing.h"
#include "Utils/Switches.h"

#include <array>
#include <atomic>
#include <chrono>
#include <deque>
#include <fstream>
#include <mutex>
#include <unordered_map>

namespace DCLF::AttachTimes
{
	namespace
	{
		constexpr std::size_t kFrames = 8;
		constexpr std::array<const char*, std::tuple_size_v<Parts>> kPartNames{ "lights", "walk", "objects", "placed", "sample", "palette", "pointers", "properties", "kept", "message" };
		struct Row
		{
			std::uint64_t ns = 0, hookNs = 0, captureNs = 0, indexNs = 0, betweenNs = 0, updateNs = 0;
			Parts partNs{};
			const void* root = nullptr;
			std::uint32_t step = 0, geometries = 0, formID = 0, formType = 0;
			bool main = false, loading = false, loaded = false, again = false, used = false;
			std::string name, parent;
			std::array<std::uint32_t, kFrames> callers{};  // the game's return addresses, from the image base
		};

		std::mutex g_lock;  // the two members below
		std::deque<Row> g_rows;
		enum Seen : std::uint8_t
		{
			kLoaded,
			kAttached
		};
		std::unordered_map<const void*, Seen> g_seen;  // by a root's address: its load, then its first attach

		struct Event
		{
			std::atomic<std::uint64_t> calls{ 0 }, ns{ 0 }, mainCalls{ 0 }, mainNs{ 0 };
		};
		constexpr std::size_t kEvents = SWF_EVENT_CALL_BASE + SWF_HOOK_COUNT;
		std::array<Event, kEvents> g_events;
		constexpr std::size_t kSteps = 1u << 16;
		std::vector<std::atomic<std::uint64_t>> g_stepNs;  // the main thread's handlers by scene step

		thread_local std::uint32_t t_depth = 0;
		thread_local std::uint64_t t_start = 0;
		thread_local Row* t_attached = nullptr;        // this thread's last attach in the world
		thread_local const void* t_parent = nullptr;   // its parent, as a key
		thread_local bool t_attaching = false;         // its own handler has not returned
		thread_local std::uint64_t t_between = 0;      // the thread's handlers since then
		thread_local Row* t_updating = nullptr;        // that attach, while the engine's update of its root or its parent runs
		thread_local const void* t_updated = nullptr;  // the object of that update

		std::uint64_t NowNs()
		{
			return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
		}

		const void* UpdatedObject(const SWF_EventHeader& a_event)
		{
			return a_event.id == SWF_EVENT_CALL(SWF_HOOK_OBJECT_UPDATE) ? SceneWriter::Arg<const void*>(&a_event, 0) : nullptr;
		}

		void Begin(const SWF_EventHeader&)
		{
			if (!t_depth++)
				t_start = NowNs();
		}

		void End(const SWF_EventHeader& a_event)
		{
			// A handler inside another's is in the outer one's time.
			if (--t_depth)
				return;
			const auto ns = NowNs() - t_start;
			if (t_updating)
				t_updating->updateNs += ns;
			else if (t_attached && !std::exchange(t_attaching, false))
				t_between += ns;
			if (a_event.phase == SWF_PHASE_POST && t_updating && UpdatedObject(a_event) == t_updated)
				t_updating = nullptr;
			if (a_event.id >= kEvents)
				return;
			auto& event = g_events[a_event.id];
			event.calls.fetch_add(1, std::memory_order_relaxed);
			event.ns.fetch_add(ns, std::memory_order_relaxed);
			if (!FrameAnchors::IsMainThread())
				return;
			event.mainCalls.fetch_add(1, std::memory_order_relaxed);
			event.mainNs.fetch_add(ns, std::memory_order_relaxed);
			g_stepNs[SceneClock::Step() % kSteps].fetch_add(ns, std::memory_order_relaxed);
		}

		/**
		 * @brief The world update that follows an attach: the first on this thread of the root attached last, or in the same step of its parent,
		 * which the engine updates after it attached a cell's 3D.
		 */
		void OnObjectUpdate(const SWF_EventHeader* a_event, std::uintptr_t*, void*)
		{
			if (!t_attached)
				return;
			const auto* updated = UpdatedObject(*a_event);
			const bool sameStep = t_attached->step == SceneClock::Step();
			if (updated != t_attached->root && (updated != t_parent || !sameStep))
				return;
			t_updating = std::exchange(t_attached, nullptr);
			t_updated = updated;
			if (sameStep)
				t_updating->betweenNs = t_between;
		}

		void OnLoaded(const SWF_EventHeader* a_event, std::uintptr_t*, void*)
		{
			const std::scoped_lock lock(g_lock);
			g_seen[reinterpret_cast<const SWF_Loaded3DEvent*>(a_event)->object] = kLoaded;
		}

		std::string Clean(const char* a_text)
		{
			std::string out = a_text ? a_text : "";
			for (char& c : out)
				if (c == ',' || c == '"' || static_cast<unsigned char>(c) < ' ')
					c = '_';
			return out;
		}

		void Write()
		{
			const auto directory = ::Testing::RunDirectory();
			const std::scoped_lock lock(g_lock);
			std::ofstream rows(directory / "attach-times.csv");
			rows << "ns,step,main,loading,loaded,again,used,root,form_id,form_type,geometries,hook_ns,capture_ns,index_ns,between_hooks_ns,update_hooks_ns,";
			for (const char* name : kPartNames)
				rows << name << "_ns,";
			rows << "name,parent,callers\n";
			for (const auto& row : g_rows) {
				rows << row.ns << ',' << row.step << ',' << row.main << ',' << row.loading << ',' << row.loaded << ',' << row.again << ',' << row.used << ',' << row.root << ',' << std::hex << row.formID
				     << std::dec << ',' << row.formType << ',' << row.geometries << ',' << row.hookNs << ',' << row.captureNs << ',' << row.indexNs << ',' << row.betweenNs << ',' << row.updateNs << ',';
				for (const auto ns : row.partNs)
					rows << ns << ',';
				rows << row.name << ',' << row.parent << ',' << std::hex;
				for (const auto caller : row.callers)
					if (caller)
						rows << caller << ' ';
				rows << std::dec << '\n';
			}
			std::ofstream events(directory / "hook-times.csv");
			events << "event,calls,ns,main_calls,main_ns\n";
			for (std::size_t id = 0; id < kEvents; ++id)
				if (const auto& event = g_events[id]; event.calls.load())
					events << SceneWriter::EventName(static_cast<std::uint32_t>(id)) << ',' << event.calls.load() << ',' << event.ns.load() << ',' << event.mainCalls.load() << ','
					       << event.mainNs.load() << '\n';
			std::ofstream steps(directory / "hook-steps.csv");
			steps << "step,main_ns\n";
			for (std::size_t step = 0; step < kSteps; ++step)
				if (const auto ns = g_stepNs[step].load())
					steps << step << ',' << ns << '\n';
			logger::info("[DCLF] attach times: {} attaches written", g_rows.size());
		}
	}

	void Init()
	{
		if (!Switches::On("CS_DCLF_ATTACH_TIMES"))
			return;
		g_stepNs = std::vector<std::atomic<std::uint64_t>>(kSteps);
		SceneWriter::ObserveHandlers({ &Begin, &End });
		Detail::on = true;
	}

	void Install()
	{
		if (!On())
			return;
		SceneWriter::FollowCall(SWF_HOOK_OBJECT_UPDATE, &OnObjectUpdate, SWF_PHASE_PRE);
		SceneWriter::Follow(SWF_EVENT_3D_LOADED, &OnLoaded);
		::Testing::RegisterExitReport(&Write);
		logger::info("[DCLF] attach times: every attach and every handler is timed");
	}

	std::uint64_t Scope::Now() { return NowNs(); }

	void Scope::End()
	{
		const auto end = NowNs();
		if (!inWorld)
			return;
		Row row;
		row.ns = end;
		row.hookNs = end - start;
		row.captureNs = capturedAt - start;
		row.indexNs = indexNs;
		for (std::size_t part = 0; part < parts.size(); ++part)
			row.partNs[part] = indexTicks ? static_cast<std::uint64_t>(static_cast<double>(parts[part]) * static_cast<double>(indexNs) / static_cast<double>(indexTicks)) : 0;
		row.root = child;
		row.step = SceneClock::Step();
		row.geometries = geometries;
		row.used = used;
		row.main = FrameAnchors::IsMainThread();
		row.loading = Scene::FrameView::LoadingMenuOpen();
		if (const auto* owner = Engine::Lifetime::ReferenceAtHook(*child)) {
			row.formID = owner->GetFormID();
			row.formType = static_cast<std::uint32_t>(owner->GetFormType());
		}
		row.name = Clean(child->name.c_str());
		row.parent = Clean(parent ? parent->name.c_str() : "");
		std::array<void*, 62> stack{};
		const auto count = ::RtlCaptureStackBackTrace(1, static_cast<DWORD>(stack.size()), stack.data(), nullptr);
		const auto text = REL::Module::get().segment(REL::Segment::textx);
		for (std::size_t i = 0, kept = 0; i < count && kept < kFrames; ++i)
			if (const auto at = reinterpret_cast<std::uintptr_t>(stack[i]); at >= text.address() && at < text.address() + text.size())
				row.callers[kept++] = static_cast<std::uint32_t>(at - REL::Module::get().base());
		const std::scoped_lock lock(g_lock);
		const auto [seen, fresh] = g_seen.try_emplace(child, kAttached);
		row.loaded = !fresh && seen->second == kLoaded;
		row.again = !fresh && seen->second == kAttached;
		seen->second = kAttached;
		t_attached = &g_rows.emplace_back(std::move(row));
		t_attaching = true;
		t_between = 0;
		t_parent = child->parent;
	}
}
