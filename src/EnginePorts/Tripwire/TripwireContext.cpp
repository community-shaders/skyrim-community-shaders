#include "EnginePorts/Buffers/EngineBuffers.h"
#include "EnginePorts/Buffers/PluginGeometry.h"
#include "EnginePorts/Constants/EngineConstants.h"
#include "EnginePorts/Tripwire/PluginGaps.h"
#include "EnginePorts/Tripwire/TripwireHandles.h"
#include "EnginePorts/Tripwire/TripwireInternal.h"
#include "RenderGraph/Frame/TapErrors.h"

#include <algorithm>
#include <atomic>

namespace RenderGraph::Engine::Tripwire
{
	namespace
	{
		/** @brief Drops a call that passes an unbacked handle. Clears go silently, other work is a tap error. */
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

		/** @brief Another plugin's work on an engine resource, which does not happen. */
		void NoteDropped(const void* a_caller, const char* a_method)
		{
			PluginGaps::Note(a_caller, "ID3D11DeviceContext", a_method, "on an engine resource, dropped");
		}

		/** @brief A plugin's query runs at once, and measures the lists that run between its begin and its end. */
		void NoteMeasured(const void* a_caller, ID3D11Asynchronous* a_query)
		{
			winrt::com_ptr<ID3D11Query> query;
			if (!a_query || !ForeignDraws::WaitsForPresent() || FAILED(a_query->QueryInterface(IID_PPV_ARGS(query.put()))))
				return;
			D3D11_QUERY_DESC desc{};
			query->GetDesc(&desc);
			if (desc.Query != D3D11_QUERY_EVENT)
				PluginGaps::Note(a_caller, "ID3D11DeviceContext", "End", "of a query around draws that read an engine texture, which run at the next present, so it measures nothing");
		}

		/** @brief A plugin's clear of its own view, into its thread's list. */
		template <class View, class Value>
		void ForeignClear(ID3D11DeviceContext* a_foreign, const Detail::CallSite& a_site, void (STDMETHODCALLTYPE ID3D11DeviceContext::*a_clear)(View*, const Value*),
			View* a_view, const Value* a_values)
		{
			if (IsHandle(a_view))
				return NoteDropped(a_site.caller, a_site.method);
			if constexpr (std::is_same_v<View, ID3D11RenderTargetView>)
				a_view = ForeignDraws::ClearTarget(a_view);
			if (!a_view)
				return;
			(a_foreign->*a_clear)(a_view, a_values);
			ForeignDraws::NoteListWrite(a_view);
		}
	}

	// Another plugin's queries go to the side device's immediate context, after what it recorded before them. An engine handle
	// among the objects drops the call.
#define TW_FOREIGN_IMMEDIATE(Drop, Call, ...)                           \
	if (auto* const twSide = ForeignDraws::NativeImmediate(twCaller)) { \
		if (ForeignDraws::AnyHandle({ __VA_ARGS__ })) {                 \
			NoteDropped(twCaller, twSite.method);                       \
			Drop;                                                       \
		}                                                               \
		ForeignDraws::RunOpenList();                                    \
		return twSide->Call;                                            \
	}

	// Another plugin's copy, update, resolve or mip generation, in the plugin's order (ForeignDraws::OrderedWork).
#define TW_FOREIGN_ORDERED(Destination, Source, Call)                          \
	if (ForeignDraws::NativeImmediate(twCaller)) {                             \
		const ForeignDraws::OrderedWork twWork(twCaller, Destination, Source); \
		if (!twWork.context)                                                   \
			return NoteDropped(twCaller, twSite.method);                       \
		return twWork.Call;                                                    \
	}

	HRESULT STDMETHODCALLTYPE DeviceContextHandle::QueryInterface(REFIID a_riid, void** a_out)
	{
		if (a_out && a_riid == __uuidof(ID3DUserDefinedAnnotation))
			return Detail::Services().queryContext(a_riid, a_out);
		if (a_out && a_riid == __uuidof(ID3D10Multithread) && ForeignDraws::IsForeign(Detail::ThroughPatches(_ReturnAddress())))
			return ForeignDraws::QueryMultithread(static_cast<ID3D11DeviceContext*>(this), a_out);
		// A later context interface has methods the handle does not answer, so it is refused.
		if (a_out && IsNativeUpgradeIid(a_riid)) {
			NoteUpgradeRefused(core, a_riid, _ReturnAddress());
			*a_out = nullptr;
			return E_NOINTERFACE;
		}
		return Detail::QueryInterface(core, static_cast<ID3D11DeviceContext*>(this), kIids, a_riid, a_out, _ReturnAddress());
	}

