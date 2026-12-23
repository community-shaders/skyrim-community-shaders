// Other plugins' hooks on the swap chain's Present in native mode. See PluginPresents.h.

#include "RenderGraph/Native/PluginPresents.h"

#include "EnginePorts/Tripwire/ForeignDraws.h"
#include "EnginePorts/Tripwire/Tripwire.h"
#include "RenderGraph/Mode.h"
#include "RenderGraph/Native/Native.h"
#include "RenderGraph/Native/RenderThread.h"
#include "StallProbe.h"
#include "Utils/Switches.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstring>
#include <mutex>
#include <utility>

namespace RenderGraph::Engine::Native::PluginPresents
{
	namespace
	{
		constexpr std::size_t kPresentSlot = 8;  // IDXGISwapChain::Present's
		constexpr std::size_t kMaxHooks = 16;

		// A function's first bytes. A hook that patches a function changes them.
		using Head = std::array<std::uint8_t, 16>;
		Head HeadOf(std::uintptr_t a_function)
		{
			Head head;
			std::memcpy(head.data(), reinterpret_cast<const void*>(a_function), head.size());
			return head;
		}

		IDXGISwapChain* g_swapChain = nullptr;
		PresentFn g_hook = nullptr;   // CS's
		PresentFn g_below = nullptr;  // what CS's hook lies on
		std::uintptr_t g_made = 0;    // the swap chain's Present when native made it, and its start then
		Head g_unhooked{};
		bool g_hookedBelow = false;  // a plugin patched it before CS did

		// Entry i's hook leads to entry i, and entry i + 1 leads to that hook. Entry 0 is the swap chain's Present, which CS's hook has.
		std::array<std::uintptr_t, kMaxHooks + 1> g_entries{};
		std::array<Head, kMaxHooks + 1> g_heads{};
		std::array<std::atomic<std::uintptr_t>, kMaxHooks> g_hooks{};
		std::atomic<std::size_t> g_top{ 0 };  // the entry in the slot

		thread_local bool t_running = false;
		thread_local bool t_below = false;          // in the hooks below CS's
		thread_local std::uint32_t t_entered = 0;   // the hooks this thread is in, a bit each
		thread_local std::uint32_t t_presents = 0;  // real presents of this render

		// The engine's arguments, interval in the high half.
		std::atomic<std::uint64_t> g_arguments{ 0 };
		std::atomic<HRESULT> g_result{ S_OK };

		struct Counters
		{
			std::atomic<std::uint64_t> updates{ 0 }, answered{ 0 }, offThread{ 0 }, presents{ 0 }, renders{ 0 }, without{ 0 }, several{ 0 }, hookUs{ 0 }, hookMaxUs{ 0 };
		} g_counts;

		void Add(std::atomic<std::uint64_t>& a_count, std::uint64_t a_by = 1) { a_count.fetch_add(a_by, std::memory_order_relaxed); }

		bool Patched(std::size_t a_entry) { return HeadOf(g_entries[a_entry]) != g_heads[a_entry]; }

		/** @brief CS's entry a_entry in the slot, or a plugin's hook going on to it. */
		HRESULT Enter(std::size_t a_entry, IDXGISwapChain* a_swapChain, UINT a_syncInterval, UINT a_flags)
		{
			if (RenderThread::OnRenderThread())
				return g_hook(a_swapChain, a_syncInterval, a_flags);
			for (std::size_t i = a_entry; i-- > 0;) {
				const auto bit = 1u << i;
				// A hook set again leads to an entry above itself. It is passed there, or it would call itself for ever.
				if (t_entered & bit)
					continue;
				t_entered |= bit;
				const HRESULT result = reinterpret_cast<PresentFn>(g_hooks[i].load(std::memory_order_acquire))(a_swapChain, a_syncInterval, a_flags);
				t_entered &= ~bit;
				return result;
			}
			// Not CS's hook at once: a plugin may have patched the swap chain's Present after CS did.
			return reinterpret_cast<PresentFn>(g_entries[0])(a_swapChain, a_syncInterval, a_flags);
		}

		template <std::size_t Entry>
		HRESULT WINAPI EntryPoint(IDXGISwapChain* a_swapChain, UINT a_syncInterval, UINT a_flags)
		{
			return Enter(Entry, a_swapChain, a_syncInterval, a_flags);
		}

		template <std::size_t... I>
		void MakeEntries(std::index_sequence<I...>)
		{
			((g_entries[I + 1] = reinterpret_cast<std::uintptr_t>(&EntryPoint<I + 1>)), ...);
		}

		/** @brief The slot of the vtable the swap chain has now. A plugin may have given it a vtable of its own. */
		std::uintptr_t* Slot()
		{
			return *reinterpret_cast<std::uintptr_t**>(g_swapChain) + kPresentSlot;
		}

