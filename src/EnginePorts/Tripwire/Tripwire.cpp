#include "EnginePorts/DrawCensus/DrawCensus.h"
#include "EnginePorts/Tripwire/PluginGaps.h"
#include "EnginePorts/Tripwire/TripwireHandles.h"
#include "EnginePorts/Tripwire/TripwireInternal.h"

#include <d3d11_4.h>
#include <dxgi1_6.h>

#include "Globals.h"
#include "RenderGraph/Fatal.h"
#include "Utils/CodeAddress.h"
#include "Utils/D3D.h"
#include "Utils/Logging.h"
#include "Utils/Modules.h"

#include "RenderGraph/Frame/BoundaryCheck.h"
#include "RenderGraph/RenderGraphRuntime.h"

#include <algorithm>
#include <atomic>
#include <cstring>

namespace RenderGraph::Engine::Tripwire
{
	namespace
	{
		constexpr std::size_t kKinds = static_cast<std::size_t>(Kind::Count);

		struct Classes
		{
			std::array<std::atomic<const void*>, kKinds> vtables{};
			std::array<std::atomic<HandleCore* (*)(void*)>, kKinds> cores{};
		};

		/** @brief The engine's handles, which are never freed, so an address here is always that handle. */
		struct KeptObjects
		{
			struct Entry
			{
				const void* object = nullptr;
				HandleCore* core = nullptr;
			};
			EngineObjects engine;
			std::array<Entry, 3> entries;
		};
		/** @brief Null before InstallEngineObjects. */
		constinit std::atomic<const KeptObjects*> g_kept{ nullptr };

		Classes& GetClasses()
		{
			static Classes classes;
			return classes;
		}

		/** @brief Each handle class's vtable as CS made it. */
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

		constexpr std::array<Kind, 2> kPatchedKinds{ Kind::Device, Kind::DeviceContext };

		/** @brief The vtable the engine's own object points at now, since another plugin may have given it a changed copy. Null before the pristine copy. */
		const void* const* PatchedTable(std::size_t a_index)
		{
			if (GetPristine().state[a_index].load(std::memory_order_acquire) != 2)
				return nullptr;
			if (const auto* const kept = g_kept.load(std::memory_order_acquire))
				for (const auto& entry : kept->entries)
					if (static_cast<std::size_t>(entry.core->kind) == a_index)
						return *static_cast<const void* const* const*>(entry.object);
			return static_cast<const void* const*>(GetClasses().vtables[a_index].load(std::memory_order_acquire));
		}

		/** @brief For its thread, whether a return address lies in another plugin's patch of a device or context method, and in which. */
		struct CallerVerdict
		{
			const void* caller = nullptr;
			const void* patch = nullptr;  // where the patch leads, or null when the caller is in none
			Kind kind{};
			std::uint16_t slot = 0;
			std::uint32_t depth = 0;  // frames up to the patch's caller at the last stack walk, or 0
		};
		thread_local std::array<CallerVerdict, 64> t_verdicts{};

		CallerVerdict Judge(const void* a_caller)
		{
			const auto* const function = Util::CodeAddress::FunctionStart(a_caller);
			if (!function)
				return { a_caller };
			const auto& pristine = GetPristine();
			for (const auto kind : kPatchedKinds) {
				const auto index = static_cast<std::size_t>(kind);
				const auto* const table = PatchedTable(index);
				for (std::size_t slot = 0; table && slot < pristine.counts[index]; ++slot) {
					// A patched slot, else an inline detour on CS's own method.
					const void* const own = pristine.slots[index][slot];
					const void* patch = table[slot] != own ? table[slot] : Util::CodeAddress::JumpTarget(own);
					if (!patch)
						continue;
					patch = Util::CodeAddress::PastStubs(patch);
					if (Util::CodeAddress::FunctionStart(patch) == function)
						return { a_caller, patch, kind, static_cast<std::uint16_t>(slot) };
				}
			}
			return { a_caller };
		}