	HRESULT STDMETHODCALLTYPE DeviceContextHandle::Map(ID3D11Resource* a_resource, UINT a_subresource, D3D11_MAP a_type, UINT a_flags,
		D3D11_MAPPED_SUBRESOURCE* a_out)
	{
		TW_SITE(Map);
		if (ForeignDraws::NativeImmediate(twCaller)) {
			if (ForeignDraws::AnyHandle({ a_resource })) {
				NoteDropped(twCaller, twSite.method);
				Detail::Zero(a_out);
				return E_INVALIDARG;
			}
			const HRESULT result = ForeignDraws::Map(twCaller, a_resource, a_subresource, a_type, a_flags, a_out);
			if (SUCCEEDED(result) && a_out)
				Buffers::PluginGeometry::Mapped(a_resource, a_type, *a_out);
			return result;
		}
		if (DropsUnbacked("Map", false, { a_resource })) {
			Detail::Zero(a_out);
			return E_INVALIDARG;
		}
		if (a_out && Constants::MapPool(a_resource, a_subresource, a_type, a_out))
			return S_OK;
		return Detail::Services().map(a_resource, a_subresource, a_type, a_flags, a_out);
	}

	void STDMETHODCALLTYPE DeviceContextHandle::Unmap(ID3D11Resource* a_resource, UINT a_subresource)
	{
		TW_SITE(Unmap);
		if (ForeignDraws::NativeImmediate(twCaller)) {
			if (!a_resource)
				return;
			Buffers::PluginGeometry::Unmapping(a_resource);
			if (ForeignDraws::AnyHandle({ a_resource }))
				return NoteDropped(twCaller, twSite.method);
			return ForeignDraws::Unmap(a_resource, a_subresource);
		}
		if (DropsUnbacked("Unmap", false, { a_resource }))
			return;
		if (Constants::UnmapPool(a_resource, a_subresource))
			return;
		Detail::Services().unmap(a_resource, a_subresource);
	}

	namespace
	{
		/** @brief A buffer only the GPU writes, with one of a_binds. An engine's vertex buffer of that kind is a mesh's or a skin partition's. */
		bool GpuOnlyBuffer(ID3D11Resource* a_resource, UINT a_binds)
		{
			return Detail::WithDescription(a_resource, [&]<class Desc>(const Desc& a_desc, auto) {
				if constexpr (std::is_same_v<Desc, D3D11_BUFFER_DESC>)
					return (a_desc.BindFlags & a_binds) && a_desc.Usage == D3D11_USAGE_DEFAULT && !a_desc.CPUAccessFlags;
				else
					return false;
			});
		}

		std::atomic<std::uint64_t> foreignVertexWrites{ 0 };

		/** @brief The geometry pool gets what a plugin copies into its mesh's buffer, when the CPU filled the source (PluginGeometry). */
		void FollowGeometryCopy(const void* a_caller, const char* a_method, ID3D11Resource* a_destination, std::uint64_t a_offset, ID3D11Resource* a_source,
			const D3D11_BOX* a_box)
		{
			using namespace Buffers::PluginGeometry;
			if (a_destination && a_source && ForeignDraws::IsForeign(a_caller) && Copied(a_destination, a_offset, a_source, a_box) == Copy::Unknown)
				PluginGaps::Note(a_caller, "ID3D11DeviceContext", a_method,
					"into a vertex or index buffer, from a source other than a staging or dynamic buffer the CPU filled. Only the plugin's own draws see it. A mesh in the "
					"scene keeps its last contents; UpdateSubresource changes them");
		}
	}