		std::uintptr_t Load(std::uintptr_t* a_slot) { return std::atomic_ref(*a_slot).load(std::memory_order_acquire); }

		/**
		 * @brief Makes a_slot writable and leaves it so. A plugin's hook changes the page's protection, writes, and changes it back. If CS
		 * did that too, one could take the write access away between the other's change and its write.
		 */
		bool MakeWritable(std::uintptr_t* a_slot)
		{
			MEMORY_BASIC_INFORMATION page{};
			if (!::VirtualQuery(a_slot, &page, sizeof(page)))
				return false;
			if (page.Protect & (PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY))
				return true;
			DWORD old = 0;
			return ::VirtualProtect(a_slot, sizeof(*a_slot), PAGE_READWRITE, &old) != FALSE;
		}

		/** @brief Puts entry a_entry into the slot in place of a_found. False when another hook got there first; the next Adopt sees it. */
		bool Put(std::uintptr_t* a_slot, std::uintptr_t a_found, std::size_t a_entry)
		{
			if (!MakeWritable(a_slot)) {
				static std::once_flag s_logged;
				std::call_once(s_logged, [] {
					logger::warn("[ORG native] the swap chain's vtable cannot be written; other plugins' Present hooks run on the render thread");
				});
				return false;
			}
			return std::atomic_ref(*a_slot).compare_exchange_strong(a_found, g_entries[a_entry], std::memory_order_acq_rel);
		}

		HMODULE ModuleOf(const void* a_code)
		{
			HMODULE module = nullptr;
			::GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, static_cast<LPCSTR>(a_code), &module);
			return module;
		}

		/**
		 * @brief Whether a_caller is in a module with a hook on Present. Another plugin's call is not a hook's: SSE Display Tweaks makes the
		 * engine's own call for it, on the thread that renders.
		 */
		bool OfHook(const void* a_caller)
		{
			const auto top = g_top.load(std::memory_order_acquire);
			if (!top || !Tripwire::ForeignDraws::IsForeign(a_caller))
				return false;
			const auto module = ModuleOf(a_caller);
			for (std::size_t i = 0; module && i < top; ++i)
				if (ModuleOf(reinterpret_cast<const void*>(g_hooks[i].load(std::memory_order_acquire))) == module)
					return true;
			return false;
		}

