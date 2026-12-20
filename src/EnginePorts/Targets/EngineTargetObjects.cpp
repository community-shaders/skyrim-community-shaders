/**
* @brief The engine targets' objects and handles: each version's D3D11 objects behind the fields, the tripwire handles the fields
* hold, the accumulation volumes without memory, and the retarget of every changed target's handles when a revision is adopted.
*/
// volk must precede every Vulkan header in this translation unit.
#include <rhi_interop_vulkan.h>
#include "Snapshot/Holders.h"

#include "EnginePorts/Targets/EngineTargetSetInternal.h"

namespace RenderGraph::Engine::Targets
{
	namespace detail
	{
		// --- Objects: the current version's D3D11 objects behind each field ---

		ID3D11Device* Device()
		{
			auto* device = globals::d3d::device;
			if (!device)
				RenderGraph::Fatal("engine targets", "there is no D3D11 device to make the targets' views on");
			return device;
		}

		HRESULT DeviceView(ID3D11Resource* a_resource, const D3D11_RENDER_TARGET_VIEW_DESC& a_desc, winrt::com_ptr<ID3D11RenderTargetView>& a_out)
		{
			return Device()->CreateRenderTargetView(a_resource, &a_desc, a_out.put());
		}
		HRESULT DeviceView(ID3D11Resource* a_resource, const D3D11_SHADER_RESOURCE_VIEW_DESC& a_desc, winrt::com_ptr<ID3D11ShaderResourceView>& a_out)
		{
			return Device()->CreateShaderResourceView(a_resource, &a_desc, a_out.put());
		}
		HRESULT DeviceView(ID3D11Resource* a_resource, const D3D11_UNORDERED_ACCESS_VIEW_DESC& a_desc, winrt::com_ptr<ID3D11UnorderedAccessView>& a_out)
		{
			return Device()->CreateUnorderedAccessView(a_resource, &a_desc, a_out.put());
		}
		HRESULT DeviceView(ID3D11Resource* a_resource, const D3D11_DEPTH_STENCIL_VIEW_DESC& a_desc, winrt::com_ptr<ID3D11DepthStencilView>& a_out)
		{
			return Device()->CreateDepthStencilView(a_resource, &a_desc, a_out.put());
		}
	}

	namespace
	{
		D3D11_RENDER_TARGET_VIEW_DESC RtvDesc(DXGI_FORMAT a_format, UINT a_mip = 0)
		{
			D3D11_RENDER_TARGET_VIEW_DESC desc{};
			desc.Format = a_format;
			desc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
			desc.Texture2D.MipSlice = a_mip;
			return desc;
		}

		D3D11_SHADER_RESOURCE_VIEW_DESC SrvDesc(DXGI_FORMAT a_format, UINT a_mip = 0)
		{
			D3D11_SHADER_RESOURCE_VIEW_DESC desc{};
			desc.Format = a_format;
			desc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
			desc.Texture2D.MostDetailedMip = a_mip;
			desc.Texture2D.MipLevels = 1;
			return desc;
		}

		D3D11_UNORDERED_ACCESS_VIEW_DESC UavDesc(DXGI_FORMAT a_format, UINT a_mip = 0)
		{
			D3D11_UNORDERED_ACCESS_VIEW_DESC desc{};
			desc.Format = a_format;
			desc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
			desc.Texture2D.MipSlice = a_mip;
			return desc;
		}

		/** @brief An unbacked colour texture has no object. Its field gets the tripwire's unbacked handle (MakeHandle), in both modes. */
		void MakeUnbackedTexture(TextureField& a_field, const D3D11_TEXTURE2D_DESC& a_desc)
		{
			a_field.used = true;
			a_field.desc = a_desc;
			a_field.object = nullptr;
		}
	}