	void STDMETHODCALLTYPE DeviceContextHandle::UpdateSubresource(ID3D11Resource* a_resource, UINT a_subresource, const D3D11_BOX* a_box, const void* a_data,
		UINT a_rowPitch, UINT a_depthPitch)
	{
		TW_SITE(UpdateSubresource);
		// A plugin's write into an engine vertex buffer, such as a body morph uploaded straight to the GPU, is meant for the drawn mesh, so it is
		// applied and not dropped. It needs no order with the plugin's draw lists. Pool objects take it through the graph's uploads, and any other
		// buffer's copy is ordered behind the GPU's use of it, both from any thread.
		if (a_resource && a_data && ForeignDraws::IsForeign(twCaller)) {
			const bool engines = IsHandle(a_resource);
			if (GpuOnlyBuffer(a_resource, engines ? D3D11_BIND_VERTEX_BUFFER : D3D11_BIND_VERTEX_BUFFER | D3D11_BIND_INDEX_BUFFER)) {
				auto* const buffer = static_cast<ID3D11Buffer*>(a_resource);
				D3D11_BUFFER_DESC desc{};
				buffer->GetDesc(&desc);
				const std::uint64_t from = a_box ? a_box->left : 0;
				const std::uint64_t size = a_box ? std::uint64_t(a_box->right) - a_box->left : desc.ByteWidth;
				const bool pooled = Buffers::WriteGeometry(buffer, from, a_data, size);
				if (engines) {
					if (foreignVertexWrites.fetch_add(1, std::memory_order_relaxed) == 0)
						logger::info("[Tripwire] another plugin writes engine vertex buffers (a GPU body morph); the writes are applied");
					if (!pooled)
						Detail::Services().updateSubresource(a_resource, a_subresource, a_box, a_data, a_rowPitch, a_depthPitch);
					return;
				}
				// A plugin's own mesh buffer has a copy in the geometry pool, which the graph draws.
				if (!pooled)
					Buffers::PluginGeometry::Updated(buffer, from, a_data, size);
			} else if (!engines) {
				Buffers::PluginGeometry::Overwritten(a_resource);
			}
		}
		TW_FOREIGN_ORDERED(a_resource, nullptr, Update(a_subresource, a_box, a_data, a_rowPitch, a_depthPitch));
		if (DropsUnbacked("UpdateSubresource", false, { a_resource }))
			return;
		Detail::Services().updateSubresource(a_resource, a_subresource, a_box, a_data, a_rowPitch, a_depthPitch);
	}

	void STDMETHODCALLTYPE DeviceContextHandle::CopyResource(ID3D11Resource* a_destination, ID3D11Resource* a_source)
	{
		TW_SITE(CopyResource);
		FollowGeometryCopy(twCaller, twSite.method, a_destination, 0, a_source, nullptr);
		TW_FOREIGN_ORDERED(a_destination, a_source, context->CopyResource(a_destination, twWork.source));
		if (DropsUnbacked("CopyResource", false, { a_destination, a_source }))
			return;
		Detail::Services().copyResource(a_destination, a_source);
	}

	void STDMETHODCALLTYPE DeviceContextHandle::CopySubresourceRegion(ID3D11Resource* a_destination, UINT a_destinationSubresource, UINT a_x, UINT a_y, UINT a_z,
		ID3D11Resource* a_source, UINT a_sourceSubresource, const D3D11_BOX* a_box)
	{
		TW_SITE(CopySubresourceRegion);
		FollowGeometryCopy(twCaller, twSite.method, a_destination, a_x, a_source, a_box);
		TW_FOREIGN_ORDERED(a_destination, a_source,
			context->CopySubresourceRegion(a_destination, a_destinationSubresource, a_x, a_y, a_z, twWork.source, a_sourceSubresource, a_box));
		core.Trip(twSite.slot, twSite.method, twCaller);
	}

	void STDMETHODCALLTYPE DeviceContextHandle::GenerateMips(ID3D11ShaderResourceView* a_view)
	{
		TW_SITE(GenerateMips);
		winrt::com_ptr<ID3D11Resource> twMipsResource;
		if (a_view && ForeignDraws::NativeImmediate(twCaller)) {
			if (IsHandle(a_view))
				return NoteDropped(twCaller, twSite.method);
			a_view->GetResource(twMipsResource.put());
		}
		TW_FOREIGN_ORDERED(twMipsResource.get(), nullptr, context->GenerateMips(a_view));
		core.Trip(twSite.slot, twSite.method, twCaller);
	}

	void STDMETHODCALLTYPE DeviceContextHandle::ResolveSubresource(ID3D11Resource* a_destination, UINT a_destinationSubresource, ID3D11Resource* a_source,
		UINT a_sourceSubresource, DXGI_FORMAT a_format)
	{
		TW_SITE(ResolveSubresource);
		TW_FOREIGN_ORDERED(a_destination, a_source,
			context->ResolveSubresource(a_destination, a_destinationSubresource, twWork.source, a_sourceSubresource, a_format));
		core.Trip(twSite.slot, twSite.method, twCaller);
	}