		/** @brief Whether any plugin hooks Present now. */
		bool Hooked()
		{
			return g_hookedBelow || Load(Slot()) != g_entries[0] || Patched(0);
		}
	}

	bool On()
	{
		static const bool s_on = !Switches::Off("CS_NATIVE_PRESENT_HOOKS");
		return s_on && Native::Active() && !RenderGraph::Mode::Lockstep();
	}

	void NoteMade(IDXGISwapChain* a_swapChain)
	{
		g_made = (*reinterpret_cast<std::uintptr_t**>(a_swapChain))[kPresentSlot];
		g_unhooked = HeadOf(g_made);
	}

	void BeforeHook(std::uintptr_t a_present)
	{
		g_hookedBelow = g_made && (a_present != g_made || HeadOf(a_present) != g_unhooked);
	}

	void Install(IDXGISwapChain* a_swapChain, std::uintptr_t a_present, PresentFn a_hook, PresentFn a_below)
	{
		if (!On())
			return;
		g_hook = a_hook;
		g_below = a_below;
		g_entries[0] = a_present;
		MakeEntries(std::make_index_sequence<kMaxHooks>());
		for (std::size_t i = 0; i < g_entries.size(); ++i)
			g_heads[i] = HeadOf(g_entries[i]);
		g_swapChain = a_swapChain;
		if (g_hookedBelow)
			logger::info("[ORG native] a plugin hooked the swap chain's Present before Community Shaders; the hook runs on the game thread");
	}

	void Adopt()
	{
		if (!g_swapChain || !On())
			return;
		auto* const slot = Slot();
		const auto found = Load(slot);
		const auto top = g_top.load(std::memory_order_relaxed);
		if (found == g_entries[top] && !Patched(top))
			return;
		// A plugin took its hook out and put back the entry it had found. The hooks above that one are gone with it.
		for (std::size_t i = 0; i < top; ++i)
			if (found == g_entries[i] && !Patched(i)) {
				g_top.store(i, std::memory_order_release);
				return;
			}
		// A plugin set its hook again. It is in the chain already.
		for (std::size_t i = 0; i < top; ++i)
			if (found == g_hooks[i].load(std::memory_order_relaxed)) {
				Put(slot, found, top);
				return;
			}
		auto entry = top;
		const auto add = [&](std::uintptr_t a_hook) { g_hooks[entry++].store(a_hook, std::memory_order_release); };
		if (entry < kMaxHooks)
			add(found);
		// An entry patched in an earlier use is a hook itself.
		while (entry < kMaxHooks && entry > top && Patched(entry))
			add(g_entries[entry]);
		if (entry == top || Patched(entry)) {
			static std::once_flag s_full;
			std::call_once(s_full, [&] {
				logger::warn("[ORG native] the swap chain's Present has more than {} hooks; {} runs on the render thread", kMaxHooks,
					Tripwire::DescribeCaller(reinterpret_cast<const void*>(found)));
			});
			return;
		}
		if (!Put(slot, found, entry))
			return;
		g_top.store(entry, std::memory_order_release);
		logger::info("[ORG native] the swap chain's Present is hooked by {}; the hook runs on the game thread at each routed update's end, and not on the render thread",
			found == g_entries[top] ? std::string("a patch of its code") : Tripwire::DescribeCaller(reinterpret_cast<const void*>(found)));
	}

	void RunAtUpdateEnd()
	{
		if (!g_swapChain || !On() || !Hooked())
			return;
		ZoneScopedN("CS.Native.PluginPresents");
		const StallProbe::SlowScope slow("game frame: plugins' Present hooks");
		static std::once_flag s_first;
		std::call_once(s_first, [] {
			logger::info("[ORG native] plugins' Present hooks run on the game thread ({}), once at each routed update's end", ::GetCurrentThreadId());
		});
		const auto arguments = g_arguments.load(std::memory_order_relaxed);
		const auto start = std::chrono::steady_clock::now();
		t_running = true;
		// As the engine calls it, so a hook set just now runs too.
		g_swapChain->Present(static_cast<UINT>(arguments >> 32), static_cast<UINT>(arguments));
		t_running = false;
		const auto us = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start).count());
		TracyPlot("CS.Native.PluginPresentsMs", static_cast<double>(us) / 1000.0);
		Add(g_counts.updates);
		Add(g_counts.hookUs, us);
		for (auto most = g_counts.hookMaxUs.load(std::memory_order_relaxed); us > most && !g_counts.hookMaxUs.compare_exchange_weak(most, us, std::memory_order_relaxed);) {}
	}

	bool Running()
	{
		return t_running;
	}

	HRESULT Continue(IDXGISwapChain* a_swapChain, UINT a_syncInterval, UINT a_flags)
	{
		if (!g_hookedBelow || t_below)
			return Answer();
		t_below = true;
		const HRESULT result = g_below(a_swapChain, a_syncInterval, a_flags);
		t_below = false;
		return result;
	}

	HRESULT Answer()
	{
		Add(g_counts.answered);
		return g_result.load(std::memory_order_relaxed);
	}

	bool PassesHooks()
	{
		return RenderThread::OnRenderThread() && On();
	}

	void NoteEntry(UINT a_syncInterval, UINT a_flags, const void* a_caller)
	{
		if (!On())
			return;
		g_arguments.store((std::uint64_t(a_syncInterval) << 32) | a_flags, std::memory_order_relaxed);
		if (RenderThread::OnRenderThread() && OfHook(a_caller))
			Add(g_counts.offThread);
	}

	void NoteResult(HRESULT a_result)
	{
		g_result.store(a_result, std::memory_order_relaxed);
	}

	void NotePresent()
	{
		Add(g_counts.presents);
		++t_presents;
	}

	void BeginRender()
	{
		t_presents = 0;
	}

	void EndRender()
	{
		Add(g_counts.renders);
		if (t_presents == 0)
			Add(g_counts.without);
		else if (t_presents > 1)
			Add(g_counts.several);
	}

	Counts Totals()
	{
		const auto read = [](const std::atomic<std::uint64_t>& a_count) { return a_count.load(std::memory_order_relaxed); };
		return { read(g_counts.updates), read(g_counts.answered), read(g_counts.offThread), read(g_counts.presents), read(g_counts.renders), read(g_counts.without),
			read(g_counts.several), read(g_counts.hookUs), read(g_counts.hookMaxUs) };
	}

	std::string TakeStatsLine()
	{
		if (!g_swapChain || !On() || !Hooked())
			return {};
		static Counts s_last;
		const auto now = Totals();
		const auto last = std::exchange(s_last, now);
		const auto updates = now.updates - last.updates, answered = now.answered - last.answered, presents = now.presents - last.presents;
		const auto per = [](std::uint64_t a_count, std::uint64_t a_of) { return a_of ? static_cast<double>(a_count) / static_cast<double>(a_of) : 0.0; };
		return fmt::format(
			"[ORG native] plugins' Present hooks: called in {} routed updates, {:.2f} ms each (at most {:.2f} since the start); their Present calls: {:.2f} an update, "
			"{:.2f} a real present; entered on the render thread {} times; {} real presents, {} renders ({} without a present, {} with several)",
			updates, per(now.hookUs - last.hookUs, updates) / 1000.0, static_cast<double>(now.hookMaxUs) / 1000.0, per(answered, updates), per(answered, presents),
			now.offThread - last.offThread, presents, now.renders - last.renders, now.without - last.without, now.several - last.several);
	}
}