	namespace detail
	{
		/** @brief A colour target's objects for its current version, from its twins or as unbacked. */
		void BuildColour(std::uint32_t a_index, const Shape& a_shape)
		{
			auto& state = Set();
			auto& record = state.colours[a_index];
			const auto name = ColourName(a_index);
			const bool rtv = (a_shape.bindFlags & D3D11_BIND_RENDER_TARGET) != 0;
			const bool uav = (a_shape.bindFlags & D3D11_BIND_UNORDERED_ACCESS) != 0;
			if (record.mode == Mode::Backed) {
				TakeObject(record.texture, record.main->D3D11(), name);
				TakeObject(record.srv, record.main->SRV(), name + " SRV");
				if (rtv)
					TakeObject(record.rtv, record.main->RTV(), name + " RTV");
				if (uav)
					TakeObject(record.uav, record.main->UAV(), name + " UAV");
				if (record.copy) {
					TakeObject(record.textureCopy, record.copy->D3D11(), name + " Copy");
					TakeObject(record.srvCopy, record.copy->SRV(), name + " Copy SRV");
				}
				return;
			}
			if (record.mode == Mode::Unbacked) {
				MakeUnbackedTexture(record.texture, Desc2D(a_shape));
				auto* texture = record.texture.object.get();
				MakeView(record.srv, texture, SrvDesc(a_shape.format), name + " SRV");
				if (rtv)
					MakeView(record.rtv, texture, RtvDesc(a_shape.format), name + " RTV");
				if (uav)
					MakeView(record.uav, texture, UavDesc(a_shape.format), name + " UAV");
				if (a_shape.copy) {
					const auto copyShape = CopyShape(a_shape, record.copyFormat);
					MakeUnbackedTexture(record.textureCopy, Desc2D(copyShape));
					MakeView(record.srvCopy, record.textureCopy.object.get(), SrvDesc(copyShape.format), name + " Copy SRV");
				}
				return;
			}
			if (record.mode == Mode::MipView) {
				// Views of the source's mip, over its current version's object.
				const auto source = record.props.textureTarget;
				const auto& from = state.colours[source];
				const auto format = from.texture.desc.Format;
				const auto mip = static_cast<UINT>(record.props.mipLevel);
				// A level past the source's mips (the native camera depth's, kNativeCameraZLevels) gets no views.
				auto* texture = mip < from.texture.desc.MipLevels ? from.texture.object.get() : nullptr;
				MakeView(record.rtv, texture, RtvDesc(format, mip), fmt::format("{} RTV (mip {} of {})", name, mip, ColourName(source)));
				MakeView(record.srv, texture, SrvDesc(format, mip), fmt::format("{} SRV (mip {} of {})", name, mip, ColourName(source)));
				if (record.props.supportUnorderedAccess && (from.texture.desc.BindFlags & D3D11_BIND_UNORDERED_ACCESS))
					MakeView(record.uav, texture, UavDesc(format, mip), fmt::format("{} UAV (mip {} of {})", name, mip, ColourName(source)));
			}
		}

		void BuildDepth(std::uint32_t a_index)
		{
			auto& record = Set().depths[a_index];
			const auto name = DepthName(a_index);
			const auto formats = FormatsOf(record.props);
			TakeObject(record.texture, record.main->D3D11(), name);
			TakeObject(record.depthSrv, record.main->SRV(), name + " SRV");
			auto* texture = record.texture.object.get();
			const UINT slices = record.texture.desc.ArraySize;
			// The views fill fixed arrays: the version's own slice count is checked too, whichever set or shape made it.
			CheckDepthSlices(a_index, slices);
			const bool array = slices > 1;
			for (UINT slice = 0; slice < slices; ++slice) {
				D3D11_DEPTH_STENCIL_VIEW_DESC dsv{};
				dsv.Format = formats.dsv;
				if (array) {
					dsv.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2DARRAY;
					dsv.Texture2DArray.FirstArraySlice = slice;
					dsv.Texture2DArray.ArraySize = 1;
				} else {
					dsv.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
				}
				MakeView(record.views[slice], texture, dsv, fmt::format("{} DSV {}", name, slice));
				dsv.Flags = D3D11_DSV_READ_ONLY_DEPTH | (record.props.stencil ? static_cast<UINT>(D3D11_DSV_READ_ONLY_STENCIL) : 0u);
				MakeView(record.readOnlyViews[slice], texture, dsv, fmt::format("{} read-only DSV {}", name, slice));
			}
			if (record.props.stencil) {
				D3D11_SHADER_RESOURCE_VIEW_DESC srv{};
				srv.Format = DXGI_FORMAT_X24_TYPELESS_G8_UINT;
				if (array) {
					srv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
					srv.Texture2DArray.MipLevels = 1;
					srv.Texture2DArray.ArraySize = slices;
				} else {
					srv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
					srv.Texture2D.MipLevels = 1;
				}
				MakeView(record.stencilSrv, texture, srv, name + " stencil SRV");
			}
		}

