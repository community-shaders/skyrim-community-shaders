#include "EnginePorts/Tripwire/GuestDevice.h"
#include "Snapshot/Holders.h"
#include "EnginePorts/Tripwire/TripwireHandles.h"
#include "EnginePorts/Tripwire/TripwireInternal.h"
#include "EnginePorts/Buffers/EngineBuffers.h"
#include "Snapshot/EngineReads.h"

#include <d3d11_4.h>
#include <dxgi1_6.h>

#include "Globals.h"
#include "RenderGraph/Native/Native.h"
#include "EnginePorts/Pipeline/StateConversion.h"
#include "RenderGraph/Fatal.h"
#include "Utils/Switches.h"
#include "Utils/D3D.h"

#include "RenderGraph/Frame/BoundaryCheck.h"
#include "RenderGraph/Frame/FrameDriver.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/RenderGraphRuntime.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <unordered_set>

namespace RenderGraph::Engine::Tripwire
{
	namespace
	{
		constexpr std::size_t kKinds = static_cast<std::size_t>(Kind::Count);

		bool LogRequested()
		{
			static const bool requested = Switches::On("CS_ORG_TRIPWIRE_LOG");
			return requested;
		}

		// Watch every method of guest resources, views, shaders, states and queries. Device, context and swap chain are the hot path and keep theirs.
		bool WatchAllRequested()
		{
			static const bool requested = Switches::On("CS_ORG_TRIPWIRE_WATCH_ALL");
			return requested;
		}