	void STDMETHODCALLTYPE DeviceContextHandle::ClearRenderTargetView(ID3D11RenderTargetView* a_view, const FLOAT a_color[4])
	{
		TW_SITE(ClearRenderTargetView);
		if (auto* const twForeign = ForeignDraws::For(twCaller, ForeignDraws::Call::State))
			return ForeignClear(twForeign, twSite, &ID3D11DeviceContext::ClearRenderTargetView, a_view, a_color);
		if (DropsUnbacked("ClearRenderTargetView", true, { a_view }))
			return;
		Detail::Services().clearRenderTargetView(a_view, a_color);
	}

	// The engine clears no unordered access view.
#define TW_CLEAR_UNORDERED(Name, Value)                                                                          \
	void STDMETHODCALLTYPE DeviceContextHandle::Name(ID3D11UnorderedAccessView* a_view, const Value a_values[4]) \
	{                                                                                                            \
		TW_SITE(Name);                                                                                           \
		if (auto* const twForeign = ForeignDraws::For(twCaller, ForeignDraws::Call::Work))                       \
			return ForeignClear(twForeign, twSite, &ID3D11DeviceContext::Name, a_view, a_values);                \
		core.Trip(twSite.slot, twSite.method, twCaller);                                                         \
	}

	TW_CLEAR_UNORDERED(ClearUnorderedAccessViewUint, UINT)
	TW_CLEAR_UNORDERED(ClearUnorderedAccessViewFloat, FLOAT)
#undef TW_CLEAR_UNORDERED

	void STDMETHODCALLTYPE DeviceContextHandle::ClearDepthStencilView(ID3D11DepthStencilView* a_view, UINT a_flags, FLOAT a_depth, UINT8 a_stencil)
	{
		TW_SITE(ClearDepthStencilView);
		if (auto* const twForeign = ForeignDraws::For(twCaller, ForeignDraws::Call::Work)) {
			if (!IsHandle(a_view)) {
				twForeign->ClearDepthStencilView(a_view, a_flags, a_depth, a_stencil);
			} else {
				NoteDropped(twCaller, "ClearDepthStencilView");
			}
			return;
		}
		if (DropsUnbacked("ClearDepthStencilView", true, { a_view }))
			return;
		Detail::Services().clearDepthStencilView(a_view, a_flags, a_depth, a_stencil);
	}

	void STDMETHODCALLTYPE DeviceContextHandle::Begin(ID3D11Asynchronous* a_query)
	{
		TW_SITE(Begin);
		TW_FOREIGN_IMMEDIATE(return, Begin(a_query), a_query);
		// Intervals are not measured.
	}

	void STDMETHODCALLTYPE DeviceContextHandle::End(ID3D11Asynchronous* a_query)
	{
		TW_SITE(End);
		if (a_query && !IsHandle(a_query) && ForeignDraws::NativeImmediate(twCaller)) {
			ForeignDraws::RunOpenList();
			NoteMeasured(twCaller, a_query);
		}
		TW_FOREIGN_IMMEDIATE(return, End(a_query), a_query);
		Detail::Services().end(a_query);
	}

	HRESULT STDMETHODCALLTYPE DeviceContextHandle::GetData(ID3D11Asynchronous* a_query, void* a_data, UINT a_size, UINT a_flags)
	{
		TW_SITE(GetData);
		TW_FOREIGN_IMMEDIATE(Detail::ZeroBytes(a_data, a_size); return E_INVALIDARG, GetData(a_query, a_data, a_size, a_flags), a_query);
		return Detail::Services().getData(a_query, a_data, a_size, a_flags);
	}

	void STDMETHODCALLTYPE DeviceContextHandle::CSSetUnorderedAccessViews(UINT a_start, UINT a_count, ID3D11UnorderedAccessView* const* a_views, const UINT* a_initialCounts)
	{
		if (const void* const twBinder = Detail::ThroughPatches(_ReturnAddress()); auto* const twForeign = ForeignDraws::For(twBinder, ForeignDraws::Call::State)) {
			for (UINT i = 0; a_views && i < a_count; ++i)
				if (a_views[i] && !IsHandle(a_views[i]))
					ForeignDraws::NoteListWrite(a_views[i]);
			ForeignDraws::Unwrapper twUnwrap(twBinder, "CSSetUnorderedAccessViews");
			return twForeign->CSSetUnorderedAccessViews(a_start, a_count, twUnwrap.Array(a_views, a_count), a_initialCounts);
		}
	}