		void BuildCube(std::uint32_t a_index)
		{
			auto& record = Set().cubes[a_index];
			const auto name = CubeName(a_index);
			TakeObject(record.texture, record.main->D3D11(), name);
			TakeObject(record.srv, record.main->SRV(), name + " SRV");
			for (UINT face = 0; face < 6; ++face) {
				D3D11_RENDER_TARGET_VIEW_DESC rtv{};
				rtv.Format = record.texture.desc.Format;
				rtv.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2DARRAY;
				rtv.Texture2DArray.FirstArraySlice = face;
				rtv.Texture2DArray.ArraySize = 1;
				MakeView(record.faces[face], record.texture.object.get(), rtv, fmt::format("{} RTV {}", name, face));
			}
		}

		// --- Handles ---

		Tripwire::Options HandleOptions(std::string a_name, std::shared_ptr<org::Resource> a_graph)
		{
			Tripwire::Options options;
			options.name = std::move(a_name);
			options.graph = std::move(a_graph);
			return options;
		}

		winrt::com_ptr<ID3D11RenderTargetView> TripwireView(ID3D11Resource* a_resource, const D3D11_RENDER_TARGET_VIEW_DESC& a_desc, Tripwire::Options a_options,
			ID3D11RenderTargetView* a_wrap)
		{
			return Tripwire::CreateRenderTargetView(a_resource, a_desc, std::move(a_options), a_wrap);
		}
		winrt::com_ptr<ID3D11ShaderResourceView> TripwireView(ID3D11Resource* a_resource, const D3D11_SHADER_RESOURCE_VIEW_DESC& a_desc, Tripwire::Options a_options,
			ID3D11ShaderResourceView* a_wrap)
		{
			return Tripwire::CreateShaderResourceView(a_resource, a_desc, std::move(a_options), a_wrap);
		}
		winrt::com_ptr<ID3D11UnorderedAccessView> TripwireView(ID3D11Resource* a_resource, const D3D11_UNORDERED_ACCESS_VIEW_DESC& a_desc, Tripwire::Options a_options,
			ID3D11UnorderedAccessView* a_wrap)
		{
			return Tripwire::CreateUnorderedAccessView(a_resource, a_desc, std::move(a_options), a_wrap);
		}
		winrt::com_ptr<ID3D11DepthStencilView> TripwireView(ID3D11Resource* a_resource, const D3D11_DEPTH_STENCIL_VIEW_DESC& a_desc, Tripwire::Options a_options,
			ID3D11DepthStencilView* a_wrap)
		{
			return Tripwire::CreateDepthStencilView(a_resource, a_desc, std::move(a_options), a_wrap);
		}

		void MakeHandle(TextureField& a_field, const std::string& a_name, const std::shared_ptr<org::Resource>& a_graph)
		{
			if (!a_field.used || a_field.handle)
				return;
			a_field.handle = a_field.object ? Tripwire::CreateTexture2D(a_field.desc, HandleOptions(a_name, a_graph), a_field.object.get()) :
			                                  Tripwire::CreateUnbackedTexture2D(a_field.desc, HandleOptions(a_name, a_graph));
		}

