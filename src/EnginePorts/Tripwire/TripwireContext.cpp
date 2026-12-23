// The tripwire's device context handle: the methods CS and the engine call on it.

#include "EnginePorts/Tripwire/GuestDevice.h"
#include "EnginePorts/Tripwire/PluginGaps.h"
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
		/**
		 * @brief Drops a context call that passes an unbacked handle, in both graph modes, before it reaches DXVK or a native
		 * service. Clears go silently, other work is a tap error.
		 */
		bool DropsUnbacked(const char* a_method, bool a_clear, std::initializer_list<const void*> a_objects)
		{
			for (const void* object : a_objects) {
				if (!object || !IsUnbacked(object))
					continue;
				if (!a_clear) {
					const auto name = Describe(object).name;
					Frame::Driver::NoteUnbackedUse(name, fmt::format("{} on the unbacked \"{}\" through the {} context", a_method, name, Frame::Driver::ModeName()));
				}
				return true;
			}
			return false;
		}

		/** @brief Another plugin's copy, update, map, clear or query on an engine resource, which does not happen. */
		void NoteDropped(const void* a_caller, const char* a_method)
		{
			PluginGaps::Note(a_caller, "ID3D11DeviceContext", a_method, "on an engine resource, dropped");
		}
	}

	// Another plugin's bind: forwarded to its thread's deferred context with handles unwrapped (ForeignDraws), and kept out of the
	// engine's binds, which CS reads.