		constexpr GUID kGraphTagGuid = { 0x6b4c2a7e, 0x3d51, 0x4f0b, { 0x9e, 0x27, 0x8a, 0x1c, 0x5d, 0x0f, 0x3b, 0x64 } };

		class GraphTag final : public IUnknown
		{
		public:
			GraphTag(std::shared_ptr<org::Resource> a_graph, std::shared_ptr<const void> a_owner, std::shared_ptr<org::RangeItem> a_geometry) :
				graph(std::move(a_graph)), owner(std::move(a_owner)), geometry(std::move(a_geometry)) {}
			GraphTag(const GraphTag&) = delete;
			GraphTag& operator=(const GraphTag&) = delete;
			~GraphTag()
			{
				auto& runtime = RenderGraphRuntime::Get();
				runtime.ReleaseAtFrameEnd(std::move(graph));
				runtime.ReleaseAtFrameEnd(std::move(owner));
				runtime.ReleaseAtFrameEnd(std::move(geometry));
			}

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

		/** @brief Interfaces the real object refuses too. */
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

		struct KindInfo
		{
			const char* name;
			std::span<const char* const> slots;
		};

		// In Kind's order.
#define TW_KIND(Iface) \
	KindInfo { #Iface, Iface##Trips::kSlotNames }
		constexpr std::array kKindInfo{ TW_KIND(ID3D11Texture1D), TW_KIND(ID3D11Texture2D), TW_KIND(ID3D11Texture3D), TW_KIND(ID3D11Buffer),
			TW_KIND(ID3D11ShaderResourceView), TW_KIND(ID3D11RenderTargetView), TW_KIND(ID3D11DepthStencilView), TW_KIND(ID3D11UnorderedAccessView),
			TW_KIND(ID3D11VertexShader), TW_KIND(ID3D11PixelShader), TW_KIND(ID3D11ComputeShader), TW_KIND(ID3D11InputLayout), TW_KIND(ID3D11BlendState),
			TW_KIND(ID3D11DepthStencilState), TW_KIND(ID3D11RasterizerState), TW_KIND(ID3D11SamplerState), TW_KIND(ID3D11Query),
			TW_KIND(ID3D11DeviceContext), TW_KIND(ID3D11Device), TW_KIND(IDXGISwapChain) };
#undef TW_KIND
		static_assert(kKindInfo.size() == kKinds);
	}

	const char* InterfaceName(Kind a_kind) { return a_kind < Kind::Count ? kKindInfo[static_cast<std::size_t>(a_kind)].name : "?"; }

	std::span<const char* const> SlotNames(Kind a_kind)
	{
		return a_kind < Kind::Count ? kKindInfo[static_cast<std::size_t>(a_kind)].slots : std::span<const char* const>{};
	}

	namespace Detail
	{
		std::atomic<const NativeServices*> nativeServices{ nullptr };
	}

	void SetNativeServices(const NativeServices& a_services)
	{
		// Handles read it from any thread without a lock.
		static NativeServices s_services;
		if (Detail::nativeServices.load(std::memory_order_acquire))
			return;
		s_services = a_services;
		Detail::nativeServices.store(&s_services, std::memory_order_release);
	}

	std::string DescribeObject(const void* a_object, Kind a_expected)
	{
		if (!a_object)
			return "null";
		if (!Util::CodeAddress::IsReadable(a_object, sizeof(void*)))
			return fmt::format("{} (unreadable)", fmt::ptr(a_object));
		const auto* const table = *static_cast<const void* const* const*>(a_object);
		const auto index = static_cast<std::size_t>(a_expected);
		const auto& pristine = GetPristine();
		// Another object may implement only the base interface, so only its slots are read.
		const std::size_t base = a_expected == Kind::Device ? 43 : a_expected == Kind::DeviceContext ? 115 :
		                                                       a_expected == Kind::SwapChain         ? 18 :
		                                                                                               3;
		const std::size_t count = pristine.state[index].load(std::memory_order_acquire) == 2 ? (std::min)(pristine.counts[index], base) : 0;
		if (!Util::CodeAddress::IsReadable(table, (std::max)(count, std::size_t{ 3 }) * sizeof(void*)))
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
				target = Util::CodeAddress::JumpTarget(method);
				if (!target || Util::CodeAddress::IsOwnCode(Util::CodeAddress::PastStubs(target)))
					continue;
			}
			others += fmt::format("{}{} -> {}", others.empty() ? "" : ", ", slot < names.size() ? names[slot] : "?", Util::CodeAddress::DescribeTarget(target));
		}