		void MakeHandle(VolumeField& a_field, const std::string& a_name, const std::shared_ptr<org::Resource>& a_graph)
		{
			if (!a_field.used || a_field.handle)
				return;
			a_field.handle = a_field.object ? Tripwire::CreateTexture3D(a_field.desc, HandleOptions(a_name, a_graph), a_field.object.get()) :
			                                  Tripwire::CreateUnbackedTexture3D(a_field.desc, HandleOptions(a_name, a_graph));
		}
	}

	namespace
	{
		template <class T, class D>
		void Retarget(FieldObject<T, D>& a_field, const std::shared_ptr<org::Resource>& a_graph)
		{
			if (!a_field.handle)
				return;
			Tripwire::Retarget(a_field.handle.get(), Tripwire::Target<D>{ a_field.object.get(), a_field.desc, a_graph, nullptr });
		}

		/** @brief The field moves from the version's object to the handle. */
		template <class T, class D>
		void InstallField(T*& a_field, FieldObject<T, D>& a_object, std::string_view a_name)
		{
			if (!a_object.handle || a_field == a_object.handle.get())
				return;
			if (a_field && a_field != a_object.object.get())
				RenderGraph::Fatal("engine targets", fmt::format("{}'s field holds an object the set did not put there", a_name));
			ReleaseField(a_field);
			PutField(a_field, a_object.handle.get());
		}

		template <class W, class T, class D>
			requires(!std::is_base_of_v<IUnknown, W>)
		void InstallField(W*& a_field, FieldObject<T, D>& a_object, std::string_view a_name)
		{
			InstallField(reinterpret_cast<T*&>(a_field), a_object, a_name);
		}
	}

	namespace detail
	{
		void Note(const void* a_handle, TargetRef a_ref)
		{
			if (a_handle)
				Set().identify.emplace(a_handle, a_ref);
		}

		std::shared_ptr<org::Resource> GraphOf(const Frame::DeclaredTexture2D& a_twin) { return a_twin ? a_twin->Graph() : nullptr; }
		std::shared_ptr<org::Resource> GraphOf(const Frame::DeclaredTexture3D& a_twin) { return a_twin ? a_twin->Graph() : nullptr; }

		// --- Per kind: handles, fields, retarget ---

		void ColourHandles(std::uint32_t a_index)
		{
			auto& state = Set();
			auto& record = state.colours[a_index];
			const auto name = ColourName(a_index);
			const auto graph = GraphOf(record.main);
			auto& data = ColourData(a_index);
			if (record.mode == Mode::MipView) {
				const auto source = record.props.textureTarget;
				auto* texture = state.colours[source].texture.handle.get();
				const auto mip = static_cast<std::uint8_t>(record.props.mipLevel);
				const auto sourceGraph = GraphOf(state.colours[source].main);
				MakeHandle(record.rtv, texture, name + " RTV", sourceGraph);
				MakeHandle(record.srv, texture, name + " SRV", sourceGraph);
				MakeHandle(record.uav, texture, name + " UAV", sourceGraph);
				InstallField(data.RTV, record.rtv, name);
				InstallField(data.SRV, record.srv, name);
				InstallField(data.UAV, record.uav, name);
				Note(record.rtv.handle.get(), { Kind::Colour, static_cast<std::uint16_t>(source), View::Rtv, 0, mip });
				Note(record.srv.handle.get(), { Kind::Colour, static_cast<std::uint16_t>(source), View::Srv, 0, mip });
				Note(record.uav.handle.get(), { Kind::Colour, static_cast<std::uint16_t>(source), View::Uav, 0, mip });
				return;
			}
			MakeHandle(record.texture, name, graph);
			auto* texture = record.texture.handle.get();
			MakeHandle(record.rtv, texture, name + " RTV", graph);
			MakeHandle(record.srv, texture, name + " SRV", graph);
			MakeHandle(record.uav, texture, name + " UAV", graph);
			const auto copyGraph = GraphOf(record.copy);
			MakeHandle(record.textureCopy, name + " Copy", copyGraph);
			MakeHandle(record.srvCopy, record.textureCopy.handle.get(), name + " Copy SRV", copyGraph);
			InstallField(data.texture, record.texture, name);
			InstallField(data.RTV, record.rtv, name);
			InstallField(data.SRV, record.srv, name);
			InstallField(data.UAV, record.uav, name);
			InstallField(data.textureCopy, record.textureCopy, name);
			InstallField(data.SRVCopy, record.srvCopy, name);
			const auto index = static_cast<std::uint16_t>(a_index);
			Note(record.texture.handle.get(), { Kind::Colour, index, View::Texture });
			Note(record.rtv.handle.get(), { Kind::Colour, index, View::Rtv });
			Note(record.srv.handle.get(), { Kind::Colour, index, View::Srv });
			Note(record.uav.handle.get(), { Kind::Colour, index, View::Uav });
			Note(record.textureCopy.handle.get(), { Kind::ColourCopy, index, View::Texture });
			Note(record.srvCopy.handle.get(), { Kind::ColourCopy, index, View::Srv });
		}