		HMODULE ModuleAt(const void* a_address)
		{
			HMODULE module = nullptr;
			if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, static_cast<LPCWSTR>(a_address), &module))
				return nullptr;
			return module;
		}

		/** @brief The address range of CS's own image, where every handle class's vtable lives. */
		struct ImageRange
		{
			std::uintptr_t begin = 0;
			std::uintptr_t end = 0;
		};

		const ImageRange& OwnImage()
		{
			static const ImageRange range = [] {
				ImageRange out;
				const HMODULE module = ModuleAt(reinterpret_cast<const void*>(&OwnImage));
				if (!module)
					return out;
				const auto base = reinterpret_cast<std::uintptr_t>(module);
				const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
				const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
				out.begin = base;
				out.end = base + nt->OptionalHeader.SizeOfImage;
				return out;
			}();
			return range;
		}

		const ImageRange& GameImage()
		{
			static const ImageRange range = [] {
				ImageRange out;
				const auto base = REL::Module::get().base();
				if (!base)
					return out;
				const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
				const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
				out.begin = base;
				out.end = base + nt->OptionalHeader.SizeOfImage;
				return out;
			}();
			return range;
		}

		std::string ModuleName(HMODULE a_module)
		{
			wchar_t path[MAX_PATH]{};
			const DWORD length = GetModuleFileNameW(a_module, path, MAX_PATH);
			if (!length)
				return "?";
			std::wstring_view file(path, length);
			if (const auto slash = file.find_last_of(L"\\/"); slash != std::wstring_view::npos)
				file.remove_prefix(slash + 1);
			return stl::utf16_to_utf8(file).value_or("?");
		}

		// The nearest Address Library ID at or before the offset, within the engine's longest function.
		bool GameId(std::uint64_t a_offset, std::uint64_t& a_id, std::uint64_t& a_within)
		{
			constexpr std::uint64_t kLongestFunction = 0x4000;
			static const REL::Offset2ID table;
			auto after = std::upper_bound(table.begin(), table.end(), a_offset, [](std::uint64_t a_value, const auto& a_entry) { return a_value < a_entry.offset; });
			if (after == table.begin())
				return false;
			--after;
			if (a_offset - after->offset >= kLongestFunction)
				return false;
			a_id = after->id;
			a_within = a_offset - after->offset;
			return true;
		}

		struct SiteKey
		{
			void* caller;
			std::uint16_t slot;
			Kind kind;
			bool operator==(const SiteKey&) const = default;
		};
		struct SiteKeyHash
		{
			std::size_t operator()(const SiteKey& a_key) const noexcept
			{
				return std::hash<void*>{}(a_key.caller) ^ (static_cast<std::size_t>(a_key.slot) << 40) ^ (static_cast<std::size_t>(a_key.kind) << 56);
			}
		};
		struct Site
		{
			const char* method = nullptr;
			std::string where;
			std::uint64_t calls = 0;
			std::uint64_t reported = 0;  // calls at the last report
			bool forwarded = false;
		};

		struct Sites
		{
			std::mutex lock;
			std::unordered_map<SiteKey, Site, SiteKeyHash> sites;
			std::uint64_t calls = 0;
			std::uint64_t reportedCalls = 0;
			std::atomic<bool> selfTest{ false };
		};
		Sites& GetSites()
		{
			static Sites sites;
			return sites;
		}

		struct Classes
		{
			std::array<std::atomic<const void*>, kKinds> vtables{};
			std::array<std::atomic<HandleCore* (*)(void*)>, kKinds> cores{};
		};

		/** @brief The handles KeepEngineObject was given. They are never freed, so an address here is always that handle. */
		struct EngineObjects
		{
			struct Entry
			{
				std::atomic<const void*> object{ nullptr };
				HandleCore* core = nullptr;  // written before object
			};
			std::array<Entry, 8> entries;
			std::mutex lock;  // writers only
		};
		EngineObjects& GetEngineObjects()
		{
			static EngineObjects objects;
			return objects;
		}

		Classes& GetClasses()
		{
			static Classes classes;
			return classes;
		}

		/** @brief Each handle class's vtable as CS made it, copied at its first registration. */
		struct Pristine
		{
			std::array<std::array<const void*, kMaxMethodSlots>, kKinds> slots{};
			std::array<std::size_t, kKinds> counts{};
			std::array<std::atomic<std::uint8_t>, kKinds> state{};  // 0 none, 1 copying, 2 ready
			std::array<std::array<std::atomic<bool>, kMaxMethodSlots>, kKinds> logged{};
		};
		Pristine& GetPristine()
		{
			static Pristine pristine;
			return pristine;
		}

		bool Readable(const void* a_address, std::size_t a_bytes)
		{
			MEMORY_BASIC_INFORMATION info{};
			if (!a_address || !::VirtualQuery(a_address, &info, sizeof(info)) || info.State != MEM_COMMIT || (info.Protect & (PAGE_NOACCESS | PAGE_GUARD)))
				return false;
			const auto end = reinterpret_cast<std::uintptr_t>(info.BaseAddress) + info.RegionSize;
			return end - reinterpret_cast<std::uintptr_t>(a_address) >= a_bytes;
		}

		/** @brief The target of the jump a_code starts with (jmp rel32, jmp [rip+disp32], mov rax, imm64; jmp rax), or null. */
		const void* JumpTarget(const void* a_code)
		{
			const auto* code = static_cast<const std::uint8_t*>(a_code);
			if (code[0] == 0xE9)
				return code + 5 + *reinterpret_cast<const std::int32_t*>(code + 1);
			if (code[0] == 0xFF && code[1] == 0x25)
				return *reinterpret_cast<const void* const*>(code + 6 + *reinterpret_cast<const std::int32_t*>(code + 2));
			if (code[0] == 0x48 && code[1] == 0xB8 && code[10] == 0xFF && code[11] == 0xE0)
				return *reinterpret_cast<const void* const*>(code + 2);
			return nullptr;
		}

		/** @brief The start of the function containing a_address, from its unwind data (chained entries followed), or 0. */
		std::uintptr_t FunctionStart(const void* a_address)
		{
			DWORD64 base = 0;
			const auto* function = ::RtlLookupFunctionEntry(reinterpret_cast<DWORD64>(a_address), &base, nullptr);
			for (int i = 0; function && i < 32; ++i) {
				// An odd UnwindData points at another entry instead of unwind info.
				if (function->UnwindData & 1) {
					function = reinterpret_cast<const RUNTIME_FUNCTION*>(base + (function->UnwindData & ~1u));
					continue;
				}
				const auto* info = reinterpret_cast<const std::uint8_t*>(base + function->UnwindData);
				constexpr std::uint8_t kChainInfo = 0x4;  // UNW_FLAG_CHAININFO
				if (!((info[0] >> 3) & kChainInfo))
					break;
				const std::uint32_t codes = (info[2] + 1u) & ~1u;
				function = reinterpret_cast<const RUNTIME_FUNCTION*>(info + 4 + codes * 2);
			}
			return function ? static_cast<std::uintptr_t>(base + function->BeginAddress) : 0;
		}

		/** @brief a_code past jump stubs without unwind data (a hook library's trampoline into the hook's function). */
		const void* PastStubs(const void* a_code)
		{
			for (int i = 0; i < 4 && a_code && !FunctionStart(a_code); ++i) {
				const void* next = JumpTarget(a_code);
				if (!next)
					break;
				a_code = next;
			}
			return a_code;
		}

		/**
		 * @brief Where other plugins' patches of the device's and the context's slots lead, worked out from one state of both
		 * vtables and of the heads of CS's methods there (ThroughPatches). Immutable once published.
		 */
		struct PatchMap
		{
			struct Table
			{
				const void* const* table = nullptr;  // null while the kind has no pristine copy
				std::size_t count = 0;
				std::array<const void*, kMaxMethodSlots> entries{};
				std::array<std::array<std::uint64_t, 2>, kMaxMethodSlots> heads{};  // first 16 bytes of CS's method in each slot
			};
			struct Hook
			{
				std::uintptr_t function = 0;  // start of the function the patch leads to
				const void* address = nullptr;
				Kind kind{};
				std::uint16_t slot = 0;
			};
			std::array<Table, 2> tables;
			std::vector<Hook> hooks;

			bool SameState(const PatchMap& a_other) const
			{
				for (std::size_t i = 0; i < tables.size(); ++i) {
					const auto& a = tables[i];
					const auto& b = a_other.tables[i];
					if (a.table != b.table || a.count != b.count || !std::equal(a.entries.begin(), a.entries.begin() + a.count, b.entries.begin()) ||
						!std::equal(a.heads.begin(), a.heads.begin() + a.count, b.heads.begin()))
						return false;
				}
				return true;
			}
		};

		constexpr std::array<Kind, 2> kPatchedKinds{ Kind::Device, Kind::DeviceContext };

		std::array<std::uint64_t, 2> CodeHead(const void* a_code)
		{
			std::array<std::uint64_t, 2> head;
			std::memcpy(head.data(), a_code, sizeof(head));
			return head;
		}

		/** @brief The vtable a_kind's handles use, once its pristine copy is ready, else null. */
		const void* const* PatchedTable(std::size_t a_index)
		{
			if (GetPristine().state[a_index].load(std::memory_order_acquire) != 2)
				return nullptr;
			return static_cast<const void* const*>(GetClasses().vtables[a_index].load(std::memory_order_acquire));
		}

		/** @brief Whether both vtables and CS's method heads are as a_map saw them. */
		bool Current(const PatchMap& a_map)
		{
			const auto& pristine = GetPristine();
			for (std::size_t i = 0; i < kPatchedKinds.size(); ++i) {
				const auto index = static_cast<std::size_t>(kPatchedKinds[i]);
				const auto& seen = a_map.tables[i];
				const auto* const table = PatchedTable(index);
				if (table != seen.table)
					return false;
				for (std::size_t slot = 0; slot < seen.count; ++slot) {
					if (table[slot] != seen.entries[slot] || CodeHead(pristine.slots[index][slot]) != seen.heads[slot])
						return false;
				}
			}
			return true;
		}

		struct PatchMaps
		{
			std::atomic<const PatchMap*> current{ nullptr };
			std::mutex lock;                                    // guards seen; taken only when a slot changed
			std::vector<std::unique_ptr<const PatchMap>> seen;  // never freed, since readers hold no reference
		};
		PatchMaps& GetPatchMaps()
		{
			static auto* maps = new PatchMaps;
			return *maps;
		}

		/** @brief The map of the current state, made when a slot changed (or at the first call). */
		const PatchMap* CurrentPatchMap()
		{
			auto& maps = GetPatchMaps();
			if (const auto* map = maps.current.load(std::memory_order_acquire); map && Current(*map))
				return map;
			auto made = std::make_unique<PatchMap>();
			const auto& pristine = GetPristine();
			for (std::size_t i = 0; i < kPatchedKinds.size(); ++i) {
				const auto kind = kPatchedKinds[i];
				const auto index = static_cast<std::size_t>(kind);
				auto& seen = made->tables[i];
				seen.table = PatchedTable(index);
				if (!seen.table)
					continue;
				seen.count = pristine.counts[index];
				for (std::size_t slot = 0; slot < seen.count; ++slot) {
					const void* const own = pristine.slots[index][slot];
					seen.entries[slot] = seen.table[slot];
					seen.heads[slot] = CodeHead(own);
					// A patched slot, else an inline detour on CS's own method.
					const void* hook = seen.entries[slot] != own ? seen.entries[slot] : JumpTarget(own);
					if (!hook)
						continue;
					hook = PastStubs(hook);
					if (IsOwnCode(hook))
						continue;
					if (const auto function = FunctionStart(hook))
						made->hooks.push_back({ function, hook, kind, static_cast<std::uint16_t>(slot) });
				}
			}
			std::lock_guard guard(maps.lock);
			const PatchMap* map = nullptr;
			for (const auto& old : maps.seen) {
				if (old->SameState(*made)) {
					map = old.get();
					break;
				}
			}
			if (!map) {
				map = maps.seen.emplace_back(std::move(made)).get();
				std::string hooks;
				for (const auto& hook : map->hooks)
					hooks += fmt::format("; {} slot {} leads to {}", InterfaceName(hook.kind), hook.slot, DescribeCaller(hook.address));
				logger::info("[ORG] tripwire: handle slot state {}: {} patched by other plugins{}", maps.seen.size(), map->hooks.size(), hooks);
			}
			maps.current.store(map, std::memory_order_release);
			return map;
		}

		/** @brief One return address's verdict under one patch map: the hook its function is, and where it sat on the stack. */
		struct CallerVerdict
		{
			const void* caller = nullptr;
			const PatchMap* map = nullptr;
			std::int32_t hook = -1;   // index into map->hooks, or -1
			std::uint32_t depth = 0;  // frames that reached a_caller's patch caller at the last stack walk, or 0
		};
		thread_local std::array<CallerVerdict, 64> t_verdicts{};

		struct Retired
		{
			std::mutex lock;
			std::vector<std::shared_ptr<const void>> owners;
		};
		// Never destroyed, since a guest object's tag can die after static destruction began.
		Retired& GetRetired()
		{
			static auto* retired = new Retired;
			return *retired;
		}

		[[maybe_unused]] const bool g_tripwireHolders = ::Snapshot::Holders::Register({ .name = "Tripwire.Retired", .bound = ::Snapshot::Holders::Bound::Frame,
			.side = ::Snapshot::Holders::Side::Any,
			.count = [] {
				auto& retired = GetRetired();
				std::scoped_lock lock(retired.lock);
				return ::Snapshot::Holders::Count{ .items = retired.owners.size() };
			},
			.holds = "a tripwire handle's ORG resource, released by its last D3D11 reference and waiting for ServiceRetired" });

		void Retire(std::shared_ptr<org::Resource> a_graph, std::shared_ptr<const void> a_owner, std::shared_ptr<org::RangeItem> a_geometry)
		{
			if (!a_graph && !a_owner && !a_geometry)
				return;
			auto& retired = GetRetired();
			std::lock_guard guard(retired.lock);
			if (a_graph)
				retired.owners.push_back(std::move(a_graph));
			if (a_owner)
				retired.owners.push_back(std::move(a_owner));
			if (a_geometry)
				retired.owners.push_back(std::move(a_geometry));
		}

		/** @brief Queues one object for ServiceRetired. Any thread. */
		void RetireObject(std::shared_ptr<const void> a_object)
		{
			if (!a_object)
				return;
			auto& retired = GetRetired();
			std::lock_guard guard(retired.lock);
			retired.owners.push_back(std::move(a_object));
		}

		// Private-data slot and IID of the tag AttachGraphResource puts on an object.
		constexpr GUID kGraphTagGuid = { 0x6b4c2a7e, 0x3d51, 0x4f0b, { 0x9e, 0x27, 0x8a, 0x1c, 0x5d, 0x0f, 0x3b, 0x64 } };

		/** @brief Holds an ORG resource or geometry object and its owner for as long as the D3D11 object that keeps it lives. */
		class GraphTag final : public IUnknown
		{
		public:
			GraphTag(std::shared_ptr<org::Resource> a_graph, std::shared_ptr<const void> a_owner, std::shared_ptr<org::RangeItem> a_geometry) :
				graph(std::move(a_graph)), owner(std::move(a_owner)), geometry(std::move(a_geometry)) {}
			GraphTag(const GraphTag&) = delete;
			GraphTag& operator=(const GraphTag&) = delete;
			// Can run on any thread. The GPU free waits for ServiceRetired.
			~GraphTag() { Retire(std::move(graph), std::move(owner), std::move(geometry)); }

			HRESULT STDMETHODCALLTYPE QueryInterface(REFIID a_riid, void** a_out) override
			{
				if (!a_out)
					return E_POINTER;
				if (a_riid == __uuidof(IUnknown) || a_riid == kGraphTagGuid) {
					AddRef();
					*a_out = static_cast<IUnknown*>(this);
					return S_OK;
				}
				*a_out = nullptr;
				return E_NOINTERFACE;
			}
			ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
			ULONG STDMETHODCALLTYPE Release() override
			{
				const ULONG left = --refs;
				if (left == 0)
					delete this;
				return left;
			}

			const std::shared_ptr<org::Resource>& Graph() const { return graph; }
			const std::shared_ptr<org::RangeItem>& Geometry() const { return geometry; }

		private:
			std::atomic<ULONG> refs{ 1 };
			std::shared_ptr<org::Resource> graph;
			std::shared_ptr<const void> owner;
			std::shared_ptr<org::RangeItem> geometry;
		};

		winrt::com_ptr<ID3D11DeviceChild> AsDeviceChild(const void* a_object)
		{
			winrt::com_ptr<ID3D11DeviceChild> child;
			if (a_object)
				(void)static_cast<IUnknown*>(const_cast<void*>(a_object))->QueryInterface(__uuidof(ID3D11DeviceChild), child.put_void());
			return child;
		}

		/** @brief Interfaces the real object refuses too, so refusing them is no tripwire. */
		bool IsOtherObjectIid(REFIID a_riid)
		{
			static const IID kIids[] = { __uuidof(ID3D11Resource), __uuidof(ID3D11View), __uuidof(ID3D11Asynchronous), __uuidof(ID3D11Texture1D),
				__uuidof(ID3D11Texture2D), __uuidof(ID3D11Texture3D), __uuidof(ID3D11Buffer), __uuidof(ID3D11ShaderResourceView),
				__uuidof(ID3D11RenderTargetView), __uuidof(ID3D11DepthStencilView), __uuidof(ID3D11UnorderedAccessView), __uuidof(ID3D11VertexShader),
				__uuidof(ID3D11PixelShader), __uuidof(ID3D11ComputeShader), __uuidof(ID3D11GeometryShader), __uuidof(ID3D11HullShader),
				__uuidof(ID3D11DomainShader), __uuidof(ID3D11InputLayout), __uuidof(ID3D11BlendState), __uuidof(ID3D11DepthStencilState),
				__uuidof(ID3D11RasterizerState), __uuidof(ID3D11SamplerState), __uuidof(ID3D11Query), __uuidof(ID3D11Predicate),
				__uuidof(ID3D11Counter) };
			return std::find(std::begin(kIids), std::end(kIids), a_riid) != std::end(kIids);
		}

		std::string IidText(REFIID a_iid)
		{
			return fmt::format("{{{:08X}-{:04X}-{:04X}-{:02X}{:02X}-{:02X}{:02X}{:02X}{:02X}{:02X}{:02X}}}", a_iid.Data1, a_iid.Data2, a_iid.Data3, a_iid.Data4[0],
				a_iid.Data4[1], a_iid.Data4[2], a_iid.Data4[3], a_iid.Data4[4], a_iid.Data4[5], a_iid.Data4[6], a_iid.Data4[7]);
		}

		// Periodic reports list only new or recalled sites so long tours stay short. The exit report lists all.
		void ReportLocked(Sites& a_sites, std::string_view a_reason, bool a_full)
		{
			struct Totals
			{
				std::uint64_t sites = 0, calls = 0, failedSites = 0;
				std::vector<const std::pair<const SiteKey, Site>*> entries;
			};
			std::array<Totals, kKinds> perKind{};
			std::size_t changed = 0;
			for (const auto& entry : a_sites.sites) {
				auto& totals = perKind[static_cast<std::size_t>(entry.first.kind)];
				++totals.sites;
				totals.calls += entry.second.calls;
				totals.failedSites += entry.second.forwarded ? 0 : 1;
				const bool active = entry.second.calls != entry.second.reported;
				changed += active ? 1 : 0;
				if (a_full || active)
					totals.entries.push_back(&entry);
			}
			logger::info("[ORG] tripwire report ({}): {} call sites, {} calls, {} sites new or called since the last report{}", a_reason,
				a_sites.sites.size(), a_sites.calls, changed, a_full ? "" : " (only those are listed)");
			for (std::size_t kind = 0; kind < kKinds; ++kind) {
				auto& totals = perKind[kind];
				if (!totals.sites)
					continue;
				logger::info("[ORG] tripwire   {}: {} sites ({} failed, {} forwarded), {} calls", InterfaceName(static_cast<Kind>(kind)), totals.sites,
					totals.failedSites, totals.sites - totals.failedSites, totals.calls);
				std::sort(totals.entries.begin(), totals.entries.end(), [](const auto* a_left, const auto* a_right) { return a_left->second.calls > a_right->second.calls; });
				for (const auto* entry : totals.entries) {
					const auto& site = entry->second;
					logger::info("[ORG] tripwire     {} x{}{} from {}, {}", site.method, site.calls,
						site.reported == 0 ? std::string(" (new)") : fmt::format(" (+{})", site.calls - site.reported), site.where,
						site.forwarded ? "forwarded" : "failed");
				}
			}
			for (auto& entry : a_sites.sites)
				entry.second.reported = entry.second.calls;
			a_sites.reportedCalls = a_sites.calls;
		}

		struct Reporter
		{
			std::mutex lock;
			std::condition_variable_any wake;
			std::jthread thread;
		};

		Reporter& GetReporter()
		{
			static Reporter s_reporter;
			return s_reporter;
		}

		void ReportLoop(std::stop_token a_stop, std::chrono::seconds a_interval)
		{
			SetThreadDescription(GetCurrentThread(), L"CS tripwire report");
			auto& reporter = GetReporter();
			for (;;) {
				{
					std::unique_lock wait(reporter.lock);
					if (reporter.wake.wait_for(wait, a_stop, a_interval, [] { return false; }) || a_stop.stop_requested())
						return;
				}
				auto& sites = GetSites();
				std::lock_guard guard(sites.lock);
				if (sites.calls != sites.reportedCalls)
					ReportLocked(sites, "periodic", false);
			}
		}
	}

	const char* InterfaceName(Kind a_kind)
	{
		switch (a_kind) {
		case Kind::Texture1D:
			return "ID3D11Texture1D";
		case Kind::Texture2D:
			return "ID3D11Texture2D";
		case Kind::Texture3D:
			return "ID3D11Texture3D";
		case Kind::Buffer:
			return "ID3D11Buffer";
		case Kind::ShaderResourceView:
			return "ID3D11ShaderResourceView";
		case Kind::RenderTargetView:
			return "ID3D11RenderTargetView";
		case Kind::DepthStencilView:
			return "ID3D11DepthStencilView";
		case Kind::UnorderedAccessView:
			return "ID3D11UnorderedAccessView";
		case Kind::VertexShader:
			return "ID3D11VertexShader";
		case Kind::PixelShader:
			return "ID3D11PixelShader";
		case Kind::ComputeShader:
			return "ID3D11ComputeShader";
		case Kind::InputLayout:
			return "ID3D11InputLayout";
		case Kind::BlendState:
			return "ID3D11BlendState";
		case Kind::DepthStencilState:
			return "ID3D11DepthStencilState";
		case Kind::RasterizerState:
			return "ID3D11RasterizerState";
		case Kind::SamplerState:
			return "ID3D11SamplerState";
		case Kind::Query:
			return "ID3D11Query";
		case Kind::DeviceContext:
			return "ID3D11DeviceContext";
		case Kind::Device:
			return "ID3D11Device";
		case Kind::SwapChain:
			return "IDXGISwapChain";
		default:
			return "?";
		}
	}

	std::span<const char* const> SlotNames(Kind a_kind)
	{
		switch (a_kind) {
		case Kind::Texture1D:
			return ID3D11Texture1DTrips::kSlotNames;
		case Kind::Texture2D:
			return ID3D11Texture2DTrips::kSlotNames;
		case Kind::Texture3D:
			return ID3D11Texture3DTrips::kSlotNames;
		case Kind::Buffer:
			return ID3D11BufferTrips::kSlotNames;
		case Kind::ShaderResourceView:
			return ID3D11ShaderResourceViewTrips::kSlotNames;
		case Kind::RenderTargetView:
			return ID3D11RenderTargetViewTrips::kSlotNames;
		case Kind::DepthStencilView:
			return ID3D11DepthStencilViewTrips::kSlotNames;
		case Kind::UnorderedAccessView:
			return ID3D11UnorderedAccessViewTrips::kSlotNames;
		case Kind::VertexShader:
			return ID3D11VertexShaderTrips::kSlotNames;
		case Kind::PixelShader:
			return ID3D11PixelShaderTrips::kSlotNames;
		case Kind::ComputeShader:
			return ID3D11ComputeShaderTrips::kSlotNames;
		case Kind::InputLayout:
			return ID3D11InputLayoutTrips::kSlotNames;
		case Kind::BlendState:
			return ID3D11BlendStateTrips::kSlotNames;
		case Kind::DepthStencilState:
			return ID3D11DepthStencilStateTrips::kSlotNames;
		case Kind::RasterizerState:
			return ID3D11RasterizerStateTrips::kSlotNames;
		case Kind::SamplerState:
			return ID3D11SamplerStateTrips::kSlotNames;
		case Kind::Query:
			return ID3D11QueryTrips::kSlotNames;
		case Kind::DeviceContext:
			return ID3D11DeviceContextTrips::kSlotNames;
		case Kind::Device:
			return ID3D11DeviceTrips::kSlotNames;
		case Kind::SwapChain:
			return IDXGISwapChainTrips::kSlotNames;
		default:
			return {};
		}
	}


	namespace Detail
	{
		std::atomic<ContextObserver> contextObserver{ nullptr };
		std::atomic<const NativeServices*> nativeServices{ nullptr };
		std::atomic<const MapHooks*> mapHooks{ nullptr };
		std::atomic<GuestCopyHook> guestCopyHook{ nullptr };
	}

	void SetGuestCopyHook(GuestCopyHook a_hook)
	{
		Detail::guestCopyHook.store(a_hook, std::memory_order_release);
	}

	void SetContextObserver(ContextObserver a_observer)
	{
		Detail::contextObserver.store(a_observer, std::memory_order_release);
	}

	void SetMapHooks(const MapHooks& a_hooks)
	{
		// Kept for the process, since the context reads it without a lock.
		static const MapHooks hooks = a_hooks;
		Detail::mapHooks.store(&hooks, std::memory_order_release);
	}

	void SetNativeServices(const NativeServices& a_services)
	{
		// Kept for the process, since handles read it from any thread without a lock.
		static NativeServices s_services;
		if (Detail::nativeServices.load(std::memory_order_acquire))
			return;
		s_services = a_services;
		Detail::nativeServices.store(&s_services, std::memory_order_release);
	}

	namespace
	{
		bool NativeServicesInstalled()
		{
			return Detail::nativeServices.load(std::memory_order_acquire) != nullptr;
		}
	}

	bool IsOwnCode(const void* a_address)
	{
		const auto& image = OwnImage();
		const auto address = reinterpret_cast<std::uintptr_t>(a_address);
		return address >= image.begin && address < image.end;
	}

	bool IsGameCode(const void* a_address)
	{
		const auto& image = GameImage();
		const auto address = reinterpret_cast<std::uintptr_t>(a_address);
		return address >= image.begin && address < image.end;
	}

	bool GameFunction(const void* a_address, std::uint64_t& a_id, std::uint64_t& a_within)
	{
		if (!IsGameCode(a_address))
			return false;
		return GameId(reinterpret_cast<std::uintptr_t>(a_address) - GameImage().begin, a_id, a_within);
	}

	std::string DescribeCaller(const void* a_address)
	{
		const HMODULE module = ModuleAt(a_address);
		if (!module)
			return fmt::format("{:#x} (no module)", reinterpret_cast<std::uintptr_t>(a_address));
		const auto offset = reinterpret_cast<std::uintptr_t>(a_address) - reinterpret_cast<std::uintptr_t>(module);
		const auto name = ModuleName(module);
		if (reinterpret_cast<std::uintptr_t>(module) == REL::Module::get().base()) {
			std::uint64_t id = 0, within = 0;
			if (GameId(offset, id, within))
				return fmt::format("{}+{:#x} (ID {}+{:#x})", name, offset, id, within);
			return fmt::format("{}+{:#x} (no Address Library ID)", name, offset);
		}
		static const HMODULE self = ModuleAt(reinterpret_cast<const void*>(&DescribeCaller));
		if (module != self)
			return fmt::format("{}+{:#x} (another plugin calls D3D11: see org-extension-api-notes.md)", name, offset);
		return fmt::format("{}+{:#x}", name, offset);
	}

	std::string DescribeCode(const void* a_address)
	{
		if (!a_address)
			return "null";
		const void* const code = Readable(a_address, 16) ? PastStubs(a_address) : a_address;
		const HMODULE module = ModuleAt(code);
		if (!module)
			return fmt::format("{} (no module)", fmt::ptr(code));
		return fmt::format("{}+{:#x}", ModuleName(module), reinterpret_cast<std::uintptr_t>(code) - reinterpret_cast<std::uintptr_t>(module));
	}

	std::string DescribeObject(const void* a_object, Kind a_expected)
	{
		if (!a_object)
			return "null";
		if (!Readable(a_object, sizeof(void*)))
			return fmt::format("{} (unreadable)", fmt::ptr(a_object));
		const auto* const table = *static_cast<const void* const* const*>(a_object);
		const auto index = static_cast<std::size_t>(a_expected);
		const auto& pristine = GetPristine();
		// Another object may implement only the base interface, so only its slots are read.
		const std::size_t base = a_expected == Kind::Device ? 43 : a_expected == Kind::DeviceContext ? 115 :
		                                                       a_expected == Kind::SwapChain         ? 18 :
		                                                                                               3;
		const std::size_t count = pristine.state[index].load(std::memory_order_acquire) == 2 ? (std::min)(pristine.counts[index], base) : 0;
		if (!Readable(table, (std::max)(count, std::size_t{ 3 }) * sizeof(void*)))
			return fmt::format("{} (its vtable {} is unreadable)", fmt::ptr(a_object), fmt::ptr(table));

		const auto names = SlotNames(a_expected);
		std::size_t own = 0;
		std::string others;
		for (std::size_t slot = 0; slot < count; ++slot) {
			const void* const method = pristine.slots[index][slot];
			const void* target = table[slot];
			// An inline detour leaves the slot as it was and changes the method's code.
			if (target == method) {
				++own;
				target = JumpTarget(method);
				if (!target)
					continue;
				target = PastStubs(target);
				if (IsOwnCode(target))
					continue;
			}
			others += fmt::format("{}{} -> {}", others.empty() ? "" : ", ", slot < names.size() ? names[slot] : "?", DescribeCode(target));
		}

		if (IsHandle(a_object)) {
			const auto info = Describe(a_object);
			return fmt::format("{} (CS's {} handle \"{}\"; methods other plugins patched: {})", fmt::ptr(a_object), InterfaceName(info.kind), info.name,
				others.empty() ? "none" : others);
		}
		const HMODULE owner = ModuleAt(table);
		return fmt::format("{} (not CS's handle; its vtable is {}; {} of {} methods are CS's; the others: {})", fmt::ptr(a_object),
			owner ? fmt::format("{}+{:#x}", ModuleName(owner), reinterpret_cast<std::uintptr_t>(table) - reinterpret_cast<std::uintptr_t>(owner)) :
					fmt::format("{}, in no module", fmt::ptr(table)),
			own, count, others.empty() ? "none" : others);
	}

	std::string ReplacingModule(const void* a_object)
	{
		if (IsHandle(a_object) || !Readable(a_object, sizeof(void*)))
			return {};
		const auto* const table = *static_cast<const void* const* const*>(a_object);
		if (const HMODULE module = ModuleAt(table); module && !IsOwnCode(table))
			return ModuleName(module);
		// A copied vtable lives on the heap: the first method that is not CS's names its maker. Every swap chain has 18.
		if (!Readable(table, 18 * sizeof(void*)))
			return {};
		for (std::size_t slot = 0; slot < 18; ++slot) {
			const void* const method = Readable(table[slot], 16) ? PastStubs(table[slot]) : nullptr;
			if (const HMODULE module = method ? ModuleAt(method) : nullptr; module && !IsOwnCode(method))
				return ModuleName(module);
		}
		return {};
	}

	HandleCore::~HandleCore()
	{
		if (auto* object = wrapped.load(std::memory_order_acquire))
			object->Release();
		if (const std::unique_ptr<const HandleState> current{ state.load(std::memory_order_acquire) })
			Retire(current->graph, current->owner, current->geometry);
	}

	void HandleCore::Init(Kind a_kind, Options&& a_options, IUnknown* a_wrap)
	{
		kind = a_kind;
		name = std::move(a_options.name);
		if (a_options.graph || a_options.owner || a_options.geometry)
			state.store(new HandleState{ std::move(a_options.graph), std::move(a_options.owner), std::move(a_options.geometry) }, std::memory_order_release);
		wrapped.store(a_wrap, std::memory_order_release);
		if (!a_wrap)
			return;
		a_wrap->AddRef();
		const bool hotPath = kind == Kind::Device || kind == Kind::DeviceContext || kind == Kind::SwapChain;
		watchAll = WatchAllRequested() && !hotPath;
		// The wrapped object carries the ORG resource too, since it can outlive the handle in DXVK's bindings or a getter's result.
		if (const auto* current = state.load(std::memory_order_acquire); current && !hotPath && !Detail::CoreOf(a_wrap))
			(void)AttachGraphResource(a_wrap, current->graph, current->owner, current->geometry);
	}

	std::string HandleCore::Name() const
	{
		std::shared_lock guard(nameLock);
		return name;
	}

	void HandleCore::SetName(std::string a_name)
	{
		std::unique_lock guard(nameLock);
		name = std::move(a_name);
	}

	namespace
	{
		// The detail text is only built for the first call at a site.
		template <class D>
		void RecordSite(const HandleCore& a_core, std::uint16_t a_slot, const char* a_method, void* a_caller, bool a_forwarded, D&& a_detail)
		{
			auto& sites = GetSites();
			std::lock_guard guard(sites.lock);
			++sites.calls;
			auto [entry, added] = sites.sites.try_emplace(SiteKey{ a_caller, a_slot, a_core.kind });
			++entry->second.calls;
			if (!added)
				return;
			entry->second.method = a_method;
			entry->second.forwarded = a_forwarded;
			entry->second.where = DescribeCaller(a_caller);
			const std::string detail = a_detail();
			const auto message = fmt::format("[ORG] tripwire: {}::{}{} from {}, {} (handle \"{}\"){}", InterfaceName(a_core.kind), a_method,
				detail.empty() ? std::string() : fmt::format("({})", detail), entry->second.where, a_forwarded ? "forwarded to D3D11" : "failed",
				a_core.Name(), sites.selfTest ? " [self-test]" : "");
			if (sites.selfTest)
				logger::info("{}", message);
			else
				logger::warn("{}", message);
			// In native mode another plugin's D3D11 call has nothing behind it, so name it as an error once per site.
			if (!a_forwarded && !sites.selfTest && NativeServicesInstalled() && !IsOwnCode(a_caller) && !IsGameCode(a_caller)) {
				const HMODULE module = ModuleAt(a_caller);
				logger::error("[ORG native] {} calls {}::{} ({}): native mode (CS_ORG_NATIVE=1) has no D3D11, so the call failed and this "
							  "plugin's rendering does not work. Disable the plugin for native runs, or run on DXVK. Recorded in "
							  "docs/development/org-extension-api-notes.md.",
					module ? ModuleName(module) : std::string("code outside any module"), InterfaceName(a_core.kind), a_method, entry->second.where);
			} else if (!a_forwarded && !sites.selfTest && a_core.kind == Kind::DeviceContext && !IsOwnCode(a_caller) && !IsGameCode(a_caller)) {
				// The guest context draws nothing either.
				const HMODULE module = ModuleAt(a_caller);
				logger::error("[ORG] {} calls ID3D11DeviceContext::{} ({}) on the engine's context: in graph mode it keeps binds and draws "
							  "nothing, so this plugin's rendering does not work. Disable the plugin, or run with CS_ORG=0.",
					module ? ModuleName(module) : std::string("code outside any module"), a_method, entry->second.where);
			}
		}
	}

	void HandleCore::Record(std::uint16_t a_slot, const char* a_method, void* a_caller, bool a_forwarded, std::string_view a_detail) const
	{
		RecordSite(*this, a_slot, a_method, a_caller, a_forwarded, [&] { return std::string(a_detail); });
	}

	void HandleCore::RecordArgument(std::uint16_t a_slot, const char* a_method, void* a_caller, const HandleCore& a_argument) const
	{
		RecordSite(*this, a_slot, a_method, a_caller, true,
			[&] { return fmt::format("{} handle \"{}\" passed on", InterfaceName(a_argument.kind), a_argument.Name()); });
	}

	InputLayoutHandle::InputLayoutHandle(std::span<const D3D11_INPUT_ELEMENT_DESC> a_elements) :
		elements(a_elements.begin(), a_elements.end())
	{
		semantics.reserve(elements.size());
		for (const auto& element : elements)
			semantics.emplace_back(element.SemanticName ? element.SemanticName : "");
		for (std::size_t i = 0; i < elements.size(); ++i)
			elements[i].SemanticName = semantics[i].c_str();
	}

	namespace Detail
	{
		void RegisterHandleClass(Kind a_kind, const void* a_vtable, HandleCore* (*a_core)(void*), std::size_t a_slots)
		{
			auto& classes = GetClasses();
			const auto index = static_cast<std::size_t>(a_kind);
			auto& pristine = GetPristine();
			if (std::uint8_t none = 0; pristine.state[index].compare_exchange_strong(none, 1, std::memory_order_acq_rel)) {
				const auto count = (std::min)(a_slots, kMaxMethodSlots);
				std::copy_n(static_cast<const void* const*>(a_vtable), count, pristine.slots[index].begin());
				pristine.counts[index] = count;
				pristine.state[index].store(2, std::memory_order_release);
			}
			classes.cores[index].store(a_core, std::memory_order_relaxed);
			classes.vtables[index].store(a_vtable, std::memory_order_release);
		}

		const void* ThroughPatches(const void* a_caller)
		{
			if (!a_caller || IsGameCode(a_caller) || IsOwnCode(a_caller))
				return a_caller;
			const PatchMap* const map = CurrentPatchMap();
			if (map->hooks.empty())
				return a_caller;
			// A call site's verdict is worked out once per patch map, in this thread's cache.
			const auto address = reinterpret_cast<std::uintptr_t>(a_caller);
			auto& verdict = t_verdicts[(address ^ (address >> 7)) % t_verdicts.size()];
			if (verdict.caller != a_caller || verdict.map != map) {
				verdict = { a_caller, map, -1, 0 };
				if (const auto function = FunctionStart(a_caller)) {
					for (std::size_t i = 0; i < map->hooks.size(); ++i) {
						if (map->hooks[i].function == function) {
							verdict.hook = static_cast<std::int32_t>(i);
							break;
						}
					}
				}
			}
			if (verdict.hook < 0)
				return a_caller;
			// a_caller is inside the patch: the patch's own caller is the next frame up. The walk stops where a_caller was last time,
			// and goes the whole way when it is not there.
			void* frames[32];
			const auto above = [&](ULONG a_frames) -> const void* {
				const USHORT count = ::RtlCaptureStackBackTrace(0, a_frames, frames, nullptr);
				for (USHORT i = 0; i + 1 < count; ++i) {
					if (frames[i] == a_caller) {
						verdict.depth = i + 2u;
						return frames[i + 1];
					}
				}
				return nullptr;
			};
			const void* patchCaller = verdict.depth ? above(verdict.depth) : nullptr;
			if (!patchCaller)
				patchCaller = above(static_cast<ULONG>(std::size(frames)));
			if (!patchCaller)
				return a_caller;
			const auto& hook = map->hooks[verdict.hook];
			if (!GetPristine().logged[static_cast<std::size_t>(hook.kind)][hook.slot].exchange(true, std::memory_order_relaxed))
				logger::info(
					"[ORG] tripwire: {} vtable slot {} leads to {}, a patch by another plugin; a call through it is judged by the patch's "
					"caller (first: {})",
					InterfaceName(hook.kind), hook.slot, DescribeCaller(hook.address), DescribeCaller(patchCaller));
			return patchCaller;
		}

		HandleCore* CoreOf(const void* a_object)
		{
			if (!a_object)
				return nullptr;
			const void* vtable = *static_cast<const void* const*>(a_object);
			if (!vtable)
				return nullptr;  // a kind with no handle yet has a null entry
			// Every handle's vtable is in CS's image, unlike DXVK's or the engine's objects.
			const auto& image = OwnImage();
			const auto address = reinterpret_cast<std::uintptr_t>(vtable);
			if (address < image.begin || address >= image.end) {
				// Unless another plugin gave one of the engine's own objects a vtable of its own.
				for (const auto& entry : GetEngineObjects().entries) {
					const void* const object = entry.object.load(std::memory_order_acquire);
					if (!object)
						break;
					if (object == a_object)
						return entry.core;
				}
				return nullptr;
			}
			auto& classes = GetClasses();
			for (std::size_t i = 0; i < kKinds; ++i) {
				if (classes.vtables[i].load(std::memory_order_acquire) == vtable)
					return classes.cores[i].load(std::memory_order_relaxed)(const_cast<void*>(a_object));
			}
			return nullptr;
		}

		void NoteHandleArgument(const CallSite& a_site, const void* a_handle)
		{
			const auto* argument = CoreOf(a_handle);
			if (a_site.core && argument)
				a_site.core->RecordArgument(a_site.slot, a_site.method, a_site.caller, *argument);
		}

		bool IsDebugName(REFGUID a_guid)
		{
			return a_guid == Util::WKPDID_D3DDebugObjectNameT;
		}

		HRESULT QueryInterface(HandleCore& a_core, IUnknown* a_self, std::span<const IID> a_iids, REFIID a_riid, void** a_out, void* a_caller)
		{
			if (!a_out)
				return E_POINTER;
			if (std::find(a_iids.begin(), a_iids.end(), a_riid) != a_iids.end()) {
				a_self->AddRef();
				*a_out = a_self;
				return S_OK;
			}
			// The real object refuses these too, so this is no tripwire. The engine's texture save helper probes this way.
			if (IsOtherObjectIid(a_riid) || (!a_core.Wrapped() && NativeServicesInstalled() && IsNativeUpgradeIid(a_riid))) {
				*a_out = nullptr;
				return E_NOINTERFACE;
			}
			// Another interface escapes the handle. Always logged, and forwarded in guest mode.
			a_core.Record(0, "QueryInterface", a_caller, a_core.Wrapped() != nullptr, IidText(a_riid));
			if (a_core.Wrapped())
				return a_core.Wrapped()->QueryInterface(a_riid, a_out);
			*a_out = nullptr;
			return E_NOINTERFACE;
		}

		template <class F>
		HRESULT OnWrapped(const HandleCore& a_core, F&& a_call)
		{
			switch (a_core.kind) {
			case Kind::Device:
				return a_call(static_cast<ID3D11Device*>(a_core.Wrapped()));
			case Kind::SwapChain:
				return a_call(static_cast<IDXGIObject*>(a_core.Wrapped()));
			default:
				return a_call(static_cast<ID3D11DeviceChild*>(a_core.Wrapped()));
			}
		}

		HRESULT SetPrivateData(HandleCore& a_core, std::uint16_t a_slot, REFGUID a_guid, UINT a_size, const void* a_data, void* a_caller)
		{
			const auto forward = [&](auto* a_object) { return a_object->SetPrivateData(a_guid, a_size, a_data); };
			if (IsDebugName(a_guid)) {
				std::string name = a_data ? std::string(static_cast<const char*>(a_data), strnlen(static_cast<const char*>(a_data), a_size)) : std::string();
				// A native texture gets the name too, so memory dumps and captures name what made it. Views share their texture's
				// owner, so only a texture's own name is passed on.
				const bool texture = a_core.kind == Kind::Texture1D || a_core.kind == Kind::Texture2D || a_core.kind == Kind::Texture3D;
				if (texture && !a_core.Wrapped() && !name.empty()) {
					const auto* services = Detail::nativeServices.load(std::memory_order_acquire);
					if (const auto owner = a_core.Owner(); owner && services && services->nameResource)
						services->nameResource(owner.get(), name);
				}
				a_core.SetName(std::move(name));
				if (a_core.Wrapped())
					OnWrapped(a_core, forward);
				return S_OK;
			}
			// A native handle keeps the bytes as D3D11 does, since the icon loader and Landscape Seams Fix use tags.
			if (!a_core.Wrapped() && NativeServicesInstalled()) {
				std::lock_guard guard(a_core.privateLock);
				auto& entries = a_core.privateData;
				std::erase_if(entries, [&](const auto& a_entry) { return a_entry.first == a_guid; });
				if (a_data && a_size)
					entries.emplace_back(a_guid, std::vector<std::uint8_t>(static_cast<const std::uint8_t*>(a_data), static_cast<const std::uint8_t*>(a_data) + a_size));
				return S_OK;
			}
			if (a_core.Enter(a_slot, "SetPrivateData", a_caller))
				return OnWrapped(a_core, forward);
			return E_FAIL;
		}

		HRESULT SetPrivateDataInterface(HandleCore& a_core, std::uint16_t a_slot, REFGUID a_guid, const IUnknown* a_data, void* a_caller)
		{
			if (a_core.Wrapped() || !NativeServicesInstalled()) {
				if (a_core.Enter(a_slot, "SetPrivateDataInterface", a_caller))
					return OnWrapped(a_core, [&](auto* a_object) { return a_object->SetPrivateDataInterface(a_guid, a_data); });
				return E_FAIL;
			}
			// A native handle keeps it as D3D11 does, released with the handle.
			winrt::com_ptr<IUnknown> held;
			held.copy_from(const_cast<IUnknown*>(a_data));
			std::lock_guard guard(a_core.privateLock);
			auto& entries = a_core.privateInterfaces;
			const auto found = std::find_if(entries.begin(), entries.end(), [&](const auto& a_entry) { return a_entry.first == a_guid; });
			if (found != entries.end()) {
				if (held)
					found->second = std::move(held);
				else
					entries.erase(found);
			} else if (held) {
				entries.emplace_back(a_guid, std::move(held));
			}
			return S_OK;
		}

		HRESULT GetPrivateData(HandleCore& a_core, std::uint16_t a_slot, REFGUID a_guid, UINT* a_size, void* a_data, void* a_caller)
		{
			if (!a_core.Wrapped() && a_size && NativeServicesInstalled()) {
				std::lock_guard guard(a_core.privateLock);
				const auto& entries = a_core.privateInterfaces;
				const auto found = std::find_if(entries.begin(), entries.end(), [&](const auto& a_entry) { return a_entry.first == a_guid; });
				if (found != entries.end()) {
					if (!a_data) {
						*a_size = sizeof(IUnknown*);
						return S_OK;
					}
					if (*a_size < sizeof(IUnknown*)) {
						*a_size = sizeof(IUnknown*);
						return DXGI_ERROR_MORE_DATA;
					}
					found->second.copy_to(static_cast<IUnknown**>(a_data));
					*a_size = sizeof(IUnknown*);
					return S_OK;
				}
				const auto& data = a_core.privateData;
				if (const auto bytes = std::find_if(data.begin(), data.end(), [&](const auto& a_entry) { return a_entry.first == a_guid; }); bytes != data.end()) {
					const auto size = static_cast<UINT>(bytes->second.size());
					if (!a_data) {
						*a_size = size;
						return S_OK;
					}
					if (*a_size < size) {
						*a_size = size;
						return DXGI_ERROR_MORE_DATA;
					}
					std::memcpy(a_data, bytes->second.data(), size);
					*a_size = size;
					return S_OK;
				}
				// In native mode a missing entry is an answer, not a tripwire, since many lookups ask every object.
				if (!IsDebugName(a_guid)) {
					*a_size = 0;
					return DXGI_ERROR_NOT_FOUND;
				}
			}
			if (IsDebugName(a_guid)) {
				if (!a_size)
					return E_INVALIDARG;
				const auto name = a_core.Name();
				const auto size = static_cast<UINT>(name.size());
				if (!a_data) {
					*a_size = size;
					return S_OK;
				}
				if (*a_size < size) {
					*a_size = size;
					return DXGI_ERROR_MORE_DATA;
				}
				std::memcpy(a_data, name.data(), size);
				*a_size = size;
				return S_OK;
			}
			if (a_core.Enter(a_slot, "GetPrivateData", a_caller))
				return OnWrapped(a_core, [&](auto* a_object) { return a_object->GetPrivateData(a_guid, a_size, a_data); });
			Zero(a_size);
			return E_FAIL;
		}

		std::uint64_t Calls(Kind a_kind, std::string_view a_method)
		{
			auto& sites = GetSites();
			std::lock_guard guard(sites.lock);
			std::uint64_t calls = 0;
			for (const auto& [key, site] : sites.sites)
				if (key.kind == a_kind && a_method == site.method)
					calls += site.calls;
			return calls;
		}

		void ClearSites()
		{
			auto& sites = GetSites();
			std::lock_guard guard(sites.lock);
			sites.sites.clear();
			sites.calls = sites.reportedCalls = 0;
		}

		void SetSelfTestRunning(bool a_running)
		{
			GetSites().selfTest = a_running;
		}
	}

	bool IsHandle(const void* a_object)
	{
		return Detail::CoreOf(a_object) != nullptr;
	}

	void KeepEngineObject(IUnknown* a_handle)
	{
		auto& objects = GetEngineObjects();
		std::lock_guard guard(objects.lock);
		auto* const core = Detail::CoreOf(a_handle);
		if (!core)
			return;
		for (auto& entry : objects.entries) {
			const void* const object = entry.object.load(std::memory_order_relaxed);
			if (object == a_handle)
				return;
			if (object)
				continue;
			a_handle->AddRef();
			entry.core = core;
			entry.object.store(a_handle, std::memory_order_release);
			return;
		}
		logger::error("[ORG] tripwire: no room to keep the engine object \"{}\"", core->Name());
	}

	Info Describe(const void* a_object)
	{
		Info info;
		if (const auto* core = Detail::CoreOf(a_object)) {
			info.kind = core->kind;
			info.name = core->Name();
			info.graph = core->Graph();
			info.wrapped = core->Wrapped();
		}
		return info;
	}

	IUnknown* WrappedOf(const void* a_object)
	{
		const auto* core = Detail::CoreOf(a_object);
		return core ? core->Wrapped() : nullptr;
	}

	Kind KindOf(const void* a_object)
	{
		const auto* core = Detail::CoreOf(a_object);
		return core ? core->kind : Kind::Count;
	}


	std::shared_ptr<const void> OwnerOf(const void* a_object)
	{
		const auto* core = Detail::CoreOf(a_object);
		return core ? core->Owner() : nullptr;
	}

	bool PairDeviceAndContext(ID3D11Device* a_device, ID3D11DeviceContext* a_context)
	{
		const auto* deviceCore = Detail::CoreOf(a_device);
		const auto* contextCore = Detail::CoreOf(a_context);
		if (!deviceCore || deviceCore->kind != Kind::Device || !contextCore || contextCore->kind != Kind::DeviceContext)
			return false;
		static_cast<DeviceHandle*>(a_device)->immediate.copy_from(a_context);
		static_cast<DeviceContextHandle*>(a_context)->device.store(a_device, std::memory_order_release);
		return true;
	}

	namespace
	{
		/** @brief The tag AttachGraphResource put on a_object, or null. */
		winrt::com_ptr<IUnknown> TagOf(const void* a_object)
		{
			const auto child = AsDeviceChild(a_object);
			if (!child)
				return {};
			winrt::com_ptr<IUnknown> stored;
			UINT size = sizeof(IUnknown*);
			if (FAILED(child->GetPrivateData(kGraphTagGuid, &size, stored.put_void())) || size != sizeof(IUnknown*) || !stored)
				return {};
			winrt::com_ptr<IUnknown> tag;
			if (FAILED(stored->QueryInterface(kGraphTagGuid, tag.put_void())))
				return {};
			return tag;
		}
	}

	std::shared_ptr<org::Resource> GraphResourceOf(const void* a_object)
	{
		if (!a_object)
			return {};
		// A native handle without its own resource may carry one from AttachGraphResource.
		if (const auto* core = Detail::CoreOf(a_object); core && (core->Graph() || core->Wrapped() || !NativeServicesInstalled()))
			return core->Graph();
		const auto tag = TagOf(a_object);
		return tag ? static_cast<GraphTag*>(tag.get())->Graph() : nullptr;
	}

	std::shared_ptr<org::RangeItem> GeometryOf(const void* a_object)
	{
		if (!a_object)
			return {};
		// Every geometry handle holds its object itself.
		if (const auto* core = Detail::CoreOf(a_object))
			return core->Geometry();
		const auto tag = TagOf(a_object);
		return tag ? static_cast<GraphTag*>(tag.get())->Geometry() : nullptr;
	}

	bool AttachGraphResource(void* a_object, std::shared_ptr<org::Resource> a_graph, std::shared_ptr<const void> a_owner, std::shared_ptr<org::RangeItem> a_geometry)
	{
		if (!a_object || (!a_graph && !a_owner && !a_geometry))
			return false;
		const auto child = AsDeviceChild(a_object);
		if (!child) {
			logger::warn("[ORG] tripwire: AttachGraphResource got an object that is not a D3D11 device child");
			return false;
		}
		winrt::com_ptr<IUnknown> tag;
		tag.attach(new GraphTag(std::move(a_graph), std::move(a_owner), std::move(a_geometry)));
		// If the object refuses the tag, it dies here and what it holds still goes through ServiceRetired.
		if (FAILED(child->SetPrivateDataInterface(kGraphTagGuid, tag.get()))) {
			logger::warn("[ORG] tripwire: AttachGraphResource: the object refused private data");
			return false;
		}
		return true;
	}

	std::span<const D3D11_INPUT_ELEMENT_DESC> InputElements(const void* a_object)
	{
		const auto* core = Detail::CoreOf(a_object);
		if (!core || core->kind != Kind::InputLayout)
			return {};
		auto* object = const_cast<IUnknown*>(static_cast<const IUnknown*>(a_object));
		return static_cast<InputLayoutHandle*>(static_cast<ID3D11InputLayout*>(object))->elements;
	}

	namespace
	{
		/**
		 * @brief The handle at the end of a_core's chain of wrapped handles, with a_object set to it. A handle can wrap another one:
		 * native's kFRAMEBUFFER field wraps the back buffer handle the native swap chain gave the engine. Either a D3D11 object or no
		 * object at all lies below the last handle, never another handle, so its Wrapped() is what callers outside Tripwire may use.
		 */
		const HandleCore* Innermost(const HandleCore* a_core, IUnknown*& a_object)
		{
			for (auto* inner = Detail::CoreOf(a_core->Wrapped()); inner; inner = Detail::CoreOf(a_core->Wrapped())) {
				a_object = a_core->Wrapped();
				a_core = inner;
			}
			return a_core;
		}
	}

	IUnknown* WrappedObject(IUnknown* a_object)
	{
		const auto* core = Detail::CoreOf(a_object);
		if (!core)
			return a_object;
		core = Innermost(core, a_object);
		if (!core->Wrapped()) {
			static std::array<std::atomic<bool>, kKinds> warned{};
			if (!warned[static_cast<std::size_t>(core->kind)].exchange(true))
				// Usually ImGui's restore of the binds it read back, which are the engine's (getters answer the engine's binds).
				logger::info("[ORG] foreign draws: another plugin passed a native {} (\"{}\"), which its own device gets as null", InterfaceName(core->kind),
					core->Name());
		}
		return core->Wrapped();
	}

	IUnknown* UnwrapObject(IUnknown* a_object)
	{
		const auto* core = Detail::CoreOf(a_object);
		if (!core)
			return a_object;
		core = Innermost(core, a_object);
		if (!core->Wrapped()) {
			// Native mode has no D3D11 below the handles, so the handle is the object.
			if (Native::Active())
				return a_object;
			// D3D11 gets null rather than a native handle it would cast to its own class.
			static std::array<std::atomic<bool>, kKinds> warned{};
			if (!warned[static_cast<std::size_t>(core->kind)].exchange(true))
				logger::warn("[ORG] tripwire: a native {} (\"{}\") was passed to D3D11, which gets null instead", InterfaceName(core->kind), core->Name());
		}
		return core->Wrapped();
	}

	namespace
	{
		/** @brief A view made over an unbacked resource with nothing of its own to forward to is unbacked too. */
		template <class I>
		winrt::com_ptr<I> MarkUnbackedView(winrt::com_ptr<I> a_view, ID3D11Resource* a_resource, const void* a_wrap)
		{
			if (a_view && !a_wrap && a_resource && IsUnbacked(a_resource))
				Detail::CoreOf(a_view.get())->unbacked.store(true, std::memory_order_release);
			return a_view;
		}
	}

	winrt::com_ptr<ID3D11Texture1D> CreateTexture1D(const D3D11_TEXTURE1D_DESC& a_desc, Options a_options, ID3D11Texture1D* a_wrap)
	{
		return Texture1DHandle::Make(std::move(a_options), a_wrap, a_desc);
	}
	winrt::com_ptr<ID3D11Texture2D> CreateTexture2D(const D3D11_TEXTURE2D_DESC& a_desc, Options a_options, ID3D11Texture2D* a_wrap)
	{
		return Texture2DHandle::Make(std::move(a_options), a_wrap, a_desc);
	}
	winrt::com_ptr<ID3D11Texture3D> CreateTexture3D(const D3D11_TEXTURE3D_DESC& a_desc, Options a_options, ID3D11Texture3D* a_wrap)
	{
		return Texture3DHandle::Make(std::move(a_options), a_wrap, a_desc);
	}
	winrt::com_ptr<ID3D11Buffer> CreateBuffer(const D3D11_BUFFER_DESC& a_desc, Options a_options, ID3D11Buffer* a_wrap)
	{
		return BufferHandle::Make(std::move(a_options), a_wrap, a_desc);
	}
	winrt::com_ptr<ID3D11ShaderResourceView> CreateShaderResourceView(ID3D11Resource* a_resource, const D3D11_SHADER_RESOURCE_VIEW_DESC& a_desc, Options a_options,
		ID3D11ShaderResourceView* a_wrap)
	{
		return MarkUnbackedView(ShaderResourceViewHandle::Make(std::move(a_options), a_wrap, a_resource, a_desc), a_resource, a_wrap);
	}
	winrt::com_ptr<ID3D11RenderTargetView> CreateRenderTargetView(ID3D11Resource* a_resource, const D3D11_RENDER_TARGET_VIEW_DESC& a_desc, Options a_options,
		ID3D11RenderTargetView* a_wrap)
	{
		return MarkUnbackedView(RenderTargetViewHandle::Make(std::move(a_options), a_wrap, a_resource, a_desc), a_resource, a_wrap);
	}
	winrt::com_ptr<ID3D11DepthStencilView> CreateDepthStencilView(ID3D11Resource* a_resource, const D3D11_DEPTH_STENCIL_VIEW_DESC& a_desc, Options a_options,
		ID3D11DepthStencilView* a_wrap)
	{
		return MarkUnbackedView(DepthStencilViewHandle::Make(std::move(a_options), a_wrap, a_resource, a_desc), a_resource, a_wrap);
	}
	winrt::com_ptr<ID3D11UnorderedAccessView> CreateUnorderedAccessView(ID3D11Resource* a_resource, const D3D11_UNORDERED_ACCESS_VIEW_DESC& a_desc, Options a_options,
		ID3D11UnorderedAccessView* a_wrap)
	{
		return MarkUnbackedView(UnorderedAccessViewHandle::Make(std::move(a_options), a_wrap, a_resource, a_desc), a_resource, a_wrap);
	}
	winrt::com_ptr<ID3D11VertexShader> CreateVertexShader(Options a_options, ID3D11VertexShader* a_wrap)
	{
		return VertexShaderHandle::Make(std::move(a_options), a_wrap);
	}
	winrt::com_ptr<ID3D11PixelShader> CreatePixelShader(Options a_options, ID3D11PixelShader* a_wrap)
	{
		return PixelShaderHandle::Make(std::move(a_options), a_wrap);
	}
	winrt::com_ptr<ID3D11ComputeShader> CreateComputeShader(Options a_options, ID3D11ComputeShader* a_wrap)
	{
		return ComputeShaderHandle::Make(std::move(a_options), a_wrap);
	}
	winrt::com_ptr<ID3D11InputLayout> CreateInputLayout(std::span<const D3D11_INPUT_ELEMENT_DESC> a_elements, Options a_options, ID3D11InputLayout* a_wrap)
	{
		return InputLayoutHandle::Make(std::move(a_options), a_wrap, a_elements);
	}
	winrt::com_ptr<ID3D11BlendState> CreateBlendState(const D3D11_BLEND_DESC& a_desc, Options a_options, ID3D11BlendState* a_wrap)
	{
		return BlendStateHandle::Make(std::move(a_options), a_wrap, a_desc);
	}
	winrt::com_ptr<ID3D11DepthStencilState> CreateDepthStencilState(const D3D11_DEPTH_STENCIL_DESC& a_desc, Options a_options, ID3D11DepthStencilState* a_wrap)
	{
		return DepthStencilStateHandle::Make(std::move(a_options), a_wrap, a_desc);
	}
	winrt::com_ptr<ID3D11RasterizerState> CreateRasterizerState(const D3D11_RASTERIZER_DESC& a_desc, Options a_options, ID3D11RasterizerState* a_wrap)
	{
		return RasterizerStateHandle::Make(std::move(a_options), a_wrap, a_desc);
	}
	winrt::com_ptr<ID3D11SamplerState> CreateSamplerState(const D3D11_SAMPLER_DESC& a_desc, Options a_options, ID3D11SamplerState* a_wrap)
	{
		return SamplerStateHandle::Make(std::move(a_options), a_wrap, a_desc);
	}
	winrt::com_ptr<ID3D11Query> CreateQuery(const D3D11_QUERY_DESC& a_desc, Options a_options, ID3D11Query* a_wrap)
	{
		return QueryHandle::Make(std::move(a_options), a_wrap, a_desc);
	}
	winrt::com_ptr<ID3D11DeviceContext> CreateDeviceContext(Options a_options, ID3D11DeviceContext* a_wrap)
	{
		return DeviceContextHandle::Make(std::move(a_options), a_wrap);
	}
	winrt::com_ptr<ID3D11Device> CreateDevice(Options a_options, ID3D11Device* a_wrap)
	{
		return DeviceHandle::Make(std::move(a_options), a_wrap);
	}
	winrt::com_ptr<IDXGISwapChain> CreateSwapChain(const DXGI_SWAP_CHAIN_DESC& a_desc, Options a_options, IDXGISwapChain* a_wrap)
	{
		return SwapChainHandle::Make(std::move(a_options), a_wrap, a_desc);
	}

	winrt::com_ptr<ID3D11Texture2D> CreateUnbackedTexture2D(const D3D11_TEXTURE2D_DESC& a_desc, Options a_options)
	{
		auto handle = Texture2DHandle::Make(std::move(a_options), nullptr, a_desc);
		Detail::CoreOf(handle.get())->unbacked.store(true, std::memory_order_release);
		return handle;
	}

	winrt::com_ptr<ID3D11Texture3D> CreateUnbackedTexture3D(const D3D11_TEXTURE3D_DESC& a_desc, Options a_options)
	{
		auto handle = Texture3DHandle::Make(std::move(a_options), nullptr, a_desc);
		Detail::CoreOf(handle.get())->unbacked.store(true, std::memory_order_release);
		return handle;
	}

	bool IsUnbacked(const void* a_object)
	{
		const auto* core = Detail::CoreOf(a_object);
		if (!core)
			return false;
		if (core->unbacked.load(std::memory_order_acquire))
			return true;
		return false;
	}

	namespace
	{
		/** @brief Whether the calling thread is the render owner inside the frame's adoption point. The self-test is let through. */
		bool AtAdoptionPoint()
		{
			if (GetSites().selfTest.load(std::memory_order_relaxed))
				return true;
			return Frame::Boundary::InAdoptionPoint();
		}

		/** @brief Whether a plain D3D11 object already carries a graph tag, which a second AttachGraphResource would replace. */
		bool HasGraphTag(const void* a_object)
		{
			const auto child = AsDeviceChild(a_object);
			if (!child)
				return false;
			winrt::com_ptr<IUnknown> stored;
			UINT size = sizeof(IUnknown*);
			return SUCCEEDED(child->GetPrivateData(kGraphTagGuid, &size, stored.put_void())) && stored;
		}

		template <class HandleT, class Interface, class Desc>
		void RetargetAs(Interface* a_handle, Target<Desc>&& a_target)
		{
			auto* core = Detail::CoreOf(a_handle);
			if (!core)
				RenderGraph::Fatal("tripwire retarget", "the object is not a tripwire handle");
			if (core->kind != HandleT::kKind)
				RenderGraph::Fatal("tripwire retarget", fmt::format("handle \"{}\" is a {}, not a {}", core->Name(), InterfaceName(core->kind), InterfaceName(HandleT::kKind)));
			if (!AtAdoptionPoint())
				RenderGraph::Fatal("tripwire retarget", fmt::format("handle \"{}\" was retargeted outside the frame's adoption point, or off the render owner", core->Name()));
			IUnknown* next = a_target.wrap;
			if (next && Detail::CoreOf(next) == core)
				RenderGraph::Fatal("tripwire retarget", fmt::format("handle \"{}\" was retargeted at itself", core->Name()));
			if (next) {
				next->AddRef();
				// As Init: the wrapped object carries the ORG resource too, unless it has a tag of its own already.
				if ((a_target.graph || a_target.owner) && !Detail::CoreOf(next) && !HasGraphTag(next))
					(void)AttachGraphResource(next, a_target.graph, a_target.owner);
			}
			const HandleState* fresh = a_target.graph || a_target.owner ? new HandleState{ std::move(a_target.graph), std::move(a_target.owner), {} } : nullptr;
			static_cast<HandleT*>(a_handle)->SetDesc(a_target.desc);
			const HandleState* oldState = core->state.exchange(fresh, std::memory_order_acq_rel);
			IUnknown* oldWrap = core->wrapped.exchange(next, std::memory_order_acq_rel);
			core->unbacked.store(next == nullptr, std::memory_order_release);
			// DXVK and the GPU may still use the old ones, so they go through ServiceRetired.
			if (oldWrap)
				RetireObject(std::shared_ptr<const void>(oldWrap, [](const void* a_object) { static_cast<IUnknown*>(const_cast<void*>(a_object))->Release(); }));
			if (oldState)
				RetireObject(std::shared_ptr<const HandleState>(oldState));
		}
	}

	void Retarget(ID3D11Texture2D* a_handle, Target<D3D11_TEXTURE2D_DESC> a_target) { RetargetAs<Texture2DHandle>(a_handle, std::move(a_target)); }
	void Retarget(ID3D11Texture3D* a_handle, Target<D3D11_TEXTURE3D_DESC> a_target) { RetargetAs<Texture3DHandle>(a_handle, std::move(a_target)); }
	void Retarget(ID3D11ShaderResourceView* a_handle, Target<D3D11_SHADER_RESOURCE_VIEW_DESC> a_target)
	{
		RetargetAs<ShaderResourceViewHandle>(a_handle, std::move(a_target));
	}
	void Retarget(ID3D11RenderTargetView* a_handle, Target<D3D11_RENDER_TARGET_VIEW_DESC> a_target)
	{
		RetargetAs<RenderTargetViewHandle>(a_handle, std::move(a_target));
	}
	void Retarget(ID3D11DepthStencilView* a_handle, Target<D3D11_DEPTH_STENCIL_VIEW_DESC> a_target)
	{
		RetargetAs<DepthStencilViewHandle>(a_handle, std::move(a_target));
	}
	void Retarget(ID3D11UnorderedAccessView* a_handle, Target<D3D11_UNORDERED_ACCESS_VIEW_DESC> a_target)
	{
		RetargetAs<UnorderedAccessViewHandle>(a_handle, std::move(a_target));
	}

	void MarkEngineBindingsDirty()
	{
		if (!CS_ENGINE_READ(ShadowState, RecordTime, globals::game::shadowState))
			return;
		auto& state = CS_ENGINE_READ(ShadowState, RecordTime, globals::game::shadowState)->GetRuntimeData();
		state.stateUpdateFlags.set(RE::BSGraphics::ShaderFlags::DIRTY_RENDERTARGET, RE::BSGraphics::ShaderFlags::DIRTY_VIEWPORT);
		state.PSResourceModifiedBits = 0xFFFF;
		state.CSResourceModifiedBits = 0xFFFF;
		state.CSUAVModifiedBits = 0xFF;
	}

	std::vector<std::shared_ptr<const void>> TakeRetired()
	{
		auto& retired = GetRetired();
		std::lock_guard guard(retired.lock);
		return std::exchange(retired.owners, {});
	}

	void ServiceRetired()
	{
		auto owners = TakeRetired();
		auto& runtime = RenderGraphRuntime::Get();
		for (auto& owner : owners)
			runtime.ReleaseAfterD3D11(std::move(owner));
	}

	void Report(std::string_view a_reason)
	{
		if (!LogRequested())
			return;
		auto& sites = GetSites();
		std::lock_guard guard(sites.lock);
		ReportLocked(sites, a_reason, true);
	}

	void Start()
	{
		if (SelfTest::Requested())
			SelfTest::Run();
		if (!LogRequested())
			return;
		const auto seconds = Switches::Number("CS_ORG_TRIPWIRE_LOG_INTERVAL", 60);
		logger::info("[ORG] tripwire log on (CS_ORG_TRIPWIRE_LOG=1): a report {}", seconds ? fmt::format("every {} s when calls changed, and at exit", seconds) : std::string("at exit"));
		if (seconds)
			GetReporter().thread = std::jthread(ReportLoop, std::chrono::seconds(seconds));
	}

	void Stop()
	{
		auto& reporter = GetReporter();
		if (reporter.thread.joinable()) {
			reporter.thread.request_stop();
			reporter.thread.join();
		}
		Report("exit");
	}
}