		if (IsHandle(a_object)) {
			const auto info = Describe(a_object);
			return fmt::format("{} (CS's {} handle \"{}\"; methods other plugins patched: {})", fmt::ptr(a_object), InterfaceName(info.kind), info.name,
				others.empty() ? "none" : others);
		}
		return fmt::format("{} (not CS's handle; its vtable is {}; {} of {} methods are CS's; the others: {})", fmt::ptr(a_object),
			Util::ModuleAt(table) ? Util::ModuleOffset(table) : fmt::format("{}, in no module", fmt::ptr(table)),
			own, count, others.empty() ? "none" : others);
	}

	std::string ReplacingModule(const void* a_object)
	{
		if (!Util::CodeAddress::IsReadable(a_object, sizeof(void*)) || IsHandle(a_object))
			return {};
		const auto* const table = *static_cast<const void* const* const*>(a_object);
		if (const HMODULE module = Util::ModuleAt(table); module && !Util::CodeAddress::IsOwnCode(table))
			return Util::ModuleFileName(module);
		// A copied vtable lives on the heap: the first method that is not CS's names its maker. Every swap chain has 18.
		if (!Util::CodeAddress::IsReadable(table, 18 * sizeof(void*)))
			return {};
		for (std::size_t slot = 0; slot < 18; ++slot) {
			const void* const method = Util::CodeAddress::PastStubs(table[slot]);
			if (const HMODULE module = Util::ModuleAt(method); module && !Util::CodeAddress::IsOwnCode(method))
				return Util::ModuleFileName(module);
		}
		return {};
	}

	HandleCore::~HandleCore()
	{
		RenderGraphRuntime::Get().ReleaseAtFrameEnd(std::move(state));
	}