		void DepthHandles(std::uint32_t a_index)
		{
			auto& record = Set().depths[a_index];
			const auto name = DepthName(a_index);
			const auto graph = GraphOf(record.main);
			auto& data = DepthData(a_index);
			MakeHandle(record.texture, name, graph);
			auto* texture = record.texture.handle.get();
			const auto index = static_cast<std::uint16_t>(a_index);
			for (std::uint32_t slice = 0; slice < kMaxDepthSlices; ++slice) {
				MakeHandle(record.views[slice], texture, fmt::format("{} DSV {}", name, slice), graph);
				MakeHandle(record.readOnlyViews[slice], texture, fmt::format("{} read-only DSV {}", name, slice), graph);
				InstallField(data.views[slice], record.views[slice], name);
				InstallField(data.readOnlyViews[slice], record.readOnlyViews[slice], name);
				Note(record.views[slice].handle.get(), { Kind::Depth, index, View::Dsv, static_cast<std::uint8_t>(slice) });
				Note(record.readOnlyViews[slice].handle.get(), { Kind::Depth, index, View::ReadOnlyDsv, static_cast<std::uint8_t>(slice) });
			}
			MakeHandle(record.depthSrv, texture, name + " SRV", graph);
			MakeHandle(record.stencilSrv, texture, name + " stencil SRV", graph);
			InstallField(data.texture, record.texture, name);
			InstallField(data.depthSRV, record.depthSrv, name);
			InstallField(data.stencilSRV, record.stencilSrv, name);
			Note(texture, { Kind::Depth, index, View::Texture });
			Note(record.depthSrv.handle.get(), { Kind::Depth, index, View::Srv });
			Note(record.stencilSrv.handle.get(), { Kind::Depth, index, View::StencilSrv });
		}

		void CubeHandles(std::uint32_t a_index)
		{
			auto& record = Set().cubes[a_index];
			const auto name = CubeName(a_index);
			const auto graph = GraphOf(record.main);
			auto& data = CubeData(a_index);
			MakeHandle(record.texture, name, graph);
			auto* texture = record.texture.handle.get();
			const auto index = static_cast<std::uint16_t>(a_index);
			for (std::uint32_t face = 0; face < 6; ++face) {
				MakeHandle(record.faces[face], texture, fmt::format("{} RTV {}", name, face), graph);
				InstallField(data.cubeSideRTV[face], record.faces[face], name);
				Note(record.faces[face].handle.get(), { Kind::Cubemap, index, View::CubeFace, static_cast<std::uint8_t>(face) });
			}
			MakeHandle(record.srv, texture, name + " SRV", graph);
			InstallField(data.texture, record.texture, name);
			InstallField(data.SRV, record.srv, name);
			Note(texture, { Kind::Cubemap, index, View::Texture });
			Note(record.srv.handle.get(), { Kind::Cubemap, index, View::Srv });
		}
	}