	void STDMETHODCALLTYPE DeviceContextHandle::OMSetRenderTargets(UINT a_count, ID3D11RenderTargetView* const* a_views, ID3D11DepthStencilView* a_depth)
	{
		if (auto* const twForeign = ForeignDraws::For(Detail::ThroughPatches(_ReturnAddress()), ForeignDraws::Call::State))
			return ForeignDraws::SetRenderTargets(twForeign, a_count, a_views, a_depth);
	}

	void STDMETHODCALLTYPE DeviceContextHandle::OMSetBlendState(ID3D11BlendState* a_state, const FLOAT a_factor[4], UINT a_sampleMask)
	{
		if (const void* const twBinder = Detail::ThroughPatches(_ReturnAddress()); auto* const twForeign = ForeignDraws::For(twBinder, ForeignDraws::Call::State)) {
			const ForeignDraws::Unwrapper twUnwrap(twBinder, "OMSetBlendState");
			return ForeignDraws::SetBlendState(twForeign, twUnwrap.Object(a_state), a_factor, a_sampleMask);
		}
	}

	void STDMETHODCALLTYPE DeviceContextHandle::OMGetBlendState(ID3D11BlendState** a_state, FLOAT a_factor[4], UINT* a_sampleMask)
	{
		if (ForeignDraws::Reader(Detail::ThroughPatches(_ReturnAddress()), false))
			return ForeignDraws::GetBlendState(a_state, a_factor, a_sampleMask);
		Detail::Zero(a_state);
		Detail::ZeroN(a_factor, 4);
		Detail::Zero(a_sampleMask);
	}

	void STDMETHODCALLTYPE DeviceContextHandle::ClearState()
	{
		if (auto* const twForeign = ForeignDraws::For(Detail::ThroughPatches(_ReturnAddress()), ForeignDraws::Call::State))
			return ForeignDraws::ClearState(twForeign);
	}

	void STDMETHODCALLTYPE DeviceContextHandle::Flush()
	{
		TW_SITE(Flush);
		if (ForeignDraws::NativeImmediate(twCaller))
			ForeignDraws::EndWorkerList();
		TW_FOREIGN_IMMEDIATE(return, Flush());
	}

	void STDMETHODCALLTYPE DeviceContextHandle::ExecuteCommandList(ID3D11CommandList* a_list, BOOL a_restore)
	{
		TW_SITE(ExecuteCommandList);
		if (auto* const twForeign = ForeignDraws::For(twCaller, ForeignDraws::Call::List)) {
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
		TW_SITE(OMSetRenderTargetsAndUnorderedAccessViews);
		if (auto* const twForeign = ForeignDraws::For(twCaller, ForeignDraws::Call::State)) {
			ForeignDraws::Unwrapper twUnwrap(twCaller, twSite.method);
			// Then it comes with no array to read.
			auto* const* const uavs = a_uavCount == D3D11_KEEP_UNORDERED_ACCESS_VIEWS ? nullptr : twUnwrap.Array(a_uavs, a_uavCount);
			return ForeignDraws::SetRenderTargetsAndViews(twForeign, a_count, a_views, a_depth, a_uavStart, a_uavCount, uavs, a_initialCounts);
		}
		core.Trip(twSite.slot, twSite.method, twCaller);
	}

	void STDMETHODCALLTYPE DeviceContextHandle::SOSetTargets(UINT a_count, ID3D11Buffer* const* a_items, const UINT* a_offsets)
	{
		TW_SITE(SOSetTargets);
		if (auto* const twForeign = ForeignDraws::For(twCaller, ForeignDraws::Call::State)) {
			ForeignDraws::Unwrapper twUnwrap(twCaller, twSite.method);
			return twForeign->SOSetTargets(a_count, twUnwrap.Array(a_items, a_count), a_offsets);
		}
		core.Trip(twSite.slot, twSite.method, twCaller);
	}

#undef TW_FOREIGN_IMMEDIATE
#undef TW_FOREIGN_ORDERED
}