	void HandleCore::Init(Kind a_kind, Options&& a_options, IUnknown* a_wrap)
	{
		kind = a_kind;
		name = std::move(a_options.name);
		if (a_options.graph || a_options.owner || a_options.geometry)
			state = std::make_shared<const HandleState>(std::move(a_options.graph), std::move(a_options.owner), std::move(a_options.geometry));
		wrapped.copy_from(a_wrap);
		// The wrapped object can outlive the handle in a getter's result.
		if (a_wrap && state && !Detail::CoreOf(a_wrap))
			(void)AttachGraphResource(a_wrap, state->graph, state->owner, state->geometry);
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

	void HandleCore::Trip(std::uint16_t a_slot, const char* a_method, void* a_caller) const
	{
		DrawCensus::NoteCall(a_slot, a_caller);
		Record(a_method, a_caller);
	}

	void HandleCore::Record(const char* a_method, const void* a_caller, std::string_view a_detail) const
	{
		a_caller = ForeignDraws::JudgedCaller(a_caller);
		if (!Util::CodeAddress::IsOwnCode(a_caller) && !Util::CodeAddress::IsGameCode(a_caller)) {
			PluginGaps::Note(a_caller, InterfaceName(kind), a_method, "not supported, so it fails or returns null", a_detail);
			return;
		}
		static auto* const seen = new Util::OnceSet;  // never destroyed: handles are called during shutdown
		if (seen->First(a_caller, a_method, a_detail))
			logger::warn("[ORG] tripwire: {}::{}{} from {}, failed (handle \"{}\")", InterfaceName(kind), a_method,
				a_detail.empty() ? std::string() : fmt::format("({})", a_detail), Util::CodeAddress::Describe(a_caller), Name());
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
			if (!a_caller || Util::CodeAddress::IsGameCode(a_caller) || Util::CodeAddress::IsOwnCode(a_caller))
				return a_caller;
			// A patch's code only runs once the patch is in place, so the first call from it finds it in the slots, and later calls need no check.
			const auto address = reinterpret_cast<std::uintptr_t>(a_caller);
			auto& verdict = t_verdicts[(address ^ (address >> 7)) % t_verdicts.size()];
			if (verdict.caller != a_caller)
				verdict = Judge(a_caller);
			if (!verdict.patch)
				return a_caller;
			// The patch's own caller is the next frame up. The walk goes as far as last time first, then the whole way.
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
			if (!GetPristine().logged[static_cast<std::size_t>(verdict.kind)][verdict.slot].exchange(true, std::memory_order_relaxed))
				logger::info(
					"[ORG] tripwire: {} vtable slot {} leads to {}, a patch by another plugin; a call through it is judged by the patch's "
					"caller (first: {})",
					InterfaceName(verdict.kind), verdict.slot, Util::CodeAddress::Describe(verdict.patch), Util::CodeAddress::Describe(patchCaller));
			return patchCaller;
		}

		HandleCore* CoreOf(const void* a_object)
		{
			if (!a_object)
				return nullptr;
			const void* vtable = *static_cast<const void* const*>(a_object);
			if (!vtable)
				return nullptr;  // a kind with no handle yet has a null entry
			if (!Util::CodeAddress::IsOwnCode(vtable)) {
				// Unless another plugin gave one of the engine's own objects a vtable of its own.
				if (const auto* const kept = g_kept.load(std::memory_order_acquire))
					for (const auto& entry : kept->entries)
						if (entry.object == a_object)
							return entry.core;
				return nullptr;
			}
			auto& classes = GetClasses();
			for (std::size_t i = 0; i < kKinds; ++i) {
				if (classes.vtables[i].load(std::memory_order_acquire) == vtable)
					return classes.cores[i].load(std::memory_order_relaxed)(const_cast<void*>(a_object));
			}
			return nullptr;
		}

		bool IsDebugName(REFGUID a_guid) { return a_guid == Util::WKPDID_D3DDebugObjectNameT; }

		HRESULT QueryInterface(HandleCore& a_core, IUnknown* a_self, std::span<const IID> a_iids, REFIID a_riid, void** a_out, void* a_caller)
		{
			if (!a_out)
				return E_POINTER;
			if (std::find(a_iids.begin(), a_iids.end(), a_riid) != a_iids.end()) {
				a_self->AddRef();
				*a_out = a_self;
				return S_OK;
			}
			// The engine's texture save helper probes this way.
			const auto wrapped = a_core.Wrapped();
			if (IsOtherObjectIid(a_riid) || (!wrapped && IsNativeUpgradeIid(a_riid))) {
				*a_out = nullptr;
				return E_NOINTERFACE;
			}
			if (wrapped) {
				const ForeignDraws::OuterCaller outer(a_caller);
				return wrapped->QueryInterface(a_riid, a_out);
			}
			a_core.Record("QueryInterface", a_caller, IidText(a_riid));
			*a_out = nullptr;
			return E_NOINTERFACE;
		}

		ID3D11DeviceChild* Child(const winrt::com_ptr<IUnknown>& a_wrapped) { return static_cast<ID3D11DeviceChild*>(a_wrapped.get()); }

		/** @brief Puts a_entry in place of whatever its GUID held. An empty one only removes it. */
		void KeepPrivateData(HandleCore& a_core, HandleCore::PrivateData&& a_entry)
		{
			HandleCore::PrivateData old;  // released after the lock
			std::lock_guard guard(a_core.privateLock);
			auto& entries = a_core.privateData;
			if (const auto found = std::ranges::find_if(entries, [&](const auto& a_old) { return a_old.guid == a_entry.guid; }); found != entries.end()) {
				old = std::move(*found);
				entries.erase(found);
			}
			if (a_entry.held || !a_entry.bytes.empty())
				entries.push_back(std::move(a_entry));
		}

		HRESULT SetPrivateData(HandleCore& a_core, REFGUID a_guid, UINT a_size, const void* a_data)
		{
			const auto wrapped = a_core.Wrapped();
			if (IsDebugName(a_guid)) {
				std::string name = a_data ? std::string(static_cast<const char*>(a_data), strnlen(static_cast<const char*>(a_data), a_size)) : std::string();
				// Memory dumps and captures then name what made a native texture. Views share their texture's owner, so only its own name is passed on.
				const bool texture = a_core.kind == Kind::Texture1D || a_core.kind == Kind::Texture2D || a_core.kind == Kind::Texture3D;
				if (texture && !wrapped && !name.empty())
					if (const auto owner = a_core.Owner())
						Services().nameResource(owner.get(), name);
				a_core.SetName(std::move(name));
				if (wrapped)
					Child(wrapped)->SetPrivateData(a_guid, a_size, a_data);
				return S_OK;
			}
			// The icon loader and Landscape Seams Fix use tags.
			if (wrapped)
				return Child(wrapped)->SetPrivateData(a_guid, a_size, a_data);
			HandleCore::PrivateData entry{ .guid = a_guid };
			if (a_data)
				entry.bytes.assign(static_cast<const std::uint8_t*>(a_data), static_cast<const std::uint8_t*>(a_data) + a_size);
			KeepPrivateData(a_core, std::move(entry));
			return S_OK;
		}

		HRESULT SetPrivateDataInterface(HandleCore& a_core, REFGUID a_guid, const IUnknown* a_data)
		{
			if (const auto wrapped = a_core.Wrapped())
				return Child(wrapped)->SetPrivateDataInterface(a_guid, a_data);
			HandleCore::PrivateData entry{ .guid = a_guid };
			entry.held.copy_from(const_cast<IUnknown*>(a_data));
			KeepPrivateData(a_core, std::move(entry));
			return S_OK;
		}

		HRESULT GetPrivateData(HandleCore& a_core, REFGUID a_guid, UINT* a_size, void* a_data, void* a_caller)
		{
			// D3D11 answers the size alone without a buffer, and MORE_DATA when the entry doesn't fit.
			HRESULT result = S_OK;
			const auto fits = [&](std::size_t a_bytes) {
				const auto room = std::exchange(*a_size, static_cast<UINT>(a_bytes));
				result = a_data && room < a_bytes ? DXGI_ERROR_MORE_DATA : S_OK;
				return a_data && room >= a_bytes;
			};
			if (!a_core.Wrapped() && a_size) {
				std::lock_guard guard(a_core.privateLock);
				const auto& entries = a_core.privateData;
				if (const auto found = std::ranges::find_if(entries, [&](const auto& a_entry) { return a_entry.guid == a_guid; }); found != entries.end()) {
					if (!fits(found->held ? sizeof(IUnknown*) : found->bytes.size()))
						return result;
					if (found->held)
						found->held.copy_to(static_cast<IUnknown**>(a_data));
					else
						std::memcpy(a_data, found->bytes.data(), found->bytes.size());
					return S_OK;
				}
				// Many lookups ask every object, so a missing entry is no tripwire.
				if (!IsDebugName(a_guid)) {
					*a_size = 0;
					return DXGI_ERROR_NOT_FOUND;
				}
			}
			if (IsDebugName(a_guid)) {
				if (!a_size)
					return E_INVALIDARG;
				const auto name = a_core.Name();
				if (fits(name.size()))
					std::memcpy(a_data, name.data(), name.size());
				return result;
			}
			if (const auto wrapped = a_core.Enter("GetPrivateData", a_caller))
				return Child(wrapped)->GetPrivateData(a_guid, a_size, a_data);
			Zero(a_size);
			return E_FAIL;
		}
	}