	namespace
	{
		void RetargetColour(std::uint32_t a_index)
		{
			auto& state = Set();
			auto& record = state.colours[a_index];
			if (record.mode == Mode::MipView) {
				const auto graph = GraphOf(state.colours[record.props.textureTarget].main);
				Retarget(record.rtv, graph);
				Retarget(record.srv, graph);
				Retarget(record.uav, graph);
				return;
			}
			const auto graph = GraphOf(record.main);
			const auto copyGraph = GraphOf(record.copy);
			Retarget(record.texture, graph);
			Retarget(record.rtv, graph);
			Retarget(record.srv, graph);
			Retarget(record.uav, graph);
			Retarget(record.textureCopy, copyGraph);
			Retarget(record.srvCopy, copyGraph);
		}

		void RetargetDepth(std::uint32_t a_index)
		{
			auto& record = Set().depths[a_index];
			const auto graph = GraphOf(record.main);
			Retarget(record.texture, graph);
			for (std::uint32_t slice = 0; slice < kMaxDepthSlices; ++slice) {
				Retarget(record.views[slice], graph);
				Retarget(record.readOnlyViews[slice], graph);
			}
			Retarget(record.depthSrv, graph);
			Retarget(record.stencilSrv, graph);
		}

		void RetargetCube(std::uint32_t a_index)
		{
			auto& record = Set().cubes[a_index];
			const auto graph = GraphOf(record.main);
			Retarget(record.texture, graph);
			for (auto& face : record.faces)
				Retarget(face, graph);
			Retarget(record.srv, graph);
		}

		// --- Volumes ---

		D3D11_SHADER_RESOURCE_VIEW_DESC VolumeSrvDesc(DXGI_FORMAT a_format)
		{
			D3D11_SHADER_RESOURCE_VIEW_DESC desc{};
			desc.Format = a_format;
			desc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE3D;
			desc.Texture3D.MipLevels = 1;
			return desc;
		}

		D3D11_UNORDERED_ACCESS_VIEW_DESC VolumeUavDesc(DXGI_FORMAT a_format, UINT a_depth)
		{
			D3D11_UNORDERED_ACCESS_VIEW_DESC desc{};
			desc.Format = a_format;
			desc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE3D;
			desc.Texture3D.WSize = a_depth;
			return desc;
		}
	}

	namespace detail
	{
		/** @brief An accumulation volume: a handle over nothing, made when the engine first asks for it. CPU only. */
		void MakeUnbackedVolume(std::uint32_t a_index, const Shape& a_shape)
		{
			auto& record = Set().volumes[a_index];
			const auto name = VolumeName(a_index);
			record.shape = a_shape;
			record.texture.used = true;
			record.texture.desc = Desc3D(a_shape);
			record.texture.object = nullptr;
			MakeView(record.srv, record.texture.object.get(), VolumeSrvDesc(a_shape.format), name + " SRV");
			MakeView(record.uav, record.texture.object.get(), VolumeUavDesc(a_shape.format, a_shape.depthOrSlices), name + " UAV");
			MakeHandle(record.texture, name, nullptr);
			MakeHandle(record.srv, record.texture.handle.get(), name + " SRV", nullptr);
			MakeHandle(record.uav, record.texture.handle.get(), name + " UAV", nullptr);
			record.known = true;
		}

		/** @brief The fields of a volume the set made: its handles, and created = 1. */
		void FillVolume(std::uint32_t a_index)
		{
			auto& record = Set().volumes[a_index];
			auto& data = VolumeFieldsOf(a_index);
			const auto name = VolumeName(a_index);
			RefillField(data.texture, record.texture, name);
			RefillField(data.srv, record.srv, name);
			RefillField(data.uav, record.uav, name);
			data.created = 1;
		}

		// --- Adoption ---