#define TW_FOREIGN(Name, Call)                                                                     \
	if (const void* const twBinder = Detail::ThroughPatches(_ReturnAddress());                     \
		auto* const twForeign = ForeignDraws::For(twBinder, false)) {                              \
		[[maybe_unused]] ForeignDraws::Unwrapper twUnwrap{ .caller = twBinder, .method = #Name }; \
		return twForeign->Call;                                                                    \
	}

	// Another plugin's getter: answered from its thread's deferred context, where its binds are. The engine's and CS's calls read the
	// engine's binds. Guest mode answers a plugin the same only for the getters that pass true.
#define TW_FOREIGN_READ(InGuest, Call)                                                                               \
	if (auto* const twReader = ForeignDraws::Reader(Detail::ThroughPatches(_ReturnAddress()), InGuest))              \
		return twReader->Call

	// Native mode: another plugin's maps and queries on its own objects go to the immediate context of its own device
	// (ForeignDraws' side device), after the compute it recorded before it (RunCompute). An engine handle among the objects drops the
	// call, since that device cannot reach the engine's resources.
#define TW_FOREIGN_IMMEDIATE(Drop, Call, ...)                                  \
	if (twNative)                                                             \
		if (auto* const twSide = ForeignDraws::NativeImmediate(twCaller)) {   \
			if (ForeignDraws::AnyHandle({ __VA_ARGS__ })) {                   \
				NoteDropped(twCaller, twSite.method);                         \
				Drop;                                                         \
			}                                                                 \
			ForeignDraws::RunCompute();                                       \
			return twSide->Call;                                              \
		}

	// Native mode: another plugin's copy, update, resolve or mip generation. It goes to the same immediate context or into the plugin's
	// list, whichever keeps the plugin's order (ForeignDraws::OrderedWork), and is dropped when it writes an engine resource.
#define TW_FOREIGN_ORDERED(Destination, Source, Call)                                      \
	if (twNative && ForeignDraws::NativeImmediate(twCaller)) {                            \
		const ForeignDraws::OrderedWork twWork(twCaller, Destination, Source);            \
		if (!twWork.context)                                                              \
			return NoteDropped(twCaller, twSite.method);                                  \
		return twWork.Call;                                                               \
	}

	// Guest mode: another plugin's copy, update or mip generation into one of the engine's or CS's handles is dropped, as its clears
	// of them are. Its draws and dispatches go to its deferred context and run at the present, so a write forwarded to DXVK's context
	// at once would land out of order with them, inside the graph's frame (a post effect's result copied back into kMAIN before the
	// effect ran blackens the world). Reads from handles are still forwarded. Native mode drops them in TW_FOREIGN_ORDERED.
#define TW_FOREIGN_GUEST_WRITE(Drop, Destination)                                                                       \
	if (!twNative && (Destination) && IsHandle(Destination) && ForeignDraws::IsForeign(twCaller)) {                     \
		core.Record(twSite.slot, twSite.method, twCaller, false, "into an engine handle from another plugin, dropped"); \
		Drop;                                                                                                           \
	}

	// The work outside draws. A guest handle forwards it to DXVK's context; with nothing to forward to, it trips.
#define TW_CONTEXT_SITE(Name)                                                                                         \
	void* const twCaller = const_cast<void*>(                                                                         \
		Detail::ThroughPatches(_ReturnAddress()));                                                                    \
	[[maybe_unused]] const Detail::CallSite twSite{ &core, static_cast<std::uint16_t>(Slot::Name), #Name, twCaller }; \
	[[maybe_unused]] const NativeServices* const twNative = NativeOf(core)
#define TW_CONTEXT_FORWARD(Name, ...)                                                       \
	if (auto* const twWrapped = static_cast<ID3D11DeviceContext*>(core.Wrapped())) {       \
		if (core.watchAll)                                                                  \
			core.Record(static_cast<std::uint16_t>(Slot::Name), #Name, twCaller, true, {}); \
		return twWrapped->Name(__VA_ARGS__);                                                \
	}                                                                                       \
	core.Trip(static_cast<std::uint16_t>(Slot::Name), #Name, twCaller)

	HRESULT STDMETHODCALLTYPE DeviceContextHandle::QueryInterface(REFIID a_riid, void** a_out)
	{
		if (const auto* native = NativeOf(core); native && native->queryContext && a_out && a_riid == __uuidof(ID3DUserDefinedAnnotation))
			return native->queryContext(a_riid, a_out);
		if (NativeOf(core) && a_out && a_riid == __uuidof(ID3D10Multithread) && ForeignDraws::IsForeign(Detail::ThroughPatches(_ReturnAddress())))
			return ForeignDraws::QueryMultithread(static_cast<ID3D11DeviceContext*>(this), a_out);
		// A later context interface would bind and draw on DXVK's context past the handle, so it is refused in both modes.
		if (a_out && IsNativeUpgradeIid(a_riid)) {
			if (NativeOf(core))
				NoteUpgradeRefused(core, a_riid, _ReturnAddress());
			*a_out = nullptr;
			return E_NOINTERFACE;
		}
		return Detail::QueryInterface(core, static_cast<ID3D11DeviceContext*>(this), kIids, a_riid, a_out, _ReturnAddress());
	}

	HRESULT STDMETHODCALLTYPE DeviceContextHandle::Map(ID3D11Resource* a_resource, UINT a_subresource, D3D11_MAP a_type, UINT a_flags,
		D3D11_MAPPED_SUBRESOURCE* a_out)
	{
		TW_CONTEXT_SITE(Map);
		if (HRESULT twForeignResult = E_FAIL; ForeignDraws::Map(twCaller, a_resource, a_subresource, a_type, a_flags, a_out, twForeignResult))
			return twForeignResult;
		TW_FOREIGN_IMMEDIATE(Detail::Zero(a_out); return E_INVALIDARG, Map(a_resource, a_subresource, a_type, a_flags, a_out), a_resource);
		if (DropsUnbacked("Map", false, { a_resource })) {
			Detail::Zero(a_out);
			return E_INVALIDARG;
		}
		if (const auto* hooks = Detail::mapHooks.load(std::memory_order_acquire); hooks && hooks->map && (twNative || core.Wrapped()) && a_out &&
			hooks->map(twNative ? a_resource : Unwrap(a_resource), a_subresource, a_type, a_flags, a_out))
			return S_OK;
		if (twNative && twNative->map)
			return twNative->map(a_resource, a_subresource, a_type, a_flags, a_out);
		TW_CONTEXT_FORWARD(Map, Detail::UnwrapAt(a_resource, twSite), a_subresource, a_type, a_flags, a_out);
		Detail::Zero(a_out);
		return E_FAIL;
	}

	void STDMETHODCALLTYPE DeviceContextHandle::Unmap(ID3D11Resource* a_resource, UINT a_subresource)
	{
		TW_CONTEXT_SITE(Unmap);
		if (ForeignDraws::Unmap(a_resource, a_subresource))
			return;
		const ForeignDraws::SideWrite twWrite(twNative && ForeignDraws::NativeImmediate(twCaller) ? a_resource : nullptr);
		TW_FOREIGN_IMMEDIATE(return, Unmap(a_resource, a_subresource), a_resource);
		if (DropsUnbacked("Unmap", false, { a_resource }))
			return;
		if (const auto* hooks = Detail::mapHooks.load(std::memory_order_acquire); hooks && hooks->unmap && (twNative || core.Wrapped()) &&
			hooks->unmap(twNative ? a_resource : Unwrap(a_resource), a_subresource))
			return;
		if (twNative && twNative->unmap)
			return twNative->unmap(a_resource, a_subresource);
		TW_CONTEXT_FORWARD(Unmap, Detail::UnwrapAt(a_resource, twSite), a_subresource);
	}

	namespace
	{
		/**
		 * @brief Whether a_resource is a buffer only the GPU writes, with one of a_binds. For an engine handle with VERTEX_BUFFER that is
		 * a mesh's or a skin partition's. Another plugin that writes one, as a body morph uploaded straight to the GPU does, means it
		 * for the drawn mesh.
		 */
		bool GpuOnlyBuffer(ID3D11Resource* a_resource, UINT a_binds)
		{
			D3D11_RESOURCE_DIMENSION dimension = D3D11_RESOURCE_DIMENSION_UNKNOWN;
			a_resource->GetType(&dimension);
			if (dimension != D3D11_RESOURCE_DIMENSION_BUFFER)
				return false;
			D3D11_BUFFER_DESC desc{};
			static_cast<ID3D11Buffer*>(a_resource)->GetDesc(&desc);
			return (desc.BindFlags & a_binds) && desc.Usage == D3D11_USAGE_DEFAULT && !desc.CPUAccessFlags;
		}

		bool EngineVertexBuffer(ID3D11Resource* a_resource) { return GpuOnlyBuffer(a_resource, D3D11_BIND_VERTEX_BUFFER); }
		bool StaticGeometryBuffer(ID3D11Resource* a_resource) { return GpuOnlyBuffer(a_resource, D3D11_BIND_VERTEX_BUFFER | D3D11_BIND_INDEX_BUFFER); }

		std::atomic<std::uint64_t> foreignVertexWrites{ 0 }, foreignVertexDrops{ 0 };
	}

	void STDMETHODCALLTYPE DeviceContextHandle::UpdateSubresource(ID3D11Resource* a_resource, UINT a_subresource, const D3D11_BOX* a_box, const void* a_data,
		UINT a_rowPitch, UINT a_depthPitch)
	{
		TW_CONTEXT_SITE(UpdateSubresource);
		// Another plugin's write into an engine vertex buffer is applied, not dropped as its other writes into engine handles are.
		// CS draws the engine's meshes from these buffers, so the write reaches every pass that reads them. It needs no order with the
		// plugin's draw lists: a vertex write only has to land before the draws that read it. A geometry pool object takes it through the
		// graph's uploads, from any thread. Native orders any other buffer's copy behind the GPU's use of it, from any thread. Guest
		// forwards it to DXVK's immediate context, which only the main thread may use.
		if (a_resource && a_data && IsHandle(a_resource) && ForeignDraws::IsForeign(twCaller) && EngineVertexBuffer(a_resource)) {
			auto* const buffer = static_cast<ID3D11Buffer*>(a_resource);
			D3D11_BUFFER_DESC desc{};
			buffer->GetDesc(&desc);
			const std::uint64_t from = a_box ? a_box->left : 0;
			const std::uint64_t size = a_box ? std::uint64_t(a_box->right) - a_box->left : desc.ByteWidth;
			const bool pooled = size && Buffers::WriteGeometry(buffer, from, a_data, size);
			const bool applied = pooled || (twNative ? twNative->updateSubresource != nullptr : ::FrameAnchors::IsMainThread() && core.Wrapped());
			if (!applied) {
				if (foreignVertexDrops.fetch_add(1, std::memory_order_relaxed) == 0)
					logger::warn("[Tripwire] another plugin wrote an engine vertex buffer off the main thread in guest mode; dropped (logged once)");
				core.Record(twSite.slot, twSite.method, twCaller, false, "into an engine vertex buffer off the main thread, dropped");
				return;
			}
			if (foreignVertexWrites.fetch_add(1, std::memory_order_relaxed) == 0)
				logger::info("[Tripwire] another plugin writes engine vertex buffers (a GPU body morph); the writes are applied");
			if (pooled)
				return;
			if (twNative)
				return twNative->updateSubresource(a_resource, a_subresource, a_box, a_data, a_rowPitch, a_depthPitch);
			if (DropsUnbacked("UpdateSubresource", false, { a_resource }))
				return;
			TW_CONTEXT_FORWARD(UpdateSubresource, Detail::UnwrapAt(a_resource, twSite), a_subresource, a_box, a_data, a_rowPitch, a_depthPitch);
			return;
		}
		// A plugin's own static buffer has a copy in the geometry pool, which the graph draws. The write below updates only the plugin's.
		if (a_resource && a_data && !IsHandle(a_resource) && ForeignDraws::IsForeign(twCaller) && StaticGeometryBuffer(a_resource)) {
			auto* const buffer = static_cast<ID3D11Buffer*>(a_resource);
			D3D11_BUFFER_DESC desc{};
			buffer->GetDesc(&desc);
			const std::uint64_t from = a_box ? a_box->left : 0;
			Buffers::WriteGeometry(buffer, from, a_data, a_box ? std::uint64_t(a_box->right) - a_box->left : desc.ByteWidth);
		}
		TW_FOREIGN_ORDERED(a_resource, nullptr, Update(a_subresource, a_box, a_data, a_rowPitch, a_depthPitch));
		TW_FOREIGN_GUEST_WRITE(return, a_resource);
		if (DropsUnbacked("UpdateSubresource", false, { a_resource }))
			return;
		if (twNative && twNative->updateSubresource)
			return twNative->updateSubresource(a_resource, a_subresource, a_box, a_data, a_rowPitch, a_depthPitch);
		TW_CONTEXT_FORWARD(UpdateSubresource, Detail::UnwrapAt(a_resource, twSite), a_subresource, a_box, a_data, a_rowPitch, a_depthPitch);
	}

	void STDMETHODCALLTYPE DeviceContextHandle::CopyResource(ID3D11Resource* a_destination, ID3D11Resource* a_source)
	{
		TW_CONTEXT_SITE(CopyResource);
		TW_FOREIGN_ORDERED(a_destination, a_source, context->CopyResource(a_destination, twWork.source));
		TW_FOREIGN_GUEST_WRITE(return, a_destination);
		if (DropsUnbacked("CopyResource", false, { a_destination, a_source }))
			return;
		if (twNative && twNative->copyResource)
			return twNative->copyResource(a_destination, a_source);
		if (const auto hook = Detail::guestCopyHook.load(std::memory_order_acquire); hook && core.Wrapped() && hook(a_destination, a_source))
			return;
		TW_CONTEXT_FORWARD(CopyResource, Detail::UnwrapAt(a_destination, twSite), Detail::UnwrapAt(a_source, twSite));
	}

	void STDMETHODCALLTYPE DeviceContextHandle::CopySubresourceRegion(ID3D11Resource* a_destination, UINT a_destinationSubresource, UINT a_x, UINT a_y, UINT a_z,
		ID3D11Resource* a_source, UINT a_sourceSubresource, const D3D11_BOX* a_box)
	{
		TW_CONTEXT_SITE(CopySubresourceRegion);
		TW_FOREIGN_ORDERED(a_destination, a_source,
			context->CopySubresourceRegion(a_destination, a_destinationSubresource, a_x, a_y, a_z, twWork.source, a_sourceSubresource, a_box));
		TW_FOREIGN_GUEST_WRITE(return, a_destination);
		if (DropsUnbacked("CopySubresourceRegion", false, { a_destination, a_source }))
			return;
		if (twNative && twNative->copySubresourceRegion)
			return twNative->copySubresourceRegion(a_destination, a_destinationSubresource, a_x, a_y, a_z, a_source, a_sourceSubresource, a_box);
		TW_CONTEXT_FORWARD(CopySubresourceRegion, Detail::UnwrapAt(a_destination, twSite), a_destinationSubresource, a_x, a_y, a_z,
			Detail::UnwrapAt(a_source, twSite), a_sourceSubresource, a_box);
	}

	void STDMETHODCALLTYPE DeviceContextHandle::GenerateMips(ID3D11ShaderResourceView* a_view)
	{
		TW_CONTEXT_SITE(GenerateMips);
		winrt::com_ptr<ID3D11Resource> twMipsResource;
		if (twNative && a_view && ForeignDraws::NativeImmediate(twCaller)) {
			if (IsHandle(a_view))
				return NoteDropped(twCaller, twSite.method);
			a_view->GetResource(twMipsResource.put());
		}
		TW_FOREIGN_ORDERED(twMipsResource.get(), nullptr, context->GenerateMips(a_view));
		TW_FOREIGN_GUEST_WRITE(return, a_view);
		if (DropsUnbacked("GenerateMips", false, { a_view }))
			return;
		if (twNative && twNative->generateMips)
			return twNative->generateMips(a_view);
		TW_CONTEXT_FORWARD(GenerateMips, Detail::UnwrapAt(a_view, twSite));
	}

	void STDMETHODCALLTYPE DeviceContextHandle::ResolveSubresource(ID3D11Resource* a_destination, UINT a_destinationSubresource, ID3D11Resource* a_source,
		UINT a_sourceSubresource, DXGI_FORMAT a_format)
	{
		TW_CONTEXT_SITE(ResolveSubresource);
		TW_FOREIGN_ORDERED(a_destination, a_source,
			context->ResolveSubresource(a_destination, a_destinationSubresource, twWork.source, a_sourceSubresource, a_format));
		// The engine resolves nothing, so only another plugin's call goes anywhere.
		if (auto* const twForeign = ForeignDraws::For(twCaller, false))
			return twForeign->ResolveSubresource(ForeignDraws::Plain(a_destination), a_destinationSubresource, ForeignDraws::Plain(a_source), a_sourceSubresource,
				a_format);
		core.Trip(twSite.slot, twSite.method, twCaller);
	}

	void STDMETHODCALLTYPE DeviceContextHandle::ClearRenderTargetView(ID3D11RenderTargetView* a_view, const FLOAT a_color[4])
	{
		TW_CONTEXT_SITE(ClearRenderTargetView);
		if (auto* const twForeign = ForeignDraws::For(twCaller, false)) {
			if (!IsHandle(a_view)) {
				ForeignDraws::NoteClear(a_view);
				twForeign->ClearRenderTargetView(a_view, a_color);
				ForeignDraws::NoteListWrite(a_view);
			} else {
				NoteDropped(twCaller, "ClearRenderTargetView");
			}
			return;
		}
		if (DropsUnbacked("ClearRenderTargetView", true, { a_view }))
			return;
		if (twNative && twNative->clearRenderTargetView)
			return twNative->clearRenderTargetView(a_view, a_color);
		TW_CONTEXT_FORWARD(ClearRenderTargetView, Detail::UnwrapAt(a_view, twSite), a_color);
	}

	void STDMETHODCALLTYPE DeviceContextHandle::ClearUnorderedAccessViewUint(ID3D11UnorderedAccessView* a_view, const UINT a_values[4])
	{
		TW_CONTEXT_SITE(ClearUnorderedAccessViewUint);
		if (auto* const twForeign = ForeignDraws::For(twCaller, false)) {
			if (!IsHandle(a_view)) {
				ForeignDraws::NoteClear(a_view);
				twForeign->ClearUnorderedAccessViewUint(a_view, a_values);
				ForeignDraws::NoteListWrite(a_view);
			} else {
				NoteDropped(twCaller, "ClearUnorderedAccessViewUint");
			}
			return;
		}
		if (DropsUnbacked("ClearUnorderedAccessViewUint", true, { a_view }))
			return;
		if (twNative && twNative->clearUnorderedAccessViewUint)
			return twNative->clearUnorderedAccessViewUint(a_view, a_values);
		TW_CONTEXT_FORWARD(ClearUnorderedAccessViewUint, Detail::UnwrapAt(a_view, twSite), a_values);
	}

	void STDMETHODCALLTYPE DeviceContextHandle::ClearUnorderedAccessViewFloat(ID3D11UnorderedAccessView* a_view, const FLOAT a_values[4])
	{
		TW_CONTEXT_SITE(ClearUnorderedAccessViewFloat);
		if (auto* const twForeign = ForeignDraws::For(twCaller, false)) {
			if (!IsHandle(a_view)) {
				ForeignDraws::NoteClear(a_view);
				twForeign->ClearUnorderedAccessViewFloat(a_view, a_values);
				ForeignDraws::NoteListWrite(a_view);
			} else {
				NoteDropped(twCaller, "ClearUnorderedAccessViewFloat");
			}
			return;
		}
		if (DropsUnbacked("ClearUnorderedAccessViewFloat", true, { a_view }))
			return;
		if (twNative && twNative->clearUnorderedAccessViewFloat)
			return twNative->clearUnorderedAccessViewFloat(a_view, a_values);
		TW_CONTEXT_FORWARD(ClearUnorderedAccessViewFloat, Detail::UnwrapAt(a_view, twSite), a_values);
	}

	void STDMETHODCALLTYPE DeviceContextHandle::ClearDepthStencilView(ID3D11DepthStencilView* a_view, UINT a_flags, FLOAT a_depth, UINT8 a_stencil)
	{
		TW_CONTEXT_SITE(ClearDepthStencilView);
		if (auto* const twForeign = ForeignDraws::For(twCaller, false)) {
			if (!IsHandle(a_view)) {
				// Draws on either kind of target may test against it, so it doesn't cut the list.
				ForeignDraws::NoteKept();
				twForeign->ClearDepthStencilView(a_view, a_flags, a_depth, a_stencil);
			} else {
				NoteDropped(twCaller, "ClearDepthStencilView");
			}
			return;
		}
		if (DropsUnbacked("ClearDepthStencilView", true, { a_view }))
			return;
		if (twNative && twNative->clearDepthStencilView)
			return twNative->clearDepthStencilView(a_view, a_flags, a_depth, a_stencil);
		TW_CONTEXT_FORWARD(ClearDepthStencilView, Detail::UnwrapAt(a_view, twSite), a_flags, a_depth, a_stencil);
	}

	void STDMETHODCALLTYPE DeviceContextHandle::Begin(ID3D11Asynchronous* a_query)
	{
		TW_CONTEXT_SITE(Begin);
		TW_FOREIGN_IMMEDIATE(return, Begin(a_query), a_query);
		// Native mode does not measure intervals, so Begin records nothing.
		if (twNative && twNative->end)
			return;
		TW_CONTEXT_FORWARD(Begin, Detail::UnwrapAt(a_query, twSite));
	}

	void STDMETHODCALLTYPE DeviceContextHandle::End(ID3D11Asynchronous* a_query)
	{
		TW_CONTEXT_SITE(End);
		TW_FOREIGN_IMMEDIATE(return, End(a_query), a_query);
		if (twNative && twNative->end)
			return twNative->end(a_query);
		TW_CONTEXT_FORWARD(End, Detail::UnwrapAt(a_query, twSite));
	}

	HRESULT STDMETHODCALLTYPE DeviceContextHandle::GetData(ID3D11Asynchronous* a_query, void* a_data, UINT a_size, UINT a_flags)
	{
		TW_CONTEXT_SITE(GetData);
		TW_FOREIGN_IMMEDIATE(Detail::ZeroBytes(a_data, a_size); return E_INVALIDARG, GetData(a_query, a_data, a_size, a_flags), a_query);
		if (twNative && twNative->getData)
			return twNative->getData(a_query, a_data, a_size, a_flags);
		TW_CONTEXT_FORWARD(GetData, Detail::UnwrapAt(a_query, twSite), a_data, a_size, a_flags);
		Detail::ZeroBytes(a_data, a_size);
		return E_FAIL;
	}

	void STDMETHODCALLTYPE DeviceContextHandle::VSSetShaderResources(UINT a_start, UINT a_count, ID3D11ShaderResourceView* const* a_items)
	{
		TW_FOREIGN(VSSetShaderResources, VSSetShaderResources(a_start, a_count, twUnwrap.Array(a_items, a_count)));
		Store(bindings.vs.srvs, a_start, a_count, a_items);
	}

	void STDMETHODCALLTYPE DeviceContextHandle::VSGetShaderResources(UINT a_start, UINT a_count, ID3D11ShaderResourceView** a_out)
	{
		TW_FOREIGN_READ(false, VSGetShaderResources(a_start, a_count, a_out));
		Load(bindings.vs.srvs, a_start, a_count, a_out);
	}

	void STDMETHODCALLTYPE DeviceContextHandle::PSSetShaderResources(UINT a_start, UINT a_count, ID3D11ShaderResourceView* const* a_items)
	{
		TW_FOREIGN(PSSetShaderResources, PSSetShaderResources(a_start, a_count, twUnwrap.Array(a_items, a_count)));
		Store(bindings.ps.srvs, a_start, a_count, a_items);
	}

	void STDMETHODCALLTYPE DeviceContextHandle::PSGetShaderResources(UINT a_start, UINT a_count, ID3D11ShaderResourceView** a_out)
	{
		TW_FOREIGN_READ(false, PSGetShaderResources(a_start, a_count, a_out));
		Load(bindings.ps.srvs, a_start, a_count, a_out);
	}

	void STDMETHODCALLTYPE DeviceContextHandle::CSSetShaderResources(UINT a_start, UINT a_count, ID3D11ShaderResourceView* const* a_items)
	{
		TW_FOREIGN(CSSetShaderResources, CSSetShaderResources(a_start, a_count, twUnwrap.Array(a_items, a_count)));
		Store(bindings.cs.srvs, a_start, a_count, a_items);
	}

	void STDMETHODCALLTYPE DeviceContextHandle::CSGetShaderResources(UINT a_start, UINT a_count, ID3D11ShaderResourceView** a_out)
	{
		TW_FOREIGN_READ(false, CSGetShaderResources(a_start, a_count, a_out));
		Load(bindings.cs.srvs, a_start, a_count, a_out);
	}

	void STDMETHODCALLTYPE DeviceContextHandle::VSSetConstantBuffers(UINT a_start, UINT a_count, ID3D11Buffer* const* a_items)
	{
		TW_FOREIGN(VSSetConstantBuffers, VSSetConstantBuffers(a_start, a_count, twUnwrap.Array(a_items, a_count)));
		Store(bindings.vs.cbs, a_start, a_count, a_items);
	}

	void STDMETHODCALLTYPE DeviceContextHandle::VSGetConstantBuffers(UINT a_start, UINT a_count, ID3D11Buffer** a_out)
	{
		TW_FOREIGN_READ(false, VSGetConstantBuffers(a_start, a_count, a_out));
		Load(bindings.vs.cbs, a_start, a_count, a_out);
	}

	void STDMETHODCALLTYPE DeviceContextHandle::PSSetConstantBuffers(UINT a_start, UINT a_count, ID3D11Buffer* const* a_items)
	{
		TW_FOREIGN(PSSetConstantBuffers, PSSetConstantBuffers(a_start, a_count, twUnwrap.Array(a_items, a_count)));
		Store(bindings.ps.cbs, a_start, a_count, a_items);
	}

	void STDMETHODCALLTYPE DeviceContextHandle::PSGetConstantBuffers(UINT a_start, UINT a_count, ID3D11Buffer** a_out)
	{
		TW_FOREIGN_READ(false, PSGetConstantBuffers(a_start, a_count, a_out));
		Load(bindings.ps.cbs, a_start, a_count, a_out);
	}

	void STDMETHODCALLTYPE DeviceContextHandle::CSSetConstantBuffers(UINT a_start, UINT a_count, ID3D11Buffer* const* a_items)
	{
		TW_FOREIGN(CSSetConstantBuffers, CSSetConstantBuffers(a_start, a_count, twUnwrap.Array(a_items, a_count)));
		Store(bindings.cs.cbs, a_start, a_count, a_items);
	}

	void STDMETHODCALLTYPE DeviceContextHandle::CSGetConstantBuffers(UINT a_start, UINT a_count, ID3D11Buffer** a_out)
	{
		TW_FOREIGN_READ(false, CSGetConstantBuffers(a_start, a_count, a_out));
		Load(bindings.cs.cbs, a_start, a_count, a_out);
	}

	void STDMETHODCALLTYPE DeviceContextHandle::VSSetSamplers(UINT a_start, UINT a_count, ID3D11SamplerState* const* a_items)
	{
		TW_FOREIGN(VSSetSamplers, VSSetSamplers(a_start, a_count, twUnwrap.Array(a_items, a_count)));
		Store(bindings.vs.samplers, a_start, a_count, a_items);
	}

	void STDMETHODCALLTYPE DeviceContextHandle::VSGetSamplers(UINT a_start, UINT a_count, ID3D11SamplerState** a_out)
	{
		TW_FOREIGN_READ(false, VSGetSamplers(a_start, a_count, a_out));
		Load(bindings.vs.samplers, a_start, a_count, a_out);
	}

	void STDMETHODCALLTYPE DeviceContextHandle::PSSetSamplers(UINT a_start, UINT a_count, ID3D11SamplerState* const* a_items)
	{
		TW_FOREIGN(PSSetSamplers, PSSetSamplers(a_start, a_count, twUnwrap.Array(a_items, a_count)));
		Store(bindings.ps.samplers, a_start, a_count, a_items);
	}

	void STDMETHODCALLTYPE DeviceContextHandle::PSGetSamplers(UINT a_start, UINT a_count, ID3D11SamplerState** a_out)
	{
		TW_FOREIGN_READ(false, PSGetSamplers(a_start, a_count, a_out));
		Load(bindings.ps.samplers, a_start, a_count, a_out);
	}

	void STDMETHODCALLTYPE DeviceContextHandle::CSSetSamplers(UINT a_start, UINT a_count, ID3D11SamplerState* const* a_items)
	{
		TW_FOREIGN(CSSetSamplers, CSSetSamplers(a_start, a_count, twUnwrap.Array(a_items, a_count)));
		Store(bindings.cs.samplers, a_start, a_count, a_items);
	}

	void STDMETHODCALLTYPE DeviceContextHandle::CSGetSamplers(UINT a_start, UINT a_count, ID3D11SamplerState** a_out)
	{
		TW_FOREIGN_READ(false, CSGetSamplers(a_start, a_count, a_out));
		Load(bindings.cs.samplers, a_start, a_count, a_out);
	}

	void STDMETHODCALLTYPE DeviceContextHandle::VSSetShader(ID3D11VertexShader* a_shader, ID3D11ClassInstance* const* a_instances, UINT a_instanceCount)
	{
		TW_FOREIGN(VSSetShader, VSSetShader(twUnwrap.Essential(a_shader), a_instances, a_instanceCount));
		std::lock_guard guard(bindings.lock);
		bindings.vsShader.copy_from(a_shader);
	}

	void STDMETHODCALLTYPE DeviceContextHandle::VSGetShader(ID3D11VertexShader** a_out, ID3D11ClassInstance** a_instances, UINT* a_instanceCount)
	{
		TW_FOREIGN_READ(false, VSGetShader(a_out, a_instances, a_instanceCount));
		// The handle has no class linkage.
		if (a_instances && a_instanceCount)
			Detail::ZeroN(a_instances, *a_instanceCount);
		Detail::Zero(a_instanceCount);
		std::lock_guard guard(bindings.lock);
		if (a_out)
			*a_out = nullptr;
		if (a_out && bindings.vsShader)
			bindings.vsShader.copy_to(a_out);
	}

	void STDMETHODCALLTYPE DeviceContextHandle::PSSetShader(ID3D11PixelShader* a_shader, ID3D11ClassInstance* const* a_instances, UINT a_instanceCount)
	{
		TW_FOREIGN(PSSetShader, PSSetShader(twUnwrap.Essential(a_shader), a_instances, a_instanceCount));
		std::lock_guard guard(bindings.lock);
		bindings.psShader.copy_from(a_shader);
	}

	void STDMETHODCALLTYPE DeviceContextHandle::PSGetShader(ID3D11PixelShader** a_out, ID3D11ClassInstance** a_instances, UINT* a_instanceCount)
	{
		TW_FOREIGN_READ(false, PSGetShader(a_out, a_instances, a_instanceCount));
		// The handle has no class linkage.
		if (a_instances && a_instanceCount)
			Detail::ZeroN(a_instances, *a_instanceCount);
		Detail::Zero(a_instanceCount);
		std::lock_guard guard(bindings.lock);
		if (a_out)
			*a_out = nullptr;
		if (a_out && bindings.psShader)
			bindings.psShader.copy_to(a_out);
	}

	void STDMETHODCALLTYPE DeviceContextHandle::CSSetShader(ID3D11ComputeShader* a_shader, ID3D11ClassInstance* const* a_instances, UINT a_instanceCount)
	{
		TW_FOREIGN(CSSetShader, CSSetShader(twUnwrap.Essential(a_shader), a_instances, a_instanceCount));
		std::lock_guard guard(bindings.lock);
		bindings.csShader.copy_from(a_shader);
	}

	void STDMETHODCALLTYPE DeviceContextHandle::CSGetShader(ID3D11ComputeShader** a_out, ID3D11ClassInstance** a_instances, UINT* a_instanceCount)
	{
		TW_FOREIGN_READ(false, CSGetShader(a_out, a_instances, a_instanceCount));
		// The handle has no class linkage.
		if (a_instances && a_instanceCount)
			Detail::ZeroN(a_instances, *a_instanceCount);
		Detail::Zero(a_instanceCount);
		std::lock_guard guard(bindings.lock);
		if (a_out)
			*a_out = nullptr;
		if (a_out && bindings.csShader)
			bindings.csShader.copy_to(a_out);
	}

	void STDMETHODCALLTYPE DeviceContextHandle::GSSetShader(ID3D11GeometryShader* a_shader, ID3D11ClassInstance* const* a_instances, UINT a_instanceCount)
	{
		TW_FOREIGN(GSSetShader, GSSetShader(twUnwrap.Essential(a_shader), a_instances, a_instanceCount));
		std::lock_guard guard(bindings.lock);
		bindings.gsShader.copy_from(a_shader);
	}

	void STDMETHODCALLTYPE DeviceContextHandle::GSGetShader(ID3D11GeometryShader** a_out, ID3D11ClassInstance** a_instances, UINT* a_instanceCount)
	{
		TW_FOREIGN_READ(false, GSGetShader(a_out, a_instances, a_instanceCount));
		// The handle has no class linkage.
		if (a_instances && a_instanceCount)
			Detail::ZeroN(a_instances, *a_instanceCount);
		Detail::Zero(a_instanceCount);
		std::lock_guard guard(bindings.lock);
		if (a_out)
			*a_out = nullptr;
		if (a_out && bindings.gsShader)
			bindings.gsShader.copy_to(a_out);
	}

	void STDMETHODCALLTYPE DeviceContextHandle::HSSetShader(ID3D11HullShader* a_shader, ID3D11ClassInstance* const* a_instances, UINT a_instanceCount)
	{
		TW_FOREIGN(HSSetShader, HSSetShader(twUnwrap.Essential(a_shader), a_instances, a_instanceCount));
		std::lock_guard guard(bindings.lock);
		bindings.hsShader.copy_from(a_shader);
	}

	void STDMETHODCALLTYPE DeviceContextHandle::HSGetShader(ID3D11HullShader** a_out, ID3D11ClassInstance** a_instances, UINT* a_instanceCount)
	{
		TW_FOREIGN_READ(false, HSGetShader(a_out, a_instances, a_instanceCount));
		// The handle has no class linkage.
		if (a_instances && a_instanceCount)
			Detail::ZeroN(a_instances, *a_instanceCount);
		Detail::Zero(a_instanceCount);
		std::lock_guard guard(bindings.lock);
		if (a_out)
			*a_out = nullptr;
		if (a_out && bindings.hsShader)
			bindings.hsShader.copy_to(a_out);
	}

	void STDMETHODCALLTYPE DeviceContextHandle::DSSetShader(ID3D11DomainShader* a_shader, ID3D11ClassInstance* const* a_instances, UINT a_instanceCount)
	{
		TW_FOREIGN(DSSetShader, DSSetShader(twUnwrap.Essential(a_shader), a_instances, a_instanceCount));
		std::lock_guard guard(bindings.lock);
		bindings.dsShader.copy_from(a_shader);
	}

	void STDMETHODCALLTYPE DeviceContextHandle::DSGetShader(ID3D11DomainShader** a_out, ID3D11ClassInstance** a_instances, UINT* a_instanceCount)
	{
		TW_FOREIGN_READ(false, DSGetShader(a_out, a_instances, a_instanceCount));
		// The handle has no class linkage.
		if (a_instances && a_instanceCount)
			Detail::ZeroN(a_instances, *a_instanceCount);
		Detail::Zero(a_instanceCount);
		std::lock_guard guard(bindings.lock);
		if (a_out)
			*a_out = nullptr;
		if (a_out && bindings.dsShader)
			bindings.dsShader.copy_to(a_out);
	}

	void STDMETHODCALLTYPE DeviceContextHandle::CSSetUnorderedAccessViews(UINT a_start, UINT a_count, ID3D11UnorderedAccessView* const* a_views, const UINT* a_initialCounts)
	{
		if (const void* const twBinder = Detail::ThroughPatches(_ReturnAddress()); auto* const twForeign = ForeignDraws::For(twBinder, false)) {
			// A UAV of a watched side texture: the list writes it.
			for (UINT i = 0; a_views && i < a_count; ++i)
				if (a_views[i] && !IsHandle(a_views[i]))
					ForeignDraws::NoteListWrite(a_views[i]);
			ForeignDraws::Unwrapper twUnwrap{ .caller = twBinder, .method = "CSSetUnorderedAccessViews" };
			return twForeign->CSSetUnorderedAccessViews(a_start, a_count, twUnwrap.Array(a_views, a_count), a_initialCounts);
		}
		Store(bindings.csUavs, a_start, a_count, a_views);
	}

	void STDMETHODCALLTYPE DeviceContextHandle::CSGetUnorderedAccessViews(UINT a_start, UINT a_count, ID3D11UnorderedAccessView** a_out)
	{
		TW_FOREIGN_READ(false, CSGetUnorderedAccessViews(a_start, a_count, a_out));
		Load(bindings.csUavs, a_start, a_count, a_out);
	}

	void STDMETHODCALLTYPE DeviceContextHandle::OMSetRenderTargets(UINT a_count, ID3D11RenderTargetView* const* a_views, ID3D11DepthStencilView* a_depth)
	{
		if (auto* const twForeign = ForeignDraws::For(Detail::ThroughPatches(_ReturnAddress()),
				false))
			return ForeignDraws::SetRenderTargets(twForeign, a_count, a_views, a_depth);
		// D3D11 unbinds every target past a_count.
		std::lock_guard guard(bindings.lock);
		for (UINT i = 0; i < bindings.rtvs.size(); ++i)
			bindings.rtvs[i].copy_from(a_views && i < a_count ? a_views[i] : nullptr);
		bindings.dsv.copy_from(a_depth);
	}

	void STDMETHODCALLTYPE DeviceContextHandle::OMGetRenderTargets(UINT a_count, ID3D11RenderTargetView** a_views, ID3D11DepthStencilView** a_depth)
	{
		// Another plugin's draws go to its thread's deferred context, so the target it would save or draw on is the one bound there.
		TW_FOREIGN_READ(true, OMGetRenderTargets(a_count, a_views, a_depth));
		Load(bindings.rtvs, 0, a_count, a_views);
		std::lock_guard guard(bindings.lock);
		if (a_depth) {
			*a_depth = nullptr;
			if (bindings.dsv)
				bindings.dsv.copy_to(a_depth);
		}
	}

	void STDMETHODCALLTYPE DeviceContextHandle::OMSetBlendState(ID3D11BlendState* a_state, const FLOAT a_factor[4], UINT a_sampleMask)
	{
		if (const void* const twBinder = Detail::ThroughPatches(_ReturnAddress()); auto* const twForeign = ForeignDraws::For(twBinder, false)) {
			const ForeignDraws::Unwrapper twUnwrap{ .caller = twBinder, .method = "OMSetBlendState" };
			return ForeignDraws::SetBlendState(twForeign, twUnwrap.Plain(a_state), a_factor, a_sampleMask);
		}
		std::lock_guard guard(bindings.lock);
		bindings.blend.copy_from(a_state);
		for (int i = 0; i < 4; ++i)
			bindings.blendFactor[i] = a_factor ? a_factor[i] : 1.0f;
		bindings.sampleMask = a_sampleMask;
	}

	void STDMETHODCALLTYPE DeviceContextHandle::OMGetBlendState(ID3D11BlendState** a_state, FLOAT a_factor[4], UINT* a_sampleMask)
	{
		if (ForeignDraws::Reader(Detail::ThroughPatches(_ReturnAddress())))
			return ForeignDraws::GetBlendState(a_state, a_factor, a_sampleMask);
		std::lock_guard guard(bindings.lock);
		if (a_state) {
			*a_state = nullptr;
			if (bindings.blend)
				bindings.blend.copy_to(a_state);
		}
		if (a_factor)
			for (int i = 0; i < 4; ++i)
				a_factor[i] = bindings.blendFactor[i];
		if (a_sampleMask)
			*a_sampleMask = bindings.sampleMask;
	}

	void STDMETHODCALLTYPE DeviceContextHandle::OMSetDepthStencilState(ID3D11DepthStencilState* a_state, UINT a_stencilRef)
	{
		TW_FOREIGN(OMSetDepthStencilState, OMSetDepthStencilState(twUnwrap.Plain(a_state), a_stencilRef));
		std::lock_guard guard(bindings.lock);
		bindings.depthStencil.copy_from(a_state);
		bindings.stencilRef = a_stencilRef;
	}

	void STDMETHODCALLTYPE DeviceContextHandle::OMGetDepthStencilState(ID3D11DepthStencilState** a_state, UINT* a_stencilRef)
	{
		TW_FOREIGN_READ(false, OMGetDepthStencilState(a_state, a_stencilRef));
		std::lock_guard guard(bindings.lock);
		if (a_state) {
			*a_state = nullptr;
			if (bindings.depthStencil)
				bindings.depthStencil.copy_to(a_state);
		}
		if (a_stencilRef)
			*a_stencilRef = bindings.stencilRef;
	}

	void STDMETHODCALLTYPE DeviceContextHandle::RSSetState(ID3D11RasterizerState* a_state)
	{
		TW_FOREIGN(RSSetState, RSSetState(twUnwrap.Plain(a_state)));
		std::lock_guard guard(bindings.lock);
		bindings.rasterizer.copy_from(a_state);
	}

	void STDMETHODCALLTYPE DeviceContextHandle::RSGetState(ID3D11RasterizerState** a_state)
	{
		TW_FOREIGN_READ(false, RSGetState(a_state));
		std::lock_guard guard(bindings.lock);
		if (a_state) {
			*a_state = nullptr;
			if (bindings.rasterizer)
				bindings.rasterizer.copy_to(a_state);
		}
	}

	void STDMETHODCALLTYPE DeviceContextHandle::RSSetViewports(UINT a_count, const D3D11_VIEWPORT* a_viewports)
	{
		TW_FOREIGN(RSSetViewports, RSSetViewports(a_count, a_viewports));
		std::lock_guard guard(bindings.lock);
		bindings.viewportCount = a_viewports ? (std::min)(a_count, static_cast<UINT>(bindings.viewports.size())) : 0;
		for (UINT i = 0; i < bindings.viewportCount; ++i)
			bindings.viewports[i] = a_viewports[i];
	}

	void STDMETHODCALLTYPE DeviceContextHandle::RSGetViewports(UINT* a_count, D3D11_VIEWPORT* a_viewports)
	{
		TW_FOREIGN_READ(true, RSGetViewports(a_count, a_viewports));
		std::lock_guard guard(bindings.lock);
		if (!a_count)
			return;
		if (!a_viewports) {
			*a_count = bindings.viewportCount;
			return;
		}
		for (UINT i = 0; i < *a_count; ++i)
			a_viewports[i] = i < bindings.viewportCount ? bindings.viewports[i] : D3D11_VIEWPORT{};
		*a_count = (std::min)(*a_count, bindings.viewportCount);
	}

	void STDMETHODCALLTYPE DeviceContextHandle::RSSetScissorRects(UINT a_count, const D3D11_RECT* a_rects)
	{
		TW_FOREIGN(RSSetScissorRects, RSSetScissorRects(a_count, a_rects));
		std::lock_guard guard(bindings.lock);
		bindings.scissorCount = a_rects ? (std::min)(a_count, static_cast<UINT>(bindings.scissors.size())) : 0;
		for (UINT i = 0; i < bindings.scissorCount; ++i)
			bindings.scissors[i] = a_rects[i];
	}

	void STDMETHODCALLTYPE DeviceContextHandle::RSGetScissorRects(UINT* a_count, D3D11_RECT* a_rects)
	{
		TW_FOREIGN_READ(false, RSGetScissorRects(a_count, a_rects));
		std::lock_guard guard(bindings.lock);
		if (!a_count)
			return;
		if (!a_rects) {
			*a_count = bindings.scissorCount;
			return;
		}
		for (UINT i = 0; i < *a_count; ++i)
			a_rects[i] = i < bindings.scissorCount ? bindings.scissors[i] : D3D11_RECT{};
		*a_count = (std::min)(*a_count, bindings.scissorCount);
	}

	void STDMETHODCALLTYPE DeviceContextHandle::IASetInputLayout(ID3D11InputLayout* a_layout)
	{
		TW_FOREIGN(IASetInputLayout, IASetInputLayout(twUnwrap.Essential(a_layout)));
		std::lock_guard guard(bindings.lock);
		bindings.inputLayout.copy_from(a_layout);
	}

	void STDMETHODCALLTYPE DeviceContextHandle::IAGetInputLayout(ID3D11InputLayout** a_layout)
	{
		TW_FOREIGN_READ(false, IAGetInputLayout(a_layout));
		std::lock_guard guard(bindings.lock);
		if (a_layout) {
			*a_layout = nullptr;
			if (bindings.inputLayout)
				bindings.inputLayout.copy_to(a_layout);
		}
	}

	void STDMETHODCALLTYPE DeviceContextHandle::IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY a_topology)
	{
		TW_FOREIGN(IASetPrimitiveTopology, IASetPrimitiveTopology(a_topology));
		bindings.topology = a_topology;
	}

	void STDMETHODCALLTYPE DeviceContextHandle::IAGetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY* a_topology)
	{
		TW_FOREIGN_READ(false, IAGetPrimitiveTopology(a_topology));
		if (a_topology)
			*a_topology = bindings.topology;
	}

	void STDMETHODCALLTYPE DeviceContextHandle::IASetVertexBuffers(UINT a_start, UINT a_count, ID3D11Buffer* const* a_buffers, const UINT* a_strides,
		const UINT* a_offsets)
	{
		TW_FOREIGN(IASetVertexBuffers, IASetVertexBuffers(a_start, a_count, twUnwrap.Essentials(a_buffers, a_count), a_strides, a_offsets));
		std::lock_guard guard(bindings.lock);
		for (UINT i = 0; i < a_count && a_start + i < bindings.vertexBuffers.size(); ++i) {
			bindings.vertexBuffers[a_start + i].copy_from(a_buffers ? a_buffers[i] : nullptr);
			bindings.strides[a_start + i] = a_strides ? a_strides[i] : 0;
			bindings.offsets[a_start + i] = a_offsets ? a_offsets[i] : 0;
		}
	}

	void STDMETHODCALLTYPE DeviceContextHandle::IAGetVertexBuffers(UINT a_start, UINT a_count, ID3D11Buffer** a_buffers, UINT* a_strides, UINT* a_offsets)
	{
		TW_FOREIGN_READ(false, IAGetVertexBuffers(a_start, a_count, a_buffers, a_strides, a_offsets));
		Load(bindings.vertexBuffers, a_start, a_count, a_buffers);
		std::lock_guard guard(bindings.lock);
		for (UINT i = 0; i < a_count; ++i) {
			const bool bound = a_start + i < bindings.vertexBuffers.size();
			if (a_strides)
				a_strides[i] = bound ? bindings.strides[a_start + i] : 0;
			if (a_offsets)
				a_offsets[i] = bound ? bindings.offsets[a_start + i] : 0;
		}
	}

	void STDMETHODCALLTYPE DeviceContextHandle::IASetIndexBuffer(ID3D11Buffer* a_buffer, DXGI_FORMAT a_format, UINT a_offset)
	{
		TW_FOREIGN(IASetIndexBuffer, IASetIndexBuffer(twUnwrap.Essential(a_buffer), a_format, a_offset));
		std::lock_guard guard(bindings.lock);
		bindings.indexBuffer.copy_from(a_buffer);
		bindings.indexFormat = a_format;
		bindings.indexOffset = a_offset;
	}

	void STDMETHODCALLTYPE DeviceContextHandle::IAGetIndexBuffer(ID3D11Buffer** a_buffer, DXGI_FORMAT* a_format, UINT* a_offset)
	{
		TW_FOREIGN_READ(false, IAGetIndexBuffer(a_buffer, a_format, a_offset));
		std::lock_guard guard(bindings.lock);
		if (a_buffer) {
			*a_buffer = nullptr;
			if (bindings.indexBuffer)
				bindings.indexBuffer.copy_to(a_buffer);
		}
		if (a_format)
			*a_format = bindings.indexFormat;
		if (a_offset)
			*a_offset = bindings.indexOffset;
	}

	void STDMETHODCALLTYPE DeviceContextHandle::ClearState()
	{
		if (auto* const twForeign = ForeignDraws::For(Detail::ThroughPatches(_ReturnAddress()),
				false))
			return ForeignDraws::ClearState(twForeign);
		// Only the kept binds. DXVK's context holds CS's own state in guest mode.
		bindings.Reset();
	}

	void DeviceContextHandle::Bindings::Reset()
	{
		std::lock_guard guard(lock);
		for (auto* stage : { &vs, &ps, &cs }) {
			for (auto& view : stage->srvs)
				view = nullptr;
			for (auto& buffer : stage->cbs)
				buffer = nullptr;
			for (auto& sampler : stage->samplers)
				sampler = nullptr;
		}
		vsShader = nullptr;
		psShader = nullptr;
		csShader = nullptr;
		gsShader = nullptr;
		hsShader = nullptr;
		dsShader = nullptr;
		for (auto& view : csUavs)
			view = nullptr;
		for (auto& view : rtvs)
			view = nullptr;
		dsv = nullptr;
		blend = nullptr;
		blendFactor = { 1.0f, 1.0f, 1.0f, 1.0f };
		sampleMask = 0xffffffffu;
		depthStencil = nullptr;
		stencilRef = 0;
		rasterizer = nullptr;
		viewportCount = scissorCount = 0;
		inputLayout = nullptr;
		topology = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
		for (auto& buffer : vertexBuffers)
			buffer = nullptr;
		strides = {};
		offsets = {};
		indexBuffer = nullptr;
		indexFormat = DXGI_FORMAT_UNKNOWN;
		indexOffset = 0;
	}

	void STDMETHODCALLTYPE DeviceContextHandle::Flush()
	{
		TW_CONTEXT_SITE(Flush);
		TW_FOREIGN_IMMEDIATE(return, Flush());
		if (twNative)
			return;
		TW_CONTEXT_FORWARD(Flush);
	}

	void STDMETHODCALLTYPE DeviceContextHandle::ExecuteCommandList(ID3D11CommandList* a_list, BOOL a_restore)
	{
		TW_CONTEXT_SITE(ExecuteCommandList);
		if (auto* const twForeign = ForeignDraws::For(twCaller, true)) {
			// What the plugin's own list writes isn't known.
			ForeignDraws::NoteKept();
			twForeign->ExecuteCommandList(a_list, a_restore);
			if (!a_restore)
				ForeignDraws::NoteStateReset();
			return;
		}
		core.Trip(twSite.slot, twSite.method, twCaller);
	}

	void STDMETHODCALLTYPE DeviceContextHandle::OMSetRenderTargetsAndUnorderedAccessViews(UINT a_count, ID3D11RenderTargetView* const* a_views,
		ID3D11DepthStencilView* a_depth, UINT a_uavStart, UINT a_uavCount, ID3D11UnorderedAccessView* const* a_uavs, const UINT* a_initialCounts)
	{
		TW_CONTEXT_SITE(OMSetRenderTargetsAndUnorderedAccessViews);
		if (auto* const twForeign = ForeignDraws::For(twCaller, false)) {
			if (!twNative)
				return twForeign->OMSetRenderTargetsAndUnorderedAccessViews(a_count, a_views, ForeignDraws::Plain(a_depth), a_uavStart, a_uavCount, a_uavs,
					a_initialCounts);
			ForeignDraws::Unwrapper twUnwrap{ .caller = twCaller, .method = twSite.method };
			// A count that keeps the bound UAVs comes with no array to read.
			auto* const* const uavs = a_uavCount == D3D11_KEEP_UNORDERED_ACCESS_VIEWS ? nullptr : twUnwrap.Array(a_uavs, a_uavCount);
			return ForeignDraws::SetRenderTargetsAndViews(twForeign, a_count, a_views, a_depth, a_uavStart, a_uavCount, uavs, a_initialCounts);
		}
		core.Trip(twSite.slot, twSite.method, twCaller);
	}

	void STDMETHODCALLTYPE DeviceContextHandle::SOSetTargets(UINT a_count, ID3D11Buffer* const* a_items, const UINT* a_offsets)
	{
		if (ForeignDraws::For(Detail::ThroughPatches(_ReturnAddress()), false))
			ForeignDraws::NoteStreamOutput(a_items && std::any_of(a_items, a_items + (std::min)(a_count, static_cast<UINT>(D3D11_SO_BUFFER_SLOT_COUNT)),
																  [](const ID3D11Buffer* a_buffer) { return a_buffer != nullptr; }));
		TW_FOREIGN(SOSetTargets, SOSetTargets(a_count, twUnwrap.Array(a_items, a_count), a_offsets));
		core.Trip(static_cast<std::uint16_t>(Slot::SOSetTargets), "SOSetTargets", const_cast<void*>(Detail::ThroughPatches(_ReturnAddress())));
	}

	// The engine binds nothing at these stages, so only another plugin's calls go anywhere.
#define TW_PLUGIN_STAGE_BIND(Name, Type)                                                                                              \
	void STDMETHODCALLTYPE DeviceContextHandle::Name(UINT a_start, UINT a_count, Type* const* a_items)                               \
	{                                                                                                                                 \
		TW_FOREIGN(Name, Name(a_start, a_count, twUnwrap.Array(a_items, a_count)));                                                   \
		core.Trip(static_cast<std::uint16_t>(Slot::Name), #Name, const_cast<void*>(Detail::ThroughPatches(_ReturnAddress())));        \
	}

	TW_PLUGIN_STAGE_BIND(GSSetShaderResources, ID3D11ShaderResourceView)
	TW_PLUGIN_STAGE_BIND(GSSetConstantBuffers, ID3D11Buffer)
	TW_PLUGIN_STAGE_BIND(GSSetSamplers, ID3D11SamplerState)
	TW_PLUGIN_STAGE_BIND(HSSetShaderResources, ID3D11ShaderResourceView)
	TW_PLUGIN_STAGE_BIND(HSSetConstantBuffers, ID3D11Buffer)
	TW_PLUGIN_STAGE_BIND(HSSetSamplers, ID3D11SamplerState)
	TW_PLUGIN_STAGE_BIND(DSSetShaderResources, ID3D11ShaderResourceView)
	TW_PLUGIN_STAGE_BIND(DSSetConstantBuffers, ID3D11Buffer)
	TW_PLUGIN_STAGE_BIND(DSSetSamplers, ID3D11SamplerState)

#undef TW_PLUGIN_STAGE_BIND
#undef TW_FOREIGN_READ
#undef TW_CONTEXT_FORWARD
#undef TW_FOREIGN_IMMEDIATE
#undef TW_FOREIGN_ORDERED
#undef TW_FOREIGN_GUEST_WRITE
#undef TW_FOREIGN
#undef TW_CONTEXT_SITE

	void STDMETHODCALLTYPE DeviceContextHandle::GetDevice(ID3D11Device** a_out)
	{
		if (auto* paired = device.load(std::memory_order_acquire)) {
			if (a_out) {
				paired->AddRef();
				*a_out = paired;
			}
			return;
		}
		if (core.Enter(static_cast<std::uint16_t>(Slot::GetDevice), "GetDevice", _ReturnAddress())) {
			static_cast<ID3D11DeviceContext*>(core.Wrapped())->GetDevice(a_out);
			return;
		}
		Detail::Zero(a_out);
	}


}