	bool IsHandle(const void* a_object) { return Detail::CoreOf(a_object) != nullptr; }

	void InstallEngineObjects(const EngineObjects& a_objects)
	{
		static KeptObjects s_kept;
		s_kept.engine = a_objects;
		IUnknown* const handles[] = { a_objects.device, a_objects.context, a_objects.swapChain };
		for (std::size_t i = 0; i < std::size(handles); ++i) {
			handles[i]->AddRef();
			s_kept.entries[i] = { handles[i], Detail::CoreOf(handles[i]) };
		}
		g_kept.store(&s_kept, std::memory_order_release);
	}

	EngineObjects EngineHandles()
	{
		const auto* const kept = g_kept.load(std::memory_order_acquire);
		return kept ? kept->engine : EngineObjects{};
	}

	Info Describe(const void* a_object)
	{
		Info info;
		if (const auto* core = Detail::CoreOf(a_object)) {
			info.kind = core->kind;
			info.name = core->Name();
			info.graph = core->Graph();
		}
		return info;
	}

	IUnknown* WrappedOf(const void* a_object)
	{
		const auto* core = Detail::CoreOf(a_object);
		return core ? core->Wrapped().get() : nullptr;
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

	namespace
	{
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
		if (const auto* core = Detail::CoreOf(a_object); core && (core->Graph() || core->Wrapped()))
			return core->Graph();
		const auto tag = TagOf(a_object);
		return tag ? static_cast<GraphTag*>(tag.get())->Graph() : nullptr;
	}

	std::shared_ptr<org::RangeItem> GeometryOf(const void* a_object)
	{
		if (!a_object)
			return {};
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
		if (FAILED(child->SetPrivateDataInterface(kGraphTagGuid, tag.get()))) {
			logger::warn("[ORG] tripwire: AttachGraphResource: the object refused private data");
			return false;
		}
		return true;
	}

	namespace
	{
		/**
		 * @brief The handle at the end of a_core's chain of wrapped handles, with a_object, which keeps it, set to it. Native's kFRAMEBUFFER field wraps the back
		 * buffer handle the native swap chain gave the engine.
		 */
		const HandleCore* Innermost(const HandleCore* a_core, winrt::com_ptr<IUnknown>& a_object)
		{
			auto wrapped = a_core->Wrapped();
			while (const auto* const inner = Detail::CoreOf(wrapped.get())) {
				a_core = inner;
				a_object = std::move(wrapped);
				wrapped = a_core->Wrapped();
			}
			return a_core;
		}
	}

	IUnknown* WrappedObject(IUnknown* a_object)
	{
		const auto* core = Detail::CoreOf(a_object);
		if (!core)
			return a_object;
		winrt::com_ptr<IUnknown> held;
		core = Innermost(core, held);
		const auto wrapped = core->Wrapped();
		if (!wrapped) {
			static std::array<std::atomic<bool>, kKinds> warned{};
			if (!warned[static_cast<std::size_t>(core->kind)].exchange(true))
				// It took it from an engine field: its getters answer its own binds.
				logger::info("[ORG] foreign draws: another plugin passed a native {} (\"{}\"), which its own device gets as null", InterfaceName(core->kind),
					core->Name());
		}
		return wrapped.get();
	}

	IUnknown* UnwrapObject(IUnknown* a_object)
	{
		const auto* core = Detail::CoreOf(a_object);
		if (!core)
			return a_object;
		winrt::com_ptr<IUnknown> held;
		core = Innermost(core, held);
		if (const auto wrapped = core->Wrapped())
			return wrapped.get();
		return held ? held.get() : a_object;
	}

	namespace
	{
		/** @brief A view over an unbacked resource with nothing of its own to forward to is unbacked too. */
		template <class HandleT, class Desc, class I>
		winrt::com_ptr<I> MakeView(ID3D11Resource* a_resource, const Desc& a_desc, Options&& a_options, I* a_wrap)
		{
			auto view = HandleT::Make(std::move(a_options), a_wrap, a_resource, a_desc);
			if (view && !a_wrap && a_resource && IsUnbacked(a_resource))
				Detail::CoreOf(view.get())->unbacked.store(true, std::memory_order_release);
			return view;
		}

		template <class HandleT, class Desc>
		auto MakeUnbacked(const Desc& a_desc, Options&& a_options)
		{
			auto handle = HandleT::Make(std::move(a_options), nullptr, a_desc);
			Detail::CoreOf(handle.get())->unbacked.store(true, std::memory_order_release);
			return handle;
		}
	}

	winrt::com_ptr<ID3D11Texture1D> CreateTexture1D(const D3D11_TEXTURE1D_DESC& a_desc, Options a_options)
	{
		return Texture1DHandle::Make(std::move(a_options), nullptr, a_desc);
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
		return MakeView<ShaderResourceViewHandle>(a_resource, a_desc, std::move(a_options), a_wrap);
	}
	winrt::com_ptr<ID3D11RenderTargetView> CreateRenderTargetView(ID3D11Resource* a_resource, const D3D11_RENDER_TARGET_VIEW_DESC& a_desc, Options a_options,
		ID3D11RenderTargetView* a_wrap)
	{
		return MakeView<RenderTargetViewHandle>(a_resource, a_desc, std::move(a_options), a_wrap);
	}
	winrt::com_ptr<ID3D11DepthStencilView> CreateDepthStencilView(ID3D11Resource* a_resource, const D3D11_DEPTH_STENCIL_VIEW_DESC& a_desc, Options a_options,
		ID3D11DepthStencilView* a_wrap)
	{
		return MakeView<DepthStencilViewHandle>(a_resource, a_desc, std::move(a_options), a_wrap);
	}
	winrt::com_ptr<ID3D11UnorderedAccessView> CreateUnorderedAccessView(ID3D11Resource* a_resource, const D3D11_UNORDERED_ACCESS_VIEW_DESC& a_desc, Options a_options,
		ID3D11UnorderedAccessView* a_wrap)
	{
		return MakeView<UnorderedAccessViewHandle>(a_resource, a_desc, std::move(a_options), a_wrap);
	}
	winrt::com_ptr<ID3D11VertexShader> CreateVertexShader(Options a_options) { return VertexShaderHandle::Make(std::move(a_options), nullptr); }
	winrt::com_ptr<ID3D11PixelShader> CreatePixelShader(Options a_options) { return PixelShaderHandle::Make(std::move(a_options), nullptr); }
	winrt::com_ptr<ID3D11ComputeShader> CreateComputeShader(Options a_options) { return ComputeShaderHandle::Make(std::move(a_options), nullptr); }
	winrt::com_ptr<ID3D11InputLayout> CreateInputLayout(Options a_options) { return InputLayoutHandle::Make(std::move(a_options), nullptr); }
	winrt::com_ptr<ID3D11BlendState> CreateBlendState(const D3D11_BLEND_DESC& a_desc, Options a_options)
	{
		return BlendStateHandle::Make(std::move(a_options), nullptr, a_desc);
	}
	winrt::com_ptr<ID3D11DepthStencilState> CreateDepthStencilState(const D3D11_DEPTH_STENCIL_DESC& a_desc, Options a_options)
	{
		return DepthStencilStateHandle::Make(std::move(a_options), nullptr, a_desc);
	}
	winrt::com_ptr<ID3D11RasterizerState> CreateRasterizerState(const D3D11_RASTERIZER_DESC& a_desc, Options a_options)
	{
		return RasterizerStateHandle::Make(std::move(a_options), nullptr, a_desc);
	}
	winrt::com_ptr<ID3D11SamplerState> CreateSamplerState(const D3D11_SAMPLER_DESC& a_desc, Options a_options)
	{
		return SamplerStateHandle::Make(std::move(a_options), nullptr, a_desc);
	}
	winrt::com_ptr<ID3D11Query> CreateQuery(const D3D11_QUERY_DESC& a_desc, Options a_options)
	{
		return QueryHandle::Make(std::move(a_options), nullptr, a_desc);
	}
	winrt::com_ptr<ID3D11DeviceContext> CreateDeviceContext(Options a_options) { return DeviceContextHandle::Make(std::move(a_options), nullptr); }
	winrt::com_ptr<ID3D11Device> CreateDevice(Options a_options) { return DeviceHandle::Make(std::move(a_options), nullptr); }
	winrt::com_ptr<IDXGISwapChain> CreateSwapChain(Options a_options) { return SwapChainHandle::Make(std::move(a_options), nullptr); }
	winrt::com_ptr<ID3D11Texture2D> CreateUnbackedTexture2D(const D3D11_TEXTURE2D_DESC& a_desc, Options a_options)
	{
		return MakeUnbacked<Texture2DHandle>(a_desc, std::move(a_options));
	}
	winrt::com_ptr<ID3D11Texture3D> CreateUnbackedTexture3D(const D3D11_TEXTURE3D_DESC& a_desc, Options a_options)
	{
		return MakeUnbacked<Texture3DHandle>(a_desc, std::move(a_options));
	}

	bool IsUnbacked(const void* a_object)
	{
		const auto* core = Detail::CoreOf(a_object);
		return core && core->unbacked.load(std::memory_order_acquire);
	}

	namespace
	{
		template <class HandleT, class Interface, class Desc>
		void RetargetAs(Interface* a_handle, Target<Desc>&& a_target)
		{
			auto* core = Detail::CoreOf(a_handle);
			if (!core)
				RenderGraph::Fatal("tripwire retarget", "the object is not a tripwire handle");
			if (core->kind != HandleT::kKind)
				RenderGraph::Fatal("tripwire retarget", fmt::format("handle \"{}\" is a {}, not a {}", core->Name(), InterfaceName(core->kind), InterfaceName(HandleT::kKind)));
			if (!Frame::Boundary::InAdoptionPoint())
				RenderGraph::Fatal("tripwire retarget", fmt::format("handle \"{}\" was retargeted outside the frame's adoption point, or off the render owner", core->Name()));
			if (a_target.wrap && Detail::CoreOf(a_target.wrap) == core)
				RenderGraph::Fatal("tripwire retarget", fmt::format("handle \"{}\" was retargeted at itself", core->Name()));
			winrt::com_ptr<IUnknown> wrapped;
			wrapped.copy_from(a_target.wrap);
			// As Init, unless the object has a tag of its own already.
			if (wrapped && (a_target.graph || a_target.owner) && !Detail::CoreOf(wrapped.get()) && !TagOf(wrapped.get()))
				(void)AttachGraphResource(wrapped.get(), a_target.graph, a_target.owner);
			std::shared_ptr<const HandleState> state;
			if (a_target.graph || a_target.owner)
				state = std::make_shared<const HandleState>(std::move(a_target.graph), std::move(a_target.owner));
			{
				std::unique_lock guard(core->targetLock);
				static_cast<HandleT*>(a_handle)->desc = a_target.desc;
				core->state.swap(state);
				std::swap(core->wrapped, wrapped);
				core->unbacked.store(a_target.wrap == nullptr, std::memory_order_release);
			}
			// The GPU may still use the old ones.
			auto& runtime = RenderGraphRuntime::Get();
			if (auto* const old = wrapped.detach())
				runtime.ReleaseAtFrameEnd(std::shared_ptr<const void>(old, [](const void* a_object) { static_cast<IUnknown*>(const_cast<void*>(a_object))->Release(); }));
			runtime.ReleaseAtFrameEnd(std::move(state));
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
}