		/**
		 * @brief After each revision's versions are adopted: points the handles of every target with a new version at it. A
		 * frame placement's layout replaces a texture at the same shape, so the twins' objects are compared, not only the shapes.
		 */
		void OnVersionsAdopted()
		{
			auto& state = Set();
			if (!g_handles.load(std::memory_order_acquire))
				return;
			const auto table = Frame::Vars::Adopted(Frame::Vars::EngineTargetShapes());
			const bool shapes = table != state.adopted;
			const auto replaced = [](const auto& a_field, const auto& a_twin) { return a_twin && a_field.object.get() != a_twin->D3D11(); };
			std::uint32_t retargeted = 0;
			std::array<bool, kColourSlots> colours{};
			for (std::uint32_t i = 0; i < kColourSlots; ++i) {
				auto& record = state.colours[i];
				colours[i] = table.colours[i] != state.adopted.colours[i] ||
				             (record.mode == Mode::Backed && (replaced(record.texture, record.main) || replaced(record.textureCopy, record.copy)));
				if (colours[i] && (record.mode == Mode::Backed || record.mode == Mode::Unbacked)) {
					BuildColour(i, table.colours[i]);
					++retargeted;
				}
			}
			// Mip views after their sources, since they read the source's new object.
			for (std::uint32_t i = 0; i < kColourSlots; ++i) {
				auto& record = state.colours[i];
				const bool changed = colours[i];
				const bool sourceChanged = record.mode == Mode::MipView && colours[record.props.textureTarget];
				if ((changed || sourceChanged) && record.mode == Mode::MipView)
					BuildColour(i, table.colours[i]);
				if ((changed || sourceChanged) && (record.mode == Mode::Backed || record.mode == Mode::Unbacked || record.mode == Mode::MipView))
					RetargetColour(i);
			}
			for (std::uint32_t i = 0; i < kDepthSlots; ++i) {
				if (!state.depths[i].main || (table.depths[i] == state.adopted.depths[i] && !replaced(state.depths[i].texture, state.depths[i].main)))
					continue;
				BuildDepth(i);
				RetargetDepth(i);
				++retargeted;
			}
			for (std::uint32_t i = 0; i < kCubeSlots; ++i) {
				if (!state.cubes[i].main || (table.cubes[i] == state.adopted.cubes[i] && !replaced(state.cubes[i].texture, state.cubes[i].main)))
					continue;
				BuildCube(i);
				RetargetCube(i);
				++retargeted;
			}
			if (!shapes) {
				if (!retargeted)
					return;
				Tripwire::MarkEngineBindingsDirty();
				logger::info("[ORG] engine target set: {} targets pointed at new versions of the same shape", retargeted);
				return;
			}
			state.adopted = table;
			// The engine draws at the size of the targets it has from now on.
			const auto display = Frame::Vars::Adopted(Frame::Vars::DisplaySize());
			EngineSize size = state.wanted;
			if (size.width != display.width || size.height != display.height)
				size = { display.width, display.height, { display.width, display.height } };
			// Game code reads the size (Scaleform's movie layout, the menu cursor's bounds). In native it is written on the game thread;
			// the render side takes its sizes from the adopted variables.
			if (Native::Active())
				GameThread::Write(GameWrite::kScreenSizeAfterResize, [size] { WriteGameScreenSize(size); });
			else
				WriteEngineSize(size);
			state.adoptedSize = size;
			Tripwire::MarkEngineBindingsDirty();
			logger::info("[ORG] engine target set: adopted {}x{} ({} targets pointed at new versions)", display.width, display.height, retargeted);
		}
	}

	namespace
	{
		[[maybe_unused]] const bool g_engineTargetHolders = ::Snapshot::Holders::Register({ .name = "EngineTargets.Identify", .bound = ::Snapshot::Holders::Bound::Process,
			.side = ::Snapshot::Holders::Side::Render, .count = [] { return ::Snapshot::Holders::Count{ .items = detail::Set().identify.size() }; },
			.limit = "fixed in practice: one per engine render target handle", .holds = "an engine target handle's target (keyed by its raw pointer)" });
	}
}
